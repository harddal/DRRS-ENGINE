#pragma once

#include <irrlicht.h>
#include <PxPhysicsAPI.h>

#include <spdlog/spdlog.h>
#include <cereal/cereal.hpp>

#define PHYSX_MAX_THREADS 4U

#define PHYSX_DEFAULT_SCALE 1.0f  // 1 meter standard size
#define PHYSX_DEFAULT_SPEED 9.81f // 9.81 meters per second standard speed

// --- Legacy time-compression tuning -------------------------------------
// PhysicsManager::update() used to call simulate(1/60) TWICE per 1/60s engine
// tick, so PhysX advanced at 2x real time. simulate() advances simulated time;
// it is not a solver-quality knob, so the second call bought speed, not
// accuracy. Everything tuned against dynamic actors was therefore tuned against
// a 2x clock: falls (distance goes as t^2) looked 4x heavy, and anything given a
// velocity travelled 2x further per wall-clock second.
//
// update() now substeps correctly and runs at 1x real time. To keep that tuning
// intact rather than silently re-balancing every prop and explosion, the
// compression is baked into the constants instead:
//
//   accelerations / continuous forces  x4   (gravity, buoyancy)
//   impulses / initial velocities      x2   (weapon splash forces)
//
// These are game-feel numbers, not physical ones. Dial them toward 9.81 / 1.0 to
// move to true real-time physics -- but expect every dynamic prop to go floaty,
// and note PlayerController hand-rolls its own gravity (g_gravity = 20.0f, x1.4
// falling) and is not affected either way.
#define PHYSX_DEFAULT_GRAVITY 0.0f, -39.24f, 0.0f // 4 x 9.81, see above
#define PHYSX_DEFAULT_MATERIAL 0.5f, 0.5f, 0.0f // static friction, dynamic friction, restitution

#define IRR_PHYSX_POS_SCALAR 1.0f
#define IRR_PHYSX_DIM_SCALAR 1.0f

enum RAYCAST_HIT_GROUP
{
    RHG_STATIC     = 1,
    RHG_DYNAMIC    = 2,
	RHG_PREFILTER  = 4,
	RHG_POSTFILTER = 8,
	RHG_ANY_HIT    = 16,
	RHG_NO_BLOCK   = 32,

	// Clip-brush shapes carry ONLY these words (no RHG_STATIC), so queries
	// masked to the structural groups skip them (see BrushManager::compileHeavy).
	RHG_CLIP_PLAYER  = 64,
	RHG_CLIP_MONSTER = 128,
	RHG_CLIP_WEAPON  = 256,

	// A living body, as opposed to world surface. Carried ALONGSIDE RHG_DYNAMIC
	// (not instead of it) by the player's character-controller capsule, so every
	// existing query masked to RHG_STATIC|RHG_DYNAMIC -- weapons, damage traces,
	// the whole lot -- still hits the player exactly as before.
	//
	// It exists to be EXCLUDED. A character is not floor and is not wall, and an
	// NPC probing for either must not find one: an unfiltered downward probe
	// treats the player's capsule as ground and stands the NPC on the player's
	// head. See PhysicsManager::raycast's excludeGroups parameter.
	RHG_CHARACTER    = 512,

	// A ragdoll limb (RagdollInstance). Carried ALONE, never with RHG_STATIC or
	// RHG_DYNAMIC, so every query masked to the structural groups -- NPC ground
	// probes, foot IK, wall slides, the player's CCT sweep, and raycast(), which
	// hardcodes STATIC|DYNAMIC -- passes straight through corpses. The CCT
	// still pushes limbs through the simulation, as a kinematic body.
	RHG_RAGDOLL      = 1024,
};

struct RaycastData
{
    bool hit;

    physx::PxRaycastBuffer data;

    RaycastData() : hit(false) {}
};

class UserErrorCallback : public physx::PxErrorCallback
{
public:
    void reportError(physx::PxErrorCode::Enum code, const char* message, const char* file, int line) override
    {
        spdlog::error("PhysX::PxErrorCallback: code {0}, {1}", code , message);
    }
};

struct PhysicsConfiguration
{
    bool gpu;

    int threads;

    template <class Archive>
    void serialize(Archive& archive)
    {
        archive(
            CEREAL_NVP(gpu), CEREAL_NVP(threads));
    }

    PhysicsConfiguration() :
        gpu(false), threads(0)
    {}
};

class PhysicsManager
{
public:
    PhysicsManager();
    ~PhysicsManager();

	static void destroy() {
		delete s_Instance;
		s_Instance = nullptr;
	}

    void update(irr::f32 dt);

    // DEPRECATED
	//void cookTriangleMeshFromFile(std::string file, physx::PxRigidDynamic*& actor, physx::PxVec3 pos = physx::PxVec3(0, 0, 0), physx::PxQuat rot = physx::PxQuat(0, physx::PxVec3(0, 1, 0)), physx::PxVec3 scale = physx::PxVec3(1, 1, 1));
	// DEPRECATED
   // void cookTriangleMesh(physx::PxRigidDynamic*& actor, physx::PxU32 nbVerts, physx::PxU32 triCount, void* verts, void* indices, physx::PxVec3 pos = physx::PxVec3(0, 0, 0), physx::PxQuat rot = physx::PxQuat(0, physx::PxVec3(0, 1, 0)), physx::PxVec3 scale = physx::PxVec3(1, 1, 1));
    
    void cookTriangleMeshFromMemory(irr::scene::IMesh* mesh, physx::PxRigidDynamic*& actor, physx::PxVec3 pos = physx::PxVec3(0, 0, 0), physx::PxQuat rot = physx::PxQuat(0, physx::PxVec3(0, 1, 0)), physx::PxVec3 scale = physx::PxVec3(1, 1, 1));
    void cookStaticTriangleMeshFromMemory(irr::scene::IMesh* mesh, physx::PxRigidStatic*& actor, physx::PxVec3 pos = physx::PxVec3(0, 0, 0), physx::PxQuat rot = physx::PxQuat(0, physx::PxVec3(0, 1, 0)), physx::PxVec3 scale = physx::PxVec3(1, 1, 1), physx::PxU32 queryFilterWord0 = RHG_STATIC);
    void cookConvexMeshFromMemory(irr::scene::IMesh* mesh, physx::PxRigidStatic*& actor, physx::PxVec3 pos = physx::PxVec3(0, 0, 0), physx::PxQuat rot = physx::PxQuat(0, physx::PxVec3(0, 1, 0)), physx::PxVec3 scale = physx::PxVec3(1, 1, 1));

    // 'excludeGroups' is a bitmask of RAYCAST_HIT_GROUP values to SKIP, and it
    // is not expressible as an include mask -- which is why it exists.
    //
    // PhysX's built-in query filter (NpQueryShared.h: applyFilterEquation) is a
    // bitwise AND: a shape is kept when queryWord0 & shapeWord0 is non-zero. It
    // can say "hit these groups"; it can never say "hit these EXCEPT". The
    // player's capsule must stay tagged RHG_DYNAMIC so weapons keep hitting it,
    // so no include mask can drop it from an NPC's ground probe. This installs
    // a PxQueryFlag::ePREFILTER callback instead, which PhysX runs IN ADDITION
    // to the AND equation, never in place of it -- so the structural-group mask
    // and the clip-brush exclusion below are both still in force.
    //
    // Costs a virtual call per candidate shape, so pass 0 (the default) unless
    // you actually need it.
    RaycastData raycast(irr::core::vector3df origin, irr::core::vector3df direction, double maxDistance,
                        int group = RHG_ANY_HIT, physx::PxU32 excludeGroups = 0);

    physx::PxMaterial* getDefaultMaterial() const { return m_material; }

    physx::PxController* createCCT(physx::PxCapsuleControllerDesc desc);

    physx::PxPhysics*           physics() const { return m_physics; }
    physx::PxScene*             scene()   const { return m_scene; }
    physx::PxCooking*           cooking() const { return m_cooking; }
    physx::PxControllerManager* cct()     const { return m_cctManager; }

    physx::PxU32 getSubstepCount() const { return m_substepCount; }
    void setSubstepCount(physx::PxU32 count) { m_substepCount = count < 1U ? 1U : count; }

    PhysicsConfiguration getConfiguration() const { return m_configuration; }
	void saveConfiguration(PhysicsConfiguration configuration);

    static PhysicsManager* Get() { return s_Instance; }

private:
    // Only Scene opens and closes the PhysX scene: see Engine::openScene().
    friend class Scene;
    void createScene();
    void destroyScene();

    static PhysicsManager* s_Instance;

    // Number of solver substeps the frame's timestep is DIVIDED into (see
    // update()). 1 reproduces the solver resolution per simulated second that
    // this project has always run at; raising it trades CPU for solver accuracy
    // and halves per-step displacement (which is what resists tunnelling).
    // It does NOT change how much time passes -- that bug is what it used to do.
    physx::PxU32 m_substepCount;

    PhysicsConfiguration m_configuration;

    physx::PxSceneDesc* m_sceneDesc;

    physx::PxDefaultAllocator m_allocator;
    UserErrorCallback m_errorCallback;

    physx::PxFoundation* m_foundation;
    physx::PxPhysics* m_physics;
    physx::PxDefaultCpuDispatcher* m_dispatcher;
	physx::PxCudaContextManager* m_cuda;
    physx::PxScene* m_scene;
    physx::PxControllerManager* m_cctManager;
    physx::PxCooking* m_cooking;
    physx::PxMaterial* m_material;
	physx::PxPvd*  m_pvd;
	physx::PxPvdTransport* m_transport;

    physx::PxVec3 m_gravity;
    physx::PxTolerancesScale m_scale;

};