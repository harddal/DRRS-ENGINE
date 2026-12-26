#pragma once

#include <irrlicht.h>

// Ropes hanging in the level, in the manner of Thief's rope arrows.
//
// The crossbow's rope bolt puts one up where it sticks in a wooden brush. The
// rope belongs to the WORLD: it stays until the player takes the bolt back, any
// number can hang at once, and shooting one does not tie the player to it. They
// have to reach it and climb.
//
// There is no PhysX joint. A joint moves rigid bodies, and the player is a
// character controller, which ignores joint forces; RopeClimber below holds them
// to the rope by adjusting their own step. The anchor is a fixed world point:
// only world brushes take a rope, and those neither move nor go away.
//
// Not saved: a rope is gone after a load.
namespace HangingRopes
{
	// Returns the rope's id, or 0 when there is no room below for one. ammoType is
	// the AMMO_TYPE the player gets back for taking it down; 0 means a bolt.
	unsigned hang(const irr::core::vector3df& anchor, int ammoType = 0);
	int      ammoTypeOf(unsigned id);
	void     takeDown(unsigned id);
	bool     exists(unsigned id);
	int      count();

	irr::core::vector3df anchorOf(unsigned id);
	float                lengthOf(unsigned id);   // what has unrolled so far

	// The rope the hands at 'grip' are touching, 0 for none.
	unsigned touching(const irr::core::vector3df& grip);

	// The rope being looked at within 'reach' of the eye, 0 for none. 'atBolt'
	// is set when it is the bolt holding it rather than the rope itself.
	unsigned aimedAt(const irr::core::vector3df& eye, const irr::core::vector3df& dir,
	                 float reach, bool& atBolt);

	// Draw the rope running to this point. Lasts until the next update().
	void setHeld(unsigned id, const irr::core::vector3df& point);

	// What the HUD should offer under the crosshair; null for nothing.
	void        setPrompt(const char* text);
	const char* prompt();

	void update(float dt);   // seconds

	// Ropes are raw scene nodes, so this must run before a level's nodes go.
	void clearAll();

	// Tuned live by the 'rope' console command. Plain globals, not cvars: cvars
	// are cleared on scene load.
	extern float g_length;
	extern float g_width;
}

// The player's hold on one rope. All vectors are WORLD space; PlayerController
// keeps its velocity relative to the camera's yaw and converts.
//
// While held, the stretch above the hands is a rigid rod: the player is always
// exactly 'along' from the anchor, and only climbing changes that. What is left
// of their velocity runs round the arc, which is the sway.
class RopeClimber
{
public:
	bool     holding() const { return m_rope != 0; }
	unsigned rope() const    { return m_rope; }
	float    along() const   { return m_along; }

	void grab(unsigned rope, const irr::core::vector3df& grip);
	void letGo() { m_rope = 0; }

	// 'push' is the sideways direction the player is leaning, unit length or zero.
	static void sway(irr::core::vector3df& velocity, const irr::core::vector3df& push, float dt);

	// Turns the frame's free movement into movement on the rope. climb: +1 up,
	// -1 down.
	void move(const irr::core::vector3df& grip, irr::core::vector3df& step,
	          irr::core::vector3df& velocity, float climb, float dt);

	// Where the hands ended up. A climb that geometry stopped does not count.
	void settle(const irr::core::vector3df& grip);

	static float g_climbSpeed;  // units/sec, up
	static float g_lowerSpeed;  // units/sec, down
	static float g_swayAccel;   // units/sec^2 of leaning
	static float g_swaySpeed;   // leaning adds nothing past this speed
	static float g_swayDrag;    // 1/sec

private:
	unsigned m_rope  = 0;
	float    m_along = 0.0f;
	float    m_alongBefore = 0.0f;
};
