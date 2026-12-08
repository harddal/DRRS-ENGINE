#pragma once

// ---------------------------------------------------------------------------
// Impact sounds: the first ImpactEvents listener (physics_contact_events_plan
// phase 2). Tuning and the sound sets come from PhysicsSurfaces.
//
// Per event, each side plays ITS surface's light or heavy set (heavy at or
// above the surface's hardSpeed), so crate-on-concrete is wood + stone. Two
// sides that resolve to the same file set (both using the default set, say)
// play it once. Character capsules never play their own side, and a pair with
// a character is judged by the OTHER body's own speed along the normal: a
// crate falling on the player is heard, the player walking into a crate is not.
//
// Gating (onImpact only, not choose): warm-up after play starts, a cooldown
// per moving entity, distance from the camera, and a shared voice cap.
//
// Phase 3: the same listener spawns each side's SurfaceDef::fx particle on a
// hard impact (at or above that surface's hardSpeed, with at least fxMinMass
// behind it), emitted out of that surface. Same gates as the sound.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <vector>

#include <irrlicht.h>

struct ImpactEvent;

struct ImpactSoundPlay
{
	std::string          file;
	irr::core::vector3df position;
	float                volume  = 1.0f;
	float                pitch   = 1.0f;
	uint16_t             surface = 0;
	bool                 heavy   = false;
};

struct ImpactFxPlay
{
	std::string          effect;    // content/particle/<effect>.psys
	irr::core::vector3df position;
	irr::core::vector3df direction; // out of the surface it came from
	float                scale   = 1.0f;
	uint16_t             surface = 0;
};

namespace ImpactSounds
{
	// Subscribes to ImpactEvents once (later calls do nothing).
	void init();

	bool enabled();
	void setEnabled(bool on);

	// What one event would play. 'randomise' false picks the first file and no
	// pitch jitter (self-tests).
	void choose(const ImpactEvent& e, std::vector<ImpactSoundPlay>& out, bool randomise = true);

	// What one event would spawn (pure; self-tests).
	void chooseFx(const ImpactEvent& e, std::vector<ImpactFxPlay>& out);

	// The listener: gates, then plays choose()'s and chooseFx()'s results.
	void onImpact(const ImpactEvent& e);

	std::string describeStats();
	void resetStats();

	// Warm-up length, dispatch ticks (30 = 0.5 s at 60 Hz).
	const uint64_t kWarmupTicks = 30;
}
