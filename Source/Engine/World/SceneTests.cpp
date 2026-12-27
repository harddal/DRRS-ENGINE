#include "Engine/World/SceneTests.h"

#include "Engine/Engine.h"
#include "Engine/Renderer/DecalManager.h"
#include "Engine/Resource/FilePaths.h"

namespace
{
	int s_pass = 0;
	int s_fail = 0;

	void check(bool ok, const char* name)
	{
		++(ok ? s_pass : s_fail);
		if (ok) spdlog::info("[scene_test] PASS {}", name);
		else    spdlog::warn("[scene_test] FAIL {}", name);
	}

	const physx::PxActorTypeFlags kBodies =
		physx::PxActorTypeFlag::eRIGID_DYNAMIC | physx::PxActorTypeFlag::eRIGID_STATIC;

	bool levelIsEmpty()
	{
		auto* scene = PhysicsManager::Get()->scene();
		return scene && PhysicsManager::Get()->cct() && scene->getNbActors(kBodies) == 0
			&& WorldManager::Get()->world()->getEntityCount() == 0
			&& !WorldManager::Get()->getCVarExists("scene_test")
			&& RenderManager::Get()->decals()->count() == 0
			&& PropManager::Get()->getAllProps().empty()
			&& BrushManager::Get()->getAllBrushes().empty()
			&& !NavigationManager::Get()->isNavMeshBuilt()
			&& Engine::Get()->getTimeScale() == 1.0f;
	}

	// One of each kind of state that must not reach the next level.
	void dirtyLevel()
	{
		auto* pm = PhysicsManager::Get();
		pm->scene()->addActor(*pm->physics()->createRigidDynamic(physx::PxTransform(physx::PxVec3(0.0f))));

		auto entity = WorldManager::Get()->world()->createEntity();
		entity.activate();
		WorldManager::Get()->world()->refresh();

		WorldManager::Get()->setCVar("scene_test", "1");
		RenderManager::Get()->decals()->spawn(irr::core::vector3df(0.0f, 0.0f, 0.0f),
			irr::core::vector3df(0.0f, 1.0f, 0.0f), 1.0f, "content/texture/color/magenta.png");
		Engine::Get()->setTimeScale(0.5f);
	}

	// An entity that exists at once, the way importScene() makes them.
	anax::Entity makeEntity()
	{
		auto* wm = WorldManager::Get();

		auto entity = wm->world()->createEntity();
		auto& desc  = entity.addComponent<DescriptorComponent>();
		desc.id     = wm->getNewID();
		desc.name   = "scene_test_" + std::to_string(desc.id);
		entity.activate();
		wm->world()->refresh();

		return entity;
	}

	entityid idOf(const anax::Entity& entity) { return entity.getComponent<DescriptorComponent>().id; }

	// The deferred kill and spawn queues. Leaves an empty level.
	void testEntityQueues()
	{
		auto* wm = WorldManager::Get();

		// Ids restart from 0 in a new level, so these two get the same one.
		Engine::Get()->openScene();
		const entityid oldId = idOf(makeEntity());
		wm->killEntityByID(oldId);
		Engine::Get()->openScene();
		auto newcomer = makeEntity();
		const bool sameId = idOf(newcomer) == oldId;
		wm->updateEntityQueues();
		check(sameId && newcomer.isValid(), "a kill queued in one level does not reach the next");

		wm->spawnEntity(_asset_ent("prop/cube"));
		Engine::Get()->openScene();
		wm->updateEntityQueues();
		check(levelIsEmpty(), "a spawn queued in one level does not reach the next");

		auto victim = makeEntity();
		wm->killEntityByID(idOf(victim));
		wm->killEntityByID(idOf(victim));
		wm->killEntityByName(victim.getComponent<DescriptorComponent>().name);
		wm->updateEntityQueues();
		auto first  = makeEntity();
		auto second = makeEntity();
		check(!victim.isValid() && first.isValid() && second.isValid() && idOf(first) != idOf(second)
			&& wm->world()->getEntityCount() == 2, "killing an entity repeatedly in one tick kills it once");

		Engine::Get()->openScene();
	}
}

int SceneTests::run()
{
	s_pass = s_fail = 0;
	Engine* engine = Engine::Get();

	// The first open below only proves something if it replaces a real level.
	spdlog::info("[scene_test] starting over {} props, {} brushes, navmesh {}", PropManager::Get()->getAllProps().size(),
		BrushManager::Get()->getAllBrushes().size(), NavigationManager::Get()->isNavMeshBuilt());

	engine->openScene();
	check(engine->hasScene() && levelIsEmpty(), "open leaves an empty level");

	dirtyLevel();
	check(PhysicsManager::Get()->scene()->getNbActors(kBodies) == 1
		&& WorldManager::Get()->world()->getEntityCount() == 1
		&& WorldManager::Get()->getCVarExists("scene_test")
		&& RenderManager::Get()->decals()->count() == 1, "level holds state");

	// The editor's File > Open / New path: a new level over a loaded one.
	engine->openScene();
	check(engine->hasScene() && levelIsEmpty(), "open over a loaded level carries nothing across");

	dirtyLevel();
	engine->closeScene();
	check(!engine->hasScene() && !PhysicsManager::Get()->scene(), "close leaves no level");
	check(WorldManager::Get()->world()->getEntityCount() == 0
		&& RenderManager::Get()->decals()->count() == 0, "close clears state");

	engine->closeScene();
	check(!engine->hasScene(), "closing twice is harmless");

	engine->openScene();
	check(engine->hasScene() && levelIsEmpty(), "reopen after close");

	testEntityQueues();
	check(engine->hasScene() && levelIsEmpty(), "queue tests leave an empty level");

	spdlog::info("[scene_test] SUMMARY pass={} fail={}", s_pass, s_fail);
	spdlog::default_logger()->flush();
	return s_fail;
}
