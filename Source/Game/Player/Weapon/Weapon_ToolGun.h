#pragma once

#include <string>
#include <vector>

#include <PxPhysicsAPI.h>

#include "../WeaponData.h"

#include "Engine/Physics/Constraints/ConstraintManager.h"

// ---------------------------------------------------------------------------
// Weapon_ToolGun — the Garry's Mod tool gun, for physics constraints.
//
//   ATTACK            click the first point, then the second: the constraint
//                     is made between whatever the two clicks landed on (a
//                     prop, or the world). Keep Upright takes one click.
//   ALT-FIRE          forget a pending first click
//   hold T            the tool menu: pick a mode and tune its settings
//   RELOAD            remove this mode's constraints from the prop under the
//                     crosshair; SHIFT+RELOAD removes all of them
//   Z                 undo the last constraint made
//
// Click order matters where GMod's does:
//   Axis / Motor      click the WHEEL first, on the face the axle comes out
//                     of — that surface normal IS the axle — then the body
//   Ballsocket        the pivot is the SECOND click
//   Slider            slides along the line from the first click to the second
//
// Motors, winches, hydraulics and muscles are driven from the NUMPAD keys set
// in the menu, whichever weapon is in hand (ConstraintManager reads them).
//
// The constraints themselves live in ConstraintManager, not here: they outlive
// the weapon being put away and are saved with the game (constraints.sav).
//
// Asset: world_model/tool_gun.glb, baked by Tools/prepare_weapon_glb.py from the
// untouched player/weapon/tool_gun.glb:
//   --length 0.55 --origin 0,320,-320 --name tool_gun
// Pistol-sized (the revolver is 0.45), origin at the grip centre, muzzle along
// glTF +Z, so the viewmodel takes the pack's usual 180 degree yaw at scale 1.
// Used for BOTH the pickup and the viewmodel. If the file is missing the
// gravity gun's model stands in (framed wrongly — it is centre-origin).
// ---------------------------------------------------------------------------
class Weapon_ToolGun : public PlayerWeapon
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

	void ownerDied() override;
	void drawUI() override;
	bool wantsCursor() const override;

	// --- Console tunables (toolgun_*) -------------------------------------------
	static float range();
	static void  setRange(float units);

	// Selects a mode by CONSTRAINT_TYPE; false if out of range.
	static bool setMode(int type);
	static int  mode();

private:
	// What a click landed on. A static actor or a brush counts as the world.
	struct Hit
	{
		entityid              id    = _entity_null_value; // null = world
		physx::PxRigidActor*  actor = nullptr;
		irr::core::vector3df  point;
		irr::core::vector3df  normal = irr::core::vector3df(0.0f, 1.0f, 0.0f);
	};

	bool trace(const irr::core::vector3df& eye, const irr::core::vector3df& forward,
	           Hit& out, std::string& why) const;

	// The first click is kept in the prop's own space, so a prop that moves
	// between the two clicks takes the first point with it.
	bool firstClickWorld(Hit& out) const;

	void click(const Hit& hit, const irr::core::vector3df& eye);
	void cancel();
	void undo();
	void removeOnAimed(const irr::core::vector3df& eye, const irr::core::vector3df& forward, bool allTypes);

	void notify(const std::string& message, bool error);
	void playSound(const char* basePath, float volume);

	void drawHud(float dt);
	void drawPreview(const irr::core::vector3df& eye, const irr::core::vector3df& forward);
	void drawTracer(float dt);
	irr::core::vector3df muzzleWorld();

	enum CrosshairTarget
	{
		CROSSHAIR_NONE,    // nothing in range
		CROSSHAIR_WORLD,   // a brush or static: the constraint anchors to the world
		CROSSHAIR_PROP,    // a physics prop
		CROSSHAIR_INVALID  // something that cannot take a constraint
	};
	void drawCrosshair(CrosshairTarget target);

	bool                 m_hasFirst = false;
	Hit                  m_first;
	physx::PxVec3        m_firstLocalPoint;
	physx::PxVec3        m_firstLocalNormal;

	std::vector<ConstraintHandle> m_undo;

	bool m_menuOpen   = false;
	bool m_attackWas  = false;
	bool m_altWas     = false;
	bool m_reloadWas  = false;
	bool m_undoWas    = false;

	std::string m_message;
	float       m_messageAge   = 99.0f;
	bool        m_messageError = false;

	irr::core::vector3df m_tracerFrom, m_tracerTo;
	float                m_tracerAge = 99.0f;
};
