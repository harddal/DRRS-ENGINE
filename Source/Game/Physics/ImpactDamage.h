#pragma once

// ---------------------------------------------------------------------------
// Impact damage: the second ImpactEvents listener (physics_contact_events_plan
// phase 3). Turns hard physics impacts into DAMAGE_TYPE::CRUSH through
// GameplaySystem::damageEntity, so gore, fracture and the death ragdoll come
// for free. Tuning: SurfacesConfig damage* (content/physics/surfaces.xml).
//
// Per side of an event, the receiver X is hurt by the OTHER body O:
//   v  = how fast O came in along the normal towards X (X's own motion does
//        not count, so running into a crate or a crate landing on the floor
//        hurts nothing) -- unless X opted in with impactSelfDamage, when the
//        full closing speed counts (a crate can break itself on the floor).
//   m  = reduced mass mX*mO/(mX+mO); an immovable side (world, kinematic, the
//        player's capsule) counts as the other side's mass.
//   E  = 0.5 * m * v^2 * damageScale of O's surface.
//   damage = (E - min energy) * damagePerEnergy, capped; the player's min
//        energy is higher (decision 2: only fast, heavy hits hurt).
//
// Never: ragdoll limbs (corpses), world, a character as the STRIKER (walking
// into a crate breaks nothing; melee is the behaviours' job), a character hit
// by an immovable body (falls are PlayerController's fall damage), or anything
// involving the prop held by the gravity gun.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <string>

#include <irrlicht.h>

struct ImpactEvent;

// What evaluate() needs to know about the receiving entity. onImpact fills it
// from the entity's components (cached per tick); tests construct it.
struct ImpactReceiver
{
	bool damageable = false; // has a DamageReceiverComponent
	bool selfDamage = false; // DamageReceiverComponent::impactSelfDamage
	bool player     = false; // ET_PLAYER: the higher threshold applies
};

struct ImpactHit
{
	int                  entityId = -1;
	float                speed    = 0.0f;  // the speed that counted
	float                mass     = 0.0f;  // reduced mass
	float                energy   = 0.0f;  // after the striking surface's damageScale
	unsigned int         damage   = 0;
	irr::core::vector3df point;
	irr::core::vector3df normal;           // out of the receiver, towards the striker
	irr::core::vector3df direction;        // the striker's travel direction (into the receiver)
};

namespace ImpactDamage
{
	// Subscribes to ImpactEvents once (later calls do nothing).
	void init();

	bool enabled();
	void setEnabled(bool on);

	// 0 = quiet, 1 = log every damage applied.
	int  debug();
	void setDebug(int level);

	// Pure: the damage side 'side' (0 = e.a, 1 = e.b) would take. 'heldEntity'
	// is the gravity gun's (-1 = none). Returns out.damage; 0 = none.
	unsigned int evaluate(const ImpactEvent& e, int side, const ImpactReceiver& receiver,
	                      int heldEntity, ImpactHit& out);

	// The listener: warm-up, receiver lookup, cooldown, damageEntity.
	void onImpact(const ImpactEvent& e);

	std::string describeStats();
	void resetStats();
}
