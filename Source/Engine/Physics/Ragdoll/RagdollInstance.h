#pragma once

#include "Engine/Animation/AnimPose.h"
#include "Engine/Physics/Ragdoll/RagdollRig.h"

#include <PxPhysicsAPI.h>
#include <irrlicht.h>

#include <vector>

// What hit the body, in engine terms. The game fills it from its own
// DamageContext; the engine never sees that type.
struct RagdollHit
{
    bool valid = false;

    irr::core::vector3df point;       // world
    irr::core::vector3df direction;   // unit; for a blast, centre -> body
    bool                 explosive = false;

    // Total impulse, mass x velocity. A shot puts all of it on the nearest
    // link; a blast spreads it over every link by mass, so the whole body
    // takes the same kick.
    float impulse = 0.0f;
};

// Per-activation knobs. RagdollSystem owns the live values (console cvars).
struct RagdollTuning
{
    physx::PxU32 positionIterations = 16;
    physx::PxU32 velocityIterations = 4;

    float linearDamping   = 0.05f;
    float angularDamping  = 0.15f;
    float jointDamping    = 0.0f;    // drive damping on every joint; 0 = free
    float maxDepenetration = 3.0f;   // units/sec - a limb spawned inside a wall must not fire out of it
    float maxLinearSpeed  = 30.0f;   // no CCD, so keep it below what tunnels a thin brush
    float maxAngularSpeed = 30.0f;   // rad/sec
    float sleepThreshold  = 0.05f;   // mass-normalised kinetic energy
    float maxImpulse      = 400.0f;

    bool  disableGravity  = false;   // RagdollSystem supplies its own scaled gravity
};

// One live maximal-coordinate PxArticulation.
//
// THE ONLY FILE THAT NAMES THE ARTICULATION TYPE. Maximal articulations are
// gone in PhysX 5; if they are ever replaced (D6 joints, reduced coordinate),
// the profile, rig and system do not change.
//
// The pose goes both ways through SkeletonTopology's matrix mirror of
// CSkinnedMesh, never through SJoint::Animated* - the mesh is shared by every
// node that loaded it, and those fields hold whichever node animated last.
class RagdollInstance
{
public:
    RagdollInstance() = default;
    ~RagdollInstance() { release(); }

    RagdollInstance(const RagdollInstance&)            = delete;
    RagdollInstance& operator=(const RagdollInstance&) = delete;

    // Build the articulation at 'pose' under 'nodeWorld' (the mesh node's
    // absolute transformation) and add it to the scene.
    //
    // 'prevPose' (optional) is the same animation 'prevDt' seconds earlier; the
    // two are differenced into per-link velocities, so a running body keeps its
    // stride. 'nodeVelocity' is how fast the whole node was travelling, world
    // units/sec, and is added to every link.
    bool activate(const RagdollRig& rig, const irr::core::matrix4& nodeWorld,
                  const AnimPose& pose, const AnimPose* prevPose, float prevDt,
                  const irr::core::vector3df& nodeVelocity, const RagdollTuning& tuning);

    void release();

    bool active() const { return m_articulation != nullptr; }
    bool sleeping() const;

    void applyHit(const RagdollHit& hit, float maxImpulse);

    // An extra acceleration on every link, for a gravity scale other than 1.
    // Skipped while asleep: a force wakes an articulation, and one that is
    // pushed every step never sleeps.
    void addAcceleration(const physx::PxVec3& accel);

    // Water: each link floats by its own density divided by 'floatRatio' (body
    // density over water density - below 1 floats, riding that fraction
    // under), so the ragdoll's mass units never have to agree with
    // PhysicsComponent::density. 'gravityScale' matches a scaled gravity.
    void applyBuoyancy(const std::vector<std::pair<irr::core::vector3df, irr::core::vector3df>>& zones,
                       float floatRatio, float gravityScale);

    // Root body's joint origin at activation, world.
    irr::core::vector3df rootCaptured() const { return RagdollMath::irrv(m_rootCaptured); }

    // The simulated pose, written into 'out' (same layout as the captured
    // pose). 'nodeShift' is the world translation the node must move by, from
    // where it was at activation, for the node to stay with the root body -
    // add it to the captured node position.
    //
    // Merged joints keep their captured local transform; a body joint's local
    // absorbs the rest.
    void readback(AnimPose& out, irr::core::vector3df& nodeShift) const;

    // World capsule of each body, for the debug draw.
    size_t bodyCount() const { return m_links.size(); }
    physx::PxArticulationLink* body(size_t i) const { return i < m_links.size() ? m_links[i] : nullptr; }
    bool   bodyCapsule(size_t i, irr::core::vector3df& a, irr::core::vector3df& b, float& radius) const;

    // Joint frames of body i's inbound joint, world space: [0] parent side,
    // [1] child side. False for the root.
    bool jointFrames(size_t i, physx::PxTransform& parentSide, physx::PxTransform& childSide) const;

    const RagdollRig* rig() const { return m_rig; }
    const AnimPose&   capturedPose() const { return m_captured; }
    float             nodeScale() const { return m_scale; }

    // Index of the link nearest a world point (its capsule segment), or -1.
    int nearestLink(const irr::core::vector3df& point) const;

private:
    const RagdollRig* m_rig = nullptr;

    physx::PxArticulation*                 m_articulation = nullptr;
    std::vector<physx::PxArticulationLink*> m_links;   // one per rig body
    std::vector<float>                      m_linkVolume;

    AnimPose                        m_captured;
    std::vector<irr::core::matrix4> m_capturedLocal;   // per joint, as the mesh builds it

    // Per body: the joint's WORLD matrix is its rigid frame times this. Holds
    // whatever scale the node and the joint chain carry, so the readback
    // restores exactly the matrix that was captured.
    std::vector<irr::core::matrix4> m_residual;
    std::vector<physx::PxTransform> m_offsetWorld;      // rig offset, translation scaled

    irr::core::matrix4 m_nodeWorld;        // mesh node absolute at activation
    physx::PxVec3      m_rootCaptured;     // root body joint origin at activation, world
    float              m_scale     = 1.0f;
    float              m_totalMass = 0.0f;
};
