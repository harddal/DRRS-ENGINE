#pragma once

#include <irrlicht.h>
#include <PxPhysicsAPI.h>

#include "Engine/Types.h"
#include "ConstraintTypes.h"

// ---------------------------------------------------------------------------
// The click rules — how two picked surface points become a constraint's joint
// frames — in exactly one place. The tool gun, the editor's Constraint Tool,
// an authored rope resolving at level start and the script creators all go
// through deriveFromClicks(), so "the axle is click 1's normal" or "rope length
// is the span plus the slack" can never mean two different things.
//
// Pure math: touches neither PhysX actors nor the ECS, so the editor can run it
// with nothing simulating.
// ---------------------------------------------------------------------------

// One end of a constraint as a tool or a script sees it: an entity (or
// _entity_null_value for the world) and a world-space point and surface
// normal on it.
struct ConstraintAttach
{
	entityid             id = _entity_null_value;
	irr::core::vector3df point;
	irr::core::vector3df normal = irr::core::vector3df(0.0f, 1.0f, 0.0f);
};

struct ConstraintFrames
{
	// The joint frame for each end, in WORLD space. Both coincide wherever the
	// joint must be satisfied at rest, so nothing jumps on creation.
	physx::PxTransform worldA = physx::PxTransform(physx::PxIdentity);
	physx::PxTransform worldB = physx::PxTransform(physx::PxIdentity);

	// The settings with their lengths resolved: a rope's 'length' is now the
	// real max length (span + slack), a hydraulic's 'length'/'length2' its
	// retracted and extended lengths. Frames are left untouched.
	ConstraintDesc desc;

	// The drive state a fresh constraint starts in: 1 for a motor or muscle
	// with no keys (it runs from the start), otherwise 0.
	int drive = 0;
};

// 'bodyPosA' is A's body origin in world space (Keep Upright pivots there);
// pass the click point for a world end. Never fails: degenerate input (two
// identical points for a slider) falls back to the first normal.
ConstraintFrames deriveFromClicks(const ConstraintDesc& settings, const ConstraintAttach& a,
                                  const ConstraintAttach& b, const physx::PxVec3& bodyPosA);

// Resolves only the length rules, for an authored two-point constraint whose
// anchors are already world points. The same arithmetic deriveFromClicks uses.
void resolveLengths(ConstraintDesc& desc, const ConstraintDesc& settings, float span);

// The rotation carrying +X onto 'axis' — D6 twist, slider travel and the
// keep-upright swing all live on the frame's X.
physx::PxQuat constraintRotationFromX(physx::PxVec3 axis);

// Smallest length a rope or rod may have.
const float kConstraintMinLength = 0.05f;
