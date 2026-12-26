#pragma once

#include <vector>

#include <PxPhysicsAPI.h>

// How a PhysX character controller (the player's CCT) acts on the dynamic
// bodies around it. A CCT is kinematic: on its own it treats props as walls,
// weighs nothing, and is not carried sideways by what it stands on. This adds
// the three missing pieces for every controller built from the shared capsule
// desc (first- and third-person alike):
//
//   RIDE  -- a NON-KINEMATIC dynamic under the feet carries the controller: the
//            foot's point in the body's own space is remembered after each
//            move, and next step the controller moves by however far that point
//            went. Rotation included, so a raft that tilts or turns takes the
//            player with it. Kinematic movers are left exactly as they were
//            (the first-person controller rides those by hand).
//
//            NOT PhysX's built-in ride. That one keys off the shape the last
//            move() touched, and a move() with zero displacement touches
//            nothing -- the first-person controller zeroes its vertical speed
//            while grounded, so standing still on a raft dropped the ride on
//            most steps. behaviorCallback() switches the built-in ride OFF for
//            these bodies (eCCT_USER_DEFINED_RIDE) so the two never stack.
//
//   PUSH  -- hitReport() turns side contacts into impulses. Each step the prop
//            is brought up to the player's walking speed, ALONG THE WALK and
//            THROUGH ITS CENTRE OF MASS (a capsule never meets a face dead
//            centre, so contact-point pushes twisted every crate), but never
//            with more than pushStrength x the player's own weight -- a bottle
//            is swept along, a crate is shoved at walking pace and a heavy chest
//            does not move (friction beats the cap). The CCT still stops against
//            the prop, so the player walks at whatever speed the prop manages.
//            While shoving a prop that CAN move, auto-step is off for the move:
//            with it on, the capsule climbed the crate instead of pushing it.
//
//   DEBRIS -- props both small (debrisSize) and light (debrisMass) are left out
//            of the controller's sweep via moveFilter(), so the player walks
//            THROUGH bottles and cans instead of being stopped by them or
//            stepping up onto them, and afterMove() kicks whatever the capsule
//            now overlaps out of the way. Never stood on, never shoved.
//
//   WEIGH -- the player's weight presses on the dynamic under the feet, at the
//            contact point, plus a one-off landing impulse on the step it lands.
//            That is what sinks a float too small to hold the player, and what
//            tips a raft stood on at the edge -- Buoyancy's probes do the rest.
//
// The player's mass is density x standing capsule volume, in the same units as
// PhysicsComponent::density and Buoyancy::waterDensity(). The weight uses the
// SCENE's gravity (not the controller's hand-rolled one) so it balances against
// buoyancy exactly: a float holds the player when
//     (waterDensity - propDensity) * propVolume >= playerMass.
//
// Usage, per controller update, around the ONE move() call:
//     disp += CharacterInteraction::beforeMove(body, *controller, disp, seconds);
//     flags = controller->move(disp, ...);
//     CharacterInteraction::afterMove(body, *controller, swimming);
// The displacement handed to beforeMove() is the controller's OWN motion: add
// any kinematic-mover delta after it, or the platform's speed would count as
// the player shoving. A controller that skips beforeMove() (noclip) neither
// pushes nor weighs anything -- call reset() instead.
namespace CharacterInteraction
{
	struct Body
	{
		// Scratch for the current move. Written by beforeMove(), read by the hit
		// report during move(), consumed by afterMove().
		float         stepSeconds  = 0.0f;
		physx::PxVec3 wishVelocity = physx::PxVec3(0.0f); // the controller's own, units/sec
		bool          moving       = false;

		struct Push
		{
			physx::PxRigidDynamic* actor;
			physx::PxVec3          point;
			physx::PxVec3          normal; // out of the prop, toward the player
		};
		std::vector<Push> pushes; // first contact per actor this move

		// Under the feet at beforeMove(). Valid only until afterMove() returns.
		physx::PxRigidDynamic* ground = nullptr;
		physx::PxVec3          groundPoint = physx::PxVec3(0.0f);

		// Ride anchor from the previous move. The actor is COMPARED ONLY, never
		// dereferenced -- it may have been released since (fracture).
		const physx::PxRigidActor* anchorActor = nullptr;
		physx::PxVec3              anchorLocal = physx::PxVec3(0.0f);
		physx::PxVec3              anchorWorld = physx::PxVec3(0.0f);

		// Last step's own velocity: the landing step's fall speed is gone by the
		// time the ground is found (controllers zero it on touchdown).
		physx::PxVec3 lastWishVelocity = physx::PxVec3(0.0f);

		// The controller's step offset while beforeMove() has zeroed it for a
		// shove; negative when untouched.
		float savedStepOffset = -1.0f;

		// Standing capsule volume, measured once -- crouching resizes the
		// capsule, and crouching must not make the player lighter.
		float volume = 0.0f;
	};

	// Install on the capsule desc before any controller is created from it.
	physx::PxUserControllerHitReport*    hitReport();
	physx::PxControllerBehaviorCallback* behaviorCallback();

	// Set as PxControllerFilters::mFilterCallback on every move(): drops debris
	// AND passable movers (see below) from the sweep. Only removes shapes; the
	// word0 groups still apply first.
	physx::PxQueryFilterCallback* moveFilter();

	// --- Passable movers ------------------------------------------------------
	// A kinematic mover the player's controllers sweep straight THROUGH for as
	// long as it is marked. A door is the reason: a swinging leaf is a wall that
	// moves, and a wall that moves into a CCT either shoves it across the room
	// or wedges it inside the leaf, because a controller only ever resolves
	// collisions during its own move(). Marked while the leaf swings, the leaf
	// passes through whoever is standing in its arc instead.
	//
	// setPassable(actor, false) does NOT take effect at once: it asks for the
	// mover to go solid again, and the engine holds the pass open until the
	// capsule is clear of the actor's bounds. Without that, a door that shut on
	// the player would turn solid around them -- exactly the wedge the pass was
	// opened to avoid. So a door arms it when it starts moving and disarms it
	// when it stops, and the player walks out of the leaf in their own time.
	//
	// ONLY the player's controllers read this (moveFilter is theirs alone):
	// raycasts, NPC movement, props and bullets all still see the mover, so a
	// swinging door still blocks and is still shot, shoved and interacted with.
	//
	// The actor is dereferenced (its bounds), so a released actor MUST be
	// dropped first -- forgetPassable() in PhysicsSystem::onEntityRemoved, the
	// same contract as Buoyancy::forget. clearPassable() goes with the scene.
	void setPassable(physx::PxRigidActor* actor, bool passable);
	bool isPassable(const physx::PxRigidActor* actor);
	void forgetPassable(const physx::PxRigidActor* actor);
	void clearPassable();

	// Drops the movers that have asked to go solid again and are no longer
	// under the capsule. Called from afterMove(); safe to call with no entries.
	void resolvePassable(physx::PxController& controller);

	// Before move(). Returns the ride displacement to ADD to the move.
	physx::PxVec3 beforeMove(Body& body, physx::PxController& controller,
	                         const physx::PxVec3& displacement, float seconds);

	// After move(): applies the queued pushes and the player's weight, and
	// re-anchors the ride. swimming = the player's own buoyancy is holding them
	// up, so they press on nothing.
	void afterMove(Body& body, physx::PxController& controller, bool swimming);

	// Drop per-controller state (teleport, respawn, noclip).
	void reset(Body& body);

	float playerMass(const Body& body);

	// --- Tuning (console: phys_player_*) --------------------------------------
	// Default 2 = the default water density: a person is roughly neutrally
	// buoyant. ~1.2 mass for the stock capsule.
	float playerDensity();
	void  setPlayerDensity(float density);

	// Hardest shove, as a multiple of the player's own weight. 0 = no pushing.
	float pushStrength();
	void  setPushStrength(float multipleOfWeight);

	// 0..1: how much of the contact's sideways lever arm a push keeps. 0 shoves
	// straight through the centre of mass; 1 is the full, physically honest,
	// twist-happy contact-point push.
	float pushSpin();
	void  setPushSpin(float fraction);

	// Debris: longest world-bounds side at or under debrisSize AND mass at or
	// under debrisMass (absolute, same units as prop mass; the player is ~1.2).
	// Size 0 turns debris handling off -- everything blocks again.
	float debrisSize();
	void  setDebrisSize(float units);
	float debrisMass();
	void  setDebrisMass(float mass);

	// Scales the standing weight and the landing impulse. 0 = weightless.
	float weightScale();
	void  setWeightScale(float scale);
}
