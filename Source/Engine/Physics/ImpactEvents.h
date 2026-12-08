#pragma once

// ---------------------------------------------------------------------------
// Physics contact / impact events (To Do Lists/physics_contact_events_plan.md)
//
// PhysX tells us when two bodies START touching; this layer turns that into a
// plain-data ImpactEvent and hands it to C++ listeners once per fixed tick.
//
// FLOW
//   1. Bodies are TAGGED (tagActor) when they are created. The tag lives in
//      the shape's SIMULATION filter data -- the only thing the filter shader
//      may read (it runs on PhysX worker threads) -- so nothing can dangle:
//        word0 = IMPACT_* flags      word1 = BodyKind
//        word2 = entity id + 1 (0 = none)   word3 = surface (phase 2)
//      actor->userData is NOT used: it already holds the entity id and the tool
//      gun / gravity gun / ConstraintManager read it back.
//   2. filterShader(): same collision behaviour as PxDefaultSimulationFilterShader
//      (nothing in the engine ever set simulation filter data before this), plus
//      TOUCH_FOUND + contact points + PRE-SOLVER velocity on any pair where
//      either shape carries IMPACT_REPORT.
//   3. The PxSimulationEventCallback (inside fetchResults, main thread) only
//      RESOLVES and QUEUES. Never mutate the scene, damage, play sounds or
//      touch entities there.
//   4. Engine::run calls dispatch() once per fixed sub-tick, after
//      PhysicsManager::update(). Events from every PhysX substep are merged per
//      shape pair (keep the fastest), capped, then handed to listeners.
//
// An event carries VALUES, never pointers: a listener may kill an entity (a
// fracture), and the next event in the same batch may name that entity. Check
// entityId validity before using it.
//
// Speeds are pre-solve (velocity read in the callback is already resolved,
// i.e. ~0 for a body that just landed) and are measured at the contact point
// (angular velocity included). Units are engine units/sec; remember gravity is
// 4x (PHYSX_DEFAULT_GRAVITY): a 1 m drop lands at ~8.9 u/s.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <irrlicht.h>
#include <PxPhysicsAPI.h>

enum class BodyKind : uint8_t
{
	UNKNOWN = 0, // untagged dynamic / kinematic
	WORLD,       // untagged static (brushes, static props until phase 2), or tagged world
	PROP,        // static prop (phase 2)
	ENTITY,      // PhysicsSystem body of an ECS entity
	RAGDOLL,     // RagdollInstance link
	CHARACTER,   // character-controller capsule (player, NPCs)

	COUNT
};

const char* bodyKindName(BodyKind kind);

// Simulation filter word0 bits. Append only.
enum IMPACT_FLAG : uint32_t
{
	// This body asks for contact reports. Only ONE side of a pair needs it, so
	// static world and character capsules do not carry it: a falling crate
	// reports its hit on the floor, and on the player, by itself.
	IMPACT_REPORT = 1u << 0,
};

struct ImpactBody
{
	BodyKind kind     = BodyKind::UNKNOWN;
	int      entityId = -1;  // -1 = not an entity (world, untagged)
	uint16_t surface  = 0;   // phase 2: SurfaceId; 0 = default
	float    mass     = 0.0f; // 0 = infinite (static or kinematic)

	// Pre-solve velocity of this body AT the contact point, world units/sec.
	irr::core::vector3df velocity;
};

struct ImpactEvent
{
	// 'a' is the moving body whenever there is one: a pair with one infinite
	// side is ordered so that b is the infinite one (world, kinematic, CCT).
	ImpactBody a, b;

	irr::core::vector3df point;
	irr::core::vector3df normal;      // unit, points from b towards a

	float closingSpeed = 0.0f;        // along the normal, > 0 = approaching
	float tangentSpeed = 0.0f;        // sliding speed at the contact point
	float impulse      = 0.0f;        // summed contact impulse of the step (solver units)
};

class ImpactEvents
{
public:
	using Listener = std::function<void(const ImpactEvent&)>;

	// --- Wiring (PhysicsManager::createScene) -----------------------------------
	static physx::PxFilterFlags filterShader(
		physx::PxFilterObjectAttributes attributes0, physx::PxFilterData filterData0,
		physx::PxFilterObjectAttributes attributes1, physx::PxFilterData filterData1,
		physx::PxPairFlags& pairFlags, const void* constantBlock, physx::PxU32 constantBlockSize);

	static physx::PxSimulationEventCallback* callback();

	// --- Tagging -----------------------------------------------------------------
	// Writes the tag into every shape of 'actor'. Non-exclusive shapes (the
	// cook functions create them) are not writable while attached, so they are
	// detached, written and re-attached -- which assumes the shape belongs to
	// this actor alone, true for every entity's cooked shape. surface 0 keeps
	// the surface a shape already carries (the cook's per-hull/mesh one).
	//
	// Call before the actor's first simulate(). For an actor that has already
	// been simulated, pass refilter = true: existing pairs keep their old flags
	// otherwise.
	static void tagActor(physx::PxRigidActor* actor, BodyKind kind, int entityId,
	                     uint32_t flags, uint16_t surface = 0, bool refilter = false);

	// --- Surfaces of cooked triangle meshes -------------------------------------------
	// A brush chunk / prop is ONE triangle mesh built from several mesh buffers,
	// one texture each. The cook functions record which original triangle range
	// came from which buffer; a contact's internal face index is mapped back
	// through PxTriangleMesh::getTrianglesRemap() and looked up here.
	// Surface ids are E_MANAGED_MATERIAL values (0 = MAT_INVALID = default).
	struct SurfaceRun
	{
		physx::PxU32 firstTriangle; // ORIGINAL (pre-cook) triangle index
		uint16_t     surface;
	};
	// 'runs' in ascending firstTriangle order. Replaces any table for 'mesh'.
	static void     setTriangleSurfaces(const physx::PxTriangleMesh* mesh, std::vector<SurfaceRun> runs);
	static uint16_t triangleSurface(const physx::PxTriangleMesh* mesh, physx::PxU32 internalFaceIndex, uint16_t fallback);
	static void     forgetTriangleSurfaces(); // scene teardown
	static size_t   triangleSurfaceTables();

	// --- Body resolver ----------------------------------------------------------------
	// Optional, installed by the game: refines a body's surface after the
	// callback (an entity's DamageReceiverComponent override, its behaviour's
	// blood type, its mesh texture). Runs for both sides of every event, in
	// dispatch() and drain(), before any listener.
	using BodyResolver = std::function<void(ImpactBody&)>;
	static void setBodyResolver(BodyResolver resolver);

	// --- Listeners -----------------------------------------------------------------
	// Called in registration order. Returns a token for unsubscribe().
	static int  subscribe(Listener listener);
	static void unsubscribe(int token);

	// --- Per tick (Engine::run, after PhysicsManager::update) ---------------------
	// Hands the pending events to every listener, then draws the debug overlay.
	// 'dtMs' advances the debug overlay's clock only.
	static void dispatch(float dtMs);

	// Takes the pending events WITHOUT calling listeners (self-tests).
	static void drain(std::vector<ImpactEvent>& out);

	// Drops pending events and the debug overlay, and restarts warmTicks().
	static void clear();

	// Consecutive dispatch() ticks since clear(), or since a gap of more than
	// two seconds between dispatches (game mode off, a level load). Bodies
	// settle in the first few ticks of play; feedback should wait them out.
	static uint64_t warmTicks();

	// The dispatch clock: sum of the dtMs passed to dispatch(), ms.
	static float clockMs();

	// Queue entry point. The contact callback uses it; public for the self-tests.
	// keyA / keyB identify the shape pair for merging -- compared, never
	// dereferenced.
	static void push(const ImpactEvent& event, const void* keyA, const void* keyB);

	// --- Knobs (statics: cvars get cleared) -----------------------------------------
	static float minSpeed()            { return s_minSpeed; }
	static void  setMinSpeed(float v)  { s_minSpeed = v < 0.0f ? 0.0f : v; }
	static int   debug()               { return s_debug; }
	static void  setDebug(int level)   { s_debug = level; }

	static const size_t kMaxPerTick = 256;

	// --- Stats (phys_impact_stats) ---------------------------------------------------
	struct Stats
	{
		uint64_t touches        = 0; // TOUCH_FOUND pairs seen by the callback
		uint64_t removed        = 0; // skipped: a shape/actor was being removed
		uint64_t noPreVelocity  = 0; // fell back to post-solve velocity (should stay 0)
		uint64_t belowThreshold = 0; // closing speed under minSpeed
		uint64_t queued         = 0; // pushed
		uint64_t merged         = 0; // folded into an existing pair this tick
		uint64_t capped         = 0; // dropped by kMaxPerTick
		uint64_t dispatched     = 0; // delivered (or drained)
		uint64_t ticks          = 0; // dispatch() calls
		size_t   peakPerTick    = 0;
	};
	static const Stats& stats() { return s_stats; }
	static void resetStats()    { s_stats = Stats(); }
	static std::string describeStats();

	static std::string describe(const ImpactEvent& e);

private:
	friend class ImpactContactCallback; // ImpactEvents.cpp: counts into s_stats

	static float s_minSpeed;
	static int   s_debug;
	static Stats s_stats;
};
