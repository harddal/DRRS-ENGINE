#pragma once

#include <PxPhysicsAPI.h>
#include <irrlicht.h>

#include <vector>

#include "ClothColliders.h"

// ---------------------------------------------------------------------------
// Turns the PhysX scene around one cloth into a ClothColliderSet
// (cloth_solver_plan.md section 3). One per cloth, owned by ClothManager;
// gather() runs once per tick, before the cloth steps.
//
// WHAT IS COLLIDED WITH: scene-query shapes whose query word0 carries
// RHG_STATIC, RHG_DYNAMIC or RHG_RAGDOLL (world brushes, props, ragdoll limbs,
// the player's CCT capsule), and only SIMULATION shapes -- triggers and
// query-only volumes are not surfaces. Clip brushes carry only RHG_CLIP_* words
// (BrushManager) and drop out of the mask by themselves.
//
// STATIC CACHE: static actors (the brush world, static props) are queried
// over a box padded well past the cloth and kept, in WORLD coordinates, until
// the cloth leaves that box, the scene changes, or kStaticRefreshTicks pass
// (picks up brush rebuilds and released statics; the cache holds copies, never
// PhysX pointers). Triangle meshes go through PxMeshQuery, which -- unlike
// PxGeometryQuery::pointDistance in PhysX 4.1 -- supports them.
//
// DYNAMIC shapes are re-queried every tick (they move), each with its body's
// velocity so friction can carry cloth along with it, and the body itself
// (motionBody) so ClothManager can push it back (Phase 3 coupling). Those
// pointers are only valid until the next PhysX step: use them in the same
// tick, never keep them.
//
// IGNORED actors: the bodies the cloth is ANCHORED to. A banner tied to the
// middle of a crate would otherwise be shoved out of the crate by its own
// anchor, fighting the pins.
// ---------------------------------------------------------------------------
class ClothPhysXCollider
{
public:
	// Clears 'out' and fills it with the geometry within 'margin' of
	// 'worldBox', in coordinates relative to 'origin' (the cloth's local frame).
	void gather(physx::PxScene* scene, const irr::core::aabbox3df& worldBox, float margin,
	            const irr::core::vector3df& origin, ClothColliderSet& out,
	            const physx::PxRigidActor* const* ignore = nullptr, size_t ignoreCount = 0);

	// The PhysX body behind collider motion m of the last gather (null for 0,
	// static, or anything that is not a rigid body). Valid this tick only.
	physx::PxRigidBody* motionBody(size_t m) const
	{
		return m < m_motionBody.size() ? m_motionBody[m] : nullptr;
	}

	// Forget the static cache (next gather re-queries).
	void invalidate() { m_cacheValid = false; }

	// A SLEEPING cloth's wake test, instead of a gather: is any non-static
	// body that the cloth collides with moving within 'margin' of 'worldBox'?
	// Moving = a dynamic body PhysX has awake and faster than kWakeSpeed, or a
	// kinematic one (the player's / NPCs' capsules) whose pose changed since
	// the last test. Anchor bodies ('ignore') never count: moving them moves
	// the pins, which wakes the cloth by itself.
	bool movingBodyNear(physx::PxScene* scene, const irr::core::aabbox3df& worldBox, float margin,
	                    const physx::PxRigidActor* const* ignore = nullptr, size_t ignoreCount = 0);
	static constexpr float kWakeSpeed = 0.05f;   // units/s (linear) or rad/s

	size_t staticCached() const   { return m_static.primitiveCount(); }
	int    dynamicShapes() const  { return m_lastDynamicShapes; }
	bool   overflowed() const     { return m_overflow; }

	static const int kStaticRefreshTicks = 120;   // 2 s at 60 Hz
	static constexpr float kCachePad     = 2.0f;  // units beyond the cloth's query box

private:
	ClothColliderSet  m_static;          // WORLD coordinates (origin 0)
	physx::PxBounds3  m_cacheBox;
	physx::PxScene*   m_cacheScene = nullptr;
	bool              m_cacheValid = false;
	int               m_cacheAge   = 0;
	int               m_lastDynamicShapes = 0;
	std::vector<physx::PxRigidBody*> m_motionBody;   // aligned with the out set's motions
	// Kinematic bodies seen by the last movingBodyNear(), and where. The
	// pointers are only compared, never dereferenced (they may be gone).
	std::vector<std::pair<const physx::PxRigidActor*, physx::PxTransform>> m_kinematicSeen;
	bool              m_overflow   = false;
};
