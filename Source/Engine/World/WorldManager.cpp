#include "Engine/World/WorldManager.h"

#include "Engine/Brush/BrushManager.h"
#include "Engine/Script/Bindings.h"
#include "Engine/Navigation/NavigationManager.h"
#include "Engine/Navigation/CrowdManager.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Renderer/Lightmapper/LightmapBaker.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/Particle/ParticleManager.h"
#include "Engine/Prop/PropManager.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Engine/Physics/Cloth/ClothManager.h"

#include <string>
#include <fstream>
#include <sstream>
#include <cstdio>   // std::remove
#include <unordered_map>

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
#include "Game/Behavior/Classes/MountedGunBehavior.h"
#include "Game/Behavior/Classes/MeleeZombieBehavior.h"
#include "Game/Behavior/Classes/SuicideBomberBehavior.h"
#include "Game/Behavior/Classes/RiflemanBehavior.h"
#include "Game/Behavior/Classes/SkeletonBehavior.h"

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
    BehaviorFactory::Get().registerBehavior("MeleeZombie",
        [] { return std::make_unique<MeleeZombieBehavior>(); });
    BehaviorFactory::Get().registerBehavior("SuicideBomber",
        [] { return std::make_unique<SuicideBomberBehavior>(); });
    BehaviorFactory::Get().registerBehavior("Rifleman",
        [] { return std::make_unique<RiflemanBehavior>(); });
    BehaviorFactory::Get().registerBehavior("Skeleton",
        [] { return std::make_unique<SkeletonBehavior>(); });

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
    for (auto id : m_killedEntityIDQueue)
    {
        auto& ent = m_managerSystem.getEntityByID(id);
        if (ent.isValid()) { m_gameWorld.killEntity(ent); }
    }
    m_killedEntityIDQueue.clear();

    m_gameWorld.refresh();

    for (auto desc : m_entitySpawnQueue)
    {
        this->deserializeEntity(desc.file, desc.id, desc.preserve_transform, desc.name, 
            desc.position, desc.rotation, desc.scale);
    }
    m_entitySpawnQueue.clear();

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

bool WorldManager::killEntityByName(const std::string& name)
{
    auto &ent = m_managerSystem.getEntityByName(name);

    if (ent.isValid()) {

        m_killedEntityIDQueue.emplace_back(ent.getComponent<DescriptorComponent>().id);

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
        auto &ent = m_managerSystem.getEntityByID(id);

        if (ent.isValid()) {

            m_killedEntityIDQueue.emplace_back(id);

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

    // Clears any remaining physx actors, mainly trimeshes
    // DEBUG
    //PhysicsManager::Get()->destroyScene();

    m_entityIDArray.fill(false);

    if (PropManager::Get())
        PropManager::Get()->clearAll();

    if (BrushManager::Get())
        BrushManager::Get()->clearAll();

    // A navmesh belongs to the scene that baked it — otherwise a scene with
    // no navmesh.nav inherits the previous one and reports a false "Baked"
    if (NavigationManager::Get())
        NavigationManager::Get()->destroyNavMesh();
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

void WorldManager::loadScene(const std::string& file)
{
	Engine::Get()->clearScene();
	PhysicsManager::Get()->createScene();
	importScene(file);
}

void WorldManager::queueSceneSave(const std::string& file)
{
	m_pendingSaveFile = file;
}

bool WorldManager::takePendingPlayerState(PlayerSaveState& out)
{
	if (!m_hasPendingPlayerState)
		return false;

	out = m_pendingPlayerState;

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

		// Extract scene.scn from the virtual FS into a temporary file alongside
		// the zip, then load it with the existing deserializeEntity path.
		irr::io::IReadFile* rfile = fs->createAndOpenFile("scene.scn");
		if (!rfile)
		{
			spdlog::error("WorldManager::importScene: 'scene.scn' not found in '{}'", file);
			fs->removeFileArchive(fs->getFileArchiveCount() - 1);
			return;
		}

		// Derive a temp path next to the pak (e.g. "content/scene/map.pak" -> "content/scene/map_tmp.scn")
		std::string tmpScn = file.substr(0, file.size() - 4) + "_tmp.scn";
		{
			std::vector<char> buf(static_cast<size_t>(rfile->getSize()));
			rfile->read(buf.data(), static_cast<irr::u32>(buf.size()));
			rfile->drop();

			std::ofstream ofs(tmpScn, std::ios::binary);
			if (!ofs)
			{
				spdlog::error("WorldManager::importScene: failed to write temp scene file '{}'", tmpScn);
				fs->removeFileArchive(fs->getFileArchiveCount() - 1);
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
		m_hasPendingPlayerState = false;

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
				std::ifstream ifs(tmpSave);
				cereal::XMLInputArchive ar(ifs);
				ar(m_pendingPlayerState);

				m_hasPendingPlayerState = true;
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
		irr::io::IReadFile* constraintFile = fs->createAndOpenFile("constraints.sav");
		if (constraintFile)
		{
			std::string constraintBuf(static_cast<size_t>(constraintFile->getSize()), '\0');
			constraintFile->read(&constraintBuf[0], static_cast<irr::u32>(constraintBuf.size()));
			constraintFile->drop();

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

		fs->removeFileArchive(fs->getFileArchiveCount() - 1);
	}
	else
	{
		// Loose .scn — original behaviour unchanged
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

	g_currentScene = Utility::FilenameFromPath(file);
}

void WorldManager::exportScene(const std::string& file)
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

		return;
	}

	// ---- .pak path — bundle scene XML + baked lightmaps ----
	auto* driver = RenderManager::Get()->driver();

	// Temp directory for PNG encoding (same folder as the zip)
	std::string tempDir = ".";
	{
		const auto slash = file.find_last_of("/\\");
		if (slash != std::string::npos)
			tempDir = file.substr(0, slash);
	}

	// 1. Serialize scene XML to memory (archive must be destroyed before str())
	std::string scnData;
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
		scnData = scnStream.str();
	}

	// 2. Collect lightmap buffers from all baked entities
	auto lightmapFiles = LightmapBaker::collectLightmapFiles(driver, tempDir);

	// 3. Collect navmesh bytes (empty if not yet baked)
	std::vector<uint8_t> navBytes;
	if (NavigationManager::Get() && NavigationManager::Get()->isNavMeshBuilt())
		navBytes = NavigationManager::Get()->serializeNavMesh();

	// 4. Write zip with miniz
	mz_zip_archive zip = {};
	if (!mz_zip_writer_init_file(&zip, file.c_str(), 0))
	{
		spdlog::error("WorldManager::exportScene: failed to create zip '{}'", file);
		return;
	}

	mz_zip_writer_add_mem(&zip, "scene.scn",
	    scnData.data(), scnData.size(), MZ_DEFAULT_COMPRESSION);

	for (auto& lm : lightmapFiles)
	{
		const std::string pngName    = "lightmap_" + std::to_string(lm.id) + ".png";
		const std::string uvmeshName = "lightmap_" + std::to_string(lm.id) + ".uvmesh";

		mz_zip_writer_add_mem(&zip, pngName.c_str(),
		    lm.pngBytes.data(), lm.pngBytes.size(), MZ_DEFAULT_COMPRESSION);
		mz_zip_writer_add_mem(&zip, uvmeshName.c_str(),
		    lm.uvmeshBytes.data(), lm.uvmeshBytes.size(), MZ_DEFAULT_COMPRESSION);
	}

	if (!navBytes.empty())
	{
		mz_zip_writer_add_mem(&zip, "navmesh.nav",
		    navBytes.data(), navBytes.size(), MZ_DEFAULT_COMPRESSION);
	}

	// 4. Serialize static props + their lightmaps
	size_t propCount = 0;
	if (PropManager::Get() && !PropManager::Get()->getAllProps().empty())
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
			    plm.pngBytes.data(), plm.pngBytes.size(), MZ_DEFAULT_COMPRESSION);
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
	if (BrushManager::Get() && !BrushManager::Get()->getAllBrushes().empty())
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
			    blm.pngBytes.data(), blm.pngBytes.size(), MZ_DEFAULT_COMPRESSION);
			mz_zip_writer_add_mem(&zip, uvmeshName.c_str(),
			    blm.uvmeshBytes.data(), blm.uvmeshBytes.size(), MZ_DEFAULT_COMPRESSION);
		}
		brushLightmapCount = brushLightmapFiles.size();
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

	if (!Engine::Get()->isEditorMode())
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

		// ALWAYS written in game mode, even when empty. Do not "optimise" this
		// back to skipping an empty file: the file's presence (with
		// authoredResolved set) is what says "every authored constraint is
		// accounted for". Without it, a save whose only authored weld had
		// broken would load the recipe from scene.scn and resurrect the weld.
		{
			std::ostringstream constraintStream;
			{
				cereal::XMLOutputArchive ar(constraintStream);
				ar(constraintSave);
			}
			const std::string constraintData = constraintStream.str();

			mz_zip_writer_add_mem(&zip, "constraints.sav",
			    constraintData.data(), constraintData.size(), MZ_DEFAULT_COMPRESSION);

			constraintCount = constraintSave.constraints.size();
		}
	}

	if (!mz_zip_writer_finalize_archive(&zip))
		spdlog::error("WorldManager::exportScene: failed to finalise zip '{}'", file);

	mz_zip_writer_end(&zip);

	spdlog::info("WorldManager::exportScene: saved '{}' ({} lightmap(s), {} prop(s), {} brush(es), {} brush lightmap(s), navmesh: {}, player: {}, constraints: {})",
	    file, lightmapFiles.size(), propCount, brushCount, brushLightmapCount,
	    navBytes.empty() ? "no" : "yes", wrotePlayerState ? "yes" : "no", constraintCount);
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
