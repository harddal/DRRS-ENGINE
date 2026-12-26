#pragma once

#include <array>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <utility>

#include "anax/Component.hpp"
#include "cereal/cereal.hpp"
#include "cereal/types/vector.hpp"
#include <angelscript.h>
#include <vector2d.h>
#include <vector3d.h>

#define _entity_script_init    "void init(int)"
#define _entity_script_update  "void update(int)"
#define _entity_script_destroy "void destroy(int)"

#define _entity_script_on_interaction    "void onInteraction(int)"
#define _entity_script_on_kill_event     "void onKill(int)"
#define _entity_script_on_use_event      "void onUse(int)"
// Optional gate in front of onUse. Returning false means "using this now
// would do nothing" — a medkit at full health — which lets an auto-use item
// be STORED rather than wasted. A script without it is always usable.
#define _entity_script_can_use_event     "bool canUse(int)"
#define _entity_script_on_logic_event    "void onLogicEvent(int)"
#define _entity_script_on_player_collide "void onPlayerCollide(int)"
// DEAD HOOK. NPCSystem was the only dispatcher of this callback and it has been
// deleted; the plumbing below still binds the function but nothing ever calls it.
// A script declaring npcUpdate() will silently never run. Behaviour-driven NPCs
// own their own update loops (see CharacterBehavior). Left in place rather than
// ripped out so the binding does not have to be re-derived if a script-driven
// NPC hook is ever wanted again.
#define _entity_script_npc_update        "void npcUpdate(int)"
// A physics impact on this entity (ImpactScript). Details through the
// physx::impact*() getters, valid only during the call.
#define _entity_script_on_impact         "void onImpact(int)"

enum class ScriptHook : uint8_t
{
    Init, Update, Destroy,
    Interaction, Kill, Use, CanUse, LogicEvent, PlayerCollide,
    NpcUpdate,          // DEAD HOOK, see _entity_script_npc_update
    Impact,
    Count
};

// Declaration per hook, indexed by ScriptHook. compile() resolves every hook by
// walking this table.
inline const char* scriptHookDecl(ScriptHook h)
{
    switch (h)
    {
    case ScriptHook::Init:          return _entity_script_init;
    case ScriptHook::Update:        return _entity_script_update;
    case ScriptHook::Destroy:       return _entity_script_destroy;
    case ScriptHook::Interaction:   return _entity_script_on_interaction;
    case ScriptHook::Kill:          return _entity_script_on_kill_event;
    case ScriptHook::Use:           return _entity_script_on_use_event;
    case ScriptHook::CanUse:        return _entity_script_can_use_event;
    case ScriptHook::LogicEvent:    return _entity_script_on_logic_event;
    case ScriptHook::PlayerCollide: return _entity_script_on_player_collide;
    case ScriptHook::NpcUpdate:     return _entity_script_npc_update;
    case ScriptHook::Impact:        return _entity_script_on_impact;
    default:                        return "";
    }
}

// The numeric values are written into level files ("NAME:TYPE:DATA"). Append only.
enum class AS_DATA_TYPE
{
    INT,
    BOOL,
    FLOAT,
    STRING,
    VECTOR2,
    VECTOR3,
    NO_TYPE
};

// Script value <-> string, in the encoding level files use. Shared by save(),
// compile() and the vars:: bindings so there is exactly one format.
inline std::string encodeScriptValue(AS_DATA_TYPE type, const void* address)
{
    if (!address) return {};

    switch (type)
    {
    case AS_DATA_TYPE::INT:    return std::to_string(*static_cast<const int*>(address));
    case AS_DATA_TYPE::BOOL:   return std::to_string(*static_cast<const bool*>(address));
    case AS_DATA_TYPE::FLOAT:  return std::to_string(*static_cast<const float*>(address));
    case AS_DATA_TYPE::STRING: return *static_cast<const std::string*>(address);
    case AS_DATA_TYPE::VECTOR2:
    {
        auto* v = static_cast<const irr::core::vector2df*>(address);
        return std::to_string(v->X) + "," + std::to_string(v->Y);
    }
    case AS_DATA_TYPE::VECTOR3:
    {
        auto* v = static_cast<const irr::core::vector3df*>(address);
        return std::to_string(v->X) + "," + std::to_string(v->Y) + "," + std::to_string(v->Z);
    }
    default:
        return {};
    }
}

inline void decodeScriptValue(AS_DATA_TYPE type, const std::string& data, void* address)
{
    if (!address) return;

    switch (type)
    {
    case AS_DATA_TYPE::INT:    *static_cast<int*>(address)   = atoi(data.c_str()); break;
    case AS_DATA_TYPE::BOOL:   *static_cast<bool*>(address)  = atoi(data.c_str()) != 0 || data == "true"; break;
    case AS_DATA_TYPE::FLOAT:  *static_cast<float*>(address) = static_cast<float>(atof(data.c_str())); break;
    case AS_DATA_TYPE::STRING: *static_cast<std::string*>(address) = data; break;
    case AS_DATA_TYPE::VECTOR2:
    {
        auto* v = static_cast<irr::core::vector2df*>(address);
        const size_t c = data.find(',');
        v->X = static_cast<float>(atof(data.substr(0, c).c_str()));
        v->Y = c == std::string::npos ? 0.0f : static_cast<float>(atof(data.substr(c + 1).c_str()));
        break;
    }
    case AS_DATA_TYPE::VECTOR3:
    {
        auto* v = static_cast<irr::core::vector3df*>(address);
        const size_t c1 = data.find(',');
        const size_t c2 = c1 == std::string::npos ? std::string::npos : data.find(',', c1 + 1);
        v->X = static_cast<float>(atof(data.substr(0, c1).c_str()));
        v->Y = c1 == std::string::npos ? 0.0f : static_cast<float>(atof(data.substr(c1 + 1, c2 - c1 - 1).c_str()));
        v->Z = c2 == std::string::npos ? 0.0f : static_cast<float>(atof(data.substr(c2 + 1).c_str()));
        break;
    }
    default:
        break;
    }
}

// One exposed value waiting to be applied to a freshly compiled module. v2 files
// key it by global NAME; v1 files keyed it by the global's position in the module,
// which is kept as legacyIndex until the next save rewrites it by name.
struct ExposedScriptData
{
    std::string  name;
    int          legacyIndex = -1;
    AS_DATA_TYPE type = AS_DATA_TYPE::NO_TYPE;
    std::string  data;

    // "NAME:TYPE:DATA", or "INDEX:TYPE:DATA" for a legacy entry that never got
    // matched to a name (its script has not compiled since it was loaded).
    std::string encode() const
    {
        const std::string key = name.empty() ? std::to_string(legacyIndex) : name;
        return key + ":" + std::to_string(static_cast<unsigned int>(type)) + ":" + data;
    }

    // Accepts both forms. An AngelScript identifier cannot start with a digit, so
    // a leading digit means a v1 index entry. Entries without two colons are
    // skipped, as they always were.
    static bool decode(const std::string& entry, ExposedScriptData& out)
    {
        const size_t c1 = entry.find(':');
        const size_t c2 = c1 == std::string::npos ? std::string::npos : entry.find(':', c1 + 1);
        if (c1 == std::string::npos || c2 == std::string::npos || c1 == 0) return false;

        const std::string key = entry.substr(0, c1);
        out = ExposedScriptData();
        if (std::isdigit(static_cast<unsigned char>(key[0])))
            out.legacyIndex = atoi(key.c_str());
        else
            out.name = key;

        out.type = static_cast<AS_DATA_TYPE>(atoi(entry.substr(c1 + 1, c2 - c1 - 1).c_str()));
        out.data = entry.substr(c2 + 1);
        return true;
    }
};

// What the tags next to [export] say about a global. Editor-only presentation,
// rebuilt from the script on every compile and never serialized:
//
//     [export]
//     [tooltip "Pins in the lock, 2 to 5."]
//     int g_lockPins = 0;
//
//     [export] [hidden]          saved with the level, not shown in the panel
//     int g_lockSeed = 0;
//
// The tooltip text must be quoted. \n breaks a line, and strings written one
// after another are joined, so a long tooltip can span several source lines.
struct ExportInfo
{
    std::string tooltip;
    bool        hidden = false;
};

// One attached .asc. Each instance owns its own AngelScript module, so two scripts on
// one entity can both define update(int) or the same global name without clashing.
//
// global_values and hooks point into the AS module, not into the instance, so a
// vector<ScriptInstance> reallocating does not invalidate them.
struct ScriptInstance
{
    std::string file;               // serialized
    bool        enabled = true;     // serialized; editor checkbox

    // ---- runtime ----
    std::string module;             // assigned by ScriptManager::newModuleName() unless preset
    std::array<asIScriptFunction*, size_t(ScriptHook::Count)> hooks{};  // null = not defined
    bool initialized   = false;
    bool built         = false;     // module compiled, globals/hooks valid
    bool compileFailed = false;

    std::vector<std::pair<int, std::string>>    globals;          // (index, declaration)
    std::vector<std::pair<AS_DATA_TYPE, void*>> global_values;    // addresses inside the module
    std::vector<int>                            exposed_global_indexes;
    std::vector<ExportInfo>                     exposed_info;     // parallel to exposed_global_indexes

    // Values read from file (or captured before a reload) waiting to be applied by
    // compile(). Consumed by a successful compile; kept if the compile fails so the
    // values survive a broken edit.
    std::vector<ExposedScriptData> script_data;

    ScriptInstance() = default;
    explicit ScriptInstance(std::string f) : file(std::move(f)) {}

    asIScriptFunction* hook(ScriptHook h) const { return hooks[size_t(h)]; }

    // Identifier part of a global's declaration ("float g_speed" -> "g_speed").
    static std::string declName(const std::string& decl)
    {
        const size_t sp = decl.find_last_of(' ');
        return sp == std::string::npos ? decl : decl.substr(sp + 1);
    }

    bool isExposed(int globalIndex) const
    {
        for (int i : exposed_global_indexes)
            if (i == globalIndex) return true;
        return false;
    }

    // What save() writes: the live exported values if the module is built,
    // otherwise whatever is still pending (so a script that failed to compile
    // does not lose its level data on save).
    std::vector<ExposedScriptData> exposedValues() const
    {
        if (!built)
            return script_data;

        std::vector<ExposedScriptData> out;
        for (int idx : exposed_global_indexes)
        {
            if (idx < 0 || size_t(idx) >= global_values.size() || size_t(idx) >= globals.size()) continue;

            const auto& gv = global_values[idx];
            if (gv.first == AS_DATA_TYPE::NO_TYPE) continue;

            ExposedScriptData d;
            d.name = declName(globals[idx].second);
            d.type = gv.first;
            d.data = encodeScriptValue(gv.first, gv.second);
            out.push_back(std::move(d));
        }
        return out;
    }

    // Writes the live exposed values back into script_data by name, ready for a
    // recompile (hot reload) to restore them.
    void captureExposed()
    {
        if (built)
            script_data = exposedValues();
    }

    // A copy that owns nothing: same file, enabled flag and current values, but
    // no module, hooks or globals. Duplicating an owner (prop paste, mesh-path
    // change) must go through this -- a copied `module` would leave two owners
    // of one AngelScript module, and the second teardown would discard it twice.
    ScriptInstance detached() const
    {
        ScriptInstance s(file);
        s.enabled     = enabled;
        s.script_data = exposedValues();
        return s;
    }

    void parseData(const std::vector<std::string>& data)
    {
        for (const auto& entry : data)
        {
            ExposedScriptData d;
            if (ExposedScriptData::decode(entry, d))
                script_data.push_back(std::move(d));
        }
    }

    template <class Archive>
    void save(Archive& archive) const
    {
        std::vector<std::string> data;
        for (const auto& d : exposedValues())
            data.push_back(d.encode());

        archive(CEREAL_NVP(file), CEREAL_NVP(enabled), CEREAL_NVP(data));
    }

    template <class Archive>
    void load(Archive& archive)
    {
        archive(CEREAL_NVP(file));
        try { archive(CEREAL_NVP(enabled)); } catch (cereal::Exception&) {}

        std::vector<std::string> data;
        try { archive(CEREAL_NVP(data)); } catch (cereal::Exception&) {}
        parseData(data);
    }
};

struct ScriptComponent : anax::Component
{
    std::vector<ScriptInstance> scripts;   // list order = dispatch order

    // Per-entity blackboard for script-to-script state (vars:: bindings). Runtime
    // only, not serialized: init() sets it up. Values use the encodeScriptValue
    // format so it can join a save game or network snapshot without a new format.
    std::unordered_map<std::string, std::string> vars;

    // Any ENABLED instance defines h.
    bool has(ScriptHook h) const
    {
        for (const auto& s : scripts)
            if (s.enabled && s.hook(h)) return true;
        return false;
    }

    template <class Archive>
    void save(Archive& archive) const
    {
        archive(CEREAL_NVP(scripts));
    }

    template <class Archive>
    void load(Archive& archive)
    {
        try { archive(CEREAL_NVP(scripts)); } catch (cereal::Exception&) {}

        // An empty list also falls through: the .ent upgrade tool inserts an
        // empty <scripts/> from the schema into files still in the v1 form.
        if (!scripts.empty()) return;

        // v1: one file + "INDEX:TYPE:DATA" strings
        std::string script;
        std::vector<std::string> data;
        try { archive(CEREAL_NVP(script)); } catch (cereal::Exception&) { return; }
        try { archive(CEREAL_NVP(data)); }   catch (cereal::Exception&) {}
        if (script.empty()) return;

        ScriptInstance s(script);
        s.parseData(data);
        scripts.push_back(std::move(s));
    }
};
