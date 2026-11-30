#include "Engine/Physics/Ragdoll/RagdollInstance.h"

#include "Engine/Physics/Buoyancy.h"
#include "Engine/Physics/PhysicsManager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

using namespace irr;
using namespace physx;
using namespace RagdollMath;

namespace
{
    // Grippier than the scene default (0.5 / 0.5): a body on the default slid
    // down gentle slopes like a sack on ice. A little restitution-free.
    PxMaterial* ragdollMaterial(PxPhysics& physics)
    {
        // Owned by PxPhysics, not by any scene, so it survives scene reloads
        // and is created exactly once.
        static PxMaterial* s_material = nullptr;
        if (!s_material)
            s_material = physics.createMaterial(0.8f, 0.7f, 0.0f);
        return s_material;
    }

    PxVec3 clampLength(const PxVec3& v, float maxLen)
    {
        const float len = v.magnitude();
        return (len > maxLen && len > 0.0f) ? v * (maxLen / len) : v;
    }

    float distanceToSegment(const PxVec3& p, const PxVec3& a, const PxVec3& b)
    {
        const PxVec3 ab = b - a;
        const float  d  = ab.magnitudeSquared();
        const float  t  = (d > 1e-12f) ? PxClamp((p - a).dot(ab) / d, 0.0f, 1.0f) : 0.0f;
        return (p - (a + ab * t)).magnitude();
    }
}

bool RagdollInstance::activate(const RagdollRig& rig, const core::matrix4& nodeWorld,
                               const AnimPose& pose, const AnimPose* prevPose, float prevDt,
                               const core::vector3df& nodeVelocity, const RagdollTuning& tuning)
{
    release();

    PhysicsManager* pm = PhysicsManager::Get();
    if (!pm || !pm->scene() || !pm->physics())
        return false;

    const SkeletonTopology& skeleton = rig.skeleton;
    const u32 count = skeleton.count();

    if (pose.size() != count || rig.bodies.empty())
        return false;

    m_rig       = &rig;
    m_captured  = pose;
    m_nodeWorld = nodeWorld;

    // --- Node scale -------------------------------------------------------------
    // Capsules cannot be rescaled after creation, and a .ent scale is not
    // guaranteed to be 1, so the profile's mesh-space sizes are scaled here.
    {
        const float sx = core::vector3df(nodeWorld[0], nodeWorld[1], nodeWorld[2]).getLength();
        const float sy = core::vector3df(nodeWorld[4], nodeWorld[5], nodeWorld[6]).getLength();
        const float sz = core::vector3df(nodeWorld[8], nodeWorld[9], nodeWorld[10]).getLength();

        m_scale = std::max(sx, std::max(sy, sz));

        if (m_scale < 1e-6f)
            return false;

        if ((m_scale - std::min(sx, std::min(sy, sz))) / m_scale > 0.01f)
            spdlog::warn("RagdollInstance: non-uniform node scale ({:.3f} {:.3f} {:.3f}) - "
                         "shapes use the largest axis", sx, sy, sz);
    }

    std::vector<core::matrix4> globals;
    skeleton.composeGlobals(pose, globals);

    m_capturedLocal.resize(count);
    for (u32 j = 0; j < count; ++j)
        m_capturedLocal[j] = skeleton.localMatrix(j, pose.joints[j]);

    // --- Where each body starts -----------------------------------------------
    const size_t n = rig.bodies.size();

    std::vector<PxTransform> jointFrame(n);
    std::vector<PxTransform> linkPose(n);
    m_residual.resize(n);
    m_offsetWorld.resize(n);

    for (size_t k = 0; k < n; ++k)
    {
        const RagdollRigBody& rb = rig.bodies[k];
        const core::matrix4   world = nodeWorld * globals[rb.joint];

        if (!rigidFromMatrix(world, jointFrame[k]))
        {
            spdlog::error("RagdollInstance: joint '{}' world transform is degenerate or mirrored",
                          rb.name);
            return false;
        }

        core::matrix4 inverseFrame;
        matrixFromRigid(jointFrame[k]).getInverse(inverseFrame);
        m_residual[k] = inverseFrame * world;

        m_offsetWorld[k] = PxTransform(rb.offset.p * m_scale, rb.offset.q);
        linkPose[k]      = jointFrame[k] * m_offsetWorld[k];
    }

    m_rootCaptured = jointFrame[rig.rootBody].p;

    // --- The articulation -----------------------------------------------------
    PxPhysics& physics = *pm->physics();

    PxArticulation* articulation = physics.createArticulation();
    if (!articulation)
        return false;

    articulation->setSolverIterationCounts(tuning.positionIterations, tuning.velocityIterations);
    articulation->setSleepThreshold(tuning.sleepThreshold);

    PxMaterial* material = ragdollMaterial(physics);

    m_links.assign(n, nullptr);
    m_totalMass = 0.0f;

    const float s3 = m_scale * m_scale * m_scale;

    for (size_t k = 0; k < n; ++k)
    {
        const RagdollRigBody& rb     = rig.bodies[k];
        PxArticulationLink*   parent = (rb.parentBody >= 0) ? m_links[rb.parentBody] : nullptr;

        PxArticulationLink* link = articulation->createLink(parent, linkPose[k]);
        if (!link)
        {
            spdlog::error("RagdollInstance: createLink failed for '{}'", rb.name);
            articulation->release();
            m_links.clear();
            return false;
        }
        m_links[k] = link;

        const float radius     = rb.radius * m_scale;
        const float halfHeight = rb.halfHeight * m_scale;

        // A zero-length capsule is invalid geometry; it is a sphere.
        PxShape* shape = (halfHeight > 1e-4f)
            ? PxRigidActorExt::createExclusiveShape(*link, PxCapsuleGeometry(radius, halfHeight), *material)
            : PxRigidActorExt::createExclusiveShape(*link, PxSphereGeometry(radius), *material);

        if (shape)
        {
            // RHG_RAGDOLL and NOTHING ELSE. Every existing probe (NPC ground,
            // foot IK, wall slide, the player's CCT sweep) is masked to the
            // structural groups, so a corpse is never floor or wall to any of
            // them - the same reasoning as RHG_CHARACTER, from the other side.
            shape->setQueryFilterData(PxFilterData(RHG_RAGDOLL, 0, 0, 0));
        }

        PxRigidBodyExt::setMassAndUpdateInertia(*link, std::max(rb.mass * s3, 0.01f));
        m_totalMass += link->getMass();

        link->setLinearDamping(tuning.linearDamping);
        link->setAngularDamping(tuning.angularDamping);
        link->setMaxDepenetrationVelocity(tuning.maxDepenetration);
        link->setMaxLinearVelocity(tuning.maxLinearSpeed);
        link->setMaxAngularVelocity(tuning.maxAngularSpeed);

        if (tuning.disableGravity)
            link->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, true);

        if (!parent)
            continue;

        PxArticulationJoint* joint = static_cast<PxArticulationJoint*>(link->getInboundJoint());

        // Anchor: this joint's origin AS CAPTURED, in the parent link. Not the
        // rest-pose anchor - a merged joint in between (a clavicle) may have
        // moved it, and it stays moved for the ragdoll's life because the
        // readback keeps merged joints at their captured locals. The two
        // anchors therefore coincide exactly at activation.
        const PxVec3 anchorInParent = linkPose[rb.parentBody].transformInv(jointFrame[k].p);

        joint->setParentPose(PxTransform(anchorInParent, rb.parentFrameRot));
        joint->setChildPose(PxTransform(rb.childFrame.p * m_scale, rb.childFrame.q));

        // NOTE THE ORDER: (z, y).
        joint->setSwingLimit(rb.swingZ, rb.swingY);
        joint->setSwingLimitEnabled(true);
        joint->setTwistLimit(rb.twistLo, rb.twistHi);
        joint->setTwistLimitEnabled(true);

        if (tuning.jointDamping > 0.0f)
            joint->setDamping(tuning.jointDamping);
    }

    pm->scene()->addArticulation(*articulation);
    m_articulation = articulation;

    m_linkVolume.resize(n);
    for (size_t k = 0; k < n; ++k)
        m_linkVolume[k] = Buoyancy::colliderVolume(*m_links[k]);

    // --- Momentum -------------------------------------------------------------
    // Velocities, not impulses: they can be set on a link directly, and a
    // falling body should carry the speed its animation had, not a kick.
    const PxVec3 nodeVel = px(nodeVelocity);

    std::vector<core::matrix4> prevGlobals;
    const bool haveprev = prevPose && prevDt > 1e-4f && prevPose->size() == count;
    if (haveprev)
        skeleton.composeGlobals(*prevPose, prevGlobals);

    for (size_t k = 0; k < n; ++k)
    {
        PxVec3 v = nodeVel;
        PxVec3 w(0.0f);

        PxTransform prevFrame;
        if (haveprev && rigidFromMatrix(nodeWorld * prevGlobals[rig.bodies[k].joint], prevFrame))
        {
            const PxTransform prevLink = prevFrame * m_offsetWorld[k];

            v += (linkPose[k].p - prevLink.p) / prevDt;

            PxQuat dq = linkPose[k].q * prevLink.q.getConjugate();
            if (dq.w < 0.0f)
                dq = -dq;

            float  angle = 0.0f;
            PxVec3 axis(1.0f, 0.0f, 0.0f);
            dq.toRadiansAndUnitAxis(angle, axis);
            w = axis * (angle / prevDt);
        }

        m_links[k]->setLinearVelocity(clampLength(v, tuning.maxLinearSpeed));
        m_links[k]->setAngularVelocity(clampLength(w, tuning.maxAngularSpeed));
    }

    return true;
}

void RagdollInstance::release()
{
    // The probe cache is keyed by address; a new actor reusing one of these
    // must not inherit a dead link's probes.
    for (PxArticulationLink* link : m_links)
        Buoyancy::forget(link);

    if (m_articulation)
    {
        if (PxScene* scene = m_articulation->getScene())
            scene->removeArticulation(*m_articulation);

        m_articulation->release();
        m_articulation = nullptr;
    }

    m_links.clear();
}

bool RagdollInstance::sleeping() const
{
    return m_articulation && m_articulation->isSleeping();
}

void RagdollInstance::applyHit(const RagdollHit& hit, float maxImpulse)
{
    if (!m_articulation || !hit.valid || m_links.empty())
        return;

    const float impulse = std::min(hit.impulse, maxImpulse);
    if (impulse <= 0.0f)
        return;

    const PxVec3 point = px(hit.point);

    if (hit.explosive)
    {
        // Along 'direction' (centre -> body), NOT radially from 'point': the
        // game's blast context carries the body's own origin as its point, not
        // the blast centre.
        //
        // Spread by mass: every link gets the same velocity change, so a blast
        // throws the body rather than tearing its lightest limb off. A little
        // lift on top, because a blast that only pushes sideways slides a body
        // along the floor instead of throwing it.
        PxVec3 dir = px(hit.direction);
        if (dir.magnitudeSquared() < 1e-6f)
            dir = PxVec3(0.0f, 1.0f, 0.0f);
        dir.normalize();
        dir.y += 0.35f;
        dir.normalize();

        for (PxArticulationLink* link : m_links)
            link->addForce(dir * (impulse * link->getMass() / std::max(m_totalMass, 1e-3f)),
                           PxForceMode::eIMPULSE);
        return;
    }

    const int k = nearestLink(hit.point);
    if (k < 0)
        return;

    PxVec3 dir = px(hit.direction);
    if (dir.magnitudeSquared() < 1e-6f)
        return;
    dir.normalize();

    PxRigidBodyExt::addForceAtPos(*m_links[k], dir * impulse, point, PxForceMode::eIMPULSE);
}

void RagdollInstance::addAcceleration(const PxVec3& accel)
{
    if (!m_articulation || m_articulation->isSleeping())
        return;

    for (PxArticulationLink* link : m_links)
        link->addForce(accel, PxForceMode::eACCELERATION, false);
}

void RagdollInstance::applyBuoyancy(const std::vector<std::pair<core::vector3df, core::vector3df>>& zones,
                                    float floatRatio, float gravityScale)
{
    if (!m_articulation || zones.empty() || floatRatio <= 0.0f)
        return;

    const bool sleeping = m_articulation->isSleeping();

    for (size_t k = 0; k < m_links.size(); ++k)
    {
        if (k >= m_linkVolume.size() || m_linkVolume[k] <= 0.0f)
            continue;

        const float density = m_links[k]->getMass() / m_linkVolume[k];
        Buoyancy::applyBody(*m_links[k], sleeping, zones, density / floatRatio * gravityScale);
    }
}

void RagdollInstance::readback(AnimPose& out, core::vector3df& nodeShift) const
{
    out = m_captured;
    nodeShift.set(0.0f, 0.0f, 0.0f);

    if (!m_articulation || !m_rig)
        return;

    const RagdollRig&       rig      = *m_rig;
    const SkeletonTopology& skeleton = rig.skeleton;
    const u32               count    = skeleton.count();

    // Each body joint's new world rigid frame.
    std::vector<PxTransform> frame(m_links.size());
    for (size_t k = 0; k < m_links.size(); ++k)
        frame[k] = m_links[k]->getGlobalPose() * m_offsetWorld[k].getInverse();

    // The node follows the root body, by translation only. Its rotation and
    // scale stay at their death values - no Euler round trip, and the residual
    // matrices captured under them stay valid.
    const PxVec3 shift = frame[rig.rootBody].p - m_rootCaptured;
    nodeShift = irrv(shift);

    core::matrix4 node = m_nodeWorld;
    node[12] += shift.x;
    node[13] += shift.y;
    node[14] += shift.z;

    core::matrix4 inverseNode;
    if (!node.getInverse(inverseNode))
        return;

    std::vector<core::matrix4> globals(count);

    for (size_t o = 0; o < skeleton.order().size(); ++o)
    {
        const int j = skeleton.order()[o];
        const int p = skeleton.parent(static_cast<u32>(j));
        const int b = rig.bodyOfJoint[j];

        if (b >= 0 && skeleton.keyed(static_cast<u32>(j)))
        {
            globals[j] = inverseNode * (matrixFromRigid(frame[b]) * m_residual[b]);

            core::matrix4 local = globals[j];
            if (p >= 0)
            {
                core::matrix4 inverseParent;
                if (globals[p].getInverse(inverseParent))
                    local = inverseParent * globals[j];
            }

            out.joints[j] = skeleton.poseFromLocal(static_cast<u32>(j), local, m_captured.joints[j]);
        }
        else
        {
            // Merged, helper, or a keyless body joint the mesh would not let us
            // rotate anyway: carried along at its captured local.
            globals[j] = (p < 0) ? m_capturedLocal[j] : (globals[p] * m_capturedLocal[j]);
        }
    }
}

bool RagdollInstance::bodyCapsule(size_t i, core::vector3df& a, core::vector3df& b, float& radius) const
{
    if (!m_articulation || i >= m_links.size() || !m_rig)
        return false;

    const PxTransform pose = m_links[i]->getGlobalPose();
    const float hh = m_rig->bodies[i].halfHeight * m_scale;

    a = irrv(pose.transform(PxVec3(-hh, 0.0f, 0.0f)));
    b = irrv(pose.transform(PxVec3( hh, 0.0f, 0.0f)));
    radius = m_rig->bodies[i].radius * m_scale;
    return true;
}

bool RagdollInstance::jointFrames(size_t i, PxTransform& parentSide, PxTransform& childSide) const
{
    if (!m_articulation || i >= m_links.size())
        return false;

    const PxArticulationJoint* joint =
        static_cast<const PxArticulationJoint*>(m_links[i]->getInboundJoint());
    if (!joint)
        return false;

    parentSide = joint->getParentArticulationLink().getGlobalPose() * joint->getParentPose();
    childSide  = m_links[i]->getGlobalPose() * joint->getChildPose();
    return true;
}

int RagdollInstance::nearestLink(const core::vector3df& point) const
{
    int   best     = -1;
    float bestDist = 1e30f;

    for (size_t k = 0; k < m_links.size(); ++k)
    {
        core::vector3df a, b;
        float r = 0.0f;
        if (!bodyCapsule(k, a, b, r))
            continue;

        const float d = distanceToSegment(px(point), px(a), px(b)) - r;
        if (d < bestDist)
        {
            bestDist = d;
            best     = static_cast<int>(k);
        }
    }

    return best;
}
