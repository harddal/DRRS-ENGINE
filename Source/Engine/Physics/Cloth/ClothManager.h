#pragma once

#include <irrlicht.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "ClothDef.h"
#include "ClothInstance.h"
#include "ClothJobs.h"
#include "ClothMesh.h"
#include "ClothPhysX.h"
#include "Engine/Types.h"
#include "Engine/World/Systems/ClothSystem.h"

// ---------------------------------------------------------------------------
// Owns and ticks every simulated cloth (To Do Lists/cloth_solver_plan.md).
//
// TWO KINDS OF CLOTH, one list:
//   - entity cloth: a ClothComponent describes it, ClothSystem (owned here)
//     spawns / rebuilds / moves it. Its stiffness etc. come from the def.
//   - console cloth: cloth_spawn. Uses params() as its settings, and the
//     cloth_stiffness / cloth_damping / cloth_tethers commands retune it live.
//
// TICK ORDER:
//   update()  fixed-step loop, right after PhysicsManager::update(), game mode
//             only. Steps the solvers. From Phase 2 it reads the poses PhysX
//             just produced and queues forces for the next simulate().
//   frame()   once per RENDERED frame (Engine::run, after updateUI): reconcile
//             entity cloth, step the editor preview, push positions into the
//             meshes, debug lines. Not from the fixed loop, which runs 0, 1 or
//             2+ times per frame.
//
// LIFETIME: get() returns a heap object that is never destroyed. Static
// teardown would run after the Irrlicht device is gone (mesh nodes) and after
// WorldManager may still reference the anax system. Engine::clearScene()
// empties it between levels.
//
// SETTINGS live here as plain fields, not cvars: the console clears cvars (see
// PlayerBreath), and these must survive a scene change.
// ---------------------------------------------------------------------------
class ClothManager
{
public:
	static ClothManager& get();

	// --- spawning --------------------------------------------------------------

	// Entity cloth (or anything else with a def): the def's grid in 'frame'
	// (rotation + translation; see ClothInstance::gridFromDef). Returns the
	// id, or 0 on failure. 'console' marks it as retunable by the console.
	uint32_t spawn(const ClothDef& def, const irr::core::matrix4& frame, bool console);

	// Console cloth from an explicit grid; settings from params(), the
	// default ClothDef's look.
	uint32_t spawnGrid(const ClothGridDesc& desc);

	ClothInstance* find(uint32_t id);
	bool remove(uint32_t id);

	// The cloth's rendered mesh, or null (headless, or not built yet).
	const ClothMesh* mesh(uint32_t id);

	// Removes everything. Engine::clearScene calls this; entity cloth comes
	// back on the next frame() via the reconcile pass.
	int clear();

	// Stiffness / damping / tethers / look from 'def', in place.
	void applyDef(uint32_t id, const ClothDef& def);

	void setVisible(uint32_t id, bool visible);

	// --- ticking ---------------------------------------------------------------

	// dt in MILLISECONDS (the engine's unit); converted once, here.
	void update(float dtMs);

	// Once per rendered frame. dtMs = real frame time (editor preview steps
	// on it); gameMode = Engine::isGameMode().
	void frame(float dtMs, bool gameMode);

	ClothSystem& system() { return m_system; }

	// --- settings ----------------------------------------------------------------

	// Console cloth settings, and the global solver quality knob (substeps,
	// pushed to EVERY cloth each tick, with the scene's gravity).
	ClothSolver::Params& params() { return m_params; }

	// Pushes params()' stiffness / damping / tethers into every console cloth
	// (after a console command changed them).
	void applyParamsToConsoleCloth();

	// 0 off, 1 stretch edges coloured by strain + pins, 2 adds bend
	// constraints and tethers, 3 adds the colliders each cloth gathered.
	int  debugMode() const   { return m_debugMode; }
	void setDebugMode(int m) { m_debugMode = m; }

	// --- anchors and two-way coupling (Phase 3) -----------------------------------
	//
	// A cloth's ClothDef names up to two anchor entities (anchorA/B); which pins
	// hang from which is ClothDef::anchorMode. Every tick each anchor is looked
	// up again (by cached id, then by name): its PhysX body's pose if it has a
	// dynamic body, otherwise its transform. An anchor that has gone (killed,
	// fractured, renamed) RELEASES its pins and that part of the cloth falls.
	//
	// COUPLING: after a cloth steps, the impulses it exerted go back to PhysX
	// -- contact pushes and friction into the bodies under / against it, pin
	// reactions into the bodies it hangs from -- scaled by coupling() (0 =
	// one-way, cosmetic). Kinematic bodies (the player's CCT) take nothing. A
	// SLEEPING body is only woken when the cloth's push is a real fraction of
	// its own weight (kWakeRatio): a resting tarp must not keep every crate
	// under it awake forever.
	static void  setCoupling(float s) { s_coupling = s < 0.0f ? 0.0f : s; }
	static float coupling()           { return s_coupling; }
	static constexpr float kWakeRatio = 0.25f;

	enum AnchorState { ANCHOR_UNUSED = 0, ANCHOR_FOLLOWING, ANCHOR_PULLING, ANCHOR_MISSING, ANCHOR_RELEASED };
	// FOLLOWING = pins track a transform (no body, or a kinematic one);
	// PULLING = pins track a dynamic body and pull it in return.
	AnchorState anchorState(uint32_t id, int slot);

	// Editor, not simulating: has an anchor moved since the cloth was built?
	// (Then it is rebuilt at rest, so a dragged anchor drags the rest shape.)
	bool anchorsMoved(uint32_t id);

	// --- damage and tearing (Phase 4a) ---------------------------------------------
	//
	// Cloth is not in the PhysX scene, so PhysX rays never see it: weapons go
	// through these. Rounds and projectiles pass THROUGH cloth (it never stops
	// a shot); every crossing punches a hole and flicks the fabric along the
	// shot. Hooked in WaterBallistics::pierce (all hitscan), ::stepProjectile
	// (all projectiles) and WeaponEffects::explosionAt (all weapon blasts).
	//
	// Holes need the cloth's def to say tearable and the global switch on;
	// the push happens either way. Topology changes land on the next tick, in
	// one pass per cloth however many pellets hit it.
	struct ClothHit
	{
		uint32_t             cloth = 0;     // instance id
		uint32_t             tri   = 0;
		float                t     = 0.0f;  // 0..1 along the segment
		irr::core::vector3df point;
		irr::core::vector3df normal;        // facing the segment's start
	};

	// Nearest cloth crossing on from->to, if any.
	bool raycast(const irr::core::vector3df& from, const irr::core::vector3df& to, ClothHit& out);

	// A round along from->to: holes of holeRadius (< 0 = bulletHoleRadius())
	// x each cloth's ClothDef::holeScale at every crossing (at most
	// kMaxCrossingsPerShot per cloth), and a push along the shot. Returns the
	// number of crossings.
	int shoot(const irr::core::vector3df& from, const irr::core::vector3df& to, float holeRadius = -1.0f);

	// A blast: every particle within 'radius' thrown outward (speed at the
	// centre, units/s, falling to 0 at the edge; < 0 = blastSpeed()), and a
	// ragged hole torn around the centre (ClothInstance::doomBlast). Walls do
	// not shelter cloth from it.
	void explode(const irr::core::vector3df& centre, float radius, float speed = -1.0f);

	static constexpr int kMaxCrossingsPerShot = 4;

	// A blade swept from a0-b0 to a1-b1 through every cloth (Phase 4b): a
	// clean cut along the swept surface (ClothInstance::cut), and what was cut
	// is nudged along the swing. Whatever comes free falls as a piece at once.
	// Returns edges cut, over all cloth.
	int slash(const irr::core::vector3df& a0, const irr::core::vector3df& b0,
	          const irr::core::vector3df& a1, const irr::core::vector3df& b1);
	// Any blade surface: world points, 3 per triangle. 'sweep' = the swing's
	// direction (the nudge), may be zero.
	int slashSurface(const std::vector<irr::core::vector3df>& blade, const irr::core::vector3df& sweep);

	// A melee swing: a blade from 'pivot' out to 'reach', turned from
	// direction 'from' to 'to' (unit vectors, < 180 degrees apart) in 'steps'
	// wedges -- the knife's, pitchfork's and sword's arcs.
	int slashArc(const irr::core::vector3df& pivot, const irr::core::vector3df& from,
	             const irr::core::vector3df& to, float reach, int steps = 8);

	// Plain statics, like the other switches (cvars are cleared on scene change).
	static void  setTearing(bool on)            { s_tearing = on; }
	static bool  tearing()                      { return s_tearing; }
	// Substeps grow with a cloth's resolution past this many segments
	// (ClothSolver.h, RESOLUTION): 8 x segments / this, at most kMaxSubsteps.
	// 0 = every cloth at the global count.
	// Resting cloth stops simulating (ClothInstance.h, SLEEPING). Off =
	// everything simulates every tick (for comparisons / debugging).
	static void  setSleepEnabled(bool on)       { s_sleep = on; }
	static bool  sleepEnabled()                 { return s_sleep; }
	// Self-collision, global switch (per cloth: ClothDef::selfCollide).
	static void  setSelfCollision(bool on)      { s_self = on; }
	static bool  selfCollision()                { return s_self; }
	// Cloths step in parallel on PhysX's idle workers (ClothJobs.h): at most
	// this many helpers join the main thread. 0 = everything on the main thread.
	static void  setMaxThreads(int n)           { s_threads = n < 0 ? 0 : n; }
	static int   maxThreads()                   { return s_threads; }

	// --- LOD -------------------------------------------------------------------
	// A cloth nobody looks at closely steps every Nth tick at the NORMAL dt:
	// slow motion, the same physics. Measured first (scratchpad lodprobe), the
	// obvious knobs are not an option: this solver's stiffness IS its
	// iteration count, so fewer substeps or a longer dt (stepping every Nth
	// tick with N x dt) stretch it -- half the substeps leave a 48-seg drape
	// resting at 1.41 (peaks 2.16, past tearStretch 1.6) and give a 32-seg heap
	// 500 crossings while costing MORE (self-collision pairs). Slow motion kept
	// every case at full-rate stretch with no crossings, at 1/N the cost.
	//   OFFSCREEN  bounds (plus a margin) outside the active camera's frustum
	//              -> one full step every s_lodOffscreen ticks (staggered by id).
	//              Cheapest (a step's fixed cost -- self-collision gather etc. --
	//              is paid once), but lumpy: the tick it steps costs what every
	//              tick did before. Nobody sees the 15 Hz motion.
	//   FAR        on screen, but its bounding sphere spans less than
	//              s_lodFarSize of the screen height -> SPREAD: every tick,
	//              1/s_lodFar of the substeps over the matching share of dt.
	//              Same substep length, so the same physics, and it still moves
	//              every frame; saves less (measured: flag 0.40 -> 0.30 ms,
	//              48-seg drape 2.2 -> 1.84 at 1/2) since the per-step costs stay.
	// It must not be driven from outside in slow motion (a carried banner
	// stepped slow: stretch 2.5, 83 crossings), so it runs at full rate while
	// DISTURBED (ClothInstance::disturbed: a pin moving, a hit, push, cut,
	// blast -- anything that wakes it -- for half a second after) or while a
	// moving body is within reach (it would sink into a slow sheet). Skipped
	// ticks still carry the pins' last reaction into anchor bodies (as asleep:
	// a body holding cloth keeps its weight); contact pushes come only from
	// steps. Staggered by cloth id so slowed cloths don't all step together.
	// No camera (headless, tests) = full rate. Editor: the ACTIVE camera only.
	static void  setLodEnabled(bool on)         { s_lod = on; }
	static bool  lodEnabled()                   { return s_lod; }
	static void  setLodStrides(int offscreenStride, int farStride)   // ('far' is a windows.h macro)
	{
		s_lodOffscreen = offscreenStride < 1 ? 1 : (offscreenStride > 16 ? 16 : offscreenStride);
		s_lodFar       = farStride < 1 ? 1 : (farStride > 16 ? 16 : farStride);
	}
	static int   lodOffscreenStride()           { return s_lodOffscreen; }
	static int   lodFarStride()                 { return s_lodFar; }
	// Over 1 catches cloth bigger than the screen: a test aid (every on-screen cloth "far").
	static void  setLodFarSize(float f)         { s_lodFarSize = f < 0.0f ? 0.0f : (f > 100.0f ? 100.0f : f); }
	static float lodFarSize()                   { return s_lodFarSize; }
	enum LodState { LOD_FULL = 0, LOD_FAR, LOD_OFFSCREEN, LOD_HELD_DISTURBED, LOD_HELD_BODY };
	// This tick's decision for one cloth (stride 1 = every tick); -1 = no such cloth.
	int          lodStride(uint32_t id);
	int          lodState(uint32_t id);
	size_t       sleepingCount() const;

	static void  setSubstepResolution(int segments) { s_substepRes = segments < 0 ? 0 : segments; }
	static int   substepResolution()            { return s_substepRes; }
	static constexpr int kMaxSubsteps = 32;
	// The substeps a cloth of that resolution runs (the global count, scaled).
	int          substepsFor(int resolution) const;

	static void  setMaxTearsPerTick(int n)      { s_maxTears = n < 1 ? 1 : n; }
	static int   maxTearsPerTick()              { return s_maxTears; }
	static void  setBulletHoleRadius(float r)   { s_bulletHole = r < 0.0f ? 0.0f : r; }
	static float bulletHoleRadius()             { return s_bulletHole; }
	static void  setProjectileHoleRadius(float r) { s_projectileHole = r < 0.0f ? 0.0f : r; }
	static float projectileHoleRadius()         { return s_projectileHole; }
	static void  setBulletPush(float s)         { s_bulletPush = s; }
	static float bulletPush()                   { return s_bulletPush; }
	static void  setSlashPush(float s)          { s_slashPush = s; }
	static float slashPush()                    { return s_slashPush; }
	static void  setBlastSpeed(float s)         { s_blastSpeed = s; }
	static float blastSpeed()                   { return s_blastSpeed; }
	// Torn-off pieces are removed after this long (seconds); and never more
	// than kMaxPieces at once (oldest first).
	static void  setPieceLifetime(float s)      { s_pieceLife = s < 0.5f ? 0.5f : s; }
	static float pieceLifetime()                { return s_pieceLife; }
	static constexpr size_t kMaxPieces = 24;

	size_t pieceCount() const;

	// Global collision switch (debugging; per-cloth is ClothDef::collide).
	static void setCollisionEnabled(bool on) { s_collision = on; }
	static bool collisionEnabled()           { return s_collision; }

	// Simulate entity cloth in the editor (otherwise it shows its rest shape).
	// A plain static like ParticleSystem's: cvars are cleared on scene change.
	static void setEditorPreview(bool on) { s_editorPreview = on; }
	static bool editorPreview()           { return s_editorPreview; }

	// Drags the most recently spawned cloth's pins with the camera's
	// translation. Phase 0 test aid; anchors replace it in Phase 3.
	void setFollowCamera(bool on);
	bool followCamera() const { return m_followId != 0; }

	// --- stats ---------------------------------------------------------------

	size_t count() const { return m_entries.size(); }
	size_t particleCount() const;
	float  lastTickMs() const { return m_lastTickMs; }
	float  avgTickMs()  const { return m_avgTickMs; }
	float  peakTickMs() const { return m_peakTickMs; }
	void   resetStats() { m_peakTickMs = 0.0f; m_avgTickMs = m_lastTickMs; }

	void describe(std::vector<std::string>& out) const;

private:
	ClothManager() = default;

	struct Anchor
	{
		std::string         name;                          // empty = slot unused
		entityid            entity = _entity_null_value;   // cached; re-checked against name
		irr::core::matrix4  built;                         // anchor frame when bound
		irr::core::matrix4  lastDelta;                     // last slot transform
		bool                hadBody = false;               // frame source when bound
		int                 state   = ANCHOR_UNUSED;
		physx::PxRigidDynamic* liveBody = nullptr;         // THIS TICK only (coupling)
	};

	struct Entry
	{
		std::unique_ptr<ClothInstance> inst;
		std::unique_ptr<ClothMesh>     mesh;    // null when headless or build failed
		ClothDef                       look;    // texture / colour / tiling in use
		std::unique_ptr<ClothPhysXCollider> physx;   // created on first collision gather
		bool                           collide = true;
		Anchor                         anchors[ClothInstance::kSlotCount];   // [kSlotSelf] unused
		bool                           console = false;
		bool                           visible = true;
		bool                           piece   = false;   // torn off another cloth; ages out
		float                          age     = 0.0f;    // seconds simulated (pieces)
		bool                           stepped = false;   // stepped this tick (stepAll)
		bool                           live    = false;   // ticked: stepped OR skipped by LOD
		int                            lodStride = 1;
		int                            lodState  = LOD_FULL;
		float                          stepDt    = 0.0f;   // this tick's step (< dt when LOD FAR spreads)
	};

	Entry*   entry(uint32_t id);
	uint32_t add(std::unique_ptr<ClothInstance> inst, const ClothDef& look, bool console);
	// 'tearing' = game mode: the editor preview never tears.
	void     stepAll(float dtSeconds, bool tearing);
	void     spawnPieces(std::vector<ClothPiece>& pieces, const ClothSolver::Params& params, const ClothDef& look,
	                     bool collide);
	void     retirePieces();
	void     debugDraw();
	static void drawColliders(class RenderManager& rm, const ClothColliderSet& set,
	                          const irr::core::vector3df& origin);

	ClothSolver::Params paramsFor(const ClothDef& def) const;

	void bindAnchors(Entry& e, const ClothDef& def);
	void updateAnchors(Entry& e, std::vector<const physx::PxRigidActor*>& ignore);
	// 'stepped' false = an LOD-skipped tick: pin reactions only.
	void applyCoupling(Entry& e, float dt, bool stepped);

	ClothSystem         m_system;
	ClothSolver::Params m_params;

	std::vector<Entry> m_entries;
	uint32_t m_nextId = 1;

	int m_debugMode = 0;

	uint32_t             m_followId = 0;
	irr::core::vector3df m_followStart;

	float m_lastTickMs = 0.0f;
	float m_avgTickMs  = 0.0f;
	float m_peakTickMs = 0.0f;

	static bool  s_editorPreview;
	static bool  s_collision;
	static float s_coupling;
	static bool  s_tearing;
	static int   s_maxTears;
	static int   s_substepRes;
	static bool  s_sleep;
	static bool  s_self;
	static float s_bulletHole;
	static float s_projectileHole;
	static float s_bulletPush;
	static float s_slashPush;
	static float s_blastSpeed;
	static float s_pieceLife;

	uint32_t m_blastSeed = 0x9E3779B9u;

	// Parallel step (stepAll phase 2).
	ClothJobs           m_jobs;
	std::vector<Entry*> m_jobOrder;
	int                 m_lastHelpers   = 0;      // workers that joined last tick
	size_t              m_lastHelperRan = 0;      // cloths they stepped
	float               m_lastStepWallMs = 0.0f;  // the parallel phase, wall clock
	float               m_lastStepSumMs  = 0.0f;  // sum of the cloths' own step times
	static int          s_threads;

	// LOD (header: LOD).
	struct LodView
	{
		bool                       valid = false;
		irr::core::vector3df       eye;
		irr::scene::SViewFrustum   frustum;
		float                      tanHalfFov = 0.0f;
	};
	LodView  lodView() const;
	void     lodClassify(const LodView& view, const irr::core::aabbox3df& bounds, int& stride, int& state) const;
	uint32_t m_tick = 0;
	static bool  s_lod;
	static int   s_lodOffscreen;
	static int   s_lodFar;
	static float s_lodFarSize;
};
