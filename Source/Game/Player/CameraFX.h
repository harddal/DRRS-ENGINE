#pragma once

#include <cstdlib>
#include <algorithm>
#include <cmath>

// ---------------------------------------------------------------------------
// CameraFX  —  lightweight "mailbox" for procedural camera effects.
//
// Weapons / systems write impulses (addRecoil / addShake).
// PlayerController reads and decays them each frame in update().
// ---------------------------------------------------------------------------

struct CameraFX
{
	// ---- Recoil -----------------------------------------------------------
	float recoilPitch      = 0.0f;   // Current accumulated pitch offset (degrees)
	float recoilYaw        = 0.0f;   // Current accumulated yaw offset (degrees)
	float recoilDecaySpeed = 8.0f;   // Exponential decay rate (multiplier per second)

	// ---- Screen shake -----------------------------------------------------
	float shakeAmount   = 0.0f;   // Peak magnitude of current shake (degrees)
	float shakeDuration = 0.0f;   // Total duration of current shake event (ms)
	float shakeTimer    = 0.0f;   // Elapsed time since shake started (ms)

	// ---- FOV kick ---------------------------------------------------------
	float fovKick       = 0.0f;   // Current FOV offset (degrees; + = wider punch, - = crunch-in)
	float fovDecaySpeed = 9.0f;   // Exponential decay rate (multiplier per second)

	// ---- FOV zoom (sustained) ---------------------------------------------
	// A HELD offset, for aiming down sights. Separate from fovKick because that
	// one is a transient that decays back to nothing every time — which is
	// exactly wrong for a scope, where the narrowed view has to stay narrowed
	// for as long as the player holds the sight up. The two are summed, so a
	// shot fired while scoped still punches out from the zoomed FOV.
	//
	// Held as a target the weapon sets and a current value that chases it, so
	// the transition is owned here in one place rather than reimplemented by
	// every weapon that wants a sight.
	float fovZoom       = 0.0f;   // Current sustained offset (degrees; negative = zoomed in)
	float fovZoomTarget = 0.0f;   // Where it is heading
	float fovZoomSpeed  = 12.0f;  // Approach rate (multiplier per second)

	// ---- Landing bob (damped spring) -------------------------------------
	// Pitch: positive = pitched down. k=200/c=16 → ζ≈0.57, returns in ~270ms
	// with a small upward overshoot — reads as a soft spring, not a hard jolt.
	float landingBobPos = 0.0f;   // Current pitch displacement (degrees)
	float landingBobVel = 0.0f;   // Rate of change (degrees/sec)

	// Y dip: camera drops in world-Y then returns. k=200/c=20 → ζ≈0.71,
	// critically damped — smooth return with no vertical bounce.
	float landingDipPos = 0.0f;   // Current Y offset (units, negative = down)
	float landingDipVel = 0.0f;   // Rate of change (units/sec)

	// ------------------------------------------------------------------
	// Call from a weapon on fire to kick the camera.
	// pitch : upward kick in degrees (negative = up in Irrlicht)
	// yaw   : sideways kick in degrees (positive = right)
	// ------------------------------------------------------------------
	void addRecoil(float pitch, float yaw = 0.0f)
	{
		recoilPitch += pitch;
		recoilYaw   += yaw;
	}

	// ------------------------------------------------------------------
	// Landing impact: displaces pitch downward by magnitude degrees and
	// lets the spring pull it back. Only triggers if the new impact would
	// produce more motion than the current spring state.
	// magnitude : peak downward pitch in degrees
	// ------------------------------------------------------------------
	void addLandingBob(float magnitude)
	{
		// The ordinary landing: the vertical drop is a fixed fraction of the
		// pitch dip, which keeps a jump-height landing subtle.
		addLandingImpact(magnitude, magnitude * 0.012f);
	}

	// ------------------------------------------------------------------
	// Hard landing (Unreal 1997 style). Same two springs, but the vertical
	// drop is given OUTRIGHT rather than derived from the pitch, because the
	// two stop being proportional once the fall is long enough to hurt: a big
	// drop is mostly the knees buckling (a real dip of the eye) and only
	// secondarily the head pitching forward. Deriving it the way
	// addLandingBob() does caps the dip at a few centimetres however far you
	// fall, which is why a long fall used to read as a small one.
	// pitchDeg : peak downward pitch in degrees
	// dipUnits : peak downward eye displacement in world units (positive)
	// ------------------------------------------------------------------
	void addLandingImpact(float pitchDeg, float dipUnits)
	{
		float currentEnergy = fabsf(landingBobPos) + fabsf(landingBobVel) * 0.05f;
		if (pitchDeg > currentEnergy)
		{
			landingBobPos = pitchDeg;      // pitch dips down
			landingBobVel = 0.0f;
			landingDipPos = -dipUnits;     // camera drops in Y
			landingDipVel = 0.0f;
		}
	}

	// ------------------------------------------------------------------
	// FOV punch: positive widens the view (fire recoil), negative crunches
	// in (nearby explosion). Recovers exponentially like recoil.
	// ------------------------------------------------------------------
	void addFovKick(float degrees)
	{
		fovKick += degrees;
	}

	// ------------------------------------------------------------------
	// Sustained FOV offset for aiming down sights. Negative zooms in.
	// Call with the desired offset while the sight is up and with 0.0f when
	// it comes down; the transition is eased in tick(). Setting it every
	// frame is fine and is the expected usage — it is a target, not an event.
	// ------------------------------------------------------------------
	void setFovZoom(float degrees)
	{
		fovZoomTarget = degrees;
	}

	// Snap the zoom to its target with no transition. For teardown paths that
	// must not leave the camera easing back over the next quarter second —
	// a weapon switch, a death, a level change.
	void clearFovZoom()
	{
		fovZoomTarget = 0.0f;
		fovZoom       = 0.0f;
	}

	// ------------------------------------------------------------------
	// Call from a weapon on impact to trigger screen shake.
	// Only upgrades an existing shake if the new one is stronger.
	// amount   : peak shake magnitude in degrees
	// duration : how long the shake lasts in milliseconds
	// ------------------------------------------------------------------
	void addShake(float amount, float duration)
	{
		if (amount > shakeAmount)
		{
			shakeAmount   = amount;
			shakeDuration = duration;
			shakeTimer    = 0.0f;
		}
	}

	// ------------------------------------------------------------------
	// Called by PlayerController::update() every frame.
	// Outputs X (pitch), Y (yaw), Z (roll) offsets in degrees, camera Y
	// displacement in units, and a FOV offset in degrees.
	// dt : delta time in milliseconds
	// ------------------------------------------------------------------
	void tick(float dt, float& outPitchOffset, float& outYawOffset, float& outRollOffset, float& outYOffset, float& outFovOffsetDeg)
	{
		float dtSec = dt / 1000.0f;

		// --- Decay recoil (exponential) ------------------------------------
		recoilPitch -= recoilPitch * recoilDecaySpeed * dtSec;
		recoilYaw   -= recoilYaw   * recoilDecaySpeed * dtSec;

		if (fabsf(recoilPitch) < 0.01f) recoilPitch = 0.0f;
		if (fabsf(recoilYaw)   < 0.01f) recoilYaw   = 0.0f;

		// --- Decay FOV kick (exponential) -----------------------------------
		fovKick -= fovKick * fovDecaySpeed * dtSec;
		if (fabsf(fovKick) < 0.01f) fovKick = 0.0f;

		// --- Ease the sustained zoom toward its target ----------------------
		// Chases rather than decays: the target is whatever the weapon last
		// asked for, and it holds there until the weapon asks for something else.
		{
			float t = fovZoomSpeed * dtSec;
			if (t > 1.0f) t = 1.0f;
			fovZoom += (fovZoomTarget - fovZoom) * t;
			if (fabsf(fovZoom - fovZoomTarget) < 0.01f) fovZoom = fovZoomTarget;
		}

		// --- Compute shake offset ------------------------------------------
		float shakeX = 0.0f;
		float shakeZ = 0.0f;

		if (shakeTimer < shakeDuration)
		{
			shakeTimer += dt;
			float progress     = shakeTimer / shakeDuration;
			float currentMag   = shakeAmount * (1.0f - progress); // linear decay

			// Random unit in [-1, 1]
			auto randUnit = []() -> float {
				return (static_cast<float>(rand() % 2001) - 1000.0f) / 1000.0f;
			};

			shakeX = randUnit() * currentMag;
			shakeZ = randUnit() * currentMag * 0.35f; // subtle roll component
		}
		else
		{
			shakeAmount = 0.0f; // reset when done
		}

		// --- Integrate landing bob springs -----------------------------------
		auto integrateSpring = [&](float& pos, float& vel, float k, float c, float deadPos, float deadVel)
		{
			if (fabsf(pos) > deadPos || fabsf(vel) > deadVel)
			{
				float force = -k * pos - c * vel;
				vel += force * dtSec;
				pos += vel * dtSec;
				if (fabsf(pos) < deadPos && fabsf(vel) < deadVel)
				{
					pos = 0.0f;
					vel = 0.0f;
				}
			}
		};

		// Pitch bob: k=200, c=16 — slightly underdamped, subtle overshoot
		integrateSpring(landingBobPos, landingBobVel, 200.0f, 16.0f, 0.001f, 0.01f);
		// Y dip: k=200, c=20 — near-critically damped, no vertical bounce
		integrateSpring(landingDipPos, landingDipVel, 200.0f, 20.0f, 0.0001f, 0.001f);

		outPitchOffset  = recoilPitch + shakeX + landingBobPos;
		outYawOffset    = recoilYaw;
		outRollOffset   = shakeZ;
		outYOffset      = landingDipPos;
		outFovOffsetDeg = fovKick + fovZoom;
	}
};

extern CameraFX g_CameraFX;
