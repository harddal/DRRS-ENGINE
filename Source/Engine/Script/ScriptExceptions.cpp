#include "ScriptExceptions.h"

#include <string>
#include <unordered_map>

#include <spdlog/spdlog.h>

exception_script_entity_name_invalid ex_ent_invalid_name;
exception_script_entity_component_invalid ex_ent_invalid_comp;

namespace {
    // key: function name + id. Value: how many times it has been suppressed.
    std::unordered_map<std::string, unsigned int> s_idErrors;
}

void logScriptIdError(const char* what, entityid id, const char* fn)
{
    const std::string key = std::string(fn ? fn : "?") + "#" + std::to_string(id);

    auto it = s_idErrors.find(key);
    if (it != s_idErrors.end())
    {
        ++it->second;          // already reported -- count it and stay quiet
        return;
    }

    s_idErrors.emplace(key, 0u);

    if (isPropHandle(id))
    {
        // Not a broken id: a prop script passing its own handle to a binding
        // that only knows about ECS entities.
        spdlog::error("Script Exception! prop {} is a static prop, not an entity, so Function: {} cannot act on it. "
                      "Use the prop:: namespace (see content/script/prop/prop.asc). Reported once per prop.",
                      propIdFromHandle(id), fn ? fn : "?");
    }
    else
    {
        spdlog::error("{}\'{}\' Function: {} (reported once per id)", what ? what : "Script Exception! ", id, fn ? fn : "?");
    }
}

void clearScriptIdErrorLog()
{
    unsigned int suppressed = 0;
    for (const auto& e : s_idErrors) suppressed += e.second;

    if (suppressed)
        spdlog::warn("Script binding errors: {} repeat(s) of {} unique error(s) were suppressed.",
                     suppressed, s_idErrors.size());

    s_idErrors.clear();
}
