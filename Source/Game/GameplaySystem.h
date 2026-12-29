#pragma once

#include <unordered_map>
#include <unordered_set>

#include <SColor.h>
#include <aabbox3d.h>
#include <string>
#include <vector>

namespace irr { namespace scene { class ISceneNode; } }

#include <vector3d.h>

// F8 link-arrow colours. Red is reserved for broken links; arrowheads are white.
namespace EntityLinkColors
{
	const irr::video::SColor logic(255, 0, 200, 255);      // LogicComponent::receiver
	const irr::video::SColor triggered(255, 0, 255, 100);  // TriggerZoneComponent::triggered_entity
	const irr::video::SColor detect(255, 255, 0, 255);     // TriggerZoneComponent::entity
	const irr::video::SColor behavior(255, 170, 130, 255); // behaviour ENTITY / ENTITY_LIST props (patrol routes)
	const irr::video::SColor brush(255, 255, 150, 0);      // trigger Brush::receiver
	const irr::video::SColor broken(255, 255, 40, 40);     // unresolved target name
	const irr::video::SColor current(255, 60, 130, 255);   // WaterComponent current (not a link)
}

// One F8 arrow origin: everything one link field points at.
struct EntityLinkSource
{
	irr::core::vector3df     pos;
	std::vector<std::string> tokens;
	irr::video::SColor       color;
};

#include "anax/anax.hpp"

#include "Game/Components/DamageReceiverComponent.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Game/LogicSignal.h"
#include "Engine/Physics/WaterZone.h"

class GameplaySystem : public anax::System<anax::Requires<DescriptorComponent>>
{
public:
    void onEntityAdded(anax::Entity& entity) override;

    void onEntityRemoved(anax::Entity& entity) override;

	void init();
    void update();
	void destroy();

	// 'ctx' tells GoreManager where the hit landed and which way it was going.
	// It is optional so the ~25 existing call sites keep compiling, but any
	// caller that knows should pass it — a default context sprays from the
	// entity's bounding-box centre, which reads as a canned effect.
	HIT_RESULT damageEntity(entityid id, unsigned int damage, DAMAGE_TYPE type = DAMAGE_TYPE::DEFAULT,
	                        const DamageContext& ctx = DamageContext());

	// Volley scope: every damageEntity() call between beginVolley() and
	// endVolley() counts as ONE hit for gibbing (DamageReceiverComponent's
	// burst). Use the DamageVolley RAII helper below rather than calling these
	// directly. Nests; only the outermost scope opens a new burst.
	static void beginVolley();
	static void endVolley();
	void healEntity(entityid id, unsigned int heal);
	void setInvulnerable(entityid id, bool set = true);
	void setBuddha(entityid id, bool set = true);

	std::vector<WaterZone> getWaterZones() { return m_waterZones; }

	// Same list without the copy. WaterBallistics reads this per projectile per
	// frame, which is not a place to be allocating a vector.
	const std::vector<WaterZone>& waterZones() const { return m_waterZones; }

	// Is this scene node the renderable of a water entity? Rebuilt every game
	// tick alongside m_waterZones, so it is only populated in game mode.
	//
	// Node pointers rather than entity ids because a raycast hands back a node,
	// and node->getID() is not a reliable way back to an entity (IDs default to
	// 0, which is itself a valid entity id).
	bool isWaterNode(const irr::scene::ISceneNode* node) const;

	void interact(entityid receiver);

	// Fire a CSV entity-name list (LogicComponent::receiver convention) as if
	// 'source' had been activated: every match gets a plain logic signal, and
	// 'source' itself is never re-entered. Used for a constraint's OnBreak.
	void fireReceivers(entityid source, const std::string& csv);

	// Hand one entity a signal, now. For the console and the self-tests; scripts
	// go through LogicComponent::outbox.
	void sendSignal(anax::Entity& target, const LogicSignal& signal);

	// Deliver everything an entity has sent since the last tick. update() does
	// this for every LogicComponent; public for the self-tests.
	void flushLogicComponent(const anax::Entity& entity);

	void setShowEntityLinks(bool show) { m_showEntityLinks = show; }
	bool isShowEntityLinks() const { return m_showEntityLinks; }

	// F8 debug view: arrows for every LogicComponent/TriggerZoneComponent link,
	// and for every water current (selected water shows its current without F8).
	// Called by WorldManager every logic tick (unlike update(), which is
	// game-mode only) so the view also works in the pure editor.
	void drawEntityLinkDebug();

	// What drawEntityLinkDebug draws, without drawing it (or the F8/editor
	// gates): one source per non-empty link field, plus every entity name's
	// positions for resolving targets. Split out so the self-tests can check it.
	static void collectEntityLinkSources(std::vector<EntityLinkSource>& sources,
	                                     std::unordered_map<std::string, std::vector<irr::core::vector3df>>* nameToPositions = nullptr);
private:
	irr::f32 m_current, m_last, m_time;

	// On by default: the editor shows link arrows until F8 turns them off.
	// Outside the editor the isDebugSpriteVisible() gate still keeps them hidden.
	bool m_showEntityLinks = true;

	std::vector<WaterZone> m_waterZones;
	std::vector<const irr::scene::ISceneNode*> m_waterNodes;

	// Reverb: CONTENT_REVERB brushes, resolved at the listener each game tick.
	float m_reverbExitFade = 0.75f;    // fade of the reverb volume last stood in

	void updateReverbZones(const irr::core::vector3df& listener, bool haveListener);

	// Tells the player controller which current it is standing or swimming in.
	void updatePlayerCurrent();

	// Radiation: CONTENT_RADIATION brushes, resolved in updateBrushVolumes().
	// The Geiger voice is refcounted and shared with radiation_source.asc, so
	// this system holds exactly one reference, only while the player is
	// exposed, tagged with the Geiger session it was taken in.
	bool         m_radiationGeigerHeld    = false;
	unsigned int m_radiationGeigerSession = 0;
	float        m_radiationDamageAccum   = 0.0f;  // sub-point damage carried between frames

	// Feeds this frame's brush exposure (max over zones, 0 = none) to the
	// radiation post pass, film grain and Geiger, taking or dropping the Geiger
	// reference on the edges.
	void applyRadiationExposure(float intensity);

	// Entities a signal has already reached. Reaching one again ends that
	// branch, which is what stops a loop of receivers.
	using VisitedSet = std::unordered_set<entityid>;

	// Make one entity react to a signal, then pass it on to its receivers.
	void propagateLogicSignal(anax::Entity& entity, VisitedSet& visited, const LogicSignal& signal);

	// The scripted half of the above: run onLogicEvent, then send on whatever
	// the hooks sent, and the signal itself if they left isActivated true.
	// passWithoutHook decides that last part for a script with no onLogicEvent.
	void signalScripts(anax::Entity& entity, VisitedSet& visited, const LogicSignal& signal, bool passWithoutHook);

	// Deliver signals to their targets, or to a receiver list. Several at once
	// are what ONE entity sent, so they do not count as visits to each other: a
	// receiver hears all of them.
	void deliverSignals(const std::vector<LogicSignal>& signals, const std::string& receivers, VisitedSet& visited);


	// Register the effects this system owns with ParticleManager, re-registering
	// them whenever they have gone away. Retried from update() rather than done
	// once in init() for TWO reasons, either of which is fatal on its own:
	//
	//  1. init() runs from the WorldManager CONSTRUCTOR, and Engine declares
	//     m_worldManager BEFORE m_particleManager -- so ParticleManager::Get()
	//     is still null there and the precache is silently skipped.
	//  2. Engine::closeScene() calls ParticleManager::clear(), which erases the
	//     whole effect table, and it runs on every editor<->game transition.
	//     init() is only ever reached once.
	//
	// 'spark' survived both because every weapon precaches it again in its own
	// precache(); 'water_splash' has no second owner, so it never loaded at all
	// and every bullet into a pool logged "spawn: unknown effect 'water_splash'".
	// Same shape, and same reasoning, as GoreManager::ensureEffects().
	void ensureEffects();

	// Latched when a .psys genuinely fails to load, so a missing file is not
	// re-read (and re-logged) once per frame forever.
	bool m_effectsUnavailable = false;

	// Resolve a CSV entity-name list (LogicComponent::receiver convention) and
	// propagate a logic signal into every match.  Shared visited set across
	// tokens, mirroring the per-frame LOGIC pass.
	void fireReceiverList(const std::string& csv);

	// Per-frame player-vs-brush volume tests: CONTENT_TRIGGER brushes fire
	// their receiver list on enter (edge-triggered, re-arms on exit);
	// CONTENT_LADDER overlap feeds PlayerController::setOnLadder;
	// CONTENT_HURT overlap drains health at the brush's authored rate.
	// (CONTENT_FOG is rendered per-view-ray from a volume array gathered in
	// RenderManager::updatePerFrameUBO, not resolved here.)
	void updateBrushVolumes();

};

// Groups the hits of one trigger pull - a shotgun's pellets - into a single
// burst, so their combined damage decides whether the target gibs. Without it
// each pellet is its own small hit and a point-blank blast could never gib.
//
//   {
//       DamageVolley volley;
//       for (each pellet) damageEntity(...);
//   }
//
// Leave single-hit weapons alone: outside a volley, every call is its own hit,
// which is exactly what stops a high-rate weapon from stacking into a gib.
struct DamageVolley
{
	DamageVolley()  { GameplaySystem::beginVolley(); }
	~DamageVolley() { GameplaySystem::endVolley(); }

	DamageVolley(const DamageVolley&) = delete;
	DamageVolley& operator=(const DamageVolley&) = delete;
};
