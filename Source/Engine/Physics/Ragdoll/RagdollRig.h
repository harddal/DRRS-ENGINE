#pragma once

#include "Engine/Animation/SkeletonTopology.h"
#include "Engine/Physics/Ragdoll/RagdollProfile.h"

#include <PxPhysicsAPI.h>
#include <irrlicht.h>

#include <string>
#include <vector>

// Helpers shared by the ragdoll code for moving between Irrlicht joint matrices
// and PhysX rigid transforms. Both libraries use the same coordinates (see
// Utility.h EulerToQuaternion: PhysicsSystem copies positions straight across),
// so these only change representation, never handedness.
namespace RagdollMath
{
    // Rigid part of a matrix: rotation from the normalised columns, translation
    // as is. 'scaleOut' receives the column lengths. Returns false when the
    // matrix is degenerate or MIRRORED (negative determinant) - a quaternion
    // cannot express a reflection, and a mirrored ragdoll is worse than none.
    bool rigidFromMatrix(const irr::core::matrix4& m, physx::PxTransform& out,
                         irr::core::vector3df* scaleOut = nullptr);

    irr::core::matrix4 matrixFromRigid(const physx::PxTransform& t);

    inline physx::PxVec3 px(const irr::core::vector3df& v) { return physx::PxVec3(v.X, v.Y, v.Z); }
    inline irr::core::vector3df irrv(const physx::PxVec3& v) { return irr::core::vector3df(v.x, v.y, v.z); }
}

// One body of a resolved rig. Everything is REST pose, MESH units, radians.
struct RagdollRigBody
{
    std::string name;             // the joint's name, for logs

    int joint      = -1;          // skeleton joint this body drives
    int parentBody = -1;          // index into RagdollRig::bodies; -1 = the root

    // Capsule frame relative to the joint's rigid frame. PhysX capsules lie
    // along their local X axis.
    physx::PxTransform offset = physx::PxTransform(physx::PxIdentity);

    float radius     = 0.05f;
    float halfHeight = 0.0f;
    float mass       = 1.0f;      // normalised, at node scale 1

    // The joint to 'parentBody'. The cone frame's ORIENTATION is fixed in the
    // parent body at rest; its ANCHOR is not stored, because it is taken from
    // the captured pose at activation (a merged clavicle can have moved the
    // shoulder, and the readback keeps it where it was captured).
    physx::PxQuat      parentFrameRot = physx::PxQuat(physx::PxIdentity);
    physx::PxTransform childFrame     = physx::PxTransform(physx::PxIdentity);

    float swingY  = 0.5f;
    float swingZ  = 0.5f;
    float twistLo = -0.3f;
    float twistHi =  0.3f;
};

// A RagdollProfile resolved against one loaded ISkinnedMesh. Built once per
// mesh and shared by every instance - it holds nothing per-character.
struct RagdollRig
{
    SkeletonTopology skeleton;

    std::vector<RagdollRigBody> bodies;       // parents before children
    std::vector<int>            bodyOfJoint;  // joint -> body index, -1 = merged

    int   rootBody = 0;
    float height   = 0.0f;                    // rest pose, mesh units

    bool build(const RagdollProfile& profile, irr::scene::ISkinnedMesh* mesh);
};
