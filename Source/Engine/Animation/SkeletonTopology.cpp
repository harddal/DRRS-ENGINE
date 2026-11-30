#include "Engine/Animation/SkeletonTopology.h"

#include "spdlog/spdlog.h"

#include <cmath>
#include <cstring>

using namespace irr;

namespace
{
    bool nameEndsWith(const char* name, const char* tail)
    {
        if (!name || !tail)
            return false;

        const size_t n = strlen(name);
        const size_t t = strlen(tail);
        return (t <= n) && (strcmp(name + (n - t), tail) == 0);
    }
}

bool SkeletonTopology::bind(scene::ISkinnedMesh* mesh)
{
    m_mesh = nullptr;
    m_parent.clear();
    m_order.clear();
    m_keyed.clear();
    m_scaleKeyed.clear();

    if (!mesh || mesh->getJointCount() == 0)
        return false;

    const core::array<scene::ISkinnedMesh::SJoint*>& joints = mesh->getAllJoints();
    const u32 count = joints.size();

    m_parent.assign(count, -1);
    for (u32 i = 0; i < count; ++i)
    {
        for (u32 c = 0; c < joints[i]->Children.size(); ++c)
        {
            for (u32 j = 0; j < count; ++j)
            {
                if (joints[j] == joints[i]->Children[c])
                {
                    m_parent[j] = static_cast<int>(i);
                    break;
                }
            }
        }
    }

    m_order.reserve(count);
    {
        std::vector<bool> done(count, false);
        bool progress = true;

        while (progress)
        {
            progress = false;
            for (u32 i = 0; i < count; ++i)
            {
                if (done[i])
                    continue;

                const int p = m_parent[i];
                if (p < 0 || done[p])
                {
                    done[i] = true;
                    m_order.push_back(static_cast<int>(i));
                    progress = true;
                }
            }
        }

        if (m_order.size() != count)
        {
            spdlog::warn("SkeletonTopology: joint hierarchy has a cycle");
            m_parent.clear();
            m_order.clear();
            return false;
        }
    }

    // The same test buildAllLocalAnimatedMatrices makes, through the same
    // indirection (UseAnimationFrom), so a mesh sharing another's animation
    // agrees with the renderer.
    m_keyed.assign(count, false);
    m_scaleKeyed.assign(count, false);
    for (u32 i = 0; i < count; ++i)
    {
        const scene::ISkinnedMesh::SJoint* src = joints[i]->getAnimationSource();
        m_keyed[i] = src && (src->PositionKeys.size() || src->ScaleKeys.size() ||
                             src->RotationKeys.size());

        // NOT through the source: CSkinnedMesh tests the joint's OWN scale keys
        // when it decides whether to apply Animatedscale.
        m_scaleKeyed[i] = joints[i]->ScaleKeys.size() != 0;
    }

    m_mesh = mesh;
    return true;
}

int SkeletonTopology::find(const char* nameOrTail) const
{
    if (!m_mesh || !nameOrTail || !*nameOrTail)
        return -1;

    const core::array<scene::ISkinnedMesh::SJoint*>& joints = m_mesh->getAllJoints();

    // Exact first: "Spine" must not resolve to "Spine2" just because it comes
    // earlier in the list and happens to end the same way.
    for (u32 i = 0; i < joints.size(); ++i)
        if (strcmp(joints[i]->Name.c_str(), nameOrTail) == 0)
            return static_cast<int>(i);

    for (u32 i = 0; i < joints.size(); ++i)
    {
        const char* n = joints[i]->Name.c_str();
        const size_t len = strlen(n);
        const size_t t   = strlen(nameOrTail);

        // A tail match has to start at a name boundary (after ':' / '_' / '|'),
        // or "Spine" would match "mixamorig:Spine" AND the tail of "LeftSpine".
        if (!nameEndsWith(n, nameOrTail) || len == t)
            continue;

        const char before = n[len - t - 1];
        if (before == ':' || before == '_' || before == '|' || before == '.')
            return static_cast<int>(i);
    }

    return -1;
}

const char* SkeletonTopology::name(u32 joint) const
{
    if (!m_mesh || joint >= count())
        return "";
    return m_mesh->getAllJoints()[joint]->Name.c_str();
}

bool SkeletonTopology::isAncestor(int ancestor, int joint) const
{
    for (int j = joint; j >= 0; j = m_parent[j])
        if (j == ancestor)
            return true;
    return false;
}

core::matrix4 SkeletonTopology::localMatrix(u32 joint, const scene::SJointPose& pose) const
{
    const scene::ISkinnedMesh::SJoint* j = m_mesh->getAllJoints()[joint];

    if (!m_keyed[joint])
        return j->LocalMatrix;

    // Literally CSkinnedMesh::buildAllLocalAnimatedMatrices. The '+= Pos*m[3]'
    // lines there reduce to setting the translation, because the transposed
    // rotation matrix has m[3] = m[7] = m[11] = 0 and m[15] = 1.
    core::matrix4 m;
    pose.Rotation.getMatrix_transposed(m);
    m[12] = pose.Position.X;
    m[13] = pose.Position.Y;
    m[14] = pose.Position.Z;

    if (m_scaleKeyed[joint])
    {
        m[0] *= pose.Scale.X; m[1] *= pose.Scale.X; m[2]  *= pose.Scale.X;
        m[4] *= pose.Scale.Y; m[5] *= pose.Scale.Y; m[6]  *= pose.Scale.Y;
        m[8] *= pose.Scale.Z; m[9] *= pose.Scale.Z; m[10] *= pose.Scale.Z;
    }

    return m;
}

void SkeletonTopology::composeGlobals(const AnimPose& pose, std::vector<core::matrix4>& out) const
{
    out.resize(count());

    for (size_t k = 0; k < m_order.size(); ++k)
    {
        const int i = m_order[k];
        const int p = m_parent[i];

        const core::matrix4 local = localMatrix(static_cast<u32>(i), pose.joints[i]);
        out[i] = (p < 0) ? local : (out[p] * local);
    }
}

void SkeletonTopology::restGlobals(std::vector<core::matrix4>& out) const
{
    out.resize(count());

    const core::array<scene::ISkinnedMesh::SJoint*>& joints = m_mesh->getAllJoints();
    for (size_t k = 0; k < m_order.size(); ++k)
    {
        const int i = m_order[k];
        const int p = m_parent[i];
        out[i] = (p < 0) ? joints[i]->LocalMatrix : (out[p] * joints[i]->LocalMatrix);
    }
}

scene::SJointPose SkeletonTopology::poseFromLocal(u32 joint, const core::matrix4& local,
                                                  const scene::SJointPose& fallback) const
{
    scene::SJointPose out = fallback;

    out.Position.set(local[12], local[13], local[14]);

    // Columns carry the scale (it multiplies each column, see localMatrix).
    core::vector3df c0(local[0], local[1], local[2]);
    core::vector3df c1(local[4], local[5], local[6]);
    core::vector3df c2(local[8], local[9], local[10]);

    const f32 sx = c0.getLength();
    const f32 sy = c1.getLength();
    const f32 sz = c2.getLength();

    if (sx < 1e-8f || sy < 1e-8f || sz < 1e-8f)
        return out;   // degenerate - keep what we had rather than NaN the skin

    if (m_scaleKeyed[joint])
        out.Scale.set(sx, sy, sz);

    c0 /= sx; c1 /= sy; c2 /= sz;

    // Standard (Hamilton) quaternion of the rotation matrix R, R(r,c) = column
    // c's component r. Shepperd's method: branch on the largest diagonal term
    // so the square root never runs near zero.
    const f32 r00 = c0.X, r10 = c0.Y, r20 = c0.Z;
    const f32 r01 = c1.X, r11 = c1.Y, r21 = c1.Z;
    const f32 r02 = c2.X, r12 = c2.Y, r22 = c2.Z;

    f32 x, y, z, w;
    const f32 trace = r00 + r11 + r22;

    if (trace > 0.0f)
    {
        const f32 s = sqrtf(trace + 1.0f) * 2.0f;
        w = 0.25f * s;
        x = (r21 - r12) / s;
        y = (r02 - r20) / s;
        z = (r10 - r01) / s;
    }
    else if (r00 > r11 && r00 > r22)
    {
        const f32 s = sqrtf(1.0f + r00 - r11 - r22) * 2.0f;
        w = (r21 - r12) / s;
        x = 0.25f * s;
        y = (r01 + r10) / s;
        z = (r02 + r20) / s;
    }
    else if (r11 > r22)
    {
        const f32 s = sqrtf(1.0f + r11 - r00 - r22) * 2.0f;
        w = (r02 - r20) / s;
        x = (r01 + r10) / s;
        y = 0.25f * s;
        z = (r12 + r21) / s;
    }
    else
    {
        const f32 s = sqrtf(1.0f + r22 - r00 - r11) * 2.0f;
        w = (r10 - r01) / s;
        x = (r02 + r20) / s;
        y = (r12 + r21) / s;
        z = 0.25f * s;
    }

    // THE CONJUGATE. localMatrix() builds the rotation with
    // getMatrix_transposed(), i.e. from the inverse of the stored quaternion, so
    // the stored quaternion for rotation R is the inverse of R's quaternion.
    out.Rotation.set(-x, -y, -z, w);
    out.Rotation.normalize();

    return out;
}
