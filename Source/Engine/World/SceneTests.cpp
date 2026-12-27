#include "Engine/World/SceneTests.h"

#include "Engine/Engine.h"
#include "Engine/Renderer/DecalManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Game/Components.h"

#include <boost/filesystem.hpp>

#include <fstream>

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

	// What can be done to a spawn between spawnEntity() and it landing. Leaves an
	// empty level.
	void testQueuedSpawns()
	{
		auto* wm = WorldManager::Get();
		auto* ms = wm->managerSystem();
		const std::string scripted = _asset_ent("logic/counter");

		Engine::Get()->openScene();
		entityid id = wm->spawnEntity(scripted);
		auto* queued = wm->findQueuedSpawn(id);
		check(queued != nullptr, "a queued spawn is found by its id");
		if (!queued)
			return;

		queued->vars["test"] = "7";
		wm->spawnEntity(_asset_ent("prop/cube"));
		wm->updateEntityQueues();
		{
			auto& ent = ms->getEntityByID(id);
			const bool landed = ent.isValid() && ent.hasComponent<ScriptComponent>();
			check(landed && ent.getComponent<ScriptComponent>().vars["test"] == "7", "vars set on a queued spawn land with it");
			check(landed && ent.getComponent<ScriptComponent>().has(ScriptHook::LogicEvent)
				&& !ent.getComponent<ScriptComponent>().scripts[0].initialized, "they are there before init()");
			check(!wm->findQueuedSpawn(id), "a landed spawn is no longer queued");
		}

		// Ids restart from 0, so this spawn gets the first one's.
		Engine::Get()->openScene();
		id = wm->spawnEntity(scripted);
		wm->findQueuedSpawn(id)->vars["test"] = "7";
		Engine::Get()->openScene();
		const entityid next = wm->spawnEntity(scripted);
		wm->updateEntityQueues();
		check(next == id && ms->getEntityByID(next).isValid()
			&& ms->getEntityByID(next).getComponent<ScriptComponent>().vars.empty(), "queued vars do not reach the next level");

		// The second kill must not reach a spawn made after the first.
		Engine::Get()->openScene();
		const entityid gone = wm->spawnEntity(scripted);
		wm->killEntityByID(gone);
		const entityid kept = wm->spawnEntity(scripted);
		wm->killEntityByID(gone);
		wm->updateEntityQueues();
		check(kept != gone && wm->world()->getEntityCount() == 1 && ms->getEntityByID(kept).isValid(),
			"killing a queued spawn calls off that one only");
		check(wm->getNewID() == gone, "and its id is free again");

		Engine::Get()->openScene();
	}

	// Writes down every signal it hears, then does what its vars say.
	const char* kSignalScript = R"(
void onLogicEvent(int self)
{
    vars::setString(self, "heard", vars::getString(self, "heard") + logic::message() + ":" + logic::value() + ":" + logic::sender() + " ");

    if (vars::getBool(self, "pass"))
        game::activateLogicEvent(self, true);
    if (vars::getBool(self, "send"))
    {
        logic::send(self, "one");
        logic::send(self, "two", 2.5);
    }
    if (vars::has(self, "to"))
        logic::sendTo(self, vars::getInt(self, "to"), "direct", 7);
}
)";

	// Logic signals. Leaves an empty level.
	void testSignals()
	{
		auto* wm = WorldManager::Get();
		auto* ms = wm->managerSystem();
		auto* gp = wm->gameplaySystem();

		boost::system::error_code ec;
		const auto file = boost::filesystem::temp_directory_path(ec) / boost::filesystem::unique_path("scene_test_%%%%%%%%.asc", ec);
		{
			std::ofstream out(file.string());
			out << kSignalScript;
		}

		auto listener = [&](const std::string& receiver)
		{
			auto entity = makeEntity();
			entity.addComponent<LogicComponent>().receiver = receiver;
			entity.addComponent<ScriptComponent>().scripts.emplace_back(file.string());
			entity.activate();
			wm->world()->refresh();
			entity.getComponent<ScriptComponent>().scripts[0].initialized = true; // init() has run
			return entity;
		};
		auto nameOf = [](const anax::Entity& entity) { return entity.getComponent<DescriptorComponent>().name; };
		auto varsOf = [](const anax::Entity& entity) -> std::unordered_map<std::string, std::string>& { return entity.getComponent<ScriptComponent>().vars; };
		auto outbox = [](const anax::Entity& entity) -> std::vector<LogicSignal>& { return entity.getComponent<LogicComponent>().outbox; };
		auto signal = [](const anax::Entity& from, const std::string& message, float value)
		{
			LogicSignal s;
			s.message = message;
			s.value   = value;
			s.sender  = static_cast<int>(idOf(from));
			return s;
		};
		auto heard = [&](const anax::Entity& entity, const std::string& expected)
		{
			const std::string got = varsOf(entity)["heard"];
			varsOf(entity)["heard"].clear();
			if (got != expected)
				spdlog::warn("[scene_test] heard '{}', expected '{}'", got, expected);
			return got == expected;
		};

		Engine::Get()->openScene();
		auto b = listener("");
		auto a = listener(nameOf(b));
		const std::string fromA = ":" + std::to_string(idOf(a)) + " ";
		const std::string fromB = ":" + std::to_string(idOf(b)) + " ";
		const bool compiled = b.getComponent<ScriptComponent>().has(ScriptHook::LogicEvent);
		check(compiled, "the signal test script compiles");
		if (compiled)
		{
			gp->fireReceivers(idOf(a), nameOf(b));
			check(heard(b, ":1" + fromA), "a plain signal has no message, value 1 and its sender");

			outbox(a) = { signal(a, "first", 2.0f), signal(a, "second", 0.5f) };
			gp->flushLogicComponent(a);
			check(heard(b, "first:2" + fromA + "second:0.5" + fromA), "two sends in one tick arrive separately and in order");
			gp->flushLogicComponent(a);
			check(heard(b, ""), "and only once");

			auto c = listener("");
			outbox(a) = { signal(a, "you", 1.0f) };
			outbox(a)[0].target = static_cast<int>(idOf(c));
			gp->flushLogicComponent(a);
			check(heard(c, "you:1" + fromA) && heard(b, ""), "sendTo reaches its target only, without a link");

			// a -> b -> c, with b passing it on and sending three of its own.
			b.getComponent<LogicComponent>().receiver = nameOf(c);
			varsOf(b)["pass"] = "1";
			varsOf(b)["send"] = "1";
			varsOf(b)["to"]   = std::to_string(idOf(c));
			outbox(a) = { signal(a, "go", 3.0f) };
			gp->flushLogicComponent(a);
			check(heard(b, "go:3" + fromA)
				&& heard(c, "go:3" + fromA + "one:1" + fromB + "two:2.5" + fromB + "direct:7" + fromB),
				"a hook can pass a signal on and send several of its own");

			// Sent from b's update() just before a's signal reached it.
			varsOf(b).clear();
			outbox(b) = { signal(b, "mine", 1.0f) };
			outbox(a) = { signal(a, "go", 1.0f) };
			gp->flushLogicComponent(a);
			const bool waited = heard(c, "");
			gp->flushLogicComponent(b);
			check(waited && heard(c, "mine:1" + fromB), "an incoming signal leaves waiting sends alone");

			// a -> b -> c -> a, everyone both passing on and sending.
			c.getComponent<LogicComponent>().receiver = nameOf(a);
			for (auto* entity : { &a, &b, &c })
			{
				varsOf(*entity).clear();
				varsOf(*entity)["pass"] = "1";
			}
			outbox(a) = { signal(a, "round", 1.0f) };
			gp->flushLogicComponent(a);
			check(heard(b, "round:1" + fromA) && heard(c, "round:1" + fromA) && heard(a, ""), "a loop of receivers ends");
			varsOf(c)["to"] = std::to_string(idOf(b));
			varsOf(b)["to"] = std::to_string(idOf(c));
			outbox(a) = { signal(a, "round", 1.0f) };
			gp->flushLogicComponent(a);
			check(heard(b, "round:1" + fromA), "so does a loop of sends");

			Engine::Get()->openScene();
			auto last  = listener("");
			auto first = listener("");
			const entityid lampId = wm->spawnEntity(_asset_ent("light/pointlight"));
			wm->updateEntityQueues();
			auto& lamp = ms->getEntityByID(lampId);
			lamp.getComponent<LogicComponent>().receiver = nameOf(last);
			const bool lit = lamp.getComponent<RenderComponent>().isVisible;
			gp->fireReceivers(idOf(first), nameOf(lamp));
			LogicSignal alarm = signal(first, "alarm", 4.0f);
			const std::string fromFirst = ":" + std::to_string(idOf(first)) + " ";
			gp->sendSignal(lamp, alarm);
			gp->sendSignal(lamp, alarm);
			check(lamp.getComponent<RenderComponent>().isVisible != lit
				&& heard(last, ":1" + fromFirst + "alarm:4" + fromFirst + "alarm:4" + fromFirst),
				"a light toggles and passes the message on");
		}

		LogicSignal outer, inner;
		{
			LogicSignals::Scope scope(outer);
			{
				LogicSignals::Scope nested(inner);
				check(LogicSignals::current() == &inner, "a nested signal is the current one");
			}
			check(LogicSignals::current() == &outer, "and the outer one comes back after it");
		}
		check(!LogicSignals::current(), "no signal is current outside a hook");

		Engine::Get()->openScene();
		boost::filesystem::remove(file, ec);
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
	testQueuedSpawns();
	testSignals();
	check(engine->hasScene() && levelIsEmpty(), "these tests leave an empty level");

	spdlog::info("[scene_test] SUMMARY pass={} fail={}", s_pass, s_fail);
	spdlog::default_logger()->flush();
	return s_fail;
}
