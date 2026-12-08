#pragma once

#include <vector>

#include <PxPhysicsAPI.h>

#include "../WeaponData.h"

// ---------------------------------------------------------------------------
// Weapon_GravityGun — the Garry's Mod physics gun, on the Half-Life 2 gravity
// gun mesh.
//
//   hold ATTACK       beam; grabs the PhysX prop under the crosshair and holds
//                     the exact point that was hit under the crosshair
//   release ATTACK    drops it, keeping its momentum, so a flick throws
//   ALT-FIRE          (while holding) freezes it in place and lets go
//   WHEEL             (while holding) pushes it away / pulls it in
//   hold USE + mouse  (while holding) rotates it instead of turning the view;
//                     add SHIFT to snap its world orientation to 45 degrees
//   RELOAD            unfreezes the frozen prop under the crosshair, or every
//                     prop this gun froze when the crosshair is on none
//
// HOW A HELD PROP MOVES. It stays a simulated dynamic body and is driven by
// VELOCITY toward a target pose every step — the same shadow-controller idea
// the Source physgun uses — rather than being made kinematic. So walls stop
// it, it shoves other props aside with real contacts, and on release it is
// already carrying the velocity it was moving at. Mass is deliberately ignored:
// a barrel and a crate follow the beam alike, as in GMod.
//
// Gravity is NOT switched off while holding; the drive subtracts this step's
// gravity from the velocity it sets instead. Nothing has to be restored on
// release, so a path that stops driving without releasing — death, a weapon
// torn down mid-hold — leaves an ordinary prop that simply falls.
//
// Frozen = kinematic, flagged on both the PxRigidDynamic and
// PhysicsComponent::kinematic (Buoyancy and PhysicsSystem read the latter to
// leave kinematic bodies alone). Only props THIS GUN froze can be grabbed or
// unfrozen again: level-authored kinematic movers are driven by scripts and
// the gun must never take them over.
//
// The asset has no animation and no arms. world_model/gravity_gun.glb (baked by
// Tools/prepare_weapon_glb.py from player/weapon/gravity_gun.glb) is used for
// BOTH the pickup and the viewmodel: 1.0 unit long, claws along glTF +Z like
// every world model, so the viewmodel takes the pack's usual 180 degree yaw.
// ---------------------------------------------------------------------------
class Weapon_GravityGun : public PlayerWeapon
{
public:
	void precache();
	void init();
	void update();
	void persist() { return; }
	void destroy();
	void equip();
	void unequip();
	void idle();
	void move();
	void fire();
	void reload();

	bool capturesMouseWheel() const override;
	bool capturesMouseLook() const override;
	void feedMouseLook(const irr::core::vector2df& delta) override;
	void ownerDied() override;

	// --- Console tunables (physgun_*) ---------------------------------------
	// Static so they survive WeaponController::init() rebuilding the weapon.
	static float range();            // world units the beam reaches
	static void  setRange(float units);
	static float stiffness();        // 1/s: how fast a held prop closes on its target
	static void  setStiffness(float perSecond);
	static float maxSpeed();         // units/s cap on the drive, and so on a throw
	static void  setMaxSpeed(float unitsPerSecond);
	static float rotateSpeed();      // degrees per mouse count while rotating
	static void  setRotateSpeed(float degreesPerCount);

	// Entity id of the prop in the beam, or -1. ImpactDamage exempts it: a held
	// prop neither deals nor takes impact damage (its sounds still play).
	static int heldEntity();

private:
	// A PhysX dynamic this gun may take hold of, or nullptr. Resolves the actor's
	// entity through userData and insists that entity's PhysicsComponent owns
	// this very actor, so a stale or foreign userData can never be driven.
	physx::PxRigidDynamic* grabbable(physx::PxRigidActor* actor, entityid& outId) const;

	// Is the held prop still the live body it was when grabbed? Entities are
	// removed (fracture, scripts) and PhysX reuses actor addresses.
	bool heldStillValid() const;

	void grab(physx::PxRigidDynamic* body, entityid id, const irr::core::vector3df& hitPoint,
	          const irr::core::vector3df& eye, const irr::core::vector3df& forward);
	void drive(const irr::core::vector3df& eye, const irr::core::vector3df& forward, float dtSeconds);
	void release(bool playSound);
	void freezeHeld();
	void reloadPressed(const irr::core::vector3df& eye, const irr::core::vector3df& forward);

	void setFrozen(entityid id, physx::PxRigidDynamic* actor, bool frozen);
	bool isFrozenByGun(entityid id) const;

	// The pose the prop's orientation is held relative to: the camera's YAW
	// only, so a prop turns with the player but not with where they look.
	// Looking straight up or down has no yaw, so the last good one is kept.
	physx::PxQuat yawFrame(const irr::core::vector3df& forward);
	float m_lastYaw = 0.0f;

	void startHum();
	void stopHum();

	// --- Visuals -------------------------------------------------------------
	void createEffects();
	void destroyEffects();
	void updateBeam(const irr::core::vector3df& eye, const irr::core::vector3df& forward,
	                const irr::core::vector3df& end, float dtSeconds);
	void hideBeam();
	void flash(const irr::core::vector3df& at, float size);
	void updateFlash(const irr::core::vector3df& eye, float dtSeconds);
	irr::core::vector3df muzzleWorld();

	// --- Held prop -----------------------------------------------------------
	physx::PxRigidDynamic* m_heldActor = nullptr;
	entityid               m_heldId    = _entity_null_value;
	physx::PxVec3          m_heldLocalGrab;       // grabbed point, actor space
	physx::PxQuat          m_heldRelRotation;     // actor orientation relative to yawFrame()
	float                  m_heldDistance = 0.0f; // eye to grabbed point

	// Mouse counts handed over by PlayerController while USE is held, spent by
	// the next drive().
	irr::core::vector2df m_pendingLook;

	// SHIFT snapping. While snapping, the free rotation keeps accumulating in
	// m_heldRelRotation and the drive targets its snapped copy; when the snap
	// ends, the snapped pose is baked back in so the prop stays where it was put.
	bool          m_snapping = false;
	physx::PxQuat m_lastSnapped;

	// Set by a freeze, which lets go while ATTACK is still down. Without it the
	// very next step would re-grab — and so unfreeze — the prop just frozen.
	bool m_waitForAttackRelease = false;

	bool m_reloadWasDown = false;
	bool m_altWasDown    = false;

	// Which props this gun froze is kept by ConstraintManager (playerFrozen()),
	// by entity id, so a save can carry it and it survives the weapon being
	// rebuilt. An id that no longer resolves is skipped when unfreezing all.

	SoundHandle m_hum;

	// --- Effect nodes (world space, drawn in the transparent pass) -----------
	// Mesh nodes, NOT billboards: billboards are drawn by drawAll(), which runs
	// before RenderManager::drawTransparentPass() — and water, drawn opaque and
	// depth-writing in that later pass, painted over them. As mesh nodes they
	// sort in with the water instead.
	//
	// m_beamNode buffers: 0 glow ribbon, 1 core ribbon, 2 muzzle glow, 3 end glow.
	irr::scene::IMeshSceneNode* m_beamNode  = nullptr;
	irr::scene::IMeshSceneNode* m_flashNode = nullptr;
	irr::core::vector3df        m_flashAt;
	float m_flashAge  = 1.0f; // seconds since the flash fired; >= kFlashTime is off
	float m_flashSize = 0.0f;
	float m_beamClock = 0.0f; // seconds, drives the shimmer
};
