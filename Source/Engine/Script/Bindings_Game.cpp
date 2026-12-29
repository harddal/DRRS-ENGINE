#include "Bindings.h"

#include "Engine/Engine.h"
#include "Engine/Navigation/NavigationManager.h"

#include "ScriptExceptions.h"
#include "Game/Components.h"
#include "Game/Item/ItemDatabase.h"
#include "Game/Player/InventoryController.h"
#include "Game/Player/Lockpicking.h"
#include "Game/Player/PlayerController.h"

#include <boost/filesystem.hpp>
#include <boost/range/iterator_range.hpp>
#include <algorithm>
#include <iomanip>
#include <set>
#include <sstream>

bool AS_GetCVarExists(std::string name)
{
	return WorldManager::Get()->getCVarExists(name);
}
std::string AS_GetCVarValue(std::string name)
{
	return WorldManager::Get()->getCVarValue(name);
}
void AS_SetCVar(std::string name, std::string value)
{
	WorldManager::Get()->setCVar(name, value);
}
void AS_RemoveCVar(std::string name)
{
	WorldManager::Get()->removeCVar(name);
}
void AS_ClearCVars()
{
	WorldManager::Get()->clearCVars();
}

static void AS_ExecuteCommand(std::string cmd)
{
	// NOIMP
}

static void AS_SaveScene(std::string file)
{
    WorldManager::Get()->exportScene(file);
}

// QUEUED, never immediate. A script calling this is inside the fixed-step loop,
// run by ScriptSystem's own iteration: loading here would kill the entity whose
// script context is currently executing. Engine::update() drains the request once
// the substep loop has closed. See WorldManager::queueSceneLoad().
//
// The player is CARRIED: health, ammunition, weapons, magazines, items and
// skills survive the transition. A destination that carries its own player.sav
// — every checkpoint save — overwrites that on arrival, so restoring a
// checkpoint still restores the player it was taken with.
static void AS_LoadScene(std::string file)
{
	WorldManager::Get()->queueSceneLoad(file, /*carryPlayerState=*/true);
}

// Same load, but the player arrives as the destination's own fresh start:
// default health, no weapons, no items, no skill ranks. For a new chapter, or a
// transition into a level that takes the player's kit away by design.
static void AS_LoadSceneFresh(std::string file)
{
	WorldManager::Get()->queueSceneLoad(file, /*carryPlayerState=*/false);
}

// As load(), but arriving at a NAMED marker in the destination rather than at
// whichever MT_PLAYER_START comes first. What makes a door work in both
// directions: the zone on each side names the marker beside the door on the
// other. An unknown name falls back to the default start with a warning.
static void AS_LoadSceneAt(std::string file, std::string entryMarker)
{
	WorldManager::Get()->queueSceneLoad(file, /*carryPlayerState=*/true, entryMarker);
}

static void AS_LoadSceneFreshAt(std::string file, std::string entryMarker)
{
	WorldManager::Get()->queueSceneLoad(file, /*carryPlayerState=*/false, entryMarker);
}

static std::string AS_SaveCheckpoint(int maxSlots)
{
	namespace fs = boost::filesystem;
	boost::system::error_code ec;

	if (maxSlots <= 0) maxSlots = 1;

	const std::string saveDir = "saves";
	fs::create_directories(saveDir, ec);

	struct Slot { fs::path path; std::time_t writeTime; int index; };
	std::vector<Slot> slots;
	std::set<int>     usedIndices;

	for (auto& entry : boost::make_iterator_range(fs::directory_iterator(saveDir, ec), {}))
	{
		const std::string name = entry.path().filename().string();
		if (name.size() > 15 &&
			name.substr(0, 11) == "checkpoint_" &&
			name.substr(name.size() - 4) == ".pak")
		{
			try {
				int idx = std::stoi(name.substr(11, name.size() - 15));
				slots.push_back({ entry.path(), fs::last_write_time(entry.path(), ec), idx });
				usedIndices.insert(idx);
			} catch (...) {}
		}
	}

	std::string targetPath;

	if (static_cast<int>(slots.size()) < maxSlots)
	{
		int next = 0;
		while (usedIndices.count(next)) ++next;

		std::ostringstream oss;
		oss << saveDir << "/checkpoint_"
		    << std::setw(3) << std::setfill('0') << next << ".pak";
		targetPath = oss.str();
	}
	else
	{
		auto oldest = std::min_element(slots.begin(), slots.end(),
			[](const Slot& a, const Slot& b){ return a.writeTime < b.writeTime; });
		targetPath = oldest->path.string();
	}

	WorldManager::Get()->queueSceneSave(targetPath);
	return targetPath;
}

void AS_ActivateLogicComponent(int e, bool b)
{
	auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

	if (!entity.isValid())
	{
		return;
	}

	if (entity.hasComponent<LogicComponent>()) 
	{
		entity.getComponent<LogicComponent>().isActivated = b;
	}
}

bool AS_IsLogicComponentActivated(int e)
{
	auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

	if (!entity.isValid())
	{
		return false;
	}

	if (entity.hasComponent<LogicComponent>()) 
	{
		return entity.getComponent<LogicComponent>().isActivated;
	}

	return false;
}

static void AS_DamageEntity(int e, int d)
{
	auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

	if (!entity.isValid())
	{
		return;
	}

	WorldManager::Get()->gameplaySystem()->damageEntity(e, d);

}

static void AS_HealEntity(int e, int d)
{
	auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);

	if (!entity.isValid())
	{
		return;
	}

	WorldManager::Get()->gameplaySystem()->healEntity(e, d);
}

void as_interact(entityid e)
{
	WorldManager::Get()->gameplaySystem()->interact(e);
}

bool as_getPlayerInventoryDisplayState()
{
	return g_PlayerInventoryIsDisplaying;
}

static void DamagePlayer(int d)
{
	WorldManager::Get()->gameplaySystem()->damageEntity(WorldManager::Get()->managerSystem()->getIDByName("player"), d);
}

static void HealPlayer(int d)
{
	WorldManager::Get()->gameplaySystem()->healEntity(WorldManager::Get()->managerSystem()->getIDByName("player"), d);
}

// ---- Inventory ----
// String-keyed throughout. The old int-id overloads are gone with the numeric
// ids themselves: those came from directory iteration order, so a script saying
// give(4) meant a different item the moment a .item file was added.

// EVERY BINDING BELOW MUST TOLERATE A NULL CONTROLLER, and that is a change
// from how they were written. The controller is constructed by the
// MT_PLAYER_START marker case now, not unconditionally by GameManager::init(),
// so a scene with no player-start marker has none at all — and a prototype that
// ships no inventory can legitimately return null from inventoryController().
//
// A script is authored against the level, not against the prototype running it,
// so the failure mode has to be "no player" rather than a crash.
static InventoryController* player_inventory()
{
	return g_PlayerController ? g_PlayerController->inventoryController() : nullptr;
}

static void player_giveitem(std::string item)
{
	if (auto* inventory = player_inventory())
		inventory->giveItem(item, 1);
}

static void player_giveitemcount(std::string item, int count)
{
	if (auto* inventory = player_inventory())
		inventory->giveItem(item, count);
}

// The lock is (seed, pins already set, wear); see Lockpicking.h. Results come back
// on the entity's own blackboard: vars "lock_set", "lock_wear", "lock_picked",
// "lock_broken" and "lock_jammed".
static bool AS_Lockpick_Begin(entityid e, int pins, float difficulty, int seed, int setPins,
	float wear, bool indestructible, bool impossible)
{
	return Lockpicking::begin(e, pins, difficulty, seed, setPins, wear, indestructible, impossible);
}

bool as_isPlayerMoving()
{
	return g_PlayerController && g_PlayerController->isMoving();
}

static void player_removeitem(std::string item)
{
	if (auto* inventory = player_inventory())
		inventory->removeItem(item, 1);
}

static bool player_useitem(std::string item)
{
	auto* inventory = player_inventory();
	return inventory && inventory->useItem(item);
}

int GetPlayerHealth()
{
	return g_PlayerController ? g_PlayerController->getCurrentHealth() : 0;
}
int GetPlayerMaxHealth()
{
	return g_PlayerController ? g_PlayerController->getMaxHealth() : 0;
}

static bool player_hasitem(std::string item)
{
	auto* inventory = player_inventory();
	return inventory && inventory->hasItem(item);
}

static int player_itemcount(std::string item)
{
	auto* inventory = player_inventory();
	return inventory ? inventory->itemCount(item) : 0;
}

bool player_isswimming()
{
	return g_PlayerController && g_PlayerController->isSwimming();
}
bool player_isheadunderwater()
{
	return g_PlayerController && g_PlayerController->isHeadUnderWater();
}

bool player_isblocking()
{
	return g_PlayerController && g_PlayerController->isBlocking();
}
void player_setblocking(bool blocking)
{
	if (g_PlayerController)
		g_PlayerController->setIsBlocking(blocking);
}

void as_lockplayerforinput(bool lock)
{
	g_LockPlayerForInput = lock;
}
bool as_isplayerlocked()
{
	return g_LockPlayerForInput;
}

// ---- AutoKillComponent ----

static unsigned int AS_AutoKill_GetLifetime(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<AutoKillComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<AutoKillComponent>().lifetime_ms;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_AutoKill_GetLifetime", ex.what(), e); }
    return 0;
}

static void AS_AutoKill_SetLifetime(entityid e, unsigned int v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<AutoKillComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<AutoKillComponent>().lifetime_ms = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_AutoKill_SetLifetime", ex.what(), e); }
}

// ---- InteractionComponent ----

static bool AS_Interaction_Get(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<InteractionComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<InteractionComponent>().interact;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Interaction_Get", ex.what(), e); }
    return false;
}

static void AS_Interaction_Set(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<InteractionComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<InteractionComponent>().interact = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Interaction_Set", ex.what(), e); }
}

static std::string AS_Interaction_GetPrompt(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<InteractionComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<InteractionComponent>().prompt;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Interaction_GetPrompt", ex.what(), e); }
    return std::string();
}

static void AS_Interaction_SetPrompt(entityid e, std::string v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<InteractionComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<InteractionComponent>().prompt = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Interaction_SetPrompt", ex.what(), e); }
}

// ---- LogicComponent ----

static bool AS_Logic_GetActive(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<LogicComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<LogicComponent>().isActivated;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Logic_GetActive", ex.what(), e); }
    return false;
}

static void AS_Logic_SetActive(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<LogicComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<LogicComponent>().isActivated = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Logic_SetActive", ex.what(), e); }
}

static std::string AS_Logic_GetReceiver(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<LogicComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<LogicComponent>().receiver;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Logic_GetReceiver", ex.what(), e); }
    return std::string();
}

static void AS_Logic_SetReceiver(entityid e, std::string v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<LogicComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<LogicComponent>().receiver = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Logic_SetReceiver", ex.what(), e); }
}

// Waits in the entity's outbox until GameplaySystem's next pass, or, from inside
// onLogicEvent, until the hook returns.
static void AS_Logic_Queue(entityid e, const std::string& message, float value, int target, const char* fn)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<LogicComponent>()) throw ex_ent_invalid_comp;

        LogicSignal signal;
        signal.message = message;
        signal.value   = value;
        signal.sender  = static_cast<int>(e);
        signal.target  = target;
        entity.getComponent<LogicComponent>().outbox.push_back(signal);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: {}", ex.what(), e, fn); }
}

static void AS_Logic_Send(entityid e, std::string message, float value)
{
    AS_Logic_Queue(e, message, value, -1, "AS_Logic_Send");
}

static void AS_Logic_SendTo(entityid e, entityid target, std::string message, float value)
{
    // Checked here, or a bad target would turn into "send to all my receivers".
    if (!WorldManager::Get()->managerSystem()->getEntityByID(target).isValid())
    {
        spdlog::error("logic::sendTo: entity {} sent '{}' to {}, which is not in the world (a new spawn arrives next tick)", e, message, target);
        return;
    }
    AS_Logic_Queue(e, message, value, static_cast<int>(target), "AS_Logic_SendTo");
}

// The signal being delivered (LogicSignal.h): valid only during an onLogicEvent call.
static std::string AS_Logic_Message()
{
    const LogicSignal* s = LogicSignals::current();
    return s ? s->message : std::string();
}
static float AS_Logic_Value()
{
    const LogicSignal* s = LogicSignals::current();
    return s ? s->value : 0.0f;
}
static int AS_Logic_Sender()
{
    const LogicSignal* s = LogicSignals::current();
    return s ? s->sender : -1;
}

// ---- TriggerZoneComponent ----

static bool AS_Trigger_GetTriggered(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<TriggerZoneComponent>().triggered;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_GetTriggered", ex.what(), e); }
    return false;
}

static bool AS_Trigger_GetReset(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<TriggerZoneComponent>().reset;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_GetReset", ex.what(), e); }
    return false;
}

static void AS_Trigger_SetReset(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<TriggerZoneComponent>().reset = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_SetReset", ex.what(), e); }
}

static bool AS_Trigger_GetSingleUse(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<TriggerZoneComponent>().single_use;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_GetSingleUse", ex.what(), e); }
    return false;
}

static void AS_Trigger_SetSingleUse(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<TriggerZoneComponent>().single_use = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_SetSingleUse", ex.what(), e); }
}

static bool AS_Trigger_GetToggle(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<TriggerZoneComponent>().toggle;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_GetToggle", ex.what(), e); }
    return false;
}

static void AS_Trigger_SetToggle(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<TriggerZoneComponent>().toggle = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_SetToggle", ex.what(), e); }
}

static bool AS_Trigger_GetInvert(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<TriggerZoneComponent>().invert;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_GetInvert", ex.what(), e); }
    return false;
}

static void AS_Trigger_SetInvert(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<TriggerZoneComponent>().invert = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_SetInvert", ex.what(), e); }
}

static int AS_Trigger_GetMask(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        return static_cast<int>(entity.getComponent<TriggerZoneComponent>().mask);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_GetMask", ex.what(), e); }
    return 0;
}

static void AS_Trigger_SetMask(entityid e, int v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<TriggerZoneComponent>().mask = static_cast<TRIGGER_ZONE_MASK>(v);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_SetMask", ex.what(), e); }
}

static std::string AS_Trigger_GetEntity(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<TriggerZoneComponent>().entity;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_GetEntity", ex.what(), e); }
    return std::string();
}

static void AS_Trigger_SetEntity(entityid e, std::string v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<TriggerZoneComponent>().entity = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_SetEntity", ex.what(), e); }
}

static std::string AS_Trigger_GetTriggeredEntity(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<TriggerZoneComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<TriggerZoneComponent>().triggered_entity;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Trigger_GetTriggeredEntity", ex.what(), e); }
    return std::string();
}

// ---- MarkerComponent ----

static int AS_Marker_GetType(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<MarkerComponent>()) throw ex_ent_invalid_comp;
        return static_cast<int>(entity.getComponent<MarkerComponent>().type);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Marker_GetType", ex.what(), e); }
    return 0;
}

static void AS_Marker_SetType(entityid e, int v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<MarkerComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<MarkerComponent>().type = static_cast<MARKER_TYPE>(v);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Marker_SetType", ex.what(), e); }
}

static bool AS_Marker_GetHasUpdated(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<MarkerComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<MarkerComponent>().hasUpdated;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Marker_GetHasUpdated", ex.what(), e); }
    return false;
}

static void AS_Marker_SetHasUpdated(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<MarkerComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<MarkerComponent>().hasUpdated = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Marker_SetHasUpdated", ex.what(), e); }
}

// ---- DamageReceiverComponent ----

static int AS_HP_GetCurrent(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DamageReceiverComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<DamageReceiverComponent>().health;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_HP_GetCurrent", ex.what(), e); }
    return 0;
}

static void AS_HP_SetCurrent(entityid e, int v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DamageReceiverComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<DamageReceiverComponent>().health = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_HP_SetCurrent", ex.what(), e); }
}

static int AS_HP_GetThreshold(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DamageReceiverComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<DamageReceiverComponent>().threshold;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_HP_GetThreshold", ex.what(), e); }
    return 0;
}

static void AS_HP_SetThreshold(entityid e, int v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DamageReceiverComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<DamageReceiverComponent>().threshold = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_HP_SetThreshold", ex.what(), e); }
}

static bool AS_HP_GetInvulnerable(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DamageReceiverComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<DamageReceiverComponent>().invulnerable;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_HP_GetInvulnerable", ex.what(), e); }
    return false;
}

static void AS_HP_SetInvulnerable(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DamageReceiverComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<DamageReceiverComponent>().invulnerable = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_HP_SetInvulnerable", ex.what(), e); }
}

static bool AS_HP_GetBuddha(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DamageReceiverComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<DamageReceiverComponent>().buddha;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_HP_GetBuddha", ex.what(), e); }
    return false;
}

static void AS_HP_SetBuddha(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DamageReceiverComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<DamageReceiverComponent>().buddha = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_HP_SetBuddha", ex.what(), e); }
}

static bool AS_HP_DidReceiveDamage(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DamageReceiverComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<DamageReceiverComponent>().didReceiveDamage();
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_HP_DidReceiveDamage", ex.what(), e); }
    return false;
}

// ---- DataComponent ----

static int AS_Data_Size(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DataComponent>()) throw ex_ent_invalid_comp;
        return static_cast<int>(entity.getComponent<DataComponent>().data.size());
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Data_Size", ex.what(), e); }
    return 0;
}

static std::string AS_Data_Get(entityid e, int index)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DataComponent>()) throw ex_ent_invalid_comp;
        auto& d = entity.getComponent<DataComponent>().data;
        if (index >= 0 && index < static_cast<int>(d.size()))
            return d[index];
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Data_Get", ex.what(), e); }
    return std::string();
}

static void AS_Data_Set(entityid e, int index, std::string v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DataComponent>()) throw ex_ent_invalid_comp;
        auto& d = entity.getComponent<DataComponent>().data;
        if (index >= 0 && index < static_cast<int>(d.size()))
            d[index] = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Data_Set", ex.what(), e); }
}

static void AS_Data_Add(entityid e, std::string v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DataComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<DataComponent>().data.push_back(v);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Data_Add", ex.what(), e); }
}

static void AS_Data_Clear(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DataComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<DataComponent>().data.clear();
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Data_Clear", ex.what(), e); }
}

// ---- ScriptComponent::vars ----
// Per-entity blackboard shared by every script instance on the entity (each
// instance has its own module, so they cannot see each other's globals). Values
// are stored in the encodeScriptValue format. Runtime only: init() sets them up.

static std::unordered_map<std::string, std::string>* AS_Vars_Of(entityid e, const char* fn)
{
    // A prop script's hooks are handed a prop handle, not an entity id; its
    // blackboard lives on the StaticProp. See Types.h.
    if (isPropHandle(e))
    {
        auto* pm = PropManager::Get();
        StaticProp* prop = pm ? pm->getPropFromHandle(e) : nullptr;
        if (prop) return &prop->vars;

        spdlog::error("No such prop '{}' Function: {}", e, fn);
        return nullptr;
    }

    // Spawned this tick and still queued: the values wait with the spawn.
    if (auto* queued = WorldManager::Get()->findQueuedSpawn(e))
        return &queued->vars;

    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<ScriptComponent>()) throw ex_ent_invalid_comp;
        return &entity.getComponent<ScriptComponent>().vars;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: {}", ex.what(), e, fn); }
    return nullptr;
}

template <typename T>
static void AS_Vars_SetT(entityid e, const std::string& key, const T& v, AS_DATA_TYPE type, const char* fn)
{
    if (auto* vars = AS_Vars_Of(e, fn))
        (*vars)[key] = encodeScriptValue(type, &v);
}

template <typename T>
static T AS_Vars_GetT(entityid e, const std::string& key, T fallback, AS_DATA_TYPE type, const char* fn)
{
    auto* vars = AS_Vars_Of(e, fn);
    if (!vars) return fallback;

    auto it = vars->find(key);
    if (it == vars->end()) return fallback;

    T out = fallback;
    decodeScriptValue(type, it->second, &out);
    return out;
}

static void  AS_Vars_SetInt(entityid e, std::string key, int v)                      { AS_Vars_SetT(e, key, v, AS_DATA_TYPE::INT,   "AS_Vars_SetInt"); }
static int   AS_Vars_GetInt(entityid e, std::string key, int fallback)               { return AS_Vars_GetT(e, key, fallback, AS_DATA_TYPE::INT,   "AS_Vars_GetInt"); }
static void  AS_Vars_SetFloat(entityid e, std::string key, float v)                  { AS_Vars_SetT(e, key, v, AS_DATA_TYPE::FLOAT, "AS_Vars_SetFloat"); }
static float AS_Vars_GetFloat(entityid e, std::string key, float fallback)           { return AS_Vars_GetT(e, key, fallback, AS_DATA_TYPE::FLOAT, "AS_Vars_GetFloat"); }
static void  AS_Vars_SetBool(entityid e, std::string key, bool v)                    { AS_Vars_SetT(e, key, v, AS_DATA_TYPE::BOOL,  "AS_Vars_SetBool"); }
static bool  AS_Vars_GetBool(entityid e, std::string key, bool fallback)             { return AS_Vars_GetT(e, key, fallback, AS_DATA_TYPE::BOOL,  "AS_Vars_GetBool"); }
static void  AS_Vars_SetString(entityid e, std::string key, std::string v)           { AS_Vars_SetT(e, key, v, AS_DATA_TYPE::STRING, "AS_Vars_SetString"); }
static std::string AS_Vars_GetString(entityid e, std::string key, std::string fallback) { return AS_Vars_GetT(e, key, fallback, AS_DATA_TYPE::STRING, "AS_Vars_GetString"); }
static void  AS_Vars_SetVector3(entityid e, std::string key, irr::core::vector3df v) { AS_Vars_SetT(e, key, v, AS_DATA_TYPE::VECTOR3, "AS_Vars_SetVector3"); }
static irr::core::vector3df AS_Vars_GetVector3(entityid e, std::string key, irr::core::vector3df fallback) { return AS_Vars_GetT(e, key, fallback, AS_DATA_TYPE::VECTOR3, "AS_Vars_GetVector3"); }

static bool AS_Vars_Has(entityid e, std::string key)
{
    auto* vars = AS_Vars_Of(e, "AS_Vars_Has");
    return vars && vars->count(key) != 0;
}

static void AS_Vars_Remove(entityid e, std::string key)
{
    if (auto* vars = AS_Vars_Of(e, "AS_Vars_Remove"))
        vars->erase(key);
}

// ---- ItemComponent ----

static std::string AS_Item_GetName(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<ItemComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<ItemComponent>().item;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Item_GetName", ex.what(), e); }
    return std::string();
}

static void AS_Item_SetName(entityid e, std::string v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<ItemComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<ItemComponent>().item = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Item_SetName", ex.what(), e); }
}

static std::string AS_Item_GetData(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<ItemComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<ItemComponent>().data;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Item_GetData", ex.what(), e); }
    return std::string();
}

static void AS_Item_SetData(entityid e, std::string v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<ItemComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<ItemComponent>().data = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Item_SetData", ex.what(), e); }
}

// ---- DialogComponent ----

static bool AS_Dialog_GetActive(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DialogComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<DialogComponent>().active;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Dialog_GetActive", ex.what(), e); }
    return false;
}

static void AS_Dialog_SetActive(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DialogComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<DialogComponent>().active = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Dialog_SetActive", ex.what(), e); }
}

static int AS_Dialog_Size(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DialogComponent>()) throw ex_ent_invalid_comp;
        return static_cast<int>(entity.getComponent<DialogComponent>().data.size());
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Dialog_Size", ex.what(), e); }
    return 0;
}

static std::string AS_Dialog_Get(entityid e, int index)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DialogComponent>()) throw ex_ent_invalid_comp;
        auto& d = entity.getComponent<DialogComponent>().data;
        if (index >= 0 && index < static_cast<int>(d.size()))
            return d[index];
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Dialog_Get", ex.what(), e); }
    return std::string();
}

static void AS_Dialog_Set(entityid e, int index, std::string v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DialogComponent>()) throw ex_ent_invalid_comp;
        auto& d = entity.getComponent<DialogComponent>().data;
        if (index >= 0 && index < static_cast<int>(d.size()))
            d[index] = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Dialog_Set", ex.what(), e); }
}

static void AS_Dialog_Add(entityid e, std::string v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DialogComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<DialogComponent>().data.push_back(v);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Dialog_Add", ex.what(), e); }
}

static void AS_Dialog_Clear(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DialogComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<DialogComponent>().data.clear();
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Dialog_Clear", ex.what(), e); }
}

// ---- WaterComponent ----

static irr::core::vector3df AS_Water_GetShallowColor(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<WaterComponent>()) throw ex_ent_invalid_comp;
        auto& c = entity.getComponent<WaterComponent>().shallowColor;
        return irr::core::vector3df(c[0], c[1], c[2]);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Water_GetShallowColor", ex.what(), e); }
    return irr::core::vector3df();
}

static void AS_Water_SetShallowColor(entityid e, irr::core::vector3df v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<WaterComponent>()) throw ex_ent_invalid_comp;
        auto& c = entity.getComponent<WaterComponent>().shallowColor;
        c[0] = v.X; c[1] = v.Y; c[2] = v.Z;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Water_SetShallowColor", ex.what(), e); }
}

static irr::core::vector3df AS_Water_GetDeepColor(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<WaterComponent>()) throw ex_ent_invalid_comp;
        auto& c = entity.getComponent<WaterComponent>().deepColor;
        return irr::core::vector3df(c[0], c[1], c[2]);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Water_GetDeepColor", ex.what(), e); }
    return irr::core::vector3df();
}

static void AS_Water_SetDeepColor(entityid e, irr::core::vector3df v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<WaterComponent>()) throw ex_ent_invalid_comp;
        auto& c = entity.getComponent<WaterComponent>().deepColor;
        c[0] = v.X; c[1] = v.Y; c[2] = v.Z;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Water_SetDeepColor", ex.what(), e); }
}

static float AS_Water_GetCurrentSpeed(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<WaterComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<WaterComponent>().currentSpeed;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Water_GetCurrentSpeed", ex.what(), e); }
    return 0.0f;
}

static void AS_Water_SetCurrentSpeed(entityid e, float speed)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<WaterComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<WaterComponent>().currentSpeed = speed > 0.0f ? speed : 0.0f;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Water_SetCurrentSpeed", ex.what(), e); }
}

static float AS_Water_GetCurrentYaw(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<WaterComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<WaterComponent>().currentYaw;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Water_GetCurrentYaw", ex.what(), e); }
    return 0.0f;
}

static void AS_Water_SetCurrentYaw(entityid e, float degrees)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<WaterComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<WaterComponent>().currentYaw = degrees;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_Water_SetCurrentYaw", ex.what(), e); }
}

// ---- NPCComponent ----

static bool AS_NPC_GetAlive(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DescriptorComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<DescriptorComponent>().isAlive;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_NPC_GetAlive", ex.what(), e); }
    return false;
}

static void AS_NPC_SetAlive(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<DescriptorComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<DescriptorComponent>().isAlive = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_NPC_SetAlive", ex.what(), e); }
}

static std::string AS_NPC_GetDisplayName(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<NPCComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<NPCComponent>().displayName;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_NPC_GetDisplayName", ex.what(), e); }
    return std::string();
}

static void AS_NPC_SetDisplayName(entityid e, std::string v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<NPCComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<NPCComponent>().displayName = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_NPC_SetDisplayName", ex.what(), e); }
}

// Reads through factionOf(), so it answers correctly for the PLAYER too -- the
// player carries no NPCComponent and resolves off its ET_PLAYER descriptor.
static int AS_NPC_GetFaction(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        return static_cast<int>(factionOf(entity));
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_NPC_GetFaction", ex.what(), e); }
    return static_cast<int>(FACTION::NEUTRAL);
}

static void AS_NPC_SetFaction(entityid e, int f)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<NPCComponent>()) throw ex_ent_invalid_comp;
        if (f < 0 || f >= static_cast<int>(FACTION::FACTION_COUNT))
            throw std::runtime_error("faction out of range");
        entity.getComponent<NPCComponent>().faction = static_cast<FACTION>(f);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_NPC_SetFaction", ex.what(), e); }
}

static bool AS_NPC_IsHostile(entityid attacker, entityid target)
{
    try {
        auto& a = WorldManager::Get()->managerSystem()->getEntityByID(attacker);
        auto& b = WorldManager::Get()->managerSystem()->getEntityByID(target);
        if (!a.isValid() || !b.isValid()) throw ex_ent_invalid_name;
        return isHostile(a, b);
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_NPC_IsHostile", ex.what(), attacker); }
    return false;
}

// Collapses this NPC to NEUTRAL in factionOf(), which makes it work in BOTH
// directions at once: a pacified NPC neither attacks nor is attacked.
static void AS_NPC_SetPacified(entityid e, bool v)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<NPCComponent>()) throw ex_ent_invalid_comp;
        entity.getComponent<NPCComponent>().pacified = v;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_NPC_SetPacified", ex.what(), e); }
}

static bool AS_NPC_GetPacified(entityid e)
{
    try {
        auto& entity = WorldManager::Get()->managerSystem()->getEntityByID(e);
        if (!entity.isValid()) throw ex_ent_invalid_name;
        if (!entity.hasComponent<NPCComponent>()) throw ex_ent_invalid_comp;
        return entity.getComponent<NPCComponent>().pacified;
    }
    catch (std::exception& ex) { spdlog::error("{} entity:{} Function: AS_NPC_GetPacified", ex.what(), e); }
    return false;
}

// Faction constants (match the FACTION enum order, which is APPEND-ONLY --
// see NPCComponent.h).
static const int NPC_FACTION_NEUTRAL  = 0;
static const int NPC_FACTION_PLAYER   = 1;
static const int NPC_FACTION_UNDEAD   = 2;
static const int NPC_FACTION_CULT     = 3;
static const int NPC_FACTION_CIVILIAN = 4;

void ScriptBindings::RegisterGame(asIScriptEngine* engine)
{
	engine->SetDefaultNamespace("game");
	{
		engine->RegisterGlobalFunction("void damage(int entityId, int amount)", asFUNCTION(AS_DamageEntity), asCALL_CDECL);
		engine->RegisterGlobalFunction("void heal(int entityId, int amount)", asFUNCTION(AS_HealEntity), asCALL_CDECL);

		engine->RegisterGlobalFunction("void activateLogicEvent(int entityId, bool active)", asFUNCTION(AS_ActivateLogicComponent), asCALL_CDECL);
		engine->RegisterGlobalFunction("bool isLogicEventActive(int entityId)", asFUNCTION(AS_IsLogicComponentActivated), asCALL_CDECL);

		engine->RegisterGlobalFunction("void interact(int entityId)", asFUNCTION(as_interact), asCALL_CDECL);

		engine->RegisterGlobalFunction("void save(string filename)", asFUNCTION(AS_SaveScene), asCALL_CDECL);
		engine->RegisterGlobalFunction("void load(string filename)", asFUNCTION(AS_LoadScene), asCALL_CDECL);
		engine->RegisterGlobalFunction("void loadFresh(string filename)", asFUNCTION(AS_LoadSceneFresh), asCALL_CDECL);
		engine->RegisterGlobalFunction("void loadAt(string filename, string entryMarker)", asFUNCTION(AS_LoadSceneAt), asCALL_CDECL);
		engine->RegisterGlobalFunction("void loadFreshAt(string filename, string entryMarker)", asFUNCTION(AS_LoadSceneFreshAt), asCALL_CDECL);
		engine->RegisterGlobalFunction("string saveCheckpoint(int maxSlots)", asFUNCTION(AS_SaveCheckpoint), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("player");
	{
		engine->RegisterGlobalFunction("bool isInventoryDisplayed()", asFUNCTION(as_getPlayerInventoryDisplayState), asCALL_CDECL);

		engine->RegisterGlobalFunction("bool isLocked()", asFUNCTION(as_isplayerlocked), asCALL_CDECL);
		engine->RegisterGlobalFunction("void lock(bool locked)", asFUNCTION(as_lockplayerforinput), asCALL_CDECL);

		engine->RegisterGlobalFunction("bool isMoving()", asFUNCTION(as_isPlayerMoving), asCALL_CDECL);
		engine->RegisterGlobalFunction("bool isSwimming()", asFUNCTION(player_isswimming), asCALL_CDECL);
		engine->RegisterGlobalFunction("bool isHeadUnderWater()", asFUNCTION(player_isheadunderwater), asCALL_CDECL);

		engine->RegisterGlobalFunction("bool isBlocking()", asFUNCTION(player_isblocking), asCALL_CDECL);
		engine->RegisterGlobalFunction("void blocking(bool blocking)", asFUNCTION(player_setblocking), asCALL_CDECL);

		engine->RegisterGlobalFunction("int health()", asFUNCTION(GetPlayerHealth), asCALL_CDECL);
		engine->RegisterGlobalFunction("int max_health()", asFUNCTION(GetPlayerMaxHealth), asCALL_CDECL);

		engine->RegisterGlobalFunction("void damage(int amount)", asFUNCTION(DamagePlayer), asCALL_CDECL);
		engine->RegisterGlobalFunction("void heal(int amount)", asFUNCTION(HealPlayer), asCALL_CDECL);

		// Items are addressed by their .item filename stem. Dropping is gone
		// along with the capacity limit that made it meaningful — without one it
		// was only a way to lose the key you needed.
		engine->RegisterGlobalFunction("void give(string item)", asFUNCTION(player_giveitem), asCALL_CDECL);
		engine->RegisterGlobalFunction("void give(string item, int count)", asFUNCTION(player_giveitemcount), asCALL_CDECL);

		engine->RegisterGlobalFunction("void remove(string item)", asFUNCTION(player_removeitem), asCALL_CDECL);

		engine->RegisterGlobalFunction("bool has(string item)", asFUNCTION(player_hasitem), asCALL_CDECL);
		engine->RegisterGlobalFunction("int count(string item)", asFUNCTION(player_itemcount), asCALL_CDECL);

		engine->RegisterGlobalFunction("bool use(string item)", asFUNCTION(player_useitem), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("lockpick");
	{
		engine->RegisterGlobalFunction("bool begin(int entityId, int pins, float difficulty, int seed, int setPins, float wear, bool indestructible, bool impossible = false)", asFUNCTION(AS_Lockpick_Begin), asCALL_CDECL);
		engine->RegisterGlobalFunction("bool active()", asFUNCTION(Lockpicking::active), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("cvar");
	{
		engine->RegisterGlobalFunction("bool exists(string name)", asFUNCTION(AS_GetCVarExists), asCALL_CDECL);
		engine->RegisterGlobalFunction("string get(string name)", asFUNCTION(AS_GetCVarValue), asCALL_CDECL);
		engine->RegisterGlobalFunction("void set(string name, string value)", asFUNCTION(AS_SetCVar), asCALL_CDECL);
		engine->RegisterGlobalFunction("void remove(string name)", asFUNCTION(AS_RemoveCVar), asCALL_CDECL);
		engine->RegisterGlobalFunction("void remove_all()", asFUNCTION(AS_ClearCVars), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("console");
	{
		engine->RegisterGlobalFunction("void execute(string command)", asFUNCTION(AS_ExecuteCommand), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("autokill");
	{
		engine->RegisterGlobalFunction("uint lifetime(int entityId)",         asFUNCTION(AS_AutoKill_GetLifetime), asCALL_CDECL);
		engine->RegisterGlobalFunction("void lifetime(int entityId, uint ms)", asFUNCTION(AS_AutoKill_SetLifetime), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("interaction");
	{
		engine->RegisterGlobalFunction("bool interact(int entityId)",              asFUNCTION(AS_Interaction_Get), asCALL_CDECL);
		engine->RegisterGlobalFunction("void interact(int entityId, bool state)", asFUNCTION(AS_Interaction_Set), asCALL_CDECL);

		// What the crosshair offers to do. Empty = the stock "Interact".
		engine->RegisterGlobalFunction("string prompt(int entityId)",              asFUNCTION(AS_Interaction_GetPrompt), asCALL_CDECL);
		engine->RegisterGlobalFunction("void prompt(int entityId, string text)",   asFUNCTION(AS_Interaction_SetPrompt), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("logic");
	{
		engine->RegisterGlobalFunction("bool active(int entityId)",               asFUNCTION(AS_Logic_GetActive),   asCALL_CDECL);
		engine->RegisterGlobalFunction("void active(int entityId, bool active)", asFUNCTION(AS_Logic_SetActive),   asCALL_CDECL);
		engine->RegisterGlobalFunction("string receiver(int entityId)",          asFUNCTION(AS_Logic_GetReceiver), asCALL_CDECL);
		engine->RegisterGlobalFunction("void receiver(int entityId, string name)",asFUNCTION(AS_Logic_SetReceiver), asCALL_CDECL);

		engine->RegisterGlobalFunction("void send(int entityId, string message, float value = 1)", asFUNCTION(AS_Logic_Send), asCALL_CDECL);
		engine->RegisterGlobalFunction("void sendTo(int entityId, int target, string message, float value = 1)", asFUNCTION(AS_Logic_SendTo), asCALL_CDECL);

		// onLogicEvent(int) context getters; outside the call: "" / 0 / -1.
		engine->RegisterGlobalFunction("string message()", asFUNCTION(AS_Logic_Message), asCALL_CDECL);
		engine->RegisterGlobalFunction("float value()",    asFUNCTION(AS_Logic_Value),   asCALL_CDECL);
		engine->RegisterGlobalFunction("int sender()",     asFUNCTION(AS_Logic_Sender),  asCALL_CDECL);
	}

	engine->SetDefaultNamespace("trigger");
	{
		engine->RegisterGlobalFunction("bool triggered(int entityId)",                    asFUNCTION(AS_Trigger_GetTriggered),       asCALL_CDECL);
		engine->RegisterGlobalFunction("bool reset(int entityId)",                      asFUNCTION(AS_Trigger_GetReset),           asCALL_CDECL);
		engine->RegisterGlobalFunction("void reset(int entityId, bool reset)",          asFUNCTION(AS_Trigger_SetReset),           asCALL_CDECL);
		engine->RegisterGlobalFunction("bool singleUse(int entityId)",                  asFUNCTION(AS_Trigger_GetSingleUse),       asCALL_CDECL);
		engine->RegisterGlobalFunction("void singleUse(int entityId, bool singleUse)",  asFUNCTION(AS_Trigger_SetSingleUse),       asCALL_CDECL);
		engine->RegisterGlobalFunction("bool toggle(int entityId)",                     asFUNCTION(AS_Trigger_GetToggle),          asCALL_CDECL);
		engine->RegisterGlobalFunction("void toggle(int entityId, bool toggle)",        asFUNCTION(AS_Trigger_SetToggle),          asCALL_CDECL);
		engine->RegisterGlobalFunction("bool invert(int entityId)",                     asFUNCTION(AS_Trigger_GetInvert),          asCALL_CDECL);
		engine->RegisterGlobalFunction("void invert(int entityId, bool invert)",        asFUNCTION(AS_Trigger_SetInvert),          asCALL_CDECL);
		engine->RegisterGlobalFunction("int mask(int entityId)",                        asFUNCTION(AS_Trigger_GetMask),            asCALL_CDECL);
		engine->RegisterGlobalFunction("void mask(int entityId, int mask)",             asFUNCTION(AS_Trigger_SetMask),            asCALL_CDECL);
		engine->RegisterGlobalFunction("string entity(int entityId)",                   asFUNCTION(AS_Trigger_GetEntity),          asCALL_CDECL);
		engine->RegisterGlobalFunction("void entity(int entityId, string name)",        asFUNCTION(AS_Trigger_SetEntity),          asCALL_CDECL);
		engine->RegisterGlobalFunction("string triggeredEntity(int entityId)",          asFUNCTION(AS_Trigger_GetTriggeredEntity),  asCALL_CDECL);
	}

	engine->SetDefaultNamespace("marker");
	{
		engine->RegisterGlobalFunction("int type(int entityId)",                  asFUNCTION(AS_Marker_GetType),       asCALL_CDECL);
		engine->RegisterGlobalFunction("void type(int entityId, int type)",      asFUNCTION(AS_Marker_SetType),       asCALL_CDECL);
		engine->RegisterGlobalFunction("bool hasUpdated(int entityId)",          asFUNCTION(AS_Marker_GetHasUpdated), asCALL_CDECL);
		engine->RegisterGlobalFunction("void hasUpdated(int entityId, bool updated)", asFUNCTION(AS_Marker_SetHasUpdated), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("hp");
	{
		engine->RegisterGlobalFunction("int current(int entityId)",                    asFUNCTION(AS_HP_GetCurrent),       asCALL_CDECL);
		engine->RegisterGlobalFunction("void current(int entityId, int hp)",         asFUNCTION(AS_HP_SetCurrent),       asCALL_CDECL);
		engine->RegisterGlobalFunction("int threshold(int entityId)",                asFUNCTION(AS_HP_GetThreshold),     asCALL_CDECL);
		engine->RegisterGlobalFunction("void threshold(int entityId, int hp)",       asFUNCTION(AS_HP_SetThreshold),     asCALL_CDECL);
		engine->RegisterGlobalFunction("bool invulnerable(int entityId)",            asFUNCTION(AS_HP_GetInvulnerable),  asCALL_CDECL);
		engine->RegisterGlobalFunction("void invulnerable(int entityId, bool state)",asFUNCTION(AS_HP_SetInvulnerable),  asCALL_CDECL);
		engine->RegisterGlobalFunction("bool buddha(int entityId)",                  asFUNCTION(AS_HP_GetBuddha),        asCALL_CDECL);
		engine->RegisterGlobalFunction("void buddha(int entityId, bool state)",      asFUNCTION(AS_HP_SetBuddha),        asCALL_CDECL);
		engine->RegisterGlobalFunction("bool didReceiveDamage(int entityId)",        asFUNCTION(AS_HP_DidReceiveDamage), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("data");
	{
		engine->RegisterGlobalFunction("int size(int entityId)",                       asFUNCTION(AS_Data_Size),  asCALL_CDECL);
		engine->RegisterGlobalFunction("string get(int entityId, int index)",         asFUNCTION(AS_Data_Get),   asCALL_CDECL);
		engine->RegisterGlobalFunction("void set(int entityId, int index, string value)", asFUNCTION(AS_Data_Set), asCALL_CDECL);
		engine->RegisterGlobalFunction("void add(int entityId, string value)",        asFUNCTION(AS_Data_Add),   asCALL_CDECL);
		engine->RegisterGlobalFunction("void clear(int entityId)",                    asFUNCTION(AS_Data_Clear), asCALL_CDECL);
	}

	// Script-to-script state on one entity; see ScriptComponent::vars.
	engine->SetDefaultNamespace("vars");
	{
		engine->RegisterGlobalFunction("void setInt(int entityId, string key, int value)",                asFUNCTION(AS_Vars_SetInt),     asCALL_CDECL);
		engine->RegisterGlobalFunction("int getInt(int entityId, string key, int fallback = 0)",          asFUNCTION(AS_Vars_GetInt),     asCALL_CDECL);
		engine->RegisterGlobalFunction("void setFloat(int entityId, string key, float value)",            asFUNCTION(AS_Vars_SetFloat),   asCALL_CDECL);
		engine->RegisterGlobalFunction("float getFloat(int entityId, string key, float fallback = 0)",    asFUNCTION(AS_Vars_GetFloat),   asCALL_CDECL);
		engine->RegisterGlobalFunction("void setBool(int entityId, string key, bool value)",              asFUNCTION(AS_Vars_SetBool),    asCALL_CDECL);
		engine->RegisterGlobalFunction("bool getBool(int entityId, string key, bool fallback = false)",   asFUNCTION(AS_Vars_GetBool),    asCALL_CDECL);
		engine->RegisterGlobalFunction("void setString(int entityId, string key, string value)",          asFUNCTION(AS_Vars_SetString),  asCALL_CDECL);
		engine->RegisterGlobalFunction("string getString(int entityId, string key, string fallback = \"\")", asFUNCTION(AS_Vars_GetString), asCALL_CDECL);
		engine->RegisterGlobalFunction("void setVector3(int entityId, string key, vector3d value)",       asFUNCTION(AS_Vars_SetVector3), asCALL_CDECL);
		engine->RegisterGlobalFunction("vector3d getVector3(int entityId, string key, vector3d fallback = vector3d(0, 0, 0))", asFUNCTION(AS_Vars_GetVector3), asCALL_CDECL);
		engine->RegisterGlobalFunction("bool has(int entityId, string key)",                              asFUNCTION(AS_Vars_Has),        asCALL_CDECL);
		engine->RegisterGlobalFunction("void remove(int entityId, string key)",                           asFUNCTION(AS_Vars_Remove),     asCALL_CDECL);
	}

	engine->SetDefaultNamespace("item");
	{
		engine->RegisterGlobalFunction("string name(int entityId)",              asFUNCTION(AS_Item_GetName), asCALL_CDECL);
		engine->RegisterGlobalFunction("void name(int entityId, string item)", asFUNCTION(AS_Item_SetName), asCALL_CDECL);
		engine->RegisterGlobalFunction("string data(int entityId)",            asFUNCTION(AS_Item_GetData), asCALL_CDECL);
		engine->RegisterGlobalFunction("void data(int entityId, string data)", asFUNCTION(AS_Item_SetData), asCALL_CDECL);
	}

	engine->SetDefaultNamespace("dialog");
	{
		engine->RegisterGlobalFunction("bool active(int entityId)",                asFUNCTION(AS_Dialog_GetActive), asCALL_CDECL);
		engine->RegisterGlobalFunction("void active(int entityId, bool active)", asFUNCTION(AS_Dialog_SetActive), asCALL_CDECL);
		engine->RegisterGlobalFunction("int size(int entityId)",                 asFUNCTION(AS_Dialog_Size),      asCALL_CDECL);
		engine->RegisterGlobalFunction("string get(int entityId, int index)",    asFUNCTION(AS_Dialog_Get),       asCALL_CDECL);
		engine->RegisterGlobalFunction("void set(int entityId, int index, string line)", asFUNCTION(AS_Dialog_Set), asCALL_CDECL);
		engine->RegisterGlobalFunction("void add(int entityId, string line)",    asFUNCTION(AS_Dialog_Add),       asCALL_CDECL);
		engine->RegisterGlobalFunction("void clear(int entityId)",               asFUNCTION(AS_Dialog_Clear),     asCALL_CDECL);
	}

	engine->SetDefaultNamespace("water");
	{
		engine->RegisterGlobalFunction("vector3d shallowColor(int entityId)",             asFUNCTION(AS_Water_GetShallowColor), asCALL_CDECL);
		engine->RegisterGlobalFunction("void shallowColor(int entityId, vector3d rgb)", asFUNCTION(AS_Water_SetShallowColor), asCALL_CDECL);
		engine->RegisterGlobalFunction("vector3d deepColor(int entityId)",              asFUNCTION(AS_Water_GetDeepColor),    asCALL_CDECL);
		engine->RegisterGlobalFunction("void deepColor(int entityId, vector3d rgb)",    asFUNCTION(AS_Water_SetDeepColor),    asCALL_CDECL);
		engine->RegisterGlobalFunction("float currentSpeed(int entityId)",              asFUNCTION(AS_Water_GetCurrentSpeed), asCALL_CDECL);
		engine->RegisterGlobalFunction("void currentSpeed(int entityId, float speed)",  asFUNCTION(AS_Water_SetCurrentSpeed), asCALL_CDECL);
		engine->RegisterGlobalFunction("float currentYaw(int entityId)",                asFUNCTION(AS_Water_GetCurrentYaw),   asCALL_CDECL);
		engine->RegisterGlobalFunction("void currentYaw(int entityId, float degrees)",  asFUNCTION(AS_Water_SetCurrentYaw),   asCALL_CDECL);
	}

	engine->SetDefaultNamespace("npc");
	{
		engine->RegisterGlobalFunction("bool alive(int entityId)",                        asFUNCTION(AS_NPC_GetAlive),           asCALL_CDECL);
		engine->RegisterGlobalFunction("void alive(int entityId, bool alive)",          asFUNCTION(AS_NPC_SetAlive),           asCALL_CDECL);
		engine->RegisterGlobalFunction("string displayName(int entityId)",              asFUNCTION(AS_NPC_GetDisplayName),     asCALL_CDECL);
		engine->RegisterGlobalFunction("void displayName(int entityId, string name)",   asFUNCTION(AS_NPC_SetDisplayName),     asCALL_CDECL);

		engine->RegisterGlobalFunction("int faction(int entityId)",                     asFUNCTION(AS_NPC_GetFaction),         asCALL_CDECL);
		engine->RegisterGlobalFunction("void faction(int entityId, int faction)",       asFUNCTION(AS_NPC_SetFaction),         asCALL_CDECL);
		engine->RegisterGlobalFunction("bool isHostile(int attackerId, int targetId)",  asFUNCTION(AS_NPC_IsHostile),          asCALL_CDECL);
		engine->RegisterGlobalFunction("bool pacified(int entityId)",                   asFUNCTION(AS_NPC_GetPacified),        asCALL_CDECL);
		engine->RegisterGlobalFunction("void pacified(int entityId, bool pacified)",    asFUNCTION(AS_NPC_SetPacified),        asCALL_CDECL);

		engine->RegisterGlobalProperty("const int FACTION_NEUTRAL",  const_cast<int*>(&NPC_FACTION_NEUTRAL));
		engine->RegisterGlobalProperty("const int FACTION_PLAYER",   const_cast<int*>(&NPC_FACTION_PLAYER));
		engine->RegisterGlobalProperty("const int FACTION_UNDEAD",   const_cast<int*>(&NPC_FACTION_UNDEAD));
		engine->RegisterGlobalProperty("const int FACTION_CULT",     const_cast<int*>(&NPC_FACTION_CULT));
		engine->RegisterGlobalProperty("const int FACTION_CIVILIAN", const_cast<int*>(&NPC_FACTION_CIVILIAN));
	}

	engine->SetDefaultNamespace("");
}
