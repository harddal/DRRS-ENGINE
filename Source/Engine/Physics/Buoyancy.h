#pragma once

#include <utility>
#include <vector>

#include <irrlicht.h>
#include <PxPhysicsAPI.h>

// Archimedes buoyancy for PhysX dynamic actors, applied at sample points.
//
// Every actor gets a cloud of probes spread through its collision shapes, each
// standing for an equal share of that shape's volume. Per step, each probe that
// is under a water surface pushes up with waterDensity * |g| * (wet volume) AT
// ITS OWN POSITION, and drags against the water at its own point velocity.
// Applying at the probes rather than the centre of mass is what gives the
// righting torque: tip a floating crate and the deeper side pushes harder.
//
// Mass is density * volume (PxCreateDynamic), and waterDensity is in the same
// units as PhysicsComponent::density, so a body floats exactly when its density
// is below waterDensity and rides with density / waterDensity of itself under.
// There is no per-object force to tune: density is the knob.
//
// The water MOVES. The surface is each zone's MaxEdge.Y plus a swell of three
// summed sine waves, and the water carries the waves' orbital velocity (fading
// with depth) plus a slow drift whose direction wanders over space and time.
// Drag works on velocity RELATIVE to that water, so the waves and drift carry
// floating bodies instead of being fought by the drag. Probes at different
// points see different heights, so size filters the swell for free: a bottle
// rides every wave, a big crate barely stirs.
//
// The swell is physics-only. The water mesh is flat (its waves are normal-map
// detail), so keep the height to a few centimetres or bodies visibly rise and
// sink through a surface that is not moving.
//
// Probes are cached per actor on first use -- call forget() when an actor is
// released, or a new actor reusing the address would inherit the old one's.
namespace Buoyancy
{
	using WaterZone = std::pair<irr::core::vector3df, irr::core::vector3df>;

	struct Result
	{
		bool wet = false;

		// The body broke the surface this step coming down at splashSpeed() or
		// faster. Buoyancy does no I/O; the caller spawns the splash.
		bool                 entered = false;
		irr::core::vector3df splashPoint;       // on the surface, under the centre of mass
		float                impactSpeed = 0.0f; // downward, units/sec
		float                volume      = 0.0f; // collider volume, for sizing the splash
	};

	// Once per physics step, before apply(): advances the wave clock. Seconds.
	void advance(float dtSeconds);

	// Applies buoyancy, water drag and the water's motion for one physics step.
	// Skip kinematic actors; call it for sleeping ones too -- it leaves them
	// alone unless moving water should wake a body floating at the surface.
	Result apply(physx::PxRigidDynamic& actor, const std::vector<WaterZone>& zones);

	// The same for any rigid body, with the sleep state supplied - an
	// articulation link has none of its own (its ARTICULATION sleeps).
	// 'densityOverride' > 0 replaces waterDensity() for this body: the ragdoll
	// links' masses are not in PhysicsComponent::density units, so their
	// buoyancy is scaled from the body's own density instead (RagdollInstance).
	Result applyBody(physx::PxRigidBody& actor, bool sleeping, const std::vector<WaterZone>& zones,
	                 float densityOverride = -1.0f);

	// Water surface height at (x, z) for a zone whose still surface is baseY.
	float surfaceHeight(float x, float z, float baseY);

	void forget(const physx::PxRigidActor* actor);
	void forgetAll();

	// Volume of the actor's collision shapes (PhysX's mass at density 1), so
	// mass = density * colliderVolume(). 0 for shapes PhysX can't measure.
	float colliderVolume(const physx::PxRigidActor& actor);

	// --- Tuning (console: phys_water_*) --------------------------------------
	// Same units as PhysicsComponent::density. Default 2: the stock density-1
	// props float half under, the density-5 shells and missile sink.
	float waterDensity();
	void  setWaterDensity(float density);

	// Per-second drag on the wet part of the body's velocity, all axes.
	float linearDrag();
	void  setLinearDrag(float perSecond);

	// Extra VERTICAL drag. The waterline is a stiff spring (a unit-tall crate
	// bobs at ~1.4 Hz under this project's 4x gravity), and real water bleeds
	// that energy off in waves -- without this a floating body bobs for ages.
	// Vertical only, so pushing a floating crate along still glides.
	float heaveDrag();
	void  setHeaveDrag(float perSecond);

	// Per-second drag on spin, scaled by the wet fraction of the body.
	float angularDrag();
	void  setAngularDrag(float perSecond);

	// Swell: height of the main wave (the two smaller ones scale from it, so the
	// peak is ~1.8x this), its length, and the speed it travels. Height 0 turns
	// the waves off.
	float waveHeight();
	void  setWaveHeight(float units);
	float waveLength();
	void  setWaveLength(float units);
	float waveSpeed();
	void  setWaveSpeed(float unitsPerSecond);

	// Speed of the wandering surface drift. 0 turns it off.
	float driftSpeed();
	void  setDriftSpeed(float unitsPerSecond);

	// Slowest downward entry that still reports a splash.
	float splashSpeed();
	void  setSplashSpeed(float unitsPerSecond);
}
