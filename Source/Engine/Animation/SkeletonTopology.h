#pragma once

#include "Engine/Animation/AnimPose.h"

#include "irrlicht.h"

#include <vector>

// A skinned mesh's joint hierarchy, plus a MATRIX-EXACT mirror of how
// CSkinnedMesh turns a pose into joint transforms.
//
// WHY MATRICES AND NOT QUATERNIONS. CSkinnedMesh builds a joint's local matrix
// with Animatedrotation.getMatrix_transposed() (CSkinnedMesh.cpp,
// buildAllLocalAnimatedMatrices), so the rotation a stored pose quaternion
// actually applies to the skin is its INVERSE. The importers know this - the
// glTF path negates w on the way in ("Irrlicht's opposite quaternion
// convention", GltfImport.cpp toIrrQuat). Anything that needs to agree with the
// rendered skin to the millimetre - a ragdoll reading a pose out and writing one
// back - must therefore compose the way the mesh does, not the way quaternion
// algebra suggests. This class does exactly that and nothing else:
//
//   local  = keyed joint ? [transposed(rot) | pos] * scale-if-scale-keys
//                        : SJoint::LocalMatrix
//   global = parentGlobal * local            (matrix4 operator*, standard order)
//
// Verified against CSkinnedMesh's own GlobalAnimatedMatrix by the
// 'ragdoll_roundtrip' console command.
//
// Two CSkinnedMesh behaviours this deliberately reproduces, because a pose
// cannot override them:
//  * A joint with NO keys anywhere ignores its pose and uses LocalMatrix.
//  * A joint with no SCALE keys ignores the pose's scale.
class SkeletonTopology
{
public:
    bool bind(irr::scene::ISkinnedMesh* mesh);
    bool valid() const { return m_mesh != nullptr; }

    irr::scene::ISkinnedMesh* mesh() const { return m_mesh; }
    irr::u32 count() const { return static_cast<irr::u32>(m_parent.size()); }

    int  parent(irr::u32 joint) const { return m_parent[joint]; }
    bool keyed(irr::u32 joint) const { return m_keyed[joint]; }

    // Parents before children. getAllJoints() is usually already in that order,
    // but "usually" is not a property to compose transforms on.
    const std::vector<int>& order() const { return m_order; }

    // Index of the first joint whose name ENDS with 'tail' (so "Hips" finds
    // "mixamorig:Hips"), or an exact match first if there is one. -1 if none.
    int find(const char* nameOrTail) const;

    const char* name(irr::u32 joint) const;

    // True if 'ancestor' is 'joint' or above it.
    bool isAncestor(int ancestor, int joint) const;

    // The local matrix CSkinnedMesh would build for this joint from this pose.
    irr::core::matrix4 localMatrix(irr::u32 joint, const irr::scene::SJointPose& pose) const;

    // Model-space (mesh-space) globals for a whole pose. 'out' is resized.
    void composeGlobals(const AnimPose& pose, std::vector<irr::core::matrix4>& out) const;

    // The rest pose: SJoint::LocalMatrix composed, which is what every loader
    // stores as the bind pose.
    void restGlobals(std::vector<irr::core::matrix4>& out) const;

    // Inverse of localMatrix() for a KEYED joint: the pose that makes
    // CSkinnedMesh build 'local'. Scale is taken from the matrix only when the
    // joint has scale keys; otherwise 'fallback.Scale' is kept, since the mesh
    // would ignore it anyway.
    irr::scene::SJointPose poseFromLocal(irr::u32 joint, const irr::core::matrix4& local,
                                         const irr::scene::SJointPose& fallback) const;

private:
    irr::scene::ISkinnedMesh* m_mesh = nullptr;

    std::vector<int>  m_parent;
    std::vector<int>  m_order;
    std::vector<bool> m_keyed;
    std::vector<bool> m_scaleKeyed;
};
