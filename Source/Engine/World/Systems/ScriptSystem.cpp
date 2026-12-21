#include "ScriptSystem.h"

#include <cassert>
#include <chrono>
#include <string>
#include <unordered_set>

#include "Engine/Script/Bindings.h"

#include "Engine/Prop/PropManager.h"
#include "Engine/Resource/FilePaths.h"

#include <boost/range/iterator_range.hpp>
#include <boost/filesystem.hpp>
#include <boost/regex.hpp>

#include "Utility/Utility.h"
#include <spdlog/spdlog.h>

#include "Engine/Engine.h"

using namespace std;
using namespace boost;
using namespace filesystem;
using namespace anax;

ScriptSystem::ScriptSystem()
{
}
ScriptSystem::~ScriptSystem()
{

}

void ScriptSystem::watchFile(const std::string& path)
{
	if (!SCRIPT_EDIT_CONTINUE_SUPPORT || path.empty())
		return;

	// emplace, not assign: if the file changed since the last poll, overwriting the
	// stored time here would hide that change from every other instance using it.
	boost::system::error_code ec;
	if (boost::filesystem::exists(path, ec))
	{
		const std::time_t t = boost::filesystem::last_write_time(path, ec);
		if (!ec)
			m_scriptModTimes.emplace(path, t);
	}
}

int ScriptSystem::compileInstance(ScriptInstance& script)
{
	if (!ScriptManager::Get() || script.file.empty())
		return -1;

	const auto t0 = std::chrono::steady_clock::now();
	const int r = ScriptManager::Get()->compile(script);
	m_compileMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	++m_compileCount;

	watchFile(script.file);
	return r;
}

void ScriptSystem::logCompileStats(const std::string& context)
{
	if (m_compileCount > 0)
		spdlog::info("Scripts: compiled {} instance(s) in {:.1f} ms ({})", m_compileCount, m_compileMs, context);

	m_compileMs    = 0.0;
	m_compileCount = 0;
}

void ScriptSystem::teardownInstance(ScriptInstance& script, int entid)
{
	if (!ScriptManager::Get())
		return;

	if (script.initialized && script.hook(ScriptHook::Destroy))
		ScriptManager::Get()->execute(script, ScriptHook::Destroy, entid);

	// Keep the tweaked values in case the instance is ever recompiled (re-added
	// entity); the editor clears them itself when the file changes.
	script.captureExposed();
	ScriptManager::Get()->discard(script);
	script.initialized = false;
}

void ScriptSystem::onEntityAdded(Entity& entity)
{
	if (!ScriptManager::Get())
		return;

	auto& scriptComponent = entity.getComponent<ScriptComponent>();

	for (auto& s : scriptComponent.scripts)
	{
		// An instance the editor already compiled keeps its module.
		if (s.file.empty() || !s.module.empty()) continue;

		compileInstance(s);
	}
}

void ScriptSystem::onEntityRemoved(Entity& entity)
{
	// ScriptManager is declared before WorldManager in Engine, so it outlives the
	// world -- but do not rely on member order for a teardown path.
	if (!ScriptManager::Get())
		return;

	auto& scriptComponent = entity.getComponent<ScriptComponent>();
	const int id = static_cast<int>(entity.getComponent<DescriptorComponent>().id);

	// Teardown mirrors setup: reverse list order.
	for (size_t i = scriptComponent.scripts.size(); i-- > 0; )
		teardownInstance(scriptComponent.scripts[i], id);
}

void ScriptSystem::update()
{
	ScriptBindings::ResetRenderAccumulators();
	ScriptBindings::ResetSoundAccumulators();

	auto* sm = ScriptManager::Get();
	if (!sm)
		return;

	auto& entities = getEntities();

	for (auto& entity : entities)
	{
		auto& descriptorComponent = entity.getComponent<DescriptorComponent>();
		auto& scriptComponent = entity.getComponent<ScriptComponent>();
		const int id = static_cast<int>(descriptorComponent.id);

		// By index: a hook cannot add or remove instances, but the reference into
		// the vector is re-taken after every call anyway.
		for (size_t i = 0; i < scriptComponent.scripts.size(); ++i)
		{
			// Not built (no file, or a compile error) -> nothing to run. It stays
			// uninitialised so a hot reload that fixes it gets its init().
			if (!scriptComponent.scripts[i].enabled || !scriptComponent.scripts[i].built)
				continue;

			if (!scriptComponent.scripts[i].initialized)
			{
				// Init this frame, update from the next -- per instance.
				sm->execute(scriptComponent.scripts[i], ScriptHook::Init, id);
				if (i < scriptComponent.scripts.size())
					scriptComponent.scripts[i].initialized = true;
				continue;
			}

			sm->execute(scriptComponent.scripts[i], ScriptHook::Update, id);
		}
	}

	updateProps();
}

// Props are not ECS entities, so their instances are driven from PropManager's
// list. The hooks get propHandleFromId(prop.id) rather than an entity id, so an
// entity:: binding called with one resolves to the null entity and logs instead
// of hitting entity <propId>. See Types.h.
void ScriptSystem::updateProps()
{
	auto* pm = PropManager::Get();
	auto* sm = ScriptManager::Get();
	if (!pm || !sm) return;

	// By index: a hook can add or remove a prop, which reallocates the vector,
	// so nothing may hold a StaticProp reference across an execute().
	auto& props = pm->props();
	for (size_t p = 0; p < props.size(); ++p)
	{
		if (props[p].scripts.empty()) continue;

		const int handle = static_cast<int>(propHandleFromId(props[p].id));

		for (size_t i = 0; i < props[p].scripts.size(); ++i)
		{
			// Re-check every step: a hook may have erased props or scripts.
			if (p >= props.size() || i >= props[p].scripts.size()) break;

			if (!props[p].scripts[i].enabled || !props[p].scripts[i].built)
				continue;

			if (!props[p].scripts[i].initialized)
			{
				// Init this frame, update from the next -- per instance.
				sm->execute(props[p].scripts[i], ScriptHook::Init, handle);
				if (p < props.size() && i < props[p].scripts.size())
					props[p].scripts[i].initialized = true;
				continue;
			}

			sm->execute(props[p].scripts[i], ScriptHook::Update, handle);
		}

		// Interaction in a pass of its own, after every update() on this prop,
		// so one script's onInteraction never runs before another's update().
		// The flag is only consumed once a script has initialised: a prop whose
		// init() runs this frame keeps the press for the next one.
		if (p >= props.size() || !props[p].interact) continue;

		bool initialized = false;
		for (const auto& script : props[p].scripts)
			if (script.enabled && script.built && script.initialized) { initialized = true; break; }

		if (!initialized) continue;
		props[p].interact = false;

		for (size_t i = 0; i < props[p].scripts.size(); ++i)
		{
			if (p >= props.size() || i >= props[p].scripts.size()) break;

			if (!props[p].scripts[i].enabled || !props[p].scripts[i].built ||
				!props[p].scripts[i].initialized ||
				!props[p].scripts[i].hook(ScriptHook::Interaction))
				continue;

			sm->execute(props[p].scripts[i], ScriptHook::Interaction, handle);
		}
	}
}

void ScriptSystem::updateHotReloadWatch()
{
	if (!SCRIPT_EDIT_CONTINUE_SUPPORT || !ScriptManager::Get())
		return;

	// Poll for script file changes every 500ms
	double now = static_cast<double>(Engine::Get()->getCurrentTime());
	if (now < m_nextPollTime)
		return;
	m_nextPollTime = now + 500.0;

	// Stat each distinct path once. The change is then applied to EVERY instance
	// using that file -- the old per-entity check updated the stored time on the
	// first entity and so never reloaded the rest.
	std::unordered_set<std::string> changed;
	for (auto& entry : m_scriptModTimes)
	{
		boost::system::error_code ec;
		if (!boost::filesystem::exists(entry.first, ec))
			continue;

		const std::time_t modTime = boost::filesystem::last_write_time(entry.first, ec);
		if (ec || modTime == entry.second)
			continue;

		entry.second = modTime;
		changed.insert(entry.first);
	}

	if (changed.empty())
		return;

	int reloaded = 0;
	for (auto& entity : getEntities())
	{
		auto& scriptComponent = entity.getComponent<ScriptComponent>();

		for (auto& s : scriptComponent.scripts)
		{
			if (!changed.count(s.file)) continue;

			// Exposed values come back by name, so editor tweaks survive the reload.
			s.captureExposed();
			ScriptManager::Get()->discard(s);
			ScriptManager::Get()->compile(s);

			if (SCRIPT_EDIT_CONTINUE_REINIT)
				s.initialized = false;

			++reloaded;
		}
	}

	if (auto* pm = PropManager::Get())
	{
		for (auto& prop : pm->props())
		{
			for (auto& s : prop.scripts)
			{
				if (!changed.count(s.file)) continue;

				s.captureExposed();
				ScriptManager::Get()->discard(s);
				ScriptManager::Get()->compile(s);

				if (SCRIPT_EDIT_CONTINUE_REINIT)
					s.initialized = false;

				++reloaded;
			}
		}
	}

	for (const auto& file : changed)
		spdlog::info("Hot-reloaded script: {}", file);
	spdlog::info("Hot reload: {} script instance(s) recompiled", reloaded);
}

void ScriptSystem::compile(ScriptInstance &script)
{
	// Items: one module per item file, named after it. Never collides with the
	// "ent_mod_<n>" entity modules unless someone names a script ent_mod_3.asc.
	script.module = Utility::FilenameFromPath(_asset_asc(script.file));

	ScriptManager::Get()->compile(script);
}

//void ScriptSystem::exportScript(const std::string& path, const std::string& module)
//{
//    ScriptManager::Get()->exportScriptByteCode(path, module);
//}
//
//void ScriptSystem::importScript(const std::string& path, const std::string& module)
//{
//    ScriptManager::Get()->importScriptByteCode(path, module);
//}
