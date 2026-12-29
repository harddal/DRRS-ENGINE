#pragma once

#include "PlayerData.h"
#include "PlayerSaveState.h"

#include "anax/anax.hpp"

#include "Engine/Physics/CharacterInteraction.h"
#include "Engine/Resource/MaterialBuilder.h"   // E_MANAGED_MATERIAL

#include "Game/IPlayerController.h"

#include "HangingRope.h"
#include "HUDController.h"
#include "InteractionController.h"
#include "InventoryController.h"
#include "Mantle.h"
#include "PlayerBreath.h"
#include "WeaponController.h"

namespace physx { class PxRigidDynamic; }

//#define DISABLE_HUD_AND_INV
//#define DISPLAY_PLAYER_STATS

// The first-person controller. See IPlayerController for why the base exists;
// nothing in here is shared with any other controller.
class PlayerController : public IPlayerController
{
public:
    PlayerController() {}

    void init() override;
    void update(float dt) override;
    void updateUI(float dt) override;
    void destroy() override;

    void pause();
    void resume();
	
    void playFootStepSound(anax::Entity& player, int _time, int _delay);
    void playJumpSound(anax::Entity& player);

    // Landing thump. Deferred to after the grounded raycast has refreshed
    // m_groundMaterial, so it is the surface landed ON that makes the noise
    // and not the one jumped off a frame earlier.
    void playLandSound(anax::Entity& player, float fallSpeed);

    bool isMoving() override { return m_isMoving; }

	void lockPlayer(bool lock = true) override { m_locked = lock; }
	void unlockPlayer() { m_locked = false; }
	bool isPlayerLocked() { return m_locked; }

	// Noclip: free-fly, no collision, no gravity. The CCT is teleported with
	// PxController::setPosition() instead of ::move(). Entering it clears any
	// momentum and any latched swim/ladder state so the player doesn't resume
	// falling or stay "on a ladder" once it's switched off; GameplaySystem also
	// skips its ladder/hurt/water volume tests while this is set.
	void setNoclip(bool on) override
	{
		if (on && m_mountOwner)
			dismount(m_mountOwner);

		m_noclip = on;
		if (on)
		{
			letGoOfRope();
			m_mantle.cancel();
			m_playerVelocity.set(0.0f, 0.0f, 0.0f);
			m_waterCarry.set(0.0f, 0.0f, 0.0f);
			m_isSwimming = false;
			m_isHeadUnderWater = false;
			m_isOnLadder = false;
			m_waterJumpUntil = 0;
			m_breath.reset();
		}
	}
	bool isNoclip() const override { return m_noclip; }

	int getCurrentHealth() override { return g_PlayerData.currentHealth; }
	int getMaxHealth() override { return WorldManager::Get()->managerSystem()->getEntityByName("player").getComponent<DamageReceiverComponent>().threshold; }

	void setIsWeaponEquipped(bool is = true) { g_PlayerData.isWeaponEquipped = is; }

	PlayerData getPlayerData() { return g_PlayerData; }

	// --- Save sidecar --------------------------------------------------------
	// Fills 'out' with everything about the player that has no entity to hang
	// off. Returns false when there is no live player to read, which is what
	// keeps a save made with no player loaded from writing a sidecar of zeroes.
	bool capturePlayerState(PlayerSaveState& out) const override;

	// The reverse. Refuses a sidecar written by a NEWER build than this one
	// rather than misreading it.
	// restorePosition: only a state read from a pak's player.sav carries a
	// resume point worth honouring. See WorldManager::takePendingPlayerState().
	void applyPlayerState(const PlayerSaveState& in, bool restorePosition = false);

	bool isSwimming() override { return m_isSwimming; }

	// Surface the player is standing on, resolved once per grounded frame.
	E_MANAGED_MATERIAL groundMaterial() const { return m_groundMaterial; }
	void setIsSwimming(bool swimming = true) override { m_isSwimming = swimming; }
	bool isHeadUnderWater() override { return m_isHeadUnderWater; }
	void setIHeadUnderWater(bool under = true) override { m_isHeadUnderWater = under; }
	void setWaterSurfaceY(float y) override { m_waterSurfaceY = y; }
	void setWaterCurrent(const irr::core::vector3df& flow, float depth) override
	{
		m_waterFlow  = flow;
		m_waterDepth = depth;
	}
	// Set per frame by GameplaySystem's ladder-brush volume test (swim pattern)
	bool isOnLadder() { return m_isOnLadder; }
	void setOnLadder(bool on = true) override { m_isOnLadder = on; }
	bool isBlocking() override { return m_isBlocking; }
	void setIsBlocking (bool blocking = true) override { m_isBlocking = blocking; }

	HUDController         *hudController() override { return &m_hudController; }
	InteractionController *interactionController() { return &m_interactionController; }
	InventoryController   *inventoryController() override { return &m_inventoryController; }
	WeaponController      *weaponController() override { return &m_weaponController; }
	PlayerBreath          *breath() override { return &m_breath; }

	// The camera's FOV with no zoom and no kick applied, captured on the first
	// update. Anything measuring "how zoomed in are we" compares against this.
	float baseFov() const { return m_baseFov; }

	// Mounted weapons. See IPlayerController.
	bool mount(const PlayerMount& m, const void* owner) override;
	void dismount(const void* owner) override;
	const void* mountOwner() const override { return m_mountOwner; }

	// Items authored on the start marker. See IPlayerController.
	void setStartItems(const std::vector<ItemStack>& items, bool onTransition) override
	{
		m_startItems             = items;
		m_startItemsOnTransition = onTransition;
	}

	// Climbing a rope bolt's rope. See HangingRopes.
	const RopeClimber& ropeClimber() const { return m_climber; }

protected:
	irr::core::vector3df Accelerate(irr::core::vector3df& accelDir, irr::core::vector3df& prevVelocity, float accelerate, float max_velocity, float dt);
	irr::core::vector3df MoveGround(irr::core::vector3df& accelDir, irr::core::vector3df& prevVelocity, float friction, float ground_accelerate, float max_velocity_ground, float dt);
	irr::core::vector3df MoveAir(irr::core::vector3df& accelDir, irr::core::vector3df& prevVelocity, float air_accelerate, float max_velocity_air, float dt);

	// Quake's "waterjump": the scripted hop that gets a swimmer out of a pool at
	// a ledge. Returns true (and writes m_playerVelocity / m_waterJumpUntil) when
	// it fires. See the definition for the conditions and for why it is needed at
	// all -- getting OUT of water is the part of swimming that fails silently.
	bool tryWaterJump(const irr::core::vector3df& position, float eyeY, float forwardInput, int currentTime);

private:
    bool m_locked = false, m_isMoving = false, m_firstUpdate = true, m_isSwimming = false, m_isHeadUnderWater = false, m_isBlocking = false, m_isSliding = false;

	// Debug free-fly (console: noclip). See setNoclip().
	bool m_noclip = false;

	// Ladder climbing (CONTENT_LADDER brush volumes)
	bool m_isOnLadder = false;
	int  m_ladderIgnoreUntil = 0;   // jump-detach grace: the volume test re-grabs
	                                // every frame, so detaching needs a timer

	// Clean camera orientation (no FX baked in) — driven by mouse input,
	// used as the authoritative base so recoil offsets decay back to the
	// player's actual aim point rather than permanently shifting it.
	float m_cameraPitch = 0.0f;  // X rotation (up/down), degrees
	float m_cameraYaw   = 0.0f;  // Y rotation (left/right), degrees

	// Death state
	bool m_isDead = false;
	float m_deathTime = 0.0f;

	// Crouch lerp state
	float m_currentCrouchHeight = 2.0f;  // Current capsule height
	float m_targetCrouchHeight = 2.0f;   // Target capsule height
	float m_crouchLerpSpeed = 8.0f;      // Speed of the transition

	// Jump feel improvements
	int m_lastGroundedTime = 0;          // Last time player was on ground (for coyote time)
	int m_lastJumpInputTime = -1000;     // Last time jump was pressed (for buffering)
	bool m_isJumping = false;            // Currently in a jump (for jump cut)
	bool m_jumpConsumed = false;         // Whether current jump press has been used
	
	// Jump tuning constants
	const float m_jumpCutMultiplier = 0.5f;      // Velocity reduction on early release
	const int m_coyoteTime = 110;               // Grace period for jumping after leaving ground (ms)
	const int m_jumpBufferTime = 120;           // Time to buffer jump inputs (ms)

	// Fall damage tuning (landing speed, units/sec — see m_lastAirVelocityY)
	//
	// These are SPEEDS, but what they are tuned against is a DROP HEIGHT, and
	// the two are not proportional: falling accelerates at g_gravity *
	// g_fallGravityMult = 34.5 u/s², so a drop of h lands at sqrt(69*h) and
	// doubling the survivable drop means multiplying the speed by sqrt(2).
	// Retune every speed below by sqrt(new/old) if that product changes. Damage
	// starts at an 8 u fall and kills outright at 22.4 u.
	const float m_fallDamageMinSpeed = 23.5f;    // below this: no damage, just the landing impact
	const float m_fallDamageMaxSpeed = 39.3f;    // at/above this: instant kill
	const float m_fallDamageMax      = 30.0f;    // falloff damage just under the instakill speed

	// --- Hard landing (Unreal 1997) ------------------------------------------
	// Above m_hardLandSpeed a landing stops being a bob and becomes an event:
	// the view buckles, the camera shakes, the FOV crunches in and the surface
	// thumps. It sits BELOW m_fallDamageMinSpeed on purpose — in Unreal you
	// feel a bad landing well before one actually hurts you, which is what
	// makes the drop that does hurt readable in advance.
	const float m_landSoundMinSpeed = 7.8f;      // below this a landing is silent
	const float m_hardLandSpeed     = 16.6f;     // the knees-buckle threshold
	const float m_hardLandMaxSpeed  = 35.5f;     // at/above this the impact is maxed out

	// Dodge mechanic (Unreal-style double-tap)
	int   m_lastForwardTapTime  = -1000;
	int   m_lastBackwardTapTime = -1000;
	int   m_lastLeftTapTime     = -1000;
	int   m_lastRightTapTime    = -1000;
	bool  m_prevForwardPressed  = false;
	bool  m_prevBackwardPressed = false;
	bool  m_prevLeftPressed     = false;
	bool  m_prevRightPressed    = false;
	int   m_lastDodgeTime       = -10000;
	bool  m_isDodging           = false;
	int   m_dodgeStartTime      = 0;
	const int   m_dodgeDoubleTapWindow = 500;
	const int   m_dodgeCooldown        = 1000;
	const float m_dodgeSpeed           = 10.0f; // units/sec burst (~1.2x sprint speed)
	const int   m_dodgeDuration        = 500;

	float m_lastAirVelocityY = 0.0f;

	// --- Dynamite (the "grenade" action) -------------------------------------
	// A throw is a short sequence around the weapon controller's holster lock:
	//
	//   IDLE --G--> HOLSTERING --hands empty--> WINDUP --release--> RECOVER --done--> IDLE
	//                                             ^                    |
	//                                             +-----G was queued---+
	//
	// HOLSTERING puts the weapon in hand away (its own unequip animation).
	// WINDUP and RECOVER are the throw animation, before and after the stick
	// leaves the hand. RECOVER ends by releasing the lock, which draws the same
	// weapon back. G again at any point in a throw queues the next one, which
	// goes from RECOVER without the draw/holster round trip.
	//
	// The throw animation itself is a SKELETON: the three grenadeAnim* hooks
	// run on timers (ThrownDynamite::g_windupMs / g_recoverMs) until a
	// first-person throw clip exists. See ThrownDynamite for the stick itself.
	enum GRENADE_THROW_STATE
	{
		GTS_IDLE = 0,
		GTS_HOLSTERING,     // weapon going away; waiting for empty hands
		GTS_WINDUP,         // throw anim playing, stick still in hand
		GTS_RECOVER         // stick gone; arm finishing, then the weapon comes back
	};
	void updateGrenade(anax::Entity& player, int currentTime, float dt);
	bool releaseGrenade(irr::scene::ICameraSceneNode* cam, int currentTime);   // spawns the stick
	void cancelGrenadeThrow();                                                  // abort, weapon back

	// Throw animation hooks (skeleton). Start plays the clip; Released is true
	// on the frame the stick should leave the hand; Finished is true once the
	// arm is back down and the weapon can be drawn again.
	void grenadeAnimStart(int currentTime);
	bool grenadeAnimReleased(int currentTime) const;
	bool grenadeAnimFinished(int currentTime) const;
	void grenadeAnimStop();

	GRENADE_THROW_STATE m_grenadeState = GTS_IDLE;
	int  m_grenadeStateTime = 0;                 // when the current state began
	int  m_grenadeAnimStartTime = 0;             // when grenadeAnimStart() ran
	// Safety net: a weapon whose unequip never reports finished must not
	// strand the throw (and the holster lock) forever.
	const int m_grenadeHolsterTimeout = 1500;    // ms

	bool m_grenadeQueued   = false;              // G pressed mid-throw; the next stick goes from RECOVER
	bool m_grenadeKeyHeld  = false;
	int  m_lastGrenadeTime = -100000;
	const int m_grenadeCooldown = 500;          // ms, release to release
	// World velocity is measured from the camera's own motion, because
	// m_playerVelocity's X/Z are in the player's LOCAL frame.
	irr::core::vector3df m_grenadePrevEye = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	irr::core::vector3df m_grenadeEyeVel  = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	bool m_grenadePrevValid = false;

	// --- Swimming ------------------------------------------------------------
	// The waterline pushed in by GameplaySystem (see setWaterSurfaceY). Buoyancy
	// springs the eye toward a rest height just above it, which is what gives the
	// water a top to float at instead of a volume to hover inside.
	float m_waterSurfaceY = 0.0f;

	// Edge detection for the entry / exit / surface-break one-shots. The volume
	// test re-pushes the swim flags every single frame, so a transition is only
	// visible by comparing against the previous frame's value.
	bool m_wasSwimming       = false;
	bool m_wasHeadUnderWater = false;

	// End of the water-jump / wade-hop window. While it is in the future the swim
	// movement branch is skipped entirely and the hop runs as an ordinary
	// ballistic jump -- water drag and the buoyancy spring would otherwise cancel
	// it long before it cleared the pool lip.
	int m_waterJumpUntil = 0;

	// Swim sway phase, and the camera Y displacement it produces. Kept separate
	// from g_headBobTimer because the two run at different rates and a footfall
	// cadence must not carry its phase into the water.
	float m_swimBobTimer  = 0.0f;
	float m_swimBobOffset = 0.0f;

	// Air supply. Ticked once per update() after the water transitions; see
	// PlayerBreath for why it does no I/O of its own.
	PlayerBreath m_breath;

	irr::core::vector3df m_lastSlideWorldAccel = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	irr::core::vector3df m_lastSlopeNormal    = irr::core::vector3df(0.0f, 1.0f, 0.0f);

	// Ground surface under the player, resolved by the single downward raycast in
	// the grounded movement branch. Friction, footsteps, jump sounds and the debug
	// overlay all read this instead of casting their own identical rays — each of
	// those rays walks the whole scene graph, so four of them per frame was by far
	// the most expensive thing about surface-material lookup.
	//
	// Refreshed every grounded frame; while airborne it holds the last surface
	// stood on, which is what the jump sound wants anyway.
	E_MANAGED_MATERIAL m_groundMaterial = MAT_INVALID;

	// Footstep sound timing
	int m_lastFootstepTime = 0;                  // Last time a footstep sound played
	const int m_minFootstepInterval = 400;       // Minimum time between footsteps (ms)

	// Ground detection state (used for reliable footstep triggering)
	int m_airborneFrameCount = 0;                // Consecutive frames without ground collision

	// Movement/physics state — deliberately members, not function-local statics.
	// GameManager fully destroys and reconstructs PlayerController on every
	// game<->editor toggle, but a local static in update() would survive that
	// swap, carrying stale state (e.g. velocity from falling into the void)
	// into the new instance. m_smoothedY/m_lastCCTPosition are seeded from the
	// live CCT the first time update() runs on this instance (see m_firstUpdate).
	irr::core::vector3df m_playerVelocity  = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	irr::core::vector3df m_lastCCTPosition = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	float m_smoothedY  = 0.0f;
	bool  m_isCrouched = false;
	physx::PxRigidDynamic* m_groundMover = nullptr;
	irr::core::vector3df   m_groundMoverLastPos = irr::core::vector3df(0.0f, 0.0f, 0.0f);

	// Pushing props, riding floating ones and weighing them down. Kinematic
	// movers stay on m_groundMover above; this covers simulated bodies only.
	CharacterInteraction::Body m_physicsBody;

	HUDController         m_hudController;
	InteractionController m_interactionController;
	InventoryController   m_inventoryController;
	WeaponController      m_weaponController;

	float m_baseFov = 0.0f; // captured on first update; see baseFov()

	// --- Mounted weapon seat ---------------------------------------------------
	// Appended last so no existing member moves (see the stale-.obj note in
	// IPlayerController). Null owner = not mounted.
	const void* m_mountOwner = nullptr;
	PlayerMount m_mount;

	// Until this time the view EASES into the mount's arcs instead of being
	// clamped hard, so taking the gun while looking past its limit turns the head
	// rather than snapping it.
	int m_mountSettleUntil = 0;

	void clampViewToMount(float dt, int currentTime);

	// --- Rope ------------------------------------------------------------------
	RopeClimber m_climber;

	void grabRope(unsigned rope, const irr::core::vector3df& grip);
	void letGoOfRope();   // hands free again; the weapon comes back out

	// Speed to leave the rope with, up and forward: enough to land on a ledge in
	// front if there is one, a plain hop if not.
	void hopOffRope(physx::PxController& controller);

	// The way the player faced when they took hold. The rope is drawn on that side
	// of them and stays there while they look about.
	irr::core::vector3df m_ropeSide = irr::core::vector3df(0.0f, 0.0f, 1.0f);

	// Dropping past a rope, or hopping up beside it, must not catch it again.
	// Holds until the player is clear of the rope just left, or lands.
	unsigned m_ropeJustLeft = 0;

	// Crouch lets go, but not the press that was already down at the grab.
	bool m_ropeCrouchReady = false;

	// The camera yaw m_playerVelocity was last expressed against. Its X/Z are
	// relative to the view, so turning the head turns the momentum with it. That
	// is wanted for a jump and wrong on a rope, where looking around must not
	// steer: climbing re-expresses the velocity from this yaw to the new one.
	float m_velocityYaw = 0.0f;

	// Waiting for the first update to decide whether they apply; empty after it.
	std::vector<ItemStack> m_startItems;
	bool                   m_startItemsOnTransition = false;

	// --- Water current ---------------------------------------------------------
	// What GameplaySystem last pushed; see IPlayerController::setWaterCurrent.
	irr::core::vector3df m_waterFlow  = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	float                m_waterDepth = 0.0f;

	// How fast the water is carrying the player right now. WORLD space, and kept
	// out of m_playerVelocity: that one is relative to the view, so turning round
	// would turn the river too.
	irr::core::vector3df m_waterCarry = irr::core::vector3df(0.0f, 0.0f, 0.0f);

	// held: the hands are on something fixed (rope, ladder, mounted gun).
	void updateWaterCarry(bool swimming, bool held, float seconds);

	// --- Mantle ----------------------------------------------------------------
	Mantle m_mantle;

	// Crouched by a mantle into a low space, not by the key. Standing up again
	// waits for full headroom there, which the usual crouch rays do not check.
	bool m_mantleCrouch = false;
};

extern PlayerData g_PlayerData;
