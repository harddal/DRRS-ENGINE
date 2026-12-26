#pragma once

#include "../WeaponData.h"
#include "WeaponEffects.h"

#include "Engine/Physics/Constraints/ConstraintManager.h"

#include <vector>

// Hold LMB to take an arrow, nock it and draw; let go to loose it. RMB steps
// through the arrow types the player has, R lets the string down. There is no
// magazine: an arrow leaves the quiver when it leaves the string.
//
//   Plain, Rope  one pool. Stick in soft surfaces, shatter on the rest.
//   Light        sticks to anything and lights the place up.
//   Tether       two of them tie what they hit together with a physics rope.
//   Blast        sticks to anything, then goes off; at once on a creature.
//
// The viewmodel is built by Tools/bow_viewmodel.py, which prints the frame table.
class Weapon_Bow : public PlayerWeapon
{
public:
	void precache();
	void init();
	void update();
	void persist();
	void destroy();
	void equip();
	void unequip();
	void startUnequip() override;
	// Covers letting the string down first, so a drawn bow is eased off before it
	// is put away.
	bool isUnequipping() const override { return m_state == State::Unequipping || m_holsterPending; }
	void idle();
	void move();
	void fire();
	void reload();
	void ownerDied() override;

	int  displayAmmo() const override { return arrowsLeft(m_arrow); }
	bool ammoIsLoose() const override { return true; }

	// Light and tether arrows can be taken back with USE, whatever is in hand.
	// The prompt for the one being looked at, or null.
	static const char* takePrompt(const irr::core::vector3df& eye, const irr::core::vector3df& look, float reach);
	static void        takeAimed(const irr::core::vector3df& eye, const irr::core::vector3df& look, float reach);

private:
	enum class State
	{
		Idle,
		Equipping,
		Unequipping,
		Drawing,   // "draw", then Holding, or Loosing if LMB was let go on the way
		Holding,   // pinned at full draw
		Loosing,   // "fireNN" for the draw frame it was loosed from
		Lowering,  // "lower" (the draw backwards) from wherever the draw had got to
	};

	State m_state = State::Idle;

	bool m_firedThisPress = false;   // one arrow per press
	bool m_releaseQueued  = false;   // let go before the string was far enough back
	bool m_holsterPending = false;   // put away once the string is down
	bool m_drawSoundPlayed = false;

	enum ArrowType { ARROW_PLAIN, ARROW_ROPE, ARROW_LIGHT, ARROW_TETHER, ARROW_BLAST, ARROW_COUNT };

	struct ArrowKind
	{
		const char*    label;
		AMMO_TYPE      ammo;
		const char*    mesh;       // in flight
		const char*    part;       // on the viewmodel
		const char*    crosshair;
	};
	static const ArrowKind s_kinds[ARROW_COUNT];

	struct Arrow : WeaponProjectile
	{
		ArrowType type = ARROW_PLAIN;

		// What it is stuck in, when that is an entity: the arrow goes where it
		// goes. Tip and a point up the shaft, in the space of the entity's node.
		bool                 attached = false;
		anax::Entity         host;
		irr::core::vector3df hostTip, hostTail;

		irr::core::vector3df flightDir;    // the way it points, once stuck

		// Tether: the first arrow waits for a second, then both hold the handle.
		bool             waiting = false;
		entityid         hostID  = _entity_null_value;
		ConstraintHandle tether  = kNoConstraint;

		float    fuseMs = 0.0f;            // blast, once stuck
		uint32_t fuseFx = 0;
	};

	ArrowType m_arrow    = ARROW_PLAIN;    // decided when it is loosed
	bool m_altWasPressed = false;

	// --- Clip frames: the FRAMES table from Tools/bow_viewmodel.py ------------
	static const int m_drawStart   = 30;
	static const int m_drawEnd     = 61;
	static const int m_grabFrame   = m_drawStart + 8;   // hand at the quiver, out of view
	static const int m_nockFrame   = m_drawStart + 18;  // arrow meets the string, pull begins
	static const int m_looseFrame  = m_drawStart + 24;  // earliest it can be loosed
	static const int m_lowerStart  = 63;
	static const int m_lowerEnd    = 94;
	static const int m_fireStart   = 113;               // first of the eight fire clips
	static const int m_fireStride  = 25;
	static const int m_fireLength  = 23;
	static const int m_fireClips   = m_drawEnd - m_looseFrame + 1;

	float m_drawSpeed  = 1.2f;
	float m_fireSpeed  = 1.3f;
	float m_lowerSpeed = 2.5f;

	// --- Projectile, at full draw ----------------------------------------------
	// A partial draw scales speed and damage by how far the string was back. The
	// arc is still solved for the FULL speed, so a weak shot drops short of the
	// crosshair instead of being lobbed onto it.
	float m_projectileSpeed = 42.0f;
	float m_gravity         = 9.0f;
	float m_damage          = 75.0f;
	float m_maxAimRange     = 80.0f;   // how far out the arc is solved to land

	float m_stuckLifetime = 120000.0f; // ms
	float m_stickEmbed    = 0.07f;     // how deep the head goes in

	// The arrow .glb files have their origin at the tip. Drawn a little thicker
	// than life, or the shaft is under a pixel wide past a few metres.
	const irr::core::vector3df m_projectileScale = irr::core::vector3df(1.4f, 1.4f, 1.0f);

	// Tip of the viewmodel's arrow in its own node space, model units.
	const irr::core::vector3df m_arrowTipOffset = irr::core::vector3df(80.1f, 0.0f, 0.0f);

	// --- Utility arrows ---------------------------------------------------------
	float m_creatureDamage = 25.0f;    // light and tether; neither hurts a prop
	float m_shallowEmbed   = 0.03f;    // in stone and metal
	float m_lightRadius    = 9.0f;
	float m_lightIntensity = 1.6f;
	float m_lightFade      = 5000.0f;  // ms, at the end of m_stuckLifetime
	float m_tetherRange    = 25.0f;    // furthest apart the two ends may be
	float m_tetherRing     = 0.16f;    // tip to ring: RING_BACK in the script
	float m_blastFuse      = 1300.0f;  // ms
	float m_blastRadius    = 4.0f;
	int   m_blastDamage    = 110;
	float m_blastForce     = 2.0f;     // the thrown dynamite's

	std::vector<Arrow> m_projectiles;

	MeshPart m_arrowParts[ARROW_COUNT];

	WeaponEffects m_effects;

	irr::video::ITexture* m_crosshairs[ARROW_COUNT] = {};

	const char* m_notice   = nullptr;  // under the crosshair for a moment
	float       m_noticeMs = 0.0f;

	static Weapon_Bow* s_live;         // for takePrompt() and takeAimed()

	void enterState(State next);
	void playRange(int first, int last, float speed);
	void drawCrosshair();
	void updateArrowToggle();
	void updateArrow(float frame);
	void beginDraw();
	void beginLower();
	void loose(float frame);
	void launchArrow(float power);
	void updateProjectiles(float dt);

	static int arrowsLeft(ArrowType type);
	void selectArrow(ArrowType type);
	void notice(const char* text);

	void stick(Arrow& arrow, const irr::core::vector3df& hitPoint, float depth, anax::Entity* host, entityid hostID);
	void followHost(Arrow& arrow);
	bool updateStuck(Arrow& arrow, float dt, std::vector<irr::core::vector3df>& blasts); // false: gone
	void joinTether(size_t index);
	void retire(Arrow& arrow);
	int  aimedArrow(const irr::core::vector3df& eye, const irr::core::vector3df& look, float reach) const;
	irr::core::vector3df blastPoint(const Arrow& arrow) const;

	static float pullAt(int drawFrame);

public:
	WeaponEffects* debugEffects() override { return &m_effects; }

	bool debugBallistics(BallisticTuning& out) override
	{
		out.speed       = &m_projectileSpeed;
		out.gravity     = &m_gravity;
		out.maxAimRange = &m_maxAimRange;
		return true;
	}
};
