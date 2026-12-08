#pragma once

// ---------------------------------------------------------------------------
// Impact script hook: the third ImpactEvents listener (physics_contact_events
// plan phase 3). An entity whose script defines
//
//     void onImpact(int id)
//
// is called for every physics impact it takes part in (after the usual
// warm-up). Hooks only take the entity id, so the details come from getters
// that are valid only DURING the call (AngelScript, physx namespace):
//
//     float    physx::impactSpeed()          closing speed along the normal, u/s
//     int      physx::impactOther()          the other entity's id, -1 = world
//     vector3d physx::impactPoint()
//     vector3d physx::impactNormal()         out of THIS entity, towards the other
//     int      physx::impactSurface()        this side's surface (E_MANAGED_MATERIAL)
//     int      physx::impactOtherSurface()
//     float    physx::impactMass()           the other body's mass, 0 = immovable
//
// Outside a call they return 0 / -1 / zero vectors. Impacts only exist where
// at least one side is a free dynamic body or a ragdoll; ragdoll limbs and
// character-vs-character pairs do not call scripts.
// ---------------------------------------------------------------------------

#include <cstdint>

#include <irrlicht.h>

struct ImpactEvent;

namespace ImpactScript
{
	// Subscribes to ImpactEvents once (later calls do nothing).
	void init();

	void onImpact(const ImpactEvent& e);

	// The call context (see above).
	bool                 active();
	float                speed();
	int                  other();
	irr::core::vector3df point();
	irr::core::vector3df normal();
	int                  surface();
	int                  otherSurface();
	float                mass();

	uint64_t calls();
}
