#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include <irrlicht.h>
#include <anax/anax.hpp>

#include <cereal/cereal.hpp>
#include <cereal/archives/xml.hpp>

#include "Engine/World/Components.h"
#include "Engine/World/Systems.h"

#include "Engine/Types.h"
#include "Game/GameplaySystem.h"
#include "Game/Behavior/BehaviorSystem.h"
#include "Game/ConstraintAuthoringSystem.h"

#include "Engine/Renderer/RenderManager.h"

#include "Game/Player/PlayerSaveState.h"

struct GlobalCVar
{
    std::string name, value;

    GlobalCVar(std::string name, std::string value)
    {
        this->name = name;
        this->value = value;
    }
};

// ---------------------------------------------------------------------------
// SaveManifest — the "manifest.sav" member of a SAVE pak.
//
// A saved game is a DELTA, not a map. Measured on the levels in content/scene,
// between 99.3% and 99.85% of a .pak is data that cannot change while the game
// is running: the CSG plane set (brushes.xml — 1.6 MB packed, 42 MB raw on
// hollowmere_pinewood), the baked lightmaps, the static props and the navmesh.
// The part that actually differs from the authored level — scene.scn,
// player.sav, constraints.sav — is two to eight kilobytes.
//
// So a save pak omits every immutable member and names the map it was taken in.
// importScene() mounts the save FIRST and the base map SECOND; Irrlicht's
// CFileSystem::createAndOpenFile returns the first archive that has the file,
// so the save's scene.scn wins and everything it leaves out falls through to
// the base. A pak with no manifest is a full map and loads exactly as before,
// which is what keeps every existing level and every existing save working.
//
// Phase 2 (several scenes in one save) extends this struct with the scene list;
// that is why the base map is named here rather than squeezed into
// SceneDescriptor.
struct SaveManifest
{
	// v1: baseMap + the size/mtime pair.
	// v2: + visitedScenes, the other scenes this run has been through.
	static const int CURRENT_VERSION = 2;

	int version = CURRENT_VERSION;

	// Path as it was passed to importScene, e.g. "content/scene/vellmoor.pak".
	std::string baseMap;

	// What the base map looked like when the save was written. Checked on load
	// and WARNED about, never refused: a designer who re-saves a level does not
	// want their old saves to stop opening, they want to know the geometry has
	// moved under them. Size and mtime rather than a hash because the base pak
	// can be tens of megabytes once lightmaps are baked, and this has to be
	// free at both ends.
	long long baseSize  = 0;
	long long baseMTime = 0;

	// Base-map paths of the scenes this run has been through and left, in the
	// order their blobs were written. Entry i is stored as the pak members
	// "visited_i.scn" and (if it had any) "visited_i.con".
	//
	// The scene the player is standing in is NOT here — it is the save's own
	// scene.scn, so the whole Phase 1 load path works unchanged and a
	// single-scene save looks exactly like it did before this field existed.
	//
	// FLAT member names with an index, not "scenes/<name>.scn": importScene
	// mounts with ignorePaths = true, which flattens directories, and a map
	// name is not a safe zip member name anyway.
	std::vector<std::string> visitedScenes;

	template <class Archive>
	void serialize(Archive& archive)
	{
		archive(CEREAL_NVP(version), CEREAL_NVP(baseMap));
		try { archive(CEREAL_NVP(baseSize));  } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(baseMTime)); } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(visitedScenes)); } catch (cereal::Exception&) {}
	}
};

// ---------------------------------------------------------------------------
// VisitedScene — one scene's mutable state while it is NOT loaded.
//
// Walking out of a level has to leave it as you left it: the NPCs you killed
// stay dead, the door you opened stays open, the ammunition you did not pick up
// is still on the floor. The state is exactly what a save already stores for
// the live scene, so it is kept in exactly that form — the serialized bytes —
// rather than as a parallel structure that could drift from it.
//
// Both are kilobytes (2.5-8 KB packed for the levels in content/scene), so a
// run through five interconnected levels costs tens of kilobytes of RAM and
// the same on disk. See SaveManifest.
struct VisitedScene
{
	std::string sceneData;        // what scene.scn would hold for it
	std::string constraintData;   // what constraints.sav would hold; may be empty
};

struct EntitySpawnDescriptor
{
    entityid id;

    std::string file;
    std::string name;

    bool preserve_transform;

    irr::core::vector3df position;
    irr::core::vector3df rotation;
    irr::core::vector3df scale;

    // Handed to the entity's ScriptComponent::vars when it lands, which is before
    // its scripts' init(). This is what makes vars:: usable on an id straight out
    // of entity::spawn().
    std::unordered_map<std::string, std::string> vars;

    // Killed before it landed.
    bool cancelled = false;

    EntitySpawnDescriptor() : 
        id(_entity_null_value), preserve_transform(false), position(irr::core::vector3df(0.0f, 0.0f, 0.0f)), rotation(irr::core::vector3df(0.0f, 0.0f, 0.0f)), scale(irr::core::vector3df(1.0f, 1.0f, 1.0f)) {}
    EntitySpawnDescriptor(const std::string& file, bool preserve_transform = false, const std::string& name = "",
        const irr::core::vector3df& position = irr::core::vector3df(0.0f, 0.0f, 0.0f),
        const irr::core::vector3df& rotation = irr::core::vector3df(0.0f, 0.0f, 0.0f),
        const irr::core::vector3df& scale    = irr::core::vector3df(1.0f, 1.0f, 1.0f)) : id(_entity_null_value)
    {
        this->file = file;
        this->preserve_transform = preserve_transform;
        this->name = name;
        this->position = position;
        this->rotation = rotation;
        this->scale = scale;
    }

    void load(const std::string& file, bool preserve_transform = false, const std::string& name = "",
        const irr::core::vector3df& position = irr::core::vector3df(0.0f, 0.0f, 0.0f),
        const irr::core::vector3df& rotation = irr::core::vector3df(0.0f, 0.0f, 0.0f),
        const irr::core::vector3df& scale    = irr::core::vector3df(1.0f, 1.0f, 1.0f))
    {
        this->file = file;
        this->preserve_transform = preserve_transform;
        this->name = name;
        this->position = position;
        this->rotation = rotation;
        this->scale = scale;
    }
};

struct SceneDescriptor
{
    std::string name, creator, notes, skydome_texture;

    // Reflection probe for phong_perpixel's ambient specular. Deliberately NOT
    // the skydome: a skydome is authored to be looked at, an env map is a light
    // probe, and the two want opposite things. A starfield sky, for instance,
    // is 99.5% black with pinprick highlights at full white — as an env map it
    // contributes no light at all while making glossy surfaces crawl with
    // sparkles. Prefer a low-frequency image with a visible horizon and ground.
    std::string envmap_texture;

    irr::video::SColorf ambient_light;

	bool useFXAA, useBloom, useTonemapping, useSharpen, useAutoExposure;
	float bloomThreshold, bloomStrength, tonemapExposure, tonemapwhitePoint, sharpenStrength;

	bool  usePixelate  = false;
	float pixelateSize = 4.0f;

	// Fog
	float fogDensity  = 0.0f;
	float fogStart    = 5.0f;
	irr::video::SColorf fogColor = irr::video::SColorf(0.0f, 0.3f, 0.6f, 1.0f);
	int   fogTarget   = 0;   // FOG_TARGET: map and 3D skybox / map only / skybox only

	// Color grade
	bool  useColorGrade  = false;
	float cgSaturation   = 1.0f;
	float cgBrightness   = 0.0f;
	float cgTintR        = 1.0f;
	float cgTintG        = 1.0f;
	float cgTintB        = 1.0f;

	// Posterize
	bool  usePosterize   = false;
	float posterizeLevels  = 24.0f;
	float posterizeStrength = 0.7f;

	// Film grain
	bool  useFilmGrain      = false;
	float filmGrainStrength = 0.025f;

	// SSAO (screen-space ambient occlusion) — matches RenderManager defaults
	bool  useSSAO       = true;
	float ssaoRadius    = 1.0f;
	float ssaoIntensity = 1.0f;

	// Lightmap bake settings, remembered PER MAP. The baked UV2 set ships
	// inside the pak ('LMSV'), so re-baking at a different density silently
	// rewrites the lighting of a map that was tuned at another one — and a
	// toolbar static resets every session. Density is texels per world unit
	// and is what sets quality; resolution is only a cap on the atlas edge.
	// See LightmapBaker.h. Defaults match the toolbar's.
	float    lightmapDensity    = 8.0f;
	uint32_t lightmapResolution = 1024;
	float    lightmapShadowBias = 0.05f;
	// Indirect light: rays per sample (0 = direct light only, as before it
	// existed), bounces, how far geometry darkens the ambient light in metres,
	// and artistic multipliers on bounced light and on the skydome's light.
	uint32_t lightmapRays            = 64;
	uint32_t lightmapBounces         = 2;
	float    lightmapAORadius        = 2.5f;
	float    lightmapBounceIntensity = 1.0f;
	float    lightmapSkyIntensity    = 1.0f;

	template <class Archive>
	void serialize(Archive& archive)
	{
		archive(
			CEREAL_NVP(name), CEREAL_NVP(creator), CEREAL_NVP(notes), CEREAL_NVP(skydome_texture),
			CEREAL_NVP(ambient_light.r), CEREAL_NVP(ambient_light.g), CEREAL_NVP(ambient_light.b),
			CEREAL_NVP(useFXAA), CEREAL_NVP(useBloom), CEREAL_NVP(useTonemapping), CEREAL_NVP(useSharpen), CEREAL_NVP(useAutoExposure),
			CEREAL_NVP(bloomThreshold), CEREAL_NVP(bloomStrength), CEREAL_NVP(tonemapExposure), CEREAL_NVP(tonemapwhitePoint), CEREAL_NVP(sharpenStrength)
		);
		// Optional fields added after initial release — old .scn files omit them; use inline defaults.
		try { archive(CEREAL_NVP(usePixelate)); } catch (...) {}
		try { archive(CEREAL_NVP(pixelateSize)); } catch (...) {}
		try { archive(CEREAL_NVP(fogDensity)); } catch (...) {}
		try { archive(CEREAL_NVP(fogStart)); } catch (...) {}
		try { archive(CEREAL_NVP(fogColor.r)); } catch (...) {}
		try { archive(CEREAL_NVP(fogColor.g)); } catch (...) {}
		try { archive(CEREAL_NVP(fogColor.b)); } catch (...) {}
		try { archive(CEREAL_NVP(useColorGrade)); } catch (...) {}
		try { archive(CEREAL_NVP(cgSaturation)); } catch (...) {}
		try { archive(CEREAL_NVP(cgBrightness)); } catch (...) {}
		try { archive(CEREAL_NVP(cgTintR)); } catch (...) {}
		try { archive(CEREAL_NVP(cgTintG)); } catch (...) {}
		try { archive(CEREAL_NVP(cgTintB)); } catch (...) {}
		try { archive(CEREAL_NVP(usePosterize)); } catch (...) {}
		try { archive(CEREAL_NVP(posterizeLevels)); } catch (...) {}
		try { archive(CEREAL_NVP(posterizeStrength)); } catch (...) {}
		try { archive(CEREAL_NVP(useFilmGrain)); } catch (...) {}
		try { archive(CEREAL_NVP(filmGrainStrength)); } catch (...) {}
		try { archive(CEREAL_NVP(useSSAO)); } catch (...) {}
		try { archive(CEREAL_NVP(ssaoRadius)); } catch (...) {}
		try { archive(CEREAL_NVP(ssaoIntensity)); } catch (...) {}
		// Scenes saved before the env map was split off the skydome omit this and
		// pick up the constructor default.
		try { archive(CEREAL_NVP(envmap_texture)); } catch (...) {}
		// Maps baked before the bake was density-driven omit these; the inline
		// defaults then stand in, and the first re-bake stores what was used.
		try { archive(CEREAL_NVP(lightmapDensity)); } catch (...) {}
		try { archive(CEREAL_NVP(lightmapResolution)); } catch (...) {}
		try { archive(CEREAL_NVP(lightmapShadowBias)); } catch (...) {}
		try { archive(CEREAL_NVP(lightmapRays)); } catch (...) {}
		try { archive(CEREAL_NVP(lightmapBounces)); } catch (...) {}
		try { archive(CEREAL_NVP(lightmapAORadius)); } catch (...) {}
		try { archive(CEREAL_NVP(lightmapBounceIntensity)); } catch (...) {}
		try { archive(CEREAL_NVP(lightmapSkyIntensity)); } catch (...) {}
		// Older scenes omit this and fog both the map and the 3D skybox.
		try { archive(CEREAL_NVP(fogTarget)); } catch (...) {}
	}
	
    SceneDescriptor& operator=(SceneDescriptor desc)
    {
        std::swap(name, desc.name);
		std::swap(creator, desc.creator);
		std::swap(notes, desc.notes);
        std::swap(skydome_texture, desc.skydome_texture);
        std::swap(envmap_texture, desc.envmap_texture);
        std::swap(ambient_light, desc.ambient_light);

		std::swap(useFXAA, desc.useFXAA);
		std::swap(useBloom, desc.useBloom);
		std::swap(useTonemapping, desc.useTonemapping);
		std::swap(useSharpen, desc.useSharpen);
		std::swap(useAutoExposure, desc.useAutoExposure);

		std::swap(bloomThreshold, desc.bloomThreshold);
		std::swap(bloomStrength, desc.bloomStrength);
		std::swap(tonemapExposure, desc.tonemapExposure);
		std::swap(tonemapwhitePoint, desc.tonemapwhitePoint);
		std::swap(sharpenStrength, desc.sharpenStrength);

		std::swap(usePixelate, desc.usePixelate);
		std::swap(pixelateSize, desc.pixelateSize);

		std::swap(fogDensity, desc.fogDensity);
		std::swap(fogStart,   desc.fogStart);
		std::swap(fogColor,   desc.fogColor);
		std::swap(fogTarget,  desc.fogTarget);

		std::swap(useColorGrade,  desc.useColorGrade);
		std::swap(cgSaturation,   desc.cgSaturation);
		std::swap(cgBrightness,   desc.cgBrightness);
		std::swap(cgTintR,        desc.cgTintR);
		std::swap(cgTintG,        desc.cgTintG);
		std::swap(cgTintB,        desc.cgTintB);

		std::swap(usePosterize,       desc.usePosterize);
		std::swap(posterizeLevels,    desc.posterizeLevels);
		std::swap(posterizeStrength,  desc.posterizeStrength);

		std::swap(useFilmGrain,      desc.useFilmGrain);
		std::swap(filmGrainStrength, desc.filmGrainStrength);

		std::swap(useSSAO,       desc.useSSAO);
		std::swap(ssaoRadius,    desc.ssaoRadius);
		std::swap(ssaoIntensity, desc.ssaoIntensity);

		std::swap(lightmapDensity,    desc.lightmapDensity);
		std::swap(lightmapResolution, desc.lightmapResolution);
		std::swap(lightmapShadowBias, desc.lightmapShadowBias);
		std::swap(lightmapRays,            desc.lightmapRays);
		std::swap(lightmapBounces,         desc.lightmapBounces);
		std::swap(lightmapAORadius,        desc.lightmapAORadius);
		std::swap(lightmapBounceIntensity, desc.lightmapBounceIntensity);
		std::swap(lightmapSkyIntensity,    desc.lightmapSkyIntensity);

        return *this;
    }

    SceneDescriptor()
    {
        skydome_texture = "content/texture/color/black.png";
        envmap_texture  = "content/texture/skydome/rogland_clear_night.jpg";
        ambient_light = irr::video::SColorf(0.5f, 0.5f, 0.5f);

		useFXAA         = true;
		useBloom        = true;
		useTonemapping  = true;
		useSharpen      = true;
		useAutoExposure = false;

		bloomThreshold    = RenderManager::Get()->bloomBrightCallback()->threshold;
		bloomStrength     = RenderManager::Get()->bloomCompositeCallback()->strength;
		tonemapExposure   = RenderManager::Get()->tonemapCallback()->exposure;
		tonemapwhitePoint = RenderManager::Get()->tonemapCallback()->whitePoint;
		sharpenStrength   = RenderManager::Get()->sharpenCallback()->strength;
		pixelateSize      = RenderManager::Get()->pixelateCallback()->pixelSize;
    }
};

class WorldManager
{
public:
    WorldManager& operator=(const WorldManager&) = delete;

    WorldManager();
    ~WorldManager();

	static void destroy() {
		delete s_Instance;
		s_Instance = nullptr;
	}

    void update(irr::f32 dt);

    // Runs ONCE PER RENDERED FRAME, from Engine::run() immediately before
    // RenderManager::draw() - NOT from update(), which is inside the fixed-step
    // loop and executes 0, 1 or 2+ times per frame.
    //
    // 'dt' is already time-scaled: characters on the external-pose path
    // (engine fork #6) no longer ride Irrlicht's virtual timer, so
    // ITimer::setSpeed() does not reach them.
    void updateAnimation(irr::f32 dt);

    void updateEntityQueues();

	entityid getNewID();
    void freeEntityID(entityid id);

    bool killEntityByName(const std::string& name);
    bool killEntityByID(int id);

    unsigned int spawnEntity(const std::string& file, const std::string&  name = "", bool preserve_transform = false,
        const irr::core::vector3df& position = irr::core::vector3df(0.0f, 0.0f, 0.0f),
        const irr::core::vector3df& rotation = irr::core::vector3df(0.0f, 0.0f, 0.0f),
        const irr::core::vector3df& scale    = irr::core::vector3df(1.0f, 1.0f, 1.0f));

    // The spawn holding this id, or null once it has landed. Only good until the
    // next spawnEntity() or updateEntityQueues().
    EntitySpawnDescriptor* findQueuedSpawn(entityid id);

	void exportEntity(anax::Entity& entity, const std::string& file, bool save_transform = false);

	// NOIMP
	void importPrefab(const std::string& file);
	// NOIMP
	void exportPrefab(const std::string& file);
	
	// carryPlayerState: capture the live player (health, ammunition, weapons,
	// magazines, items, skills) BEFORE the old scene is torn down and stage it
	// for the new one — a level transition that must not strip the player. The
	// destination's own player.sav, if it has one, overwrites the carry-over:
	// loading a checkpoint restores THAT checkpoint's player, not whoever
	// walked into the trigger. Defaults to false, which is the boot behaviour.
	void loadScene(const std::string& file, bool carryPlayerState = false,
	    const std::string& spawnTarget = std::string());
	void importScene(const std::string& file);
	// False when the file could not be written. Callers about to throw the live
	// scene away on the strength of it must check.
	bool exportScene(const std::string& file);
	void queueSceneSave(const std::string& file);

	// --- Deferred scene load -------------------------------------------------
	// loadScene() tears the world down synchronously: killAllEntities() and
	// PhysicsManager::destroyScene(). Anything that asks for a load from INSIDE
	// the fixed-step loop — a trigger-zone script, an entity behaviour, a
	// contact event — is being run BY one of the systems doing the iterating,
	// and a script calling it directly destroys the ScriptComponent whose
	// AngelScript context is on the stack at that moment.
	//
	// So requests are queued and drained by Engine::update() once the substep loop
	// has closed, with no system mid-iteration and PhysX's own step finished.
	// Queuing twice in one frame keeps the FIRST request: two zones overlapping
	// at a doorway must not load two levels.
	// spawnTarget: the NAME of the marker entity to arrive at in the
	// destination, for a level with more than one door. Empty keeps the old
	// behaviour — the first MT_PLAYER_START in the scene wins — and a name that
	// the destination does not have falls back to that with a warning, so a
	// renamed marker gives you a playable level and a log line rather than an
	// unspawnable one.
	void queueSceneLoad(const std::string& file, bool carryPlayerState = true,
	    const std::string& spawnTarget = std::string());

	// Consumed by the MT_PLAYER_START case in GameplaySystem on the first
	// game-mode frame of the new scene, and cleared as the player spawns.
	const std::string& pendingSpawnTarget() const { return m_pendingSpawnTarget; }
	void clearPendingSpawnTarget() { m_pendingSpawnTarget.clear(); }
	bool hasPendingSceneLoad() const { return !m_pendingLoadFile.empty(); }

	// Engine::update() only. Runs the queued load and clears the request.
	void runPendingSceneLoad();

	// --- Visited scenes ------------------------------------------------------
	// The states of scenes this run has been through and walked out of, keyed
	// by base-map path. The LIVE scene is never in here: it moves in when
	// loadScene() leaves it and moves out when importScene() walks back into
	// it, so the two can never disagree about which copy is authoritative.
	//
	// A scene with no entry loads from its authored map — which is both "never
	// been there" and the reset primitive.
	void snapshotCurrentScene();
	void clearVisitedScenes();
	size_t visitedSceneCount() const { return m_visitedScenes.size(); }
	bool   hasVisited(const std::string& baseMap) const { return m_visitedScenes.count(baseMap) != 0; }

	// --- Staged player state -------------------------------------------------
	// importScene() only STAGES what it finds in a .pak's player.sav; it never
	// applies it. The two load paths run in opposite orders and applying directly
	// loses under both:
	//
	//   Boot        GameManager::init() runs loadScene() BEFORE
	//               PlayerController::init(), and WeaponController::init() clears
	//               ownership and the ammo pools — anything applied during the
	//               import is wiped moments later.
	//   Checkpoint  AS_LoadScene() runs loadScene() and does NOT re-init the
	//               controller, so a hook on init() never fires at all.
	//
	// Staging suits both: PlayerController::update() takes it on the next frame,
	// whichever way round the load happened, and any load path added later gets
	// the behaviour without knowing this exists.
	bool hasPendingPlayerState() const { return m_hasPendingPlayerState; }

	// One-shot: clears the flag, so two consumers cannot both apply it.
	//
	// fromSaveFile, when asked for, says where the state came from: a pak's own
	// player.sav (true) or a carry-over captured on the way out of the previous
	// scene (false). It decides whether the saved POSITION is restored -- a save
	// resumes where you stood, a transition arrives at the destination's entry
	// marker and must ignore where you were standing in the scene you left.
	bool takePendingPlayerState(PlayerSaveState& out, bool* fromSaveFile = nullptr);

	// Drops a staged state nobody consumed. Called by GameManager::destroy():
	// leaving game mode ends the run, and a state staged by a load whose player
	// never spawned (killed on the first frame, a map with no start marker)
	// must not be handed to the next run's player. NOT called on a scene
	// transition — that is exactly when the staged state has to survive.
	void clearPendingPlayerState() { m_hasPendingPlayerState = false; }

	// The authored map the live scene came from — the pak that owns its
	// brushes, lightmaps, props and navmesh. Set by importScene(): a map pak
	// names itself, a save pak names what its manifest points at, so saving a
	// save still refers back to the original map and never chains. Empty means
	// nothing was imported from a pak, and exportScene() then writes a full map
	// rather than a delta that nothing could resolve.
	const std::string& currentSceneBase() const { return m_currentSceneBase; }

	SceneDescriptor getCurrentSceneDescriptor() const { return m_currentSceneDescriptor; }
	// Read-only view, for per-frame readers that must not pay for the copy
	// (the descriptor holds five std::strings).
	const SceneDescriptor& currentSceneDescriptor() const { return m_currentSceneDescriptor; }
	void setCurrentSceneDescriptor(SceneDescriptor& desc) { m_currentSceneDescriptor = desc; }
	
    bool getCVarExists(const std::string& name);
    std::string getCVarValue(const std::string& name);
    void setCVar(const std::string& name, const std::string& value);
    void removeCVar(const std::string& name);
    void clearCVars();
    const std::vector<GlobalCVar>& getCVars() const { return m_globalCVarList; } // console cvarlist/completion

    anax::World* world() { return &m_gameWorld; }

    CameraSystem*    cameraSystem()    { return &m_cameraSystem; }
    ManagerSystem*   managerSystem()   { return &m_managerSystem; }
    PhysicsSystem*   physicsSystem()   { return &m_physicsSystem; }
    CCTSubsystem*    cctSystem()       { return &m_cctSystem; }
    RenderSystem*    renderSystem()    { return &m_renderSystem; }
    ScriptSystem*    scriptSystem()    { return &m_scriptSystem; }
    SoundSystem*     soundSystem()     { return &m_soundSystem; }
    TransformSystem* transformSystem() { return &m_transformSystem; }
	TweenSystem*      tweenSystem()      { return &m_tweenSystem; }
	SignSystem*       signSystem()       { return &m_signSystem; }
	NavigationSystem* navigationSystem() { return &m_navigationSystem; }
	GameplaySystem*   gameplaySystem()   { return &m_gameplaySystem; }
	ParticleSystem*   particleSystem()   { return &m_particleSystem; }
	// Entity effects (reconcile) + ParticleManager tick; game AND editor.
	void updateParticles(irr::f32 dt);
	BehaviorSystem*   behaviorSystem()   { return &m_behaviorSystem; }
	AnimationSystem*  animationSystem()  { return &m_animationSystem; }
	RagdollSystem*    ragdollSystem()    { return &m_ragdollSystem; }
	ConstraintAuthoringSystem* constraintAuthoringSystem() { return &m_constraintAuthoring; }
	irr::f32 getParticleTime() { return m_particleTime; }

    static WorldManager* Get() { return s_Instance; }

	irr::f32 getWorldTime() { return m_worldTime; }
	irr::f32 getCameraTime() { return m_cameraTime; }
	irr::f32 getManagerTime() { return m_managerTime; }
	irr::f32 getPhysicsTime() { return m_physicsTime; }
	irr::f32 getRenderTime() { return m_renderTime; }
	irr::f32 getScriptTime() { return m_scriptTime; }
	irr::f32 getSoundTime() { return m_soundTime; }
	irr::f32 getTransformTime() { return m_transformTime; }
	irr::f32 getGameplayTime() { return m_gameplayTime; }
	irr::f32 getNpcTime()     { return m_npcTime; }

protected:
    std::vector<GlobalCVar> m_globalCVarList;

    void serializeEntity(anax::Entity& entity, cereal::XMLOutputArchive& archive, bool save_transform = false);
    entityid deserializeEntity(const std::string& file = "", entityid id = _entity_null_value,
        bool use_saved_transform = false, const std::string& name = "",
        const irr::core::vector3df& position = irr::core::vector3df(0.0f, 0.0f, 0.0f),
        const irr::core::vector3df& rotation = irr::core::vector3df(0.0f, 0.0f, 0.0f),
        const irr::core::vector3df& scale    = irr::core::vector3df(1.0f, 1.0f, 1.0f));

private:
    // Part of tearing a level down, never the whole of it, so only Scene may
    // call it: use Engine::openScene() for an empty level.
    friend class Scene;
    void killAllEntities();

    static WorldManager* s_Instance;

	SceneDescriptor m_currentSceneDescriptor;
	std::string     m_currentSceneBase;   // see currentSceneBase()
	
    anax::World m_gameWorld;

    // Handles, not ids: ids are reused as soon as they are freed and restart
    // from 0 in every level, so a queued id can come to mean another entity. A
    // handle to an entity that is gone just stops being valid.
    std::vector<anax::Entity> m_killedEntityQueue;
    bool queueKill(const anax::Entity& entity);

    std::vector<EntitySpawnDescriptor> m_entitySpawnQueue;
    std::string m_pendingSaveFile;

    // See queueSceneLoad(). Empty = nothing queued.
    std::string m_pendingLoadFile;
    bool        m_pendingLoadCarryPlayer = true;
    std::string m_pendingLoadSpawnTarget;

    // See pendingSpawnTarget(). Survives the load itself: it is set before
    // closeScene() and read on the first frame after the new scene is in.
    std::string m_pendingSpawnTarget;

    PlayerSaveState m_pendingPlayerState;
    bool            m_hasPendingPlayerState = false;
    // true = staged from a pak's player.sav, false = carried through a
    // transition. See takePendingPlayerState().
    bool            m_pendingPlayerStateFromSave = false;

    // See snapshotCurrentScene(). Keyed by base-map path.
    std::unordered_map<std::string, VisitedScene> m_visitedScenes;

    // The scene.scn / constraints.sav bytes for the live scene. Shared by
    // exportScene() (which writes them into a pak) and snapshotCurrentScene()
    // (which parks them in m_visitedScenes) so a saved scene and a remembered
    // scene can never be serialized two different ways.
    std::string serializeSceneEntities();
    std::string serializeConstraints(size_t* outCount = nullptr);

    // While importScene() reads scene.scn, deserializeEntity() records the id
    // it gave each <entity> node, in file order (_entity_null_value for one
    // that failed). constraints.sav names its props by that ordinal, because
    // entity ids are not saved. See ConstraintManager::stage().
    bool                  m_recordImportOrder = false;
    std::vector<entityid> m_importOrder;

    std::array<bool, _entity_null_value> m_entityIDArray;

    CameraSystem m_cameraSystem;
    ManagerSystem m_managerSystem;
    PhysicsSystem m_physicsSystem;
    CCTSubsystem m_cctSystem;
    RenderSystem m_renderSystem;
    ScriptSystem m_scriptSystem;
    SoundSystem m_soundSystem;
    TransformSystem m_transformSystem;
	TweenSystem m_tweenSystem;
	SignSystem  m_signSystem;
	NavigationSystem m_navigationSystem;
	GameplaySystem m_gameplaySystem;
	ParticleSystem m_particleSystem;
	BehaviorSystem m_behaviorSystem;
	AnimationSystem m_animationSystem;
	RagdollSystem   m_ragdollSystem;   // not an anax system - see RagdollSystem.h
	ConstraintAuthoringSystem m_constraintAuthoring; // editor-authored constraints (ConstraintComponent)

	irr::f32 m_worldCurrent, m_worldLast, m_worldTime;
	irr::f32 m_cameraCurrent, m_cameraLast, m_cameraTime;
	irr::f32 m_managerCurrent, m_managerLast, m_managerTime;
	irr::f32 m_physicsCurrent, m_physicsLast, m_physicsTime;
	irr::f32 m_renderCurrent, m_renderLast, m_renderTime;
	irr::f32 m_scriptCurrent, m_scriptLast, m_scriptTime;
	irr::f32 m_soundCurrent, m_soundLast, m_soundTime;
	irr::f32 m_transformCurrent, m_transformLast, m_transformTime;
	irr::f32 m_gameplayCurrent, m_gameplayLast, m_gameplayTime;
	irr::f32 m_npcCurrent, m_npcTime;
	irr::f32 m_particleCurrent, m_particleTime;
};