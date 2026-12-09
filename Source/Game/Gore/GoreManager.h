#pragma once

// ---------------------------------------------------------------------------
// GoreManager — blood, splatter and (from phase 2) gibs.
//
// Hangs off GameplaySystem::damageEntity(), which is the single chokepoint every
// weapon, script binding, console 'hurt' and fall-damage path already routes
// through. Severity comes from DamageReceiverComponent::burstRatio(): how hard
// the ONE hit that did it was (a shotgun volley counts as one hit), as a
// fraction of the entity's own health pool. Never the running total - that let
// any weapon gib anything given enough rounds into the corpse.
//
//   TIER_HIT     still alive              spray + splatter behind the wound
//   TIER_DEATH   burst < messy ratio      death anim, bigger spray, pool under the body
//   TIER_MESSY   messy .. gib ratio       death anim, heavy gush, partial gibs
//   TIER_GIB     burst >= gib threshold   body deleted, full gib burst
//
// Ratios: 0.5 / 0.8 for a normal hit, 0.3 / 0.5 when the burst included a blast,
// so explosives gib more readily. DamageReceiverComponent::minimumGibDamage
// overrides the gib threshold per entity.
//
// Lives in Game rather than Engine because the tier rules are gameplay policy,
// and ticks from GameplaySystem::update() — which is game-mode only, so nothing
// here simulates in the editor viewport.
// ---------------------------------------------------------------------------

#include <string>
#include <vector>

#include "irrlicht.h"

#include "anax/anax.hpp"

#include "Engine/Types.h"   // entityid

struct DamageContext;
struct DamageReceiverComponent;

enum GORE_TIER
{
	TIER_HIT   = 0,
	TIER_DEATH = 1,
	TIER_MESSY = 2,
	TIER_GIB   = 3
};

class GoreManager
{
public:
	static GoreManager* Get() { return s_Instance; }

	static void create()
	{
		if (!s_Instance)
			s_Instance = new GoreManager();
	}

	static void destroy()
	{
		delete s_Instance;
		s_Instance = nullptr;
	}

	// Load the blood effects. Idempotent — ParticleManager::precache() is a
	// no-op on a name it already holds, so this is safe to call per scene load.
	void precache();

	// Milliseconds, matching every other update() in the game layer.
	void update(float dt);

	// --- Entry points --------------------------------------------------------

	// A hit that did not kill. 'damage' scales the spray.
	void wound(const anax::Entity& entity, const DamageContext& ctx, unsigned int damage);

	// The killing blow. 'tier' comes from tierFor() (the caller has the
	// component); 'severity' is the burst ratio and scales the theatre. Returns
	// the tier, so damageEntity() can tell the behavior layer whether to
	// suppress the death animation.
	GORE_TIER kill(const anax::Entity& entity, const DamageContext& ctx,
	               GORE_TIER tier, float severity);

	// A corpse hit hard enough, in one burst, to come apart.
	void gib(const anax::Entity& entity, const DamageContext& ctx, float severity);

	// Break a body into its OWN mesh pieces -- one flying gib per mesh buffer,
	// baked in the pose the body is in right now (standing, crawling or limp),
	// with the body's own materials. No blood: bone chips and a dry clatter.
	// For behaviours whose shattersIntoParts() is true. Removes the body like
	// a gib does. False (and nothing removed) if the entity has no usable mesh,
	// so the caller can fall back to an ordinary death.
	bool shatter(const anax::Entity& entity, const DamageContext& ctx, float severity);

	// Standalone blood burst with no entity behind it — gore props, the console
	// 'gib' command, anything that wants the effect without a damage receiver.
	void burst(const irr::core::vector3df& pos,
	           const irr::core::vector3df& dir,
	           float power);

	// Retire every gib currently in the air or on the floor, but keep the node
	// pool, meshes and texture. Called from Engine::clearScene() — gibs are raw
	// scene nodes owned by nobody, so killAllEntities() does not touch them and
	// they would otherwise hang in space across a scene load or an
	// editor/game mode switch.
	void clearScene();

	// Full teardown: removes the pooled nodes, drops the mesh copies and the
	// generated texture. Shutdown only.
	//
	// Safe because Engine declares RenderManager before WorldManager, so members
	// destruct in reverse and the scene manager outlives the WorldManager dtor
	// that reaches this.
	void clear();

	// Throw loose gibs from a point without killing anything. Used by TIER_MESSY
	// and by burst(); 'power' scales both count and launch speed.
	void throwGibs(const irr::core::vector3df& pos,
	               const irr::core::vector3df& dir,
	               int count, float power);

	// --- Tuning (console: gore_gib_ratio, gore_gib_explosive_ratio, ...) -------
	// 0 off | 1 blood only | 2 blood + gibs | 3 everything
	int   goreLevel   = 3;

	// Fractions of the target's health pool that ONE burst must reach. At 100
	// HP: 80 to gib (sniper, crossbow, shotgun at close range, launcher direct),
	// 50 from a blast (the inner part of a launcher/rocket radius). Pistol, SMG,
	// LMG, minigun, rifles and melee all sit below and never gib.
	float messyRatio          = 0.5f;
	float gibRatio            = 0.8f;
	float messyExplosiveRatio = 0.3f;
	float gibExplosiveRatio   = 0.5f;

	int   gibCount    = 20;    // base count at TIER_GIB, before the severity scale

	// gore_debug: log each flesh hit's burst, gib threshold and tier.
	bool  debugLog    = false;

	// Damage the current burst needs to gib this entity: minimumGibDamage when
	// set, otherwise threshold x the (explosive) gib ratio.
	float gibDamageFor(const DamageReceiverComponent& dcomp) const;

	// Tier for the entity's CURRENT burst, assuming it is dead (TIER_HIT is the
	// caller's call). Never returns TIER_GIB below gibDamageFor().
	GORE_TIER tierFor(const DamageReceiverComponent& dcomp) const;

private:
	GoreManager() = default;
	~GoreManager() = default;

	// One flying chunk of meat. Deliberately NOT an ECS entity and NOT a PhysX
	// actor: a raw scene node with the same fake physics WeaponEffects uses for
	// shell casings, so a burst costs no actor churn and no entity queue traffic.
	//
	// Because these are raw nodes, TransformSystem never sees them and calling
	// node->setPosition() directly is correct here — unlike anywhere that owns a
	// TransformComponent, where the system does the syncing.
	struct Gib
	{
		irr::scene::IMeshSceneNode* node = nullptr;

		irr::core::vector3df velocity;
		irr::core::vector3df angularVelocity;   // degrees/second
		irr::core::vector3df rotation;

		float spawnTime      = 0.0f;
		float lastTrailDecal = 0.0f;
		int   bounceCount    = 0;
		bool  active         = false;
		bool  physicsActive  = false;
		bool  inWater        = false;   // inside a water volume at the start of this step

		// A body part from shatter() rather than a meat chunk: no blood trail,
		// a dry clatter instead of the wet slap, and it rests on 'clearance'
		// (its own half-thickness) instead of sinking half into the floor.
		bool  part           = false;
		float clearance      = 0.0f;
	};

	// Build the node pool and the tinted meshes. Driven from update() rather
	// than precache() because it needs RenderManager, which is not guaranteed to
	// be up when GameplaySystem::init() runs — so it retries until it is, and
	// lands well before any gore. The gib paths still call it as a safety net.
	bool ensurePool();

	void updateGibs(float dt);

	// Bind the meat texture and the lit material onto a gib node.
	//
	// Must be re-applied after EVERY setMesh(): CMeshSceneNode::setMesh calls
	// copyMaterials(), which clears the node's materials and reloads them from
	// the new mesh's buffers — silently discarding whatever was set at pool
	// construction. A gib would render with the raw .obj material from its
	// second use onward.
	void applyGibMaterial(irr::scene::IMeshSceneNode* node) const;

	// A free slot, or the OLDEST ACTIVE one when the pool is dry.
	//
	// WeaponEffects::acquireShell() returns null on exhaustion and silently drops
	// the casing, which is right for brass and wrong for gore: a rocket into a
	// group is exactly when the pool runs out and exactly when the effect matters
	// most. Recycling means a burst always produces a full complement.
	Gib* acquireGib();

	// Blood spray at a wound, aimed along 'dir'. 'scale' multiplies the effect.
	void spray(const std::string& effect,
	           const irr::core::vector3df& pos,
	           const irr::core::vector3df& dir,
	           float scale);

	// Cast through the body along 'dir' and stamp a splatter decal on whatever
	// is behind it. 'count' decals in a cone; 'spread' is the cone half-angle
	// in radians. No-op when the ray finds nothing (open air behind the target).
	void splatterBehind(const irr::core::vector3df& origin,
	                    const irr::core::vector3df& dir,
	                    float size, int count, float spread);

	// Fan rays outward from 'centre' in all directions and stamp a decal wherever
	// each one lands — this is what actually coats the floor and the surrounding
	// walls, as opposed to splatterBehind() which only paints what is directly
	// downrange of the shot.
	//
	// 'upBias' is the highest Y a ray direction may take: -0.1 keeps everything
	// heading floorward, 1.0 lets a gib burst reach the ceiling.
	void splatterAround(const irr::core::vector3df& centre,
	                    int count, float size, float upBias);

	// Blood pooling down from 'pos' onto the floor, as a scattered cluster
	// rather than one disc.
	void poolUnder(const irr::core::vector3df& pos, float size);

	// A random one of blood1..blood5, which are RGBA dark-red blobs and so work
	// directly as MODULATE decals (decal.frag mixes toward white on alpha 0).
	std::string randomBloodTexture() const;

	// Pull every blood decal texture into the driver's cache up front, so the
	// first gib does not stall the frame decoding PNGs. Kept out of the
	// m_precached path and retried from update(), because like ensurePool() it
	// needs RenderManager, which is not guaranteed to be up when
	// GameplaySystem::init() runs.
	void warmBloodTextures();

	// Register blood_spray / blood_mist with ParticleManager. Kept out of the
	// m_precached path and retried from update() for the same reason as
	// warmBloodTextures(), plus one of its own: Engine::clearScene() wipes
	// ParticleManager's whole effect table on every editor<->game switch, so a
	// one-shot registration only ever survives the first game session.
	void ensureEffects();

	// Bounding-box centre of the entity in world space, or its transform
	// position when it has no mesh. The fallback wound position.
	static irr::core::vector3df bodyCentre(const anax::Entity& entity);

	// Take the body off the screen this frame and queue the entity for removal.
	// Visibility goes through RenderComponent, not the node: RenderSystem
	// re-applies node->setVisible(render.isVisible) every frame, so hiding the
	// node alone is undone before it is ever presented.
	static void removeBody(const anax::Entity& entity);

	bool m_precached   = false;

	// Set only when a blood .psys genuinely fails to load, so ensureEffects()
	// stops retrying a missing file every frame. NOT set when the effects are
	// simply absent from ParticleManager — that is the case it exists to repair.
	bool m_effectsUnavailable = false;

	bool m_bloodWarmed = false;
	bool m_poolReady   = false;

	// --- Deferred death pools ---------------------------------------------------
	// A death pool is no longer laid at the moment of death: a ragdoll falls,
	// slides and comes to rest somewhere else, and a pool left at the standing
	// position reads as blood under nothing. kill() queues it instead, and
	// updatePools() lays it
	//   - under the PELVIS once the ragdoll has frozen (settled), or
	//   - under the body after a short grace if it never went limp (death clip,
	//     ragdolls off) - the grace being what lets handleDeath, a step or two
	//     later, start the ragdoll first.
	struct PendingPool
	{
		anax::Entity entity;
		entityid     id     = 0;
		float        size   = 1.0f;
		float        ageMs  = 0.0f;
	};
	std::vector<PendingPool> m_pendingPools;

	void updatePools(float dtMs);

	std::vector<Gib> m_gibs;

	// Copies of the primitive meshes rather than the shared scene-manager
	// assets, which are handed out to every other caller of getMesh().
	std::vector<irr::scene::IMesh*> m_gibMeshes;

	// The gore material, from content/texture/gib. phong_perpixel takes albedo
	// ONLY from tDiffuse and never reads vertex colour, so tinting the mesh would
	// have been invisible — the colour has to arrive as a texture for a lit gib
	// to be red.
	//
	// Borrowed from the driver's texture cache, not owned: never drop or remove
	// them. m_gibORM is the ao/roughness pair packed into one map by
	// Tools/generate_gib_meshes.py.
	irr::video::ITexture* m_gibTexture = nullptr;
	irr::video::ITexture* m_gibNormal  = nullptr;
	irr::video::ITexture* m_gibORM     = nullptr;

	static GoreManager* s_Instance;
};
