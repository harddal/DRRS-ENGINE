#pragma once

#include "irrlicht.h"

#include <vector>

// ---------------------------------------------------------------------------
// WeaponEffects — shared muzzle flash / tracer / shell / impact VFX.
//
// Each weapon composes one instance and configures it with a WeaponEffectsDesc
// (its "character sheet") in init(). Call muzzleFlash()/spawnTracer()/
// ejectShell()/impact() from fire paths and update(dt) from persist() so
// in-flight effects keep simulating while the weapon is holstered.
// ---------------------------------------------------------------------------

struct WeaponEffectsDesc
{
	// --- Muzzle flash (muzzleJointName = nullptr disables) ------------------
	// muzzleJointName does NOT have to be a dedicated marker. A model with no
	// FIRESPOT empty can name any joint that moves with the barrel — "base" on
	// the revolver — and put the barrel tip in muzzleJointOffset. That keeps the
	// flash riding the animation (recoil, reload, holster) instead of being
	// pinned to the viewmodel root, which is the gun's pivot, i.e. the grip.
	//
	// "" (empty, not nullptr) means "the weapon node itself" with no warning —
	// for a static model that has no joints at all, such as an NPC's rifle.
	const char* muzzleJointName = "FIRESPOT";        // "MUZZLE" on minigun, "base" on revolver

	// Exactly one of these applies, depending on whether muzzleJointName
	// resolved. Both are local to the node the flash ends up parented to.
	irr::core::vector3df muzzleJointOffset;          // joint found: offset within the joint, in MODEL units
	irr::core::vector3df muzzleFallbackOffset;       // joint missing: offset from the weapon node
	irr::video::SColor flashColor = irr::video::SColor(255, 255, 204, 76);
	float flashSize         = 0.8f;
	float flashSizeVariance = 0.3f;                  // ± fraction per shot
	float flashDuration     = 50.0f;                 // ms
	const char* flashTexture = "content/texture/particle/star_05.png";
	irr::video::E_MATERIAL_TYPE flashMaterial = irr::video::EMT_TRANSPARENT_ADD_COLOR;
	bool  flashLight = true;
	irr::video::SColorf lightColor = irr::video::SColorf(1.0f, 0.8f, 0.3f);
	float lightRadius = 3.0f;

	// --- Mesh muzzle flash (flashMeshCount = 0 disables) ---------------------
	// A 3D flash (a cone/fan opening forward from the muzzle) drawn ON TOP of
	// the billboard on some shots, so a sustained burst does not repeat one
	// sprite. Each shot that gets one picks a mesh at random and rolls it to a
	// random angle about the bore. The gap between mesh flashes is a random
	// number of shots in [flashMeshGapMin, flashMeshGapMax].
	//
	// The mesh is drawn additively (black = invisible), so the TEXTURE named
	// here is the one used, NOT the .glb's own material: give it the black-
	// background emissive map, never an alpha-cutout basecolor. Geometry may
	// open along any axis from its origin; createFlashMeshNodes() re-orients it
	// to open along muzzle-local -Z, which is forward for every joint offset in
	// this codebase (GltfImport mirrors Z). flashMeshRotation re-aims it if a
	// weapon's muzzle joint faces elsewhere.
	static constexpr int kMaxFlashMeshes = 4;
	const char* flashMeshes[kMaxFlashMeshes]        = {};
	const char* flashMeshTextures[kMaxFlashMeshes]  = {};
	int   flashMeshCount         = 0;
	float flashMeshSize          = 0.5f;   // WORLD units across the mouth
	float flashMeshStretch       = 1.0f;   // x the mesh's own length along the bore
	float flashMeshSizeVariance  = 0.25f;  // ± fraction per shot
	float flashMeshDuration      = 35.0f;  // ms
	int   flashMeshGapMin        = 1;      // shots between mesh flashes (1 = can be consecutive)
	int   flashMeshGapMax        = 3;
	irr::video::SColor flashMeshColor = irr::video::SColor(255, 255, 255, 255); // vertex tint (ADD_COLOR ignores alpha)
	irr::core::vector3df flashMeshRotation;  // degrees, muzzle-local, applied after the roll

	// --- Tracers (tracerPoolSize = 0 disables) ------------------------------
	int   tracerFrequency     = 3;                   // every Nth shot
	float tracerSpeed         = 400.0f;              // units/sec along the flight path
	float tracerSegmentLength = 4.0f;                // visible bright segment length
	float tracerWidth         = 0.1f;
	irr::video::SColor tracerColor = irr::video::SColor(255, 255, 200, 100);
	const char* tracerTexture = "content/texture/particle/trace_07.png";
	int   tracerPoolSize      = 16;

	// --- Shell casings (shellPoolSize = 0 or shellMesh = nullptr disables) --
	const char* shellMesh    = nullptr;              // e.g. "content/mesh/prop/shells/shellsmall.obj"
	const char* shellTexture = "content/mesh/prop/shells/shellsColor.png";
	const char* shellEjectJoint = "BRASS";           // "EJECT" on minigun; nullptr = offset mode
	irr::core::vector3df shellEjectOffset;           // offset mode: (right, up, forward) from weapon node
	float shellScale    = 1.0f;
	float shellSpeed    = 8.0f;                      // ejection speed, units/sec
	int   shellPoolSize = 64;
	const char* shellBounceSoundBase = "content/sound/prop/shell"; // playRandomized3D base path

	// --- Impacts (impactParticle = nullptr disables) -------------------------
	const char* impactParticle = "spark";            // ParticleManager effect name
	const char* impactDecal    = "content/texture/fx/bullet_hole.png"; // nullptr = no decal
	float impactDecalSize      = 0.2f;
};

class WeaponEffects
{
public:
	void init(irr::scene::IAnimatedMeshSceneNode* weaponNode, const WeaponEffectsDesc& desc);
	void destroy();          // idempotent — WeaponController re-inits on editor↔game switches
	void update(float dt);   // flash fade, tracer motion, shell physics (call from persist())

	// Show the flash with per-shot randomized size + texture roll.
	void muzzleFlash();

	// World position of the muzzle attachment — the exact point the flash is
	// drawn at. Weapons should use this as the ray/tracer origin so the shot and
	// the flash agree by construction rather than by two hand-tuned guesses.
	// Forces the joint transform up to date, so call it after animateJoints().
	irr::core::vector3df muzzleWorldPosition();

	// Live tuning hooks for the viewmodel debug window (F2). Mutate the offset
	// through the reference, then call applyMuzzleOffset() to push it to the
	// flash billboard and light. Resolves to whichever of the two desc offsets
	// is actually in play, so the slider always edits the live one.
	irr::core::vector3df& debugMuzzleOffset() { return activeMuzzleOffset(); }
	void applyMuzzleOffset();

	// Register a shot for tracer emission; only every desc.tracerFrequency-th
	// call actually launches a segment (counter lives here).
	void spawnTracer(const irr::core::vector3df& start, const irr::core::vector3df& end);

	// Pooled fake-physics shell casing from the eject joint (or offset port).
	void ejectShell();

	// Pooled casing placed at an explicit world transform with an explicit
	// velocity, instead of at a port derived from the weapon node and camera
	// basis. This is what makes a casing hand-off seamless: a weapon that hides
	// an animated round mid-flight can spawn a real one on the same frame, at the
	// same place, carrying the same velocity, so the swap is invisible.
	// Returns false when the pool is exhausted.
	bool spawnShellAt(const irr::core::vector3df& position,
	                  const irr::core::vector3df& rotation,
	                  const irr::core::vector3df& velocity,
	                  const irr::core::vector3df& scale);

	// Unscaled per-axis size of the pooled casing mesh, so a caller can scale it
	// to match geometry it is standing in for. Per-axis rather than a single
	// figure because the casing and whatever it replaces rarely share an aspect
	// ratio. Zero vector if there is no pool.
	const irr::core::vector3df& shellMeshExtent() const;

	// --- Underwater casing tunables (global, console-backed) -----------------
	// Shared by every weapon's casings; the shell_water_* console commands edit
	// them live. They only apply while a casing is inside a water volume, so the
	// dry path is untouched.
	//
	// Drag is what sells water, not the reduced gravity: casings leave the port
	// at ~8 u/s, and with less gravity alone they glide sideways for metres.
	// Terminal sink speed is g * gravityScale / drag. Keep it times the lifetime
	// above the deepest pool, or casings vanish partway down.
	static float shellWaterGravityScale();           // x the dry gravity while submerged
	static void  setShellWaterGravityScale(float scale);
	static float shellWaterDrag();                   // 1/s, linear velocity drag
	static void  setShellWaterDrag(float perSecond);
	static float shellWaterAngularDrag();            // 1/s, tumble drag
	static void  setShellWaterAngularDrag(float perSecond);
	static float shellWaterRestitution();            // bounce energy kept, 0..1
	static void  setShellWaterRestitution(float restitution);
	static float shellWaterLifetime();               // ms, once a casing has entered water
	static void  setShellWaterLifetime(float ms);
	static float shellWaterEntryDamp();              // speed KEPT on dropping in from outside, 0..1
	static void  setShellWaterEntryDamp(float keep);

	// Impact particles fanned along the surface normal + optional decal.
	void impact(const irr::core::vector3df& point, const irr::core::vector3df& normal);

	// Explosion theater at 'pos': brief point-light flash, scorch decal,
	// lingering smoke psys if the "explosion_smoke" asset exists, and
	// proximity-scaled camera feedback (shake + directional shove away from
	// the blast + FOV crunch). Call from detonation sites.
	//
	// surfaceNormal: the impact surface normal when the detonation was a
	// contact hit — the scorch is projected onto that surface (walls and
	// ceilings included). Pass a zero vector for timer/airburst detonations;
	// a short downward raycast then finds the floor, or skips the decal.
	void explosionAt(const irr::core::vector3df& pos,
		irr::video::SColorf lightColor = irr::video::SColorf(1.0f, 0.75f, 0.35f),
		float lightRadius  = 9.0f,
		float shakePeak    = 3.5f,
		float shakeMaxDist = 5.0f,
		float shakeDurMs   = 300.0f,
		const irr::core::vector3df& surfaceNormal = irr::core::vector3df(0.0f, 0.0f, 0.0f));

private:
	void createFlashNodes();
	void createFlashMeshNodes();
	void updateFlash(float dt);
	void updateFlashMesh(float dt);
	void setFlashMeshBrightness(irr::scene::IMeshSceneNode* node, float brightness);
	void updateTracers(float dt);
	void updateShells(float dt);

	WeaponEffectsDesc m_desc;

	irr::scene::IAnimatedMeshSceneNode* m_weaponNode = nullptr;
	irr::scene::ISceneNode*             m_muzzleNode = nullptr; // joint, or weapon node fallback

	// Muzzle flash
	irr::scene::IBillboardSceneNode* m_flashNode  = nullptr;
	irr::scene::ILightSceneNode*     m_flashLight = nullptr;
	float m_flashTime = 1.0e9f; // elapsed ms; >= duration means hidden

	// Mesh muzzle flash — one node per desc.flashMeshes entry, at most one lit
	// at a time. Each node owns its own normalised mesh copy (apex at the
	// origin, opening along -Z, 1 unit across the mouth) because the fade is
	// written into its vertex colours.
	std::vector<irr::scene::IMeshSceneNode*> m_flashMeshNodes;
	int   m_flashMeshLit       = -1;      // index into m_flashMeshNodes, -1 = none
	float m_flashMeshTime      = 1.0e9f;  // elapsed ms
	int   m_flashMeshCountdown = 1;       // shots until the next mesh flash; 1 = the first shot gets one

	// Tracers — pooled moving segments
	struct Tracer
	{
		irr::scene::IMeshSceneNode* node = nullptr;
		irr::core::vector3df start, dir;
		float distance = 0.0f;   // total flight length
		float traveled = 0.0f;
		bool  active   = false;
	};
	std::vector<Tracer> m_tracers;
	int m_shotCounter = 0;

	// Explosion light flashes — small pool, faded out in update()
	struct ExplosionLight
	{
		irr::scene::ILightSceneNode* node = nullptr;
		irr::video::SColorf color;
		float time     = 1.0e9f;   // elapsed ms
		float duration = 150.0f;
		bool  active   = false;
	};
	std::vector<ExplosionLight> m_explosionLights;
	void updateExplosionLights(float dt);

	// Shell casings — pooled fake physics (no ECS/PhysX)
	struct Shell
	{
		irr::scene::IMeshSceneNode* node = nullptr;
		irr::core::vector3df velocity;        // units/second
		irr::core::vector3df angularVelocity; // degrees/second
		irr::core::vector3df rotation;
		float spawnTime     = 0.0f;
		bool  active        = false;
		bool  physicsActive = false;
		bool  enteredWater  = false; // switches the shell onto the underwater lifetime
		bool  inWater       = false; // submerged as of the last step; its rising edge is a surface entry
		int   bounceCount   = 0;
	};
	std::vector<Shell> m_shells;
	float m_lastShellBounceSound = 0.0f;
	irr::core::vector3df m_shellMeshExtent; // unscaled per-axis size of the casing mesh

	Shell* acquireShell(); // free pool slot, or nullptr when exhausted

	// Whichever muzzle offset is live: the fallback one when muzzleJointName did
	// not resolve and the flash hangs off the weapon node, the joint one
	// otherwise. Single source of truth for the flash, the light, the debug
	// slider and muzzleWorldPosition().
	irr::core::vector3df& activeMuzzleOffset();
};
