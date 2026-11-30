#include "Engine/Physics/Ragdoll/RagdollRig.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

using namespace irr;
using namespace physx;
using namespace RagdollMath;

namespace
{
    const float k_eps = 1e-6f;

    // Shortest-arc rotation taking +X onto 'dir' (unit).
    PxQuat rotationFromX(const PxVec3& dir)
    {
        const PxVec3 x(1.0f, 0.0f, 0.0f);
        const float  d = x.dot(dir);

        if (d < -0.9999f)
            return PxQuat(PxPi, PxVec3(0.0f, 1.0f, 0.0f));

        const PxVec3 axis = x.cross(dir);
        PxQuat q(axis.x, axis.y, axis.z, 1.0f + d);
        return q.getNormalized();
    }

    // Orthonormal right-handed axes -> quaternion.
    PxQuat fromAxes(const PxVec3& x, const PxVec3& y, const PxVec3& z)
    {
        return PxQuat(PxMat33(x, y, z)).getNormalized();
    }

    // Any unit vector perpendicular to 'x', chosen stably: against world up
    // unless the bone is nearly vertical, then against +X.
    PxVec3 anyPerpendicular(const PxVec3& x)
    {
        const PxVec3 ref = (fabsf(x.y) < 0.9f) ? PxVec3(0.0f, 1.0f, 0.0f) : PxVec3(1.0f, 0.0f, 0.0f);
        return x.cross(ref).getNormalized();
    }

    float degToRad(float d) { return d * (PxPi / 180.0f); }

    float capsuleVolume(float r, float hh)
    {
        return PxPi * r * r * (2.0f * hh) + (4.0f / 3.0f) * PxPi * r * r * r;
    }
}

bool RagdollMath::rigidFromMatrix(const core::matrix4& m, PxTransform& out, core::vector3df* scaleOut)
{
    PxVec3 c0(m[0], m[1], m[2]);
    PxVec3 c1(m[4], m[5], m[6]);
    PxVec3 c2(m[8], m[9], m[10]);

    const float sx = c0.magnitude();
    const float sy = c1.magnitude();
    const float sz = c2.magnitude();

    if (scaleOut)
        scaleOut->set(sx, sy, sz);

    if (sx < k_eps || sy < k_eps || sz < k_eps)
        return false;

    c0 /= sx; c1 /= sy; c2 /= sz;

    // +1 for a proper rotation, -1 for a mirror, anything else is shear. The
    // generous threshold accepts float noise and rejects both of the others.
    if (c0.dot(c1.cross(c2)) < 0.5f)
        return false;

    out.p = PxVec3(m[12], m[13], m[14]);
    out.q = PxQuat(PxMat33(c0, c1, c2)).getNormalized();
    return true;
}

core::matrix4 RagdollMath::matrixFromRigid(const PxTransform& t)
{
    const PxMat33 r(t.q);

    core::matrix4 m;   // identity
    m[0]  = r.column0.x; m[1]  = r.column0.y; m[2]  = r.column0.z;
    m[4]  = r.column1.x; m[5]  = r.column1.y; m[6]  = r.column1.z;
    m[8]  = r.column2.x; m[9]  = r.column2.y; m[10] = r.column2.z;
    m[12] = t.p.x;       m[13] = t.p.y;       m[14] = t.p.z;
    return m;
}

bool RagdollRig::build(const RagdollProfile& profile, scene::ISkinnedMesh* mesh)
{
    bodies.clear();
    bodyOfJoint.clear();

    if (!skeleton.bind(mesh))
    {
        spdlog::error("RagdollRig: '{}' - mesh has no usable skeleton", profile.path);
        return false;
    }

    const u32 count = skeleton.count();

    std::vector<core::matrix4> rest;
    skeleton.restGlobals(rest);

    // Height from the rest-pose joints. It slightly under-reads (no joint sits
    // on the crown or the sole) but only feeds the default total mass.
    {
        float lo = 1e30f, hi = -1e30f;
        for (u32 i = 0; i < count; ++i)
        {
            lo = std::min(lo, rest[i][13]);
            hi = std::max(hi, rest[i][13]);
        }
        height = (hi > lo) ? (hi - lo) : 1.0f;
    }

    // Order-of-evaluation index per joint, so bodies can be sorted parents
    // first - the articulation must be built root outward.
    std::vector<int> orderIndex(count, 0);
    for (size_t k = 0; k < skeleton.order().size(); ++k)
        orderIndex[skeleton.order()[k]] = static_cast<int>(k);

    struct Pending { const RagdollBodySpec* spec; int joint; };
    std::vector<Pending> pending;
    bodyOfJoint.assign(count, -1);

    for (const RagdollBodySpec& spec : profile.bodies)
    {
        const int j = skeleton.find(spec.joint.c_str());
        if (j < 0)
        {
            spdlog::warn("RagdollRig: '{}' - no joint '{}' in this mesh, body skipped",
                         profile.path, spec.joint);
            continue;
        }

        bool duplicate = false;
        for (const Pending& p : pending)
            duplicate = duplicate || (p.joint == j);

        if (duplicate)
        {
            spdlog::warn("RagdollRig: '{}' - joint '{}' has two bodies, second skipped",
                         profile.path, spec.joint);
            continue;
        }

        pending.push_back({ &spec, j });
    }

    std::sort(pending.begin(), pending.end(),
              [&](const Pending& a, const Pending& b) { return orderIndex[a.joint] < orderIndex[b.joint]; });

    if (pending.empty())
        return false;

    for (size_t i = 0; i < pending.size(); ++i)
        bodyOfJoint[pending[i].joint] = static_cast<int>(i);

    // --- Parents (as indices into 'pending') -----------------------------------
    std::vector<int> parentOf(pending.size(), -1);
    for (size_t i = 0; i < pending.size(); ++i)
    {
        const RagdollBodySpec& spec = *pending[i].spec;
        const int joint = pending[i].joint;

        if (!spec.parent.empty())
        {
            // Normally a body above this one. It does not HAVE to be: the
            // articulation tree and the skeleton are independent (the readback
            // composes through the skeleton), so a skeleton with two weighted
            // roots - a biped whose thighs hang off a helper beside the spine -
            // can hang one off the other. The generator writes exactly that.
            const int pj = skeleton.find(spec.parent.c_str());
            const int pb = (pj >= 0) ? bodyOfJoint[pj] : -1;

            if (pb < 0 || pj == joint)
            {
                spdlog::error("RagdollRig: '{}' - body '{}' names parent '{}', which has no body",
                              profile.path, spec.joint, spec.parent);
                return false;
            }
            parentOf[i] = pb;
        }
        else
        {
            for (int a = skeleton.parent(joint); a >= 0; a = skeleton.parent(a))
            {
                if (bodyOfJoint[a] >= 0)
                {
                    parentOf[i] = bodyOfJoint[a];
                    break;
                }
            }
        }
    }

    // An articulation is a single tree.
    int roots = 0;
    for (size_t i = 0; i < pending.size(); ++i)
        roots += (parentOf[i] < 0) ? 1 : 0;

    if (roots != 1)
    {
        spdlog::error("RagdollRig: '{}' - {} bodies have no body above them. An articulation "
                      "has exactly one root: give the others a parent=\"...\"", profile.path, roots);
        return false;
    }

    // Root outward. Skeleton order is not enough once a parent can be a
    // non-ancestor, so this is a proper topological sort (and a cycle check).
    std::vector<int> topo;
    {
        std::vector<bool> placed(pending.size(), false);
        bool progress = true;
        while (progress && topo.size() < pending.size())
        {
            progress = false;
            for (size_t i = 0; i < pending.size(); ++i)
            {
                if (placed[i] || (parentOf[i] >= 0 && !placed[parentOf[i]]))
                    continue;
                placed[i] = true;
                topo.push_back(static_cast<int>(i));
                progress = true;
            }
        }

        if (topo.size() != pending.size())
        {
            spdlog::error("RagdollRig: '{}' - body parents form a cycle", profile.path);
            return false;
        }
    }

    {
        std::vector<Pending> sorted;
        std::vector<int>     newIndex(pending.size(), -1);
        for (size_t k = 0; k < topo.size(); ++k)
        {
            newIndex[topo[k]] = static_cast<int>(k);
            sorted.push_back(pending[topo[k]]);
        }

        std::vector<int> sortedParent(pending.size(), -1);
        for (size_t k = 0; k < topo.size(); ++k)
            sortedParent[k] = (parentOf[topo[k]] >= 0) ? newIndex[parentOf[topo[k]]] : -1;

        pending  = sorted;
        parentOf = sortedParent;
    }

    bodies.resize(pending.size());
    bodyOfJoint.assign(count, -1);
    for (size_t i = 0; i < pending.size(); ++i)
    {
        RagdollRigBody& body = bodies[i];
        body.joint      = pending[i].joint;
        body.name       = skeleton.name(static_cast<u32>(pending[i].joint));
        body.parentBody = parentOf[i];
        bodyOfJoint[body.joint] = static_cast<int>(i);

        if (!skeleton.keyed(static_cast<u32>(body.joint)))
        {
            // CSkinnedMesh uses LocalMatrix for a joint with no keys and ignores
            // any pose it is given, so this body simulates but its own skin
            // cannot follow it. Children still land correctly.
            spdlog::warn("RagdollRig: '{}' - joint '{}' has no animation keys; its body "
                         "will simulate but its skin cannot rotate", profile.path, body.name);
        }
    }
    rootBody = 0;

    // --- Shapes and joint frames, all at rest in mesh space --------------------
    std::vector<PxTransform> capsuleRest(bodies.size());
    float rawTotal = 0.0f;

    for (size_t i = 0; i < bodies.size(); ++i)
    {
        const RagdollBodySpec& spec = *pending[i].spec;
        RagdollRigBody&        body = bodies[i];

        PxTransform jointFrame;
        if (!rigidFromMatrix(rest[body.joint], jointFrame))
        {
            spdlog::error("RagdollRig: '{}' - joint '{}' rest transform is degenerate or "
                          "MIRRORED (det <= 0). Refusing to build a mirrored ragdoll.",
                          profile.path, body.name);
            return false;
        }

        const int fromJ = spec.from.empty() ? body.joint : skeleton.find(spec.from.c_str());
        if (fromJ < 0 && !spec.hasA)
        {
            spdlog::error("RagdollRig: '{}' - body '{}': no joint '{}'", profile.path, body.name, spec.from);
            return false;
        }

        const PxVec3 a = spec.hasA ? px(spec.a) : PxVec3(rest[fromJ][12], rest[fromJ][13], rest[fromJ][14]);
        PxVec3 b;

        if (spec.hasB)
        {
            b = px(spec.b);
        }
        else if (!spec.to.empty())
        {
            const int toJ = skeleton.find(spec.to.c_str());
            if (toJ < 0)
            {
                spdlog::error("RagdollRig: '{}' - body '{}': no joint '{}'", profile.path, body.name, spec.to);
                return false;
            }
            b = PxVec3(rest[toJ][12], rest[toJ][13], rest[toJ][14]);
        }
        else
        {
            const PxVec3 dir = spec.hasAxis ? px(spec.axis).getNormalized()
                                            : jointFrame.q.rotate(PxVec3(0.0f, 1.0f, 0.0f));
            b = a + dir * spec.length;
        }

        PxVec3 seg = b - a;
        float  len = seg.magnitude();

        if (spec.extend > 0.0f && len > k_eps)
        {
            b  += seg * (spec.extend / len);
            seg = b - a;
            len = seg.magnitude();
        }

        const PxVec3 boneDir = (len > k_eps) ? seg / len : jointFrame.q.rotate(PxVec3(0.0f, 1.0f, 0.0f));
        const PxVec3 capDir  = spec.hasAxis ? px(spec.axis).getNormalized() : boneDir;

        body.radius     = std::max(spec.radius, 0.005f);
        body.halfHeight = (spec.halfHeight >= 0.0f) ? spec.halfHeight
                                                    : std::max(0.0f, len * 0.5f - body.radius);

        const PxVec3 capCentre = spec.hasCapsuleCentre ? px(spec.capsuleCentre) : (a + b) * 0.5f;
        capsuleRest[i] = PxTransform(capCentre, rotationFromX(capDir));
        body.offset    = jointFrame.getInverse() * capsuleRest[i];

        body.mass = std::max(spec.density, 0.01f) * capsuleVolume(body.radius, body.halfHeight);
        rawTotal += body.mass;

        if (body.parentBody < 0)
            continue;

        // The joint frame. X is the bone, which is the twist axis. Z points the
        // way the joint bends (or anywhere, for a ball joint), and swing about
        // Y moves the bone toward Z.
        const RagdollJointSpec& lim = spec.limits;

        const PxVec3 x = boneDir;
        PxVec3 z;
        if (lim.hasBend)
        {
            const PxVec3 bend = px(lim.bend);
            z = bend - x * bend.dot(x);
            if (z.magnitude() < 1e-3f)
            {
                spdlog::warn("RagdollRig: '{}' - body '{}': bend direction is along the bone; "
                             "ignored", profile.path, body.name);
                z = anyPerpendicular(x);
            }
            else
            {
                z.normalize();
            }
        }
        else
        {
            z = anyPerpendicular(x);
        }
        const PxVec3 y = z.cross(x);

        // The PARENT's frame is the child's rest frame tilted toward the bend
        // by 'centre' about Y. At rest the child therefore sits 'centre' away
        // from the middle of its cone - a straight knee at one end of its range.
        const float  c  = degToRad(lim.centre);
        const PxVec3 xp = x * cosf(c) + z * sinf(c);
        const PxVec3 zp = z * cosf(c) - x * sinf(c);

        const PxVec3 anchor(rest[body.joint][12], rest[body.joint][13], rest[body.joint][14]);

        const PxTransform childJoint(anchor, fromAxes(x, y, z));
        const PxQuat      parentJointRot = fromAxes(xp, y, zp);

        body.childFrame     = capsuleRest[i].getInverse() * childJoint;
        body.parentFrameRot = (capsuleRest[body.parentBody].q.getConjugate() * parentJointRot).getNormalized();

        // PhysX: swing half-angles in (0, pi), twist within (-pi, pi), lo < hi.
        const float maxA = PxPi - 0.01f;
        body.swingY  = PxClamp(degToRad(lim.swingY), 0.01f, maxA);
        body.swingZ  = PxClamp(degToRad(lim.swingZ), 0.01f, maxA);
        body.twistLo = PxClamp(degToRad(std::min(lim.twistLo, lim.twistHi)), -maxA, maxA);
        body.twistHi = PxClamp(degToRad(std::max(lim.twistLo, lim.twistHi)), -maxA, maxA);

        if (body.twistHi - body.twistLo < 0.01f)
            body.twistHi = body.twistLo + 0.01f;
    }

    // --- Mass -----------------------------------------------------------------
    const float h     = height / 1.8f;
    const float total = (profile.totalMass > 0.0f) ? profile.totalMass : 70.0f * h * h * h;
    const float ratio = std::max(profile.maxMassRatio, 1.0f);

    for (RagdollRigBody& body : bodies)
        body.mass *= total / std::max(rawTotal, k_eps);

    // Children up to parent/ratio, then parents up to child/ratio. Each pass
    // only ever RAISES a mass, so it cannot undo the other.
    for (size_t i = 0; i < bodies.size(); ++i)
    {
        const int p = bodies[i].parentBody;
        if (p >= 0)
            bodies[i].mass = std::max(bodies[i].mass, bodies[p].mass / ratio);
    }
    for (size_t i = bodies.size(); i-- > 0; )
    {
        const int p = bodies[i].parentBody;
        if (p >= 0)
            bodies[p].mass = std::max(bodies[p].mass, bodies[i].mass / ratio);
    }

    float clamped = 0.0f;
    for (const RagdollRigBody& body : bodies)
        clamped += body.mass;
    for (RagdollRigBody& body : bodies)
        body.mass *= total / std::max(clamped, k_eps);

    spdlog::info("RagdollRig: '{}' - {} bodies, height {:.2f}, mass {:.1f}",
                 profile.path, bodies.size(), height, total);
    return true;
}
