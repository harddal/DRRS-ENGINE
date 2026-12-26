#pragma once

#include "Lockpicking.h"

// ---------------------------------------------------------------------------
// LockpickView — the lock of the lockpicking minigame, in 3D, cut open.
//
// Its own little scene, drawn into its own transparent target and laid over the
// middle of the finished frame. So it looks the same in a dark cellar as in the
// sun, the level cannot clip it, and the room stays visible all around it.
//
// Only shows what it is given. Nothing here may give away which pin binds: that
// is the puzzle, and State does not know it either.
//
// The meshes come from Tools/make_lockpick_meshes.py.
// ---------------------------------------------------------------------------
namespace LockpickView
{
	struct State
	{
		int   pins     = 0;
		int   selected = 0;
		float lean     = 0.0f;                    // -1 to 1: on the way to the next pin
		float lift[Lockpicking::MAX_PINS]   = {};
		float center[Lockpicking::MAX_PINS] = {};
		bool  set[Lockpicking::MAX_PINS]    = {};
		Lockpicking::PinKind kind[Lockpicking::MAX_PINS] = {};   // trick pins look different
		bool  open     = false;
		bool  dead     = false;                   // broken, or jammed by a security pin
		float shake    = 0.0f;                    // 1 at the slip, fading to 0
	};

	struct Layout
	{
		float alpha   = 0.0f;                     // 0: nothing was drawn
		float centreX = 0.0f;
		float bottom  = 0.0f;                     // just below the lock
	};

	// Loads everything, so the first lock does not stutter as it opens.
	void preload();

	// Once per rendered frame, whether or not a lock is being picked: with
	// 'visible' false it fades out what it last showed, then costs nothing.
	Layout draw(const State& state, bool visible);

	void destroy();

	extern float g_size;    // 1 = a six-pin lock takes about 40% of a 16:9 screen's width
}
