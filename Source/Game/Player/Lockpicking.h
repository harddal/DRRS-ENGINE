#pragma once

#include <string>

#include <irrlicht.h>

#include "Engine/Types.h"

// ---------------------------------------------------------------------------
// Lockpicking — a pin-tumbler lock, picked in REAL TIME.
//
// The world does not stop. That is the whole design: the puzzle is small and the
// pressure comes from whatever is walking up behind the player. So it can be
// abandoned at any instant (USE, any movement key, Escape, or being hurt), and
// the pins already set STAY set for the next attempt.
//
//   mouse left / right   move the pick between pins
//   mouse up             lift the pin
//
// One pin BINDS at a time. The others are loose: they lift easily and spring
// back. The binding one is stiff. Every pin makes the SAME sound going up, on
// purpose: which one binds is for the player to work out from how it moves.
// Lift it until it clicks, then stop pushing, and it sets. Push past the click
// and it slips: the last pin set drops again, and the LOCK wears. Enough slips
// and the lock breaks, and can never be picked again; the pick itself never
// does. A lock the level depends on can be made indestructible.
//
// Above TRICK_DIFFICULTY some of the pins are not what they should be, and look it:
//
//   SECURITY  already where it belongs, so it must be left ALONE. It is loose, and
//             raising it JAMS the lock: no pick opens it again, but its key still
//             does. An indestructible lock drops every set pin instead.
//   FALSE     stiff, and clicks at the line like the binding pin, but never sets:
//             it drops back. Costs time, never wear.
//
// An IMPOSSIBLE lock is one of difficulty 1, whatever it was given, whose last real
// pin clicks like any other and then lets go. Nothing on screen says so. Slips and
// security pins still do what they do to any other lock.
//
// The lock itself is described by its pin count, its difficulty and three numbers:
// a SEED, which fixes the pin heights, which pins are tricks and the order the
// others bind in, how many are SET, which is always a prefix of that order, and its
// WEAR. A script that stores those has stored the lock,
// which is how door.asc carries a half-picked lock through a save.
//
// It takes the player through IPlayerController::mount(), the seat the mounted
// guns use: hands empty, feet planted, USE left to us, and death or noclip ends
// it from their side. A controller without a seat (third person) cannot pick.
//
// Results go to the lock entity's script blackboard (vars::):
//   "lock_set"     int    pins set so far, written every time it changes
//   "lock_wear"    float  0 to 100, written along with lock_set
//   "lock_picked"  bool   true once, when the last pin sets
//   "lock_broken"  bool   true once, when the lock breaks
//   "lock_jammed"  bool   true once, when a security pin is raised
// ---------------------------------------------------------------------------
namespace Lockpicking
{
	const int MIN_PINS = 1;
	const int MAX_PINS = 10;

	// Locks harder than this have trick pins, if they have the pins to spare.
	const float TRICK_DIFFICULTY = 0.5f;

	enum PinKind { PIN_NORMAL, PIN_FALSE, PIN_SECURITY };

	// The item a pick is, by .item stem. Carrying one is enough; it is never spent.
	extern const char* const PICK_ITEM;

	// False if the player has no pick, is busy, the lock is already broken, or the
	// entity has no script to report to. difficulty is 0 (wide window) to 1
	// (narrow). An indestructible lock never wears. An impossible one never opens.
	bool begin(entityid lock, int pins, float difficulty, int seed, int setPins,
	           float wear, bool indestructible, bool impossible);

	// A new lock attached to nothing, no pick needed. It can break like any other.
	// For the 'lockpick' console command.
	bool beginPractice(int pins, float difficulty, bool impossible);

	// Backs out, keeping the pins set. Safe to call when nothing is being picked.
	void cancel(const char* why);

	bool active();

	// Mouse deltas in InputManager's convention: NEGATIVE is right / down.
	void feedMouse(const irr::core::vector2df& delta);

	void update(float dtMs);   // fixed step, no ImGui
	void updateUI();           // once per rendered frame

	// The controller is going away.
	void reset();

	// Plays the lock itself, live, instead of the mouse. For scripted tests.
	// 0 off, 1 a careful hand, 2 one that does not look and raises security pins.
	extern int g_autoPlay;

	// Thousands of simulated locks, no player needed: a careful hand must always
	// open them, a rough one must slip, an indestructible lock must never break,
	// and an impossible one must never open. Reports times and how many locks a rough hand breaks, for tuning.
	std::string selfTest();

	// ---- Tuning ---------------------------------------------------------------
	// Lift is 0 (resting) to 1 (chamber full).
	extern float g_pixelsPerPin;     // sideways mouse travel between two pins
	extern float g_looseGain;        // lift per pixel, loose pin
	extern float g_bindGain;         // lift per pixel, binding pin: lower is stiffer
	extern float g_bindMaxSpeed;     // lift per second, however hard it is pushed
	extern float g_windowEasy;       // full height of the set window at difficulty 0
	extern float g_windowHard;       // ... and at difficulty 1
	extern float g_crossEasy;        // ms a pin takes to cross that window, however hard it is
	extern float g_crossHard;        // pushed: the time there is to hear the click and stop
	extern float g_settleMs;         // how long the pin must rest in the window
	extern float g_slipWear;         // of 100, added to the lock's wear by each slip
	extern float g_tripLift;         // how far a security pin goes up before it jams the lock
}
