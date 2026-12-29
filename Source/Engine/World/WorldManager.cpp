#include "Engine/World/WorldManager.h"

#include "Engine/Brush/BrushManager.h"
#include "Engine/Script/Bindings.h"
#include "Engine/Script/ScriptExceptions.h"
#include "Engine/Navigation/NavigationManager.h"
#include "Engine/Navigation/CrowdManager.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Renderer/Lightmapper/LightmapBaker.h"
#include "Engine/Renderer/Lightmapper/ReflectionProbes.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Prop/PropManager.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Engine/Physics/Cloth/ClothManager.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <fstream>
#include <sstream>
#include <cstdio>   // std::remove
#include <unordered_map>

#include <boost/filesystem.hpp>   // base-map size/mtime stamp in SaveManifest

#define MINIZ_IMPLEMENTATION
#include "miniz/miniz.h"

#include <spdlog/spdlog.h>
#include <tinyxml2.h>

#include "Utility/Utility.h"
#include "Engine/Engine.h"

#include "Editor/SceneInteractionManager.h"

#include "Game/AI/AICoordinator.h"
#include "Game/Behavior/BehaviorFactory.h"
#include "Game/Behavior/Classes/PickupBehavior.h"
#include "Game/Player/PlayerController.h"
#include "Game/Behavior/Classes/TurretBehavior.h"
#include "Game/Behavior/Classes/MountedCannonBehavior.h"
#include "Game/Behavior/Classes/MountedGunBehavior.h"
#include "Game/Behavior/Classes/MeleeZombieBehavior.h"
#include "Game/Behavior/Classes/SuicideBomberBehavior.h"
#include "Game/Behavior/Classes/RiflemanBehavior.h"
#include "Game/Behavior/Classes/SkeletonBehavior.h"
#include "Game/Behavior/Classes/SewerGoblinBehavior.h"

using namespace anax;
using namespace cereal;
using namespace std;
using namespace tinyxml2;

WorldManager* WorldManager::s_Instance = nullptr;

WorldManager::WorldManager()
{
    if (s_Instance) { Utility::Error("Pointer to class \'WorldManager\' is invalid"); }
    s_Instance = this;

    m_entityIDArray.fill(false);

    m_gameWorld.addSystem(m_managerSystem);
    m_gameWorld.addSystem(m_cameraSystem);
    m_gameWorld.addSystem(m_transformSystem);
    m_gameWorld.addSystem(m_renderSystem);
    m_gameWorld.addSystem(m_tweenSystem);
    m_gameWorld.addSystem(m_signSystem);
    m_gameWorld.addSystem(m_physicsSystem);
    m_gameWorld.addSystem(m_cctSystem);
    m_gameWorld.addSystem(m_scriptSystem);
    m_gameWorld.addSystem(m_soundSystem);
	m_gameWorld.addSystem(m_navigationSystem);
	m_gameWorld.addSystem(m_gameplaySystem);
	m_gameWorld.addSystem(m_particleSystem);
	m_gameWorld.addSystem(m_behaviorSystem);
	m_gameWorld.addSystem(m_animationSystem);
	m_gameWorld.addSystem(m_constraintAuthoring);

	// Owned by ClothManager, not a member here: see ClothSystem.h.
	m_gameWorld.addSystem(ClothManager::get().system());

    // Registered under BOTH names. "WeaponPickup" is what every already-placed
    // .ent file says, and renaming a behavior must not silently turn placed
    // pickups into inert props.
    BehaviorFactory::Get().registerBehavior("Pickup",
        [] { return std::make_unique<PickupBehavior>(); });
    BehaviorFactory::Get().registerBehavior("WeaponPickup",
        [] { return std::make_unique<PickupBehavior>(); });
    BehaviorFactory::Get().registerBehavior("Turret",
        [] { return std::make_unique<TurretBehavior>(); });
    BehaviorFactory::Get().registerBehavior("MountedGun",
        [] { return std::make_unique<MountedGunBehavior>(); });
    BehaviorFactory::Get().registerBehavior("MountedCannon",
        [] { return std::make_unique<MountedCannonBehavior>(); });
    BehaviorFactory::Get().registerBehavior("MeleeZombie",
        [] { return std::make_unique<MeleeZombieBehavior>(); });
    BehaviorFactory::Get().registerBehavior("SuicideBomber",
        [] { return std::make_unique<SuicideBomberBehavior>(); });
    BehaviorFactory::Get().registerBehavior("Rifleman",
        [] { return std::make_unique<RiflemanBehavior>(); });
    BehaviorFactory::Get().registerBehavior("Skeleton",
        [] { return std::make_unique<SkeletonBehavior>(); });
    BehaviorFactory::Get().registerBehavior("SewerGoblin",
        [] { return std::make_unique<SewerGoblinBehavior>(); });

    m_physicsSystem.init();
    m_cctSystem.init(PhysicsManager::Get()->scene());
    m_gameplaySystem.init();

    m_gameWorld.refresh();
}

WorldManager::~WorldManager()
{
    m_gameplaySystem.destroy();

    m_gameWorld.removeAllSystems();

    s_Instance = nullptr;
}

void WorldManager::updateParticles(irr::f32 dt)
{
	const bool gameMode = Engine::Get()->isGameMode();

	// Editor with preview off: the reconcile pass tears entity effects down and
	// nothing ticks, exactly as before particles ran in the editor.
	m_particleSystem.update(dt, gameMode);
	if (!gameMode && !ParticleSystem::editorPreview())
		return;

	if (ParticleManager::Get()) ParticleManager::Get()->update(dt);
}

void WorldManager::update(irr::f32 dt)
{
#ifdef NDEBUG
	updateEntityQueues();

	m_managerSystem.update();
	m_transformSystem.update();
	m_renderSystem.update();
	m_cameraSystem.update();

	if (PropManager::Get()) PropManager::Get()->update();
	if (BrushManager::Get()) BrushManager::Get()->rebuildDirtyChunks();

	// Runs outside the game-mode gate so the F8 link view works in the editor
	m_gameplaySystem.drawEntityLinkDebug();
	AICoordinator::Get()->drawDebug();

	// Decorative wires own no joint, so the editor can show them for real while
	// they are being strung. A no-op in game mode. See the class comment on
	// ConstraintAuthoringSystem.
	m_constraintAuthoring.resolveDecorative();

	if (Engine::Get()->isGameMode())
	{
		// Constraints first: a game save's, then the authored recipes. Both
		// BEFORE the scripts, so a script's init() (which runs inside the
		// first ScriptSystem::update) already sees live handles.
		ConstraintManager::get().resolveStaged();
		m_constraintAuthoring.resolvePending();

		m_scriptSystem.update();
		m_tweenSystem.update(dt);
		m_navigationSystem.update(dt);
		m_physicsSystem.update(dt);
		m_cctSystem.update(dt);

		// Both run BEFORE the behaviours, and in this order. CrowdManager syncs
		// every agent from its transform and ticks dtCrowd once for the whole
		// world; AICoordinator then arbitrates slots and tokens. A behaviour's
		// steer() and requestSquadOrder() calls below therefore read state
		// computed this frame rather than last.
		if (CrowdManager::Get())   CrowdManager::Get()->update(dt);
		AICoordinator::Get()->update(dt);

		m_behaviorSystem.update(dt);
		m_behaviorSystem.persist(dt);

		// After the behaviours (they are what start ragdolls), before
		// PhysicsManager::update (which Engine::run calls after this).
		m_ragdollSystem.step(dt);

		// Same slot, same reason: breaks from the last simulate are collected
		// and motor/winch/hydraulic drives pushed before the next one. The
		// authoring system then fires OnBreak for what broke.
		ConstraintManager::get().step(dt);
		m_constraintAuthoring.update();

		m_gameplaySystem.update();
		m_soundSystem.update();
	}

	// Particles run in the editor too (preview, behind the editor toggle).
	// After the gameplay block in game mode: the behaviours above spawn and
	// steer effects, and logic signals set entity effects active this frame.
	updateParticles(dt);

	// Signs reconcile in the editor too, or their text would only appear on
	// Play. After RenderSystem, so the board's mesh node exists this frame.
	m_signSystem.update();
#else
	m_worldCurrent = Engine::Get()->GetCounter();

    updateEntityQueues();

	m_managerCurrent = Engine::Get()->GetCounter();
    m_managerSystem.update();
	m_managerTime = Engine::Get()->GetCounter() - m_managerCurrent;

	m_transformCurrent = Engine::Get()->GetCounter();
    m_transformSystem.update();
	m_transformTime = Engine::Get()->GetCounter() - m_transformCurrent;

	m_cameraCurrent = Engine::Get()->GetCounter();
	m_cameraSystem.update();
	m_cameraTime = Engine::Get()->GetCounter() - m_cameraCurrent;

	if (PropManager::Get()) PropManager::Get()->update();
	if (BrushManager::Get()) BrushManager::Get()->rebuildDirtyChunks();

	m_renderCurrent = Engine::Get()->GetCounter();
    m_renderSystem.update();
	m_renderTime = Engine::Get()->GetCounter() - m_renderCurrent;

	// Runs outside the game-mode gate so the F8 link view works in the editor
	m_gameplaySystem.drawEntityLinkDebug();
	AICoordinator::Get()->drawDebug();

	// Decorative wires own no joint, so the editor can show them for real while
	// they are being strung. A no-op in game mode. See the class comment on
	// ConstraintAuthoringSystem.
	m_constraintAuthoring.resolveDecorative();

    if (Engine::Get()->isGameMode())
    {
		// See the NDEBUG branch: constraints resolve before the scripts.
		ConstraintManager::get().resolveStaged();
		m_constraintAuthoring.resolvePending();

		m_scriptCurrent = Engine::Get()->GetCounter();
        m_scriptSystem.update();
		m_scriptTime = Engine::Get()->GetCounter() - m_scriptCurrent;

		m_tweenSystem.update(dt);
		m_navigationSystem.update(dt);

		m_physicsCurrent = Engine::Get()->GetCounter();
        m_physicsSystem.update(dt);
		m_physicsTime = Engine::Get()->GetCounter() - m_physicsCurrent;

        m_cctSystem.update(dt);

		// See the NDEBUG branch: crowd first, coordinator second, behaviours
		// third. The old NPCSystem timer bracket is reused to measure them.
		m_npcCurrent = Engine::Get()->GetCounter();
		if (CrowdManager::Get())   CrowdManager::Get()->update(dt);
		AICoordinator::Get()->update(dt);
		m_npcTime = Engine::Get()->GetCounter() - m_npcCurrent;

		m_behaviorSystem.update(dt);
		m_behaviorSystem.persist(dt);

		// See the NDEBUG branch.
		m_ragdollSystem.step(dt);
		ConstraintManager::get().step(dt);
		m_constraintAuthoring.update();

		m_gameplayCurrent = Engine::Get()->GetCounter();
		m_gameplaySystem.update();
		m_gameplayTime = Engine::Get()->GetCounter() - m_gameplayCurrent;

		m_soundCurrent = Engine::Get()->GetCounter();
		m_soundSystem.update();
		m_soundTime = Engine::Get()->GetCounter() - m_soundCurrent;
    }

	// See the NDEBUG branch.
	m_particleCurrent = Engine::Get()->GetCounter();
	updateParticles(dt);
	m_particleTime = Engine::Get()->GetCounter() - m_particleCurrent;

	m_signSystem.update();

	m_worldTime = Engine::Get()->GetCounter() - m_worldCurrent;
#endif

	if (!m_pendingSaveFile.empty())
	{
		exportScene(m_pendingSaveFile);
		m_pendingSaveFile.clear();
	}
}

void WorldManager::updateAnimation(irr::f32 dt)
{
    // Deliberately NOT gated on isGameMode. A character posed by AnimGraph must
    // keep being posed in the editor too, or it freezes on whatever pose it held
    // when play mode ended - setExternalPose pins the node until it is cleared.
    m_animationSystem.update(dt);

    // AFTER the animation system, always: a character that was on an AnimGraph
    // has its graph released (clearExternalPose) above, and the ragdoll's
    // setExternalPose must be the last write of the frame.
    m_ragdollSystem.readback();

    // Ropes follow the poses the props are DRAWN at, which are final only
    // here, once per rendered frame. Empty outside game mode.
    ConstraintManager::get().updateVisuals(dt);
}

void WorldManager::updateEntityQueues()
{
    // Both queues are taken whole before they are walked. Every refresh() runs
    // destroy() hooks and behaviour init()s, deserializeEntity() refreshes once
    // per entity, and any of those may queue more: that waits for the next call.
    std::vector<anax::Entity> killed;
    killed.swap(m_killedEntityQueue);

    for (auto& ent : killed)
    {
        if (ent.isValid()) { m_gameWorld.killEntity(ent); }
    }

    m_gameWorld.refresh();

    std::vector<EntitySpawnDescriptor> spawned;
    spawned.swap(m_entitySpawnQueue);

    for (const auto& desc : spawned)
    {
        if (desc.cancelled)
        {
            freeEntityID(desc.id);
            continue;
        }

        this->deserializeEntity(desc.file, desc.id, desc.preserve_transform, desc.name, 
            desc.position, desc.rotation, desc.scale);

        if (desc.vars.empty())
            continue;

        // The scripts are compiled by now, but init() waits for ScriptSystem::update().
        auto& ent = m_managerSystem.getEntityByID(desc.id);
        if (ent.isValid() && ent.hasComponent<ScriptComponent>())
            ent.getComponent<ScriptComponent>().vars = desc.vars;
        else
            spdlog::warn("Spawned '{}' has no script, so the {} vars set on it are dropped", desc.file, desc.vars.size());
    }

    m_gameWorld.refresh();
}

entityid WorldManager::getNewID()
{
	entityid id = _entity_null_value;

	bool flag = true;
	for (auto i = 0U; i < _entity_null_value; i++) {
		if (!m_entityIDArray[i]) {
			id = i;

			m_entityIDArray[i] = true;
			flag = false;

			break;
		}
	}

	if (flag) {
		spdlog::warn("World reports entity count exceeded entity_null_value " + std::to_string(_entity_null_value));

		return _entity_null_value;
	}
	else
	{
		return id;
	}
}

void WorldManager::freeEntityID(entityid id) { if (id < _entity_null_value) { m_entityIDArray[id] = false; } }

// An entity stays valid until the refresh() after it is killed, so two kills in
// one tick both get this far. anax does not guard against the second: it would
// free the entity's slot twice, and two later entities would share it.
bool WorldManager::queueKill(const anax::Entity& entity)
{
    if (!entity.isValid())
        return false;

    if (std::find(m_killedEntityQueue.begin(), m_killedEntityQueue.end(), entity) == m_killedEntityQueue.end())
        m_killedEntityQueue.push_back(entity);

    return true;
}

bool WorldManager::killEntityByName(const std::string& name)
{
    auto &ent = m_managerSystem.getEntityByName(name);

    if (queueKill(ent)) {

        //ent.kill();
        // DEBUG If the world refreshes the entity is removed in the frame so other functions that relie on its ID will fail
        //       Not refreshing the world 'waits' until the end of the frame to 'remove' the entity
        //       May cause problems if an entity is 'killed' then accessed before a world refresh
        //world()->refresh();

        return true;
    }

    return false;
}

bool WorldManager::killEntityByID(int id)
{
    if (id >= 0) {
        // Not landed yet: call the spawn off. The id is freed when the queue is
        // walked, not here, so it cannot go to another entity this same tick.
        if (auto* queued = findQueuedSpawn(static_cast<entityid>(id)))
        {
            queued->cancelled = true;
            return true;
        }

        auto &ent = m_managerSystem.getEntityByID(id);

        if (queueKill(ent)) {

            //ent.kill();
            // DEBUG If the world refreshes the entity is removed in the frame so other functions that relie on its ID will fail
            //       Not refreshing the world 'waits' until the end of the frame to 'remove' the entity
            //       May cause problems if an entity is 'killed' then accessed before a world refresh
            //world()->refresh();

            return true;
        }

        spdlog::warn("Entity invalid in WorldManager::killEntityByID()");

        return false;
    }

    //log::write("Entity ID out of range in WorldManager::killEntityByID()", LOG_WARNING);
    return false;
}

void WorldManager::killAllEntities()
{
    if (SoundManager::Get())
        SoundManager::Get()->sound()->stopAllVoices();

    ScriptBindings::ResetRenderAccumulators();
    ScriptBindings::BeginSoundSession();

    for (auto entity : m_gameWorld.getEntities()) { m_gameWorld.killEntity(entity); }

    m_gameWorld.refresh();

    // What was still queued belongs to the level that just went. After the
    // refresh, because the destroy() hooks it runs can queue more.
    m_killedEntityQueue.clear();
    m_entitySpawnQueue.clear();

    m_entityIDArray.fill(false);
}

unsigned int WorldManager::spawnEntity(const std::string& file, const std::string& name, bool preserve_transform,
    const irr::core::vector3df& position,
    const irr::core::vector3df& rotation,
    const irr::core::vector3df& scale)
{
    EntitySpawnDescriptor entity;

    bool flag = true;
    for (auto i = 0U; i < _entity_null_value; i++) {
        if (!m_entityIDArray[i]) {
            entity.id = i;

            m_entityIDArray[i] = true;
            flag = false;

            break;
        }
    }

    if (flag) {
        spdlog::warn("World reports entity count exceeded entity_null_value " + std::to_string(_entity_null_value));
    }

    entity.load(file, preserve_transform, name, position, rotation, scale);
    m_entitySpawnQueue.emplace_back(entity);

    return entity.id;
}

EntitySpawnDescriptor* WorldManager::findQueuedSpawn(entityid id)
{
    // Every spawn made with no id left holds the null id.
    if (id >= _entity_null_value)
        return nullptr;

    for (auto& desc : m_entitySpawnQueue) { if (desc.id == id) { return &desc; } }

    return nullptr;
}

void WorldManager::exportEntity(anax::Entity& entity, const std::string& file, bool save_transform)
{
	std::ofstream ofs_entity(file);
	XMLOutputArchive archive(ofs_entity);
	
	serializeEntity(entity, archive, save_transform);
}

void WorldManager::importPrefab(const std::string& file)
{
	deserializeEntity(file, _entity_null_value, true);
}

void WorldManager::exportPrefab(const std::string& file)
{
	std::ofstream ofs_entity(file);
	XMLOutputArchive archive(ofs_entity);

	try
	{
		archive.setNextName("prefab");
		archive.startNode();

		//archive(prefab_data);

		archive.finishNode();
	}
	catch (Exception& ex)
	{
		spdlog::warn("Failed to serialize prefab data {0}", ex.what());
	}

	// TODO: Loop through entities in the prefab and serialize them
	// for (entity in prefab)
	//     serializeEntity(entity)
}

void WorldManager::loadScene(const std::string& file, bool carryPlayerState,
    const std::string& spawnTarget)
{
	// Same check queueSceneLoad() makes, repeated for the callers that do not go
	// through it (GameManager::init, the editor's play/stop round trip). Nothing
	// has been destroyed at this point, so returning here costs nothing and
	// keeps a bad path from emptying the world.
	if (file.empty() || !boost::filesystem::exists(file))
	{
		spdlog::error("WorldManager::loadScene: '{}' does not exist — nothing loaded", file);
		return;
	}

	// Set before anything else: closeScene() is about to run, and this has to
	// survive it to be read when the new scene spawns its player.
	m_pendingSpawnTarget = spawnTarget;

	// --- Carry the player across the transition ------------------------------
	// Captured HERE, before closeScene() kills the player entity, and staged
	// exactly as a pak's own player.sav would be. That is the whole trick: the
	// restore then rides the already-proven path at the end of
	// PlayerController::update() and needs no new machinery, no new ordering
	// rule and no second serialisation format.
	//
	// The flag is cleared either way, so a stale state staged by an earlier
	// load can never leak into this one. A pak carrying its own player.sav
	// overwrites what is staged here — see importScene().
	m_hasPendingPlayerState = false;

	if (carryPlayerState && !Engine::Get()->isEditorMode() && g_PlayerController)
	{
		PlayerSaveState carried;
		if (g_PlayerController->capturePlayerState(carried))
		{
			m_pendingPlayerState    = carried;
			m_hasPendingPlayerState = true;

			// A CARRY-OVER, not a save: the position in it describes the scene
			// being left and means nothing in the destination, whose entry
			// marker decides where the player arrives.
			m_pendingPlayerStateFromSave = false;
		}
	}

	// --- Retire the outgoing controller --------------------------------------
	// The MT_PLAYER_START case REPLACES g_PlayerController when the next scene
	// spawns its player, and nothing used to call destroy() on the way out.
	// PlayerController has no destructor, so the reassignment ran no teardown at
	// all: weapon viewmodels are added with a null parent — the scene-manager
	// ROOT, not the player's node — so killAllEntities() does not take them and
	// every weapon the player was carrying orphaned into the new scene.
	//
	// Done here, while those nodes are still valid, and the pointer dropped so
	// the spawn case builds cleanly. Must come AFTER the capture above: a
	// destroyed controller has nothing left to read.
	if (g_PlayerController)
	{
		g_PlayerController->destroy();
		g_PlayerController.reset();
	}

	// --- Remember the scene being left --------------------------------------
	// Same flag, same meaning: carrying the player across means this is one
	// continuous run, and a run remembers the levels it has walked out of.
	// Starting fresh means a new run, which forgets them — that is what makes
	// loadFresh() a real chapter break and not just a stripped player.
	//
	// Before closeScene(), while the entities still exist to be serialized.
	if (carryPlayerState)
		snapshotCurrentScene();
	else
		clearVisitedScenes();

	Engine::Get()->openScene();
	importScene(file);
}

void WorldManager::queueSceneSave(const std::string& file)
{
	m_pendingSaveFile = file;
}

void WorldManager::queueSceneLoad(const std::string& file, bool carryPlayerState,
    const std::string& spawnTarget)
{
	if (file.empty())
		return;

	// Checked BEFORE anything is torn down. loadScene() destroys the player
	// controller and clears the scene and only then asks importScene() to mount
	// the pak, so a zone pointing at a scene that is not there used to leave an
	// empty world with no player and no way out of it -- the same dead end a
	// missing editor scratch pak produced. Refusing to queue leaves the level
	// the player is standing in exactly as it was.
	if (!boost::filesystem::exists(file))
	{
		spdlog::error("WorldManager::queueSceneLoad: '{}' does not exist — transition refused, "
		              "the current scene is untouched", file);
		return;
	}

	// First request wins. Two overlapping zones in one doorway, or a zone that
	// also fires a script relay, must not queue two levels — and the second
	// would silently replace the first's carry-over flag too.
	if (!m_pendingLoadFile.empty())
	{
		if (m_pendingLoadFile != file)
			spdlog::warn("WorldManager::queueSceneLoad: '{}' already queued this frame — '{}' ignored",
			    m_pendingLoadFile, file);
		return;
	}

	m_pendingLoadFile        = file;
	m_pendingLoadCarryPlayer = carryPlayerState;
	m_pendingLoadSpawnTarget = spawnTarget;
}

void WorldManager::runPendingSceneLoad()
{
	if (m_pendingLoadFile.empty())
		return;

	// Taken by value and cleared BEFORE the load: importScene() runs entity
	// init() hooks, and a script that queues another load from one of those is
	// asking for the NEXT transition, not for this one to be re-run.
	const std::string file   = m_pendingLoadFile;
	const bool        carry  = m_pendingLoadCarryPlayer;
	const std::string target = m_pendingLoadSpawnTarget;

	m_pendingLoadFile.clear();
	m_pendingLoadCarryPlayer = true;
	m_pendingLoadSpawnTarget.clear();

	spdlog::info("WorldManager: scene transition to '{}' (player state {}, entry {})",
	    file, carry ? "carried" : "reset", target.empty() ? "default" : target);

	loadScene(file, carry, target);
}

bool WorldManager::takePendingPlayerState(PlayerSaveState& out, bool* fromSaveFile)
{
	if (!m_hasPendingPlayerState)
		return false;

	out = m_pendingPlayerState;

	if (fromSaveFile)
		*fromSaveFile = m_pendingPlayerStateFromSave;

	// One-shot. Cleared here rather than by the caller so two consumers cannot
	// both apply the same sidecar — and so a load that finds no player.sav
	// leaves the player exactly as they were rather than resetting them.
	m_hasPendingPlayerState = false;

	return true;
}

void WorldManager::importScene(const std::string& file)
{
	const bool isZip = file.size() >= 4 &&
	                   file.compare(file.size() - 4, 4, ".pak") == 0;

	if (isZip)
	{
		auto* smgr   = RenderManager::Get()->sceneManager();
		auto* driver = RenderManager::Get()->driver();
		auto* fs     = smgr->getFileSystem();

		// Mount the zip — all IFileSystem reads now look inside it transparently
		if (!fs->addFileArchive(file.c_str(), /*ignoreCase=*/true, /*ignorePaths=*/true, irr::io::EFAT_ZIP))
		{
			spdlog::error("WorldManager::importScene: failed to mount zip '{}'", file);
			return;
		}

		// --- Base map ------------------------------------------------------
		// A SAVE pak carries only what changed (scene.scn, player.sav,
		// constraints.sav) and names the map that owns the rest. Mount that map
		// UNDERNEATH this one: CFileSystem::createAndOpenFile walks the archive
		// list front to back and takes the first hit, so the save — mounted
		// first, above — wins for every member it has, and brushes, lightmaps,
		// props and the navmesh fall through to the base.
		//
		// A pak with no manifest carries everything itself and mounts nothing
		// extra, so every level and every save written before this existed
		// loads on exactly the path it always did.
		int  archivesMounted = 1;

		// A pak with no manifest is either an authored MAP or a save written
		// before the split, and the two must not be treated alike. Only a map
		// may become a base: chaining a save onto another save would make the
		// new one depend on a file the checkpoint rotation is free to
		// overwrite, and the geometry would change under it. A legacy save is
		// self-contained, so it renders fine as its own base — it just must
		// not be RECORDED as one, which leaves the base empty and makes the
		// next save a full pak again. player.sav is what tells them apart:
		// exportScene refuses to write one in editor mode, so no map has it.
		bool carriesPlayerSave = false;
		{
			irr::io::IReadFile* probe = fs->createAndOpenFile("player.sav");
			carriesPlayerSave = probe != nullptr;
			if (probe) probe->drop();

			// Corrected below if a manifest names a real base map — a NEW save
			// has a player.sav too, and its manifest is what distinguishes it
			// from a legacy one.
			m_currentSceneBase = carriesPlayerSave ? std::string() : file;
		}

		bool baseFromManifest = false;

		if (irr::io::IReadFile* manifestFile = fs->createAndOpenFile("manifest.sav"))
		{
			std::string manifestBuf(static_cast<size_t>(manifestFile->getSize()), '\0');
			manifestFile->read(&manifestBuf[0], static_cast<irr::u32>(manifestBuf.size()));
			manifestFile->drop();

			SaveManifest manifest;
			bool manifestOk = false;

			try
			{
				std::istringstream iss(manifestBuf);
				cereal::XMLInputArchive ar(iss);
				ar(manifest);
				manifestOk = true;
			}
			catch (std::exception& ex)
			{
				spdlog::error("WorldManager::importScene: manifest.sav in '{}' could not be read ({}) — "
				              "the save cannot find its level", file, ex.what());
			}

			if (manifestOk && manifest.version > SaveManifest::CURRENT_VERSION)
			{
				spdlog::error("WorldManager::importScene: '{}' was written by a newer build "
				              "(manifest version {}, this build reads {}) — refusing to guess at it",
				    file, manifest.version, SaveManifest::CURRENT_VERSION);
				manifestOk = false;
			}

			if (manifestOk && !manifest.baseMap.empty())
			{
				// Warned, never refused: a designer who re-saves a level wants
				// to know their old saves no longer match it, not to be locked
				// out of them.
				boost::system::error_code ec;
				const auto sizeNow  = static_cast<long long>(boost::filesystem::file_size(manifest.baseMap, ec));
				const auto mtimeNow = ec ? 0LL
				    : static_cast<long long>(boost::filesystem::last_write_time(manifest.baseMap, ec));

				if (!ec && manifest.baseSize != 0
				    && (sizeNow != manifest.baseSize || mtimeNow != manifest.baseMTime))
				{
					spdlog::warn("WorldManager::importScene: base map '{}' has changed since '{}' was saved "
					             "(was {} bytes @ {}, now {} @ {}) — geometry may not match the save",
					    manifest.baseMap, file, manifest.baseSize, manifest.baseMTime, sizeNow, mtimeNow);
				}

				if (fs->addFileArchive(manifest.baseMap.c_str(), /*ignoreCase=*/true,
				        /*ignorePaths=*/true, irr::io::EFAT_ZIP))
				{
					++archivesMounted;
					m_currentSceneBase = manifest.baseMap;

					baseFromManifest = true;

					spdlog::info("WorldManager::importScene: '{}' is a save over base map '{}'",
					    file, manifest.baseMap);

					// The other scenes this run had been through. REPLACES
					// whatever the live run was holding: loading a save means
					// taking on that save's whole world, not merging it with
					// the one being abandoned.
					m_visitedScenes.clear();

					for (size_t i = 0; i < manifest.visitedScenes.size(); ++i)
					{
						const std::string scnName = "visited_" + std::to_string(i) + ".scn";
						const std::string conName = "visited_" + std::to_string(i) + ".con";

						VisitedScene restored;

						if (irr::io::IReadFile* vf = fs->createAndOpenFile(scnName.c_str()))
						{
							restored.sceneData.resize(static_cast<size_t>(vf->getSize()), '\0');
							vf->read(&restored.sceneData[0], static_cast<irr::u32>(restored.sceneData.size()));
							vf->drop();
						}
						else
						{
							spdlog::warn("WorldManager::importScene: '{}' names remembered scene '{}' "
							             "but has no {} — that scene will reset to its authored state",
							    file, manifest.visitedScenes[i], scnName);
							continue;
						}

						if (irr::io::IReadFile* cf = fs->createAndOpenFile(conName.c_str()))
						{
							restored.constraintData.resize(static_cast<size_t>(cf->getSize()), '\0');
							cf->read(&restored.constraintData[0], static_cast<irr::u32>(restored.constraintData.size()));
							cf->drop();
						}

						m_visitedScenes[manifest.visitedScenes[i]] = std::move(restored);
					}

					if (!m_visitedScenes.empty())
						spdlog::info("WorldManager::importScene: '{}' restored {} remembered scene(s)",
						    file, m_visitedScenes.size());
				}
				else
				{
					// The level the save was taken in is gone or unreadable.
					// scene.scn still loads, so the entities come back standing
					// in empty space — loud, rather than a silent empty level.
					spdlog::error("WorldManager::importScene: base map '{}' named by '{}' could not be mounted "
					              "— the level's geometry, lightmaps and navmesh will be MISSING",
					    manifest.baseMap, file);
				}
			}
		}

		// Said once, and only for a pak that really has no base: a save written
		// before the split, or one whose base map could not be mounted.
		if (carriesPlayerSave && !baseFromManifest)
			spdlog::info("WorldManager::importScene: '{}' is a self-contained save with no base map "
			             "— saves taken from here stay full paks", file);

		// Every exit from here must drop BOTH mounts (the save and, if there was
		// one, its base map) — they are the last entries in the archive list.
		auto unmountAll = [fs, &archivesMounted]()
		{
			for (int i = 0; i < archivesMounted; ++i)
				fs->removeFileArchive(fs->getFileArchiveCount() - 1);
			archivesMounted = 0;
		};

		// --- Walking back into a scene we have already been through ---------
		// Its state was parked in m_visitedScenes when loadScene() left it, and
		// that is what the player expects to find: the NPCs they killed still
		// dead, the door they opened still open. It REPLACES the authored map's
		// scene.scn; the geometry, lightmaps and navmesh still come from the
		// pak, because only the entity state ever changed.
		//
		// Taken OUT of the store as it becomes live, so the store only ever
		// holds scenes that are not loaded and the two copies can never
		// disagree about which is authoritative.
		std::string rememberedScn, rememberedCon;
		bool        haveRemembered = false;
		{
			auto it = m_visitedScenes.find(m_currentSceneBase);
			if (it != m_visitedScenes.end())
			{
				rememberedScn  = std::move(it->second.sceneData);
				rememberedCon  = std::move(it->second.constraintData);
				haveRemembered = !rememberedScn.empty();
				m_visitedScenes.erase(it);

				if (haveRemembered)
					spdlog::info("WorldManager::importScene: returning to '{}' — restoring its remembered state "
					             "({} bytes) instead of the authored map's",
					    m_currentSceneBase, rememberedScn.size());
			}
		}

		// Extract scene.scn from the virtual FS into a temporary file alongside
		// the zip, then load it with the existing deserializeEntity path.
		irr::io::IReadFile* rfile = haveRemembered ? nullptr : fs->createAndOpenFile("scene.scn");
		if (!haveRemembered && !rfile)
		{
			spdlog::error("WorldManager::importScene: 'scene.scn' not found in '{}'", file);
			unmountAll();
			return;
		}

		// Derive a temp path next to the pak (e.g. "content/scene/map.pak" -> "content/scene/map_tmp.scn")
		std::string tmpScn = file.substr(0, file.size() - 4) + "_tmp.scn";
		{
			std::vector<char> buf;

			if (haveRemembered)
			{
				buf.assign(rememberedScn.begin(), rememberedScn.end());
			}
			else
			{
				buf.resize(static_cast<size_t>(rfile->getSize()));
				rfile->read(buf.data(), static_cast<irr::u32>(buf.size()));
				rfile->drop();
			}

			std::ofstream ofs(tmpScn, std::ios::binary);
			if (!ofs)
			{
				spdlog::error("WorldManager::importScene: failed to write temp scene file '{}'", tmpScn);
				unmountAll();
				return;
			}
			ofs.write(buf.data(), static_cast<std::streamsize>(buf.size()));
		}

		// Load CSG brushes BEFORE the entities (plane data is the source of
		// truth; chunk meshes, selectors and collision are recompiled by
		// deserialize -> compileAll).  Mover entities reference brush-compiled
		// meshes through the mesh cache ("brushmover:<name>"), so those cache
		// entries must exist before RenderSystem/PhysicsSystem create the
		// entities' nodes and actors.
		irr::io::IReadFile* brushFile = fs->createAndOpenFile("brushes.xml");
		if (brushFile && BrushManager::Get())
		{
			std::vector<char> brushBuf(static_cast<size_t>(brushFile->getSize()));
			brushFile->read(brushBuf.data(), static_cast<irr::u32>(brushBuf.size()));
			brushFile->drop();

			std::string tmpBrushes = file.substr(0, file.size() - 4) + "_tmp_brushes.xml";
			{
				std::ofstream ofs(tmpBrushes, std::ios::binary);
				ofs.write(brushBuf.data(), static_cast<std::streamsize>(brushBuf.size()));
			}
			{
				std::ifstream ifs(tmpBrushes);
				cereal::XMLInputArchive ar(ifs);
				BrushManager::Get()->deserialize(ar);
			}
			std::remove(tmpBrushes.c_str());

			// Reattach baked chunk lightmaps — must follow deserialize
			// (compileAll has recreated the chunks, clean) while the zip is
			// still mounted so getTexture/createAndOpenFile resolve inside it
			BrushManager::Get()->loadChunkLightmaps(fs, driver);
		}
		else if (brushFile)
		{
			brushFile->drop();
		}

		// Record which id each <entity> node became, for constraints.sav below.
		m_importOrder.clear();
		m_recordImportOrder = true;
		deserializeEntity(tmpScn, _entity_null_value, true);
		m_recordImportOrder = false;
		std::remove(tmpScn.c_str());

		// Apply baked lightmaps — the zip is still mounted so driver->getTexture
		// and fs->createAndOpenFile find the lightmap files transparently
		LightmapBaker::loadLightmaps(fs, driver);

		if (irr::io::IReadFile* probeFile = fs->createAndOpenFile("probes.bin"))
		{
			std::vector<uint8_t> probeBuf(static_cast<size_t>(probeFile->getSize()));
			probeFile->read(probeBuf.data(), static_cast<irr::u32>(probeBuf.size()));
			probeFile->drop();
			ReflectionProbes::get().deserialize(probeBuf);
		}

		// Load static props and their baked lightmaps
		irr::io::IReadFile* propsFile = fs->createAndOpenFile("props.xml");
		if (propsFile && PropManager::Get())
		{
			std::vector<char> propsBuf(static_cast<size_t>(propsFile->getSize()));
			propsFile->read(propsBuf.data(), static_cast<irr::u32>(propsBuf.size()));
			propsFile->drop();

			std::string tmpProps = file.substr(0, file.size() - 4) + "_tmp_props.xml";
			{
				std::ofstream ofs(tmpProps, std::ios::binary);
				ofs.write(propsBuf.data(), static_cast<std::streamsize>(propsBuf.size()));
			}
			{
				std::ifstream ifs(tmpProps);
				cereal::XMLInputArchive ar(ifs);
				PropManager::Get()->deserialize(ar);
			}
			std::remove(tmpProps.c_str());

			PropManager::Get()->loadPropLightmaps(fs, driver);
		}
		else if (propsFile)
		{
			propsFile->drop();
		}

		// (CSG brushes were loaded before the entities — see above)

		// Stage the player sidecar if this pak carries one. A map saved from the
		// editor has none, and its absence is what makes a fresh start of that
		// map behave exactly as it did before any of this existed.
		//
		// STAGED, NOT APPLIED — see hasPendingPlayerState() for why.
		//
		// DELIBERATELY NOT CLEARED HERE any more. loadScene() owns the staging
		// lifecycle: it clears the flag, or pre-stages a carry-over from the
		// outgoing player, before this runs. Clearing it here would throw that
		// carry-over away for exactly the paks that need it — the ones authored
		// in the editor, which have no sidecar of their own. A pak that DOES
		// carry one still wins, because it overwrites below.
		irr::io::IReadFile* saveFile = fs->createAndOpenFile("player.sav");
		if (saveFile)
		{
			std::vector<char> saveBuf(static_cast<size_t>(saveFile->getSize()));
			saveFile->read(saveBuf.data(), static_cast<irr::u32>(saveBuf.size()));
			saveFile->drop();

			std::string tmpSave = file.substr(0, file.size() - 4) + "_tmp_player.sav";
			{
				std::ofstream ofs(tmpSave, std::ios::binary);
				ofs.write(saveBuf.data(), static_cast<std::streamsize>(saveBuf.size()));
			}

			try
			{
				// Read into a LOCAL and assign only on success. Reading straight
				// into m_pendingPlayerState would half-overwrite a staged
				// carry-over if the archive threw part way through, leaving a
				// corrupt state with the flag still set from loadScene().
				PlayerSaveState fromPak;

				std::ifstream ifs(tmpSave);
				cereal::XMLInputArchive ar(ifs);
				ar(fromPak);

				m_pendingPlayerState    = fromPak;
				m_hasPendingPlayerState = true;

				// From the pak's own player.sav, so its position is this run's
				// resume point and is restored.
				m_pendingPlayerStateFromSave = true;
			}
			catch (std::exception& ex)
			{
				spdlog::warn("WorldManager::importScene: player.sav in '{}' could not be read ({}) — starting fresh",
				    file, ex.what());
			}

			std::remove(tmpSave.c_str());
		}

		// Constraints (tool gun, authored, persistent script ones) and
		// player-frozen props, from a game save. Staged like player.sav:
		// applied at the top of the first game-mode tick, once every
		// PhysicsComponent has its actor. An editor-saved map has none, so its
		// authored constraints are built from their recipes; a v2 game save
		// replaces the recipes entirely (ConstraintSave::authoredResolved).
		// A remembered scene brings its own, for the same reason it brings its
		// own entities: the ordinals in it index the remembered scene.scn, not
		// the authored map's, and the two need not agree.
		irr::io::IReadFile* constraintFile = haveRemembered ? nullptr
		                                                    : fs->createAndOpenFile("constraints.sav");
		if (constraintFile || (haveRemembered && !rememberedCon.empty()))
		{
			std::string constraintBuf;

			if (constraintFile)
			{
				constraintBuf.resize(static_cast<size_t>(constraintFile->getSize()), '\0');
				constraintFile->read(&constraintBuf[0], static_cast<irr::u32>(constraintBuf.size()));
				constraintFile->drop();
			}
			else
			{
				constraintBuf = rememberedCon;
			}

			try
			{
				std::istringstream iss(constraintBuf);
				cereal::XMLInputArchive ar(iss);

				ConstraintSave save;
				ar(save);

				ConstraintManager::get().stage(save, m_importOrder);
			}
			catch (std::exception& ex)
			{
				spdlog::warn("WorldManager::importScene: constraints.sav in '{}' could not be read ({}) — skipped",
				    file, ex.what());
			}
		}

		// Load baked navmesh if present
		if (NavigationManager::Get())
		{
			irr::io::IReadFile* navFile = fs->createAndOpenFile("navmesh.nav");
			if (navFile)
			{
				std::vector<uint8_t> navBytes(static_cast<size_t>(navFile->getSize()));
				navFile->read(navBytes.data(), static_cast<irr::u32>(navBytes.size()));
				navFile->drop();
				NavigationManager::Get()->loadNavMesh(navBytes.data(), navBytes.size());
			}
			else
			{
				spdlog::warn("WorldManager::importScene: no navmesh.nav in '{}' — bake one in the editor", file);
			}
		}

		unmountAll();
	}
	else
	{
		// Loose .scn — original behaviour unchanged. No base: a .scn carries no
		// brushes, lightmaps or navmesh for a save to leave out, so a save
		// taken here has to be a full pak. Cleared rather than left alone so it
		// cannot inherit the base of whatever pak was loaded before.
		m_currentSceneBase.clear();

		deserializeEntity(file, _entity_null_value, true);
	}

	// Common post-load steps
	auto &entities = world()->getEntities();
	for (auto &entity : entities)
	{
		auto &descriptor = entity.getComponent<DescriptorComponent>();
		auto &transform  = entity.getComponent<TransformComponent>();

		// DEBUG TODO: Find all parents and assign them their children by name format 'childName childID parentName parentID' no spaces
	}

	RenderManager::Get()->sceneManager()->setAmbientLight(m_currentSceneDescriptor.ambient_light);
	RenderManager::Get()->swapSkyDomeTexture(m_currentSceneDescriptor.skydome_texture);
	RenderManager::Get()->setEnvMap(m_currentSceneDescriptor.envmap_texture);

	RenderManager::Get()->setPostProcessPassEnabled("fxaa", m_currentSceneDescriptor.useFXAA);
	RenderManager::Get()->setBloomEnabled(m_currentSceneDescriptor.useBloom);
	RenderManager::Get()->bloomBrightCallback()->threshold = m_currentSceneDescriptor.bloomThreshold;
	RenderManager::Get()->bloomCompositeCallback()->strength = m_currentSceneDescriptor.bloomStrength;
	RenderManager::Get()->setTonemapEnabled(m_currentSceneDescriptor.useTonemapping);
	RenderManager::Get()->tonemapCallback()->exposure = m_currentSceneDescriptor.tonemapExposure;
	RenderManager::Get()->tonemapCallback()->whitePoint = m_currentSceneDescriptor.tonemapwhitePoint;
	RenderManager::Get()->setSharpenEnabled(m_currentSceneDescriptor.useSharpen);
	RenderManager::Get()->sharpenCallback()->strength = m_currentSceneDescriptor.sharpenStrength;
	RenderManager::Get()->setAutoExposure(m_currentSceneDescriptor.useAutoExposure);
	RenderManager::Get()->setPixelateEnabled(m_currentSceneDescriptor.usePixelate);
	RenderManager::Get()->pixelateCallback()->pixelSize = m_currentSceneDescriptor.pixelateSize;

	{
		auto* cb = RenderManager::Get()->mainShaderCallback();
		cb->fogDensity  = m_currentSceneDescriptor.fogDensity;
		cb->fogStart    = m_currentSceneDescriptor.fogStart;
		cb->fogTarget   = m_currentSceneDescriptor.fogTarget;
		cb->fogColor[0] = m_currentSceneDescriptor.fogColor.r;
		cb->fogColor[1] = m_currentSceneDescriptor.fogColor.g;
		cb->fogColor[2] = m_currentSceneDescriptor.fogColor.b;
	}
	RenderManager::Get()->setColorGradeEnabled(m_currentSceneDescriptor.useColorGrade);
	RenderManager::Get()->colorGradeCallback()->saturation    = m_currentSceneDescriptor.cgSaturation;
	RenderManager::Get()->colorGradeCallback()->brightness    = m_currentSceneDescriptor.cgBrightness;
	RenderManager::Get()->colorGradeCallback()->colorTint[0]  = m_currentSceneDescriptor.cgTintR;
	RenderManager::Get()->colorGradeCallback()->colorTint[1]  = m_currentSceneDescriptor.cgTintG;
	RenderManager::Get()->colorGradeCallback()->colorTint[2]  = m_currentSceneDescriptor.cgTintB;
	RenderManager::Get()->setPosterizeEnabled(m_currentSceneDescriptor.usePosterize);
	RenderManager::Get()->posterizeCallback()->levels   = m_currentSceneDescriptor.posterizeLevels;
	RenderManager::Get()->posterizeCallback()->strength = m_currentSceneDescriptor.posterizeStrength;
	RenderManager::Get()->setFilmGrainEnabled(m_currentSceneDescriptor.useFilmGrain);
	RenderManager::Get()->filmGrainCallback()->strength = m_currentSceneDescriptor.filmGrainStrength;

	RenderManager::Get()->setSSAOEnabled(m_currentSceneDescriptor.useSSAO);
	if (auto* ssao = RenderManager::Get()->ssaoGenCallback())
	{
		ssao->radius    = m_currentSceneDescriptor.ssaoRadius;
		ssao->intensity = m_currentSceneDescriptor.ssaoIntensity;
	}

	if (PropManager::Get() && !Engine::Get()->isEditorMode())
		PropManager::Get()->setVegetationBatched(true);

	m_scriptSystem.logCompileStats(file);

	// Report and forget the suppressed binding errors of the scene just left,
	// so the new one logs its own first occurrence of each. See ScriptExceptions.h.
	clearScriptIdErrorLog();

	g_currentScene = Utility::FilenameFromPath(file);
}

// The live scene's entities, in the form scene.scn stores them. Shared by
// exportScene() and snapshotCurrentScene() so a scene written to disk and a
// scene parked in memory are byte-identical.
std::string WorldManager::serializeSceneEntities()
{
	std::ostringstream scnStream;
	{
		XMLOutputArchive archive(scnStream);
		try
		{
			archive.setNextName("scene");
			archive.startNode();
			archive(m_currentSceneDescriptor);
			archive.finishNode();
		}
		catch (Exception& ex)
		{
			spdlog::warn("Failed to serialize scene data {0}", ex.what());
		}

		for (auto e : m_gameWorld.getEntities())
			serializeEntity(e, archive, true);
	}
	return scnStream.str();
}

// The live scene's constraints, in the form constraints.sav stores them.
//
// Entities are named by their ORDINAL among the <entity> nodes that
// serializeSceneEntities() writes, because entity ids are not saved — so this
// walk must apply the same skip rule serializeEntity() does, and the two must
// always be called as a pair.
std::string WorldManager::serializeConstraints(size_t* outCount)
{
	std::unordered_map<entityid, int> ordinals;
	int ordinal = 0;
	for (auto e : m_gameWorld.getEntities())
	{
		if (!e.hasComponent<DescriptorComponent>())
			continue;
		const auto& descriptor = e.getComponent<DescriptorComponent>();
		if (!descriptor.isSerializable)
			continue;
		ordinals[descriptor.id] = ordinal++;
	}

	ConstraintSave constraintSave;
	ConstraintManager::get().capture(constraintSave, [&ordinals](entityid id)
	{
		auto it = ordinals.find(id);
		return it == ordinals.end() ? -1 : it->second;
	});

	if (outCount)
		*outCount = constraintSave.constraints.size();

	std::ostringstream constraintStream;
	{
		cereal::XMLOutputArchive ar(constraintStream);
		ar(constraintSave);
	}
	return constraintStream.str();
}

// Park the live scene's state so walking back into it later restores it rather
// than resetting it to the authored map. Called by loadScene() while the
// entities are still alive, before closeScene() takes them.
void WorldManager::snapshotCurrentScene()
{
	// Nothing to key it by: a scene with no base map (a loose .scn, or a
	// legacy self-contained save) cannot be walked back into by path.
	if (m_currentSceneBase.empty())
		return;

	// Editor-authored content is not a run. Snapshotting here would let an
	// editor session's dummy state follow the next game into the level.
	if (Engine::Get()->isEditorMode())
		return;

	VisitedScene snapshot;
	snapshot.sceneData      = serializeSceneEntities();
	snapshot.constraintData = serializeConstraints();

	const size_t bytes = snapshot.sceneData.size() + snapshot.constraintData.size();

	m_visitedScenes[m_currentSceneBase] = std::move(snapshot);

	spdlog::info("WorldManager: remembered scene '{}' ({} bytes raw); {} scene(s) held",
	    m_currentSceneBase, bytes, m_visitedScenes.size());
}

void WorldManager::clearVisitedScenes()
{
	if (!m_visitedScenes.empty())
		spdlog::info("WorldManager: forgetting {} remembered scene(s)", m_visitedScenes.size());

	m_visitedScenes.clear();
}

bool WorldManager::exportScene(const std::string& file)
{
	const bool isZip = file.size() >= 4 &&
	                   file.compare(file.size() - 4, 4, ".pak") == 0;

	if (!isZip)
	{
		// ---- Loose .scn — original behaviour unchanged ----
		std::ofstream ofs_entity(file);
		XMLOutputArchive archive(ofs_entity);

		try
		{
			archive.setNextName("scene");
			archive.startNode();
			archive(m_currentSceneDescriptor);
			archive.finishNode();
		}
		catch (Exception& ex)
		{
			spdlog::warn("Failed to serialize scene data {0}", ex.what());
		}

		for (auto e : m_gameWorld.getEntities())
			serializeEntity(e, archive, true);

		return ofs_entity.good();
	}

	// ---- .pak path — bundle scene XML + baked lightmaps ----
	const auto exportStart = std::chrono::steady_clock::now();
	auto* driver = RenderManager::Get()->driver();

	// Temp directory for PNG encoding (same folder as the zip)
	std::string tempDir = ".";
	{
		const auto slash = file.find_last_of("/\\");
		if (slash != std::string::npos)
			tempDir = file.substr(0, slash);

		// miniz will not make the folder. content/scene/editor holds only the
		// editor's scratch paks, so it is easily tidied away.
		boost::system::error_code ec;
		boost::filesystem::create_directories(tempDir, ec);
		if (ec)
			spdlog::error("WorldManager::exportScene: cannot create folder '{}': {}", tempDir, ec.message());
	}

	// 1. Serialize scene XML to memory
	const std::string scnData = serializeSceneEntities();

	// --- Map or save? --------------------------------------------------------
	// A SAVE writes only what can differ from the authored level — scene.scn,
	// player.sav, constraints.sav — plus a manifest naming the map that owns
	// the rest. Everything below gated on !asSaveGame is immutable at runtime
	// and is already sitting in that map: re-bundling it made every checkpoint
	// a full copy of the level (1.59 MB for hollowmere_pinewood, of which
	// 2.5 KB was the part that had actually changed), and would have made a
	// multi-scene save N copies of N levels.
	//
	// The test is the same one that already decides whether to write
	// player.sav: in the editor you are authoring a map, in game you are saving
	// a game. An empty base means nothing was imported from a pak and there
	// would be nothing for a delta to resolve against, so that writes a full
	// map too.
	const bool asSaveGame = !Engine::Get()->isEditorMode() && !m_currentSceneBase.empty();

	if (asSaveGame)
		spdlog::info("WorldManager::exportScene: '{}' is a save over base map '{}'", file, m_currentSceneBase);

	// 2. Collect lightmap buffers from all baked entities
	std::vector<LightmapBaker::LightmapFiles> lightmapFiles;
	if (!asSaveGame)
		lightmapFiles = LightmapBaker::collectLightmapFiles(driver, tempDir);

	// 3. Collect navmesh bytes (empty if not yet baked)
	std::vector<uint8_t> navBytes;
	if (!asSaveGame && NavigationManager::Get() && NavigationManager::Get()->isNavMeshBuilt())
		navBytes = NavigationManager::Get()->serializeNavMesh();

	// 4. Write zip with miniz
	mz_zip_archive zip = {};
	if (!mz_zip_writer_init_file(&zip, file.c_str(), 0))
	{
		spdlog::error("WorldManager::exportScene: failed to create zip '{}'", file);
		return false;
	}

	mz_zip_writer_add_mem(&zip, "scene.scn",
	    scnData.data(), scnData.size(), MZ_DEFAULT_COMPRESSION);

	// PNGs are stored, not deflated: they are already compressed, and a second
	// pass costs time to save about 1%.
	for (auto& lm : lightmapFiles)
	{
		const std::string pngName    = "lightmap_" + std::to_string(lm.id) + ".png";
		const std::string uvmeshName = "lightmap_" + std::to_string(lm.id) + ".uvmesh";

		mz_zip_writer_add_mem(&zip, pngName.c_str(),
		    lm.pngBytes.data(), lm.pngBytes.size(), MZ_NO_COMPRESSION);
		mz_zip_writer_add_mem(&zip, uvmeshName.c_str(),
		    lm.uvmeshBytes.data(), lm.uvmeshBytes.size(), MZ_DEFAULT_COMPRESSION);
	}

	if (!navBytes.empty())
	{
		mz_zip_writer_add_mem(&zip, "navmesh.nav",
		    navBytes.data(), navBytes.size(), MZ_DEFAULT_COMPRESSION);
	}

	// Baked reflection probes (map only, like the lightmaps they were baked with)
	if (!asSaveGame)
	{
		const std::vector<uint8_t> probeBytes = ReflectionProbes::get().serialize();
		if (!probeBytes.empty())
			mz_zip_writer_add_mem(&zip, "probes.bin",
			    probeBytes.data(), probeBytes.size(), MZ_DEFAULT_COMPRESSION);
	}

	// 4. Serialize static props + their lightmaps (map only — see asSaveGame)
	size_t propCount = 0;
	if (!asSaveGame && PropManager::Get() && !PropManager::Get()->getAllProps().empty())
	{
		std::ostringstream propsStream;
		{
			cereal::XMLOutputArchive ar(propsStream);
			PropManager::Get()->serialize(ar);
		}
		const std::string propsData = propsStream.str();
		mz_zip_writer_add_mem(&zip, "props.xml",
		    propsData.data(), propsData.size(), MZ_DEFAULT_COMPRESSION);

		auto propLightmapFiles = PropManager::Get()->collectPropLightmapFiles(driver, tempDir);
		for (auto& plm : propLightmapFiles)
		{
			const std::string pngName    = "prop_lightmap_" + std::to_string(plm.propId) + ".png";
			const std::string uvmeshName = "prop_lightmap_" + std::to_string(plm.propId) + ".uvmesh";
			mz_zip_writer_add_mem(&zip, pngName.c_str(),
			    plm.pngBytes.data(), plm.pngBytes.size(), MZ_NO_COMPRESSION);
			mz_zip_writer_add_mem(&zip, uvmeshName.c_str(),
			    plm.uvmeshBytes.data(), plm.uvmeshBytes.size(), MZ_DEFAULT_COMPRESSION);
		}
		propCount = PropManager::Get()->getAllProps().size();
	}

	// 5. Serialize CSG brushes (plane data only — meshes are derived caches)
	//    plus any baked chunk lightmaps, keyed by chunk key (deterministic
	//    across save/load for the same brush set and cell size)
	size_t brushCount = 0;
	size_t brushLightmapCount = 0;
	if (!asSaveGame && BrushManager::Get() && !BrushManager::Get()->getAllBrushes().empty())
	{
		std::ostringstream brushStream;
		{
			cereal::XMLOutputArchive ar(brushStream);
			BrushManager::Get()->serialize(ar);
		}
		const std::string brushData = brushStream.str();
		mz_zip_writer_add_mem(&zip, "brushes.xml",
		    brushData.data(), brushData.size(), MZ_DEFAULT_COMPRESSION);
		brushCount = BrushManager::Get()->getAllBrushes().size();

		auto brushLightmapFiles = BrushManager::Get()->collectChunkLightmapFiles(driver, tempDir);
		for (auto& blm : brushLightmapFiles)
		{
			const std::string pngName    = "brush_lightmap_" + std::to_string(blm.chunkKey) + ".png";
			const std::string uvmeshName = "brush_lightmap_" + std::to_string(blm.chunkKey) + ".uvmesh";
			mz_zip_writer_add_mem(&zip, pngName.c_str(),
			    blm.pngBytes.data(), blm.pngBytes.size(), MZ_NO_COMPRESSION);
			mz_zip_writer_add_mem(&zip, uvmeshName.c_str(),
			    blm.uvmeshBytes.data(), blm.uvmeshBytes.size(), MZ_DEFAULT_COMPRESSION);
		}
		brushLightmapCount = brushLightmapFiles.size();
	}

	// 5b. The save manifest — which map owns the geometry this save leaves out,
	//     and what that map looked like at the time. Written LAST of the
	//     immutable-vs-mutable split so a reader that finds it knows every
	//     omission above was deliberate.
	if (asSaveGame)
	{
		SaveManifest manifest;
		manifest.baseMap = m_currentSceneBase;

		// Every scene this run has been through and left, as flat indexed
		// members. The LIVE scene is not among them — it is scene.scn above.
		{
			int index = 0;
			for (const auto& entry : m_visitedScenes)
			{
				const std::string scnName = "visited_" + std::to_string(index) + ".scn";
				mz_zip_writer_add_mem(&zip, scnName.c_str(),
				    entry.second.sceneData.data(), entry.second.sceneData.size(), MZ_DEFAULT_COMPRESSION);

				if (!entry.second.constraintData.empty())
				{
					const std::string conName = "visited_" + std::to_string(index) + ".con";
					mz_zip_writer_add_mem(&zip, conName.c_str(),
					    entry.second.constraintData.data(), entry.second.constraintData.size(),
					    MZ_DEFAULT_COMPRESSION);
				}

				manifest.visitedScenes.push_back(entry.first);
				++index;
			}
		}

		boost::system::error_code ec;
		manifest.baseSize = static_cast<long long>(boost::filesystem::file_size(m_currentSceneBase, ec));
		if (ec) manifest.baseSize = 0;

		boost::system::error_code ec2;
		manifest.baseMTime = static_cast<long long>(boost::filesystem::last_write_time(m_currentSceneBase, ec2));
		if (ec2) manifest.baseMTime = 0;

		std::ostringstream manifestStream;
		{
			cereal::XMLOutputArchive ar(manifestStream);
			ar(manifest);
		}
		const std::string manifestData = manifestStream.str();

		mz_zip_writer_add_mem(&zip, "manifest.sav",
		    manifestData.data(), manifestData.size(), MZ_DEFAULT_COMPRESSION);
	}

	// 6. The player sidecar — health, reserve ammunition, which weapons are
	//    carried and what is in each of them.
	//
	//    GAME MODE ONLY. An editor map save must never bake the editor's dummy
	//    player inventory into the level, or every fresh start of that map would
	//    hand the player whatever happened to be in hand when it was saved.
	bool wrotePlayerState = false;
	std::string playerData;

	if (!Engine::Get()->isEditorMode() && g_PlayerController)
	{
		PlayerSaveState state;

		if (g_PlayerController->capturePlayerState(state))
		{
			std::ostringstream playerStream;
			{
				cereal::XMLOutputArchive ar(playerStream);
				ar(state);
			}
			playerData = playerStream.str();

			mz_zip_writer_add_mem(&zip, "player.sav",
			    playerData.data(), playerData.size(), MZ_DEFAULT_COMPRESSION);

			wrotePlayerState = true;
		}
	}

	// 7. Constraints and player-frozen props. GAME MODE ONLY, for the same
	//    reason as player.sav. Entities are named by their ordinal among the
	//    <entity> nodes written to scene.scn above; this walk must apply the
	//    same skip rule as serializeEntity().
	size_t constraintCount = 0;

	std::string constraintData;

	if (!Engine::Get()->isEditorMode())
	{
		// ALWAYS written in game mode, even when empty. Do not "optimise" this
		// back to skipping an empty file: the file's presence (with
		// authoredResolved set) is what says "every authored constraint is
		// accounted for". Without it, a save whose only authored weld had
		// broken would load the recipe from scene.scn and resurrect the weld.
		constraintData = serializeConstraints(&constraintCount);

		mz_zip_writer_add_mem(&zip, "constraints.sav",
		    constraintData.data(), constraintData.size(), MZ_DEFAULT_COMPRESSION);
	}

	const bool written = mz_zip_writer_finalize_archive(&zip) != 0;
	if (!written)
		spdlog::error("WorldManager::exportScene: failed to finalise zip '{}'", file);

	mz_zip_writer_end(&zip);

	// Logged so a scripted run can read the size back: a save that has grown a
	// brushes.xml is a save that has silently become a full level copy again.
	long long writtenBytes = 0;
	{
		boost::system::error_code ec;
		writtenBytes = static_cast<long long>(boost::filesystem::file_size(file, ec));
		if (ec) writtenBytes = -1;
	}

	spdlog::info("WorldManager::exportScene: {} '{}' ({} bytes; {} lightmap(s), {} prop(s), {} brush(es), {} brush lightmap(s), navmesh: {}, player: {}, constraints: {}) in {} ms",
	    asSaveGame ? "save over '" + m_currentSceneBase + "' ->" : "map", file, writtenBytes,
	    lightmapFiles.size(), propCount, brushCount, brushLightmapCount,
	    navBytes.empty() ? "no" : "yes", wrotePlayerState ? "yes" : "no", constraintCount,
	    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - exportStart).count());

	if (asSaveGame && !m_visitedScenes.empty())
		spdlog::info("WorldManager::exportScene: '{}' also carries {} remembered scene(s)",
		    file, m_visitedScenes.size());

	return written;
}

bool WorldManager::getCVarExists(const std::string& name)
{
    for (auto &cvar : m_globalCVarList) {
        if (cvar.name == name) {
            return true;
        }
    }

    return false;
}

std::string WorldManager::getCVarValue(const std::string& name)
{
    for (auto &cvar : m_globalCVarList) {
        if (cvar.name == name) {
            return cvar.value;
        }
    }

    return std::string();
}

void WorldManager::setCVar(const std::string& name, const std::string& value)
{
    for (auto &cvar : m_globalCVarList) {
        if (cvar.name == name) {
            cvar.value = value;
            return;
        }
    }

    m_globalCVarList.emplace_back(GlobalCVar(name, value));
}

void WorldManager::removeCVar(const std::string& name)
{
    for (auto i = 0U; i < m_globalCVarList.size(); i++) {
        if (m_globalCVarList[i].name == name) {
            m_globalCVarList.erase(m_globalCVarList.begin() + i);
        }
    }
}

void WorldManager::clearCVars()
{
    vector<GlobalCVar>().swap(m_globalCVarList);
}
