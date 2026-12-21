#pragma once

#include <exception>

#include "Engine/Types.h"

class exception_script_entity_name_invalid
    : public std::exception
{
public:
    const char* what() const throw() override { return "Script Exception! Invalid entity name/id parameter. Entity: "; }
};

class exception_script_entity_component_invalid
    : public std::exception
{
public:
    const char* what() const throw() override { return "Script Exception! Entity does not contain specified component. Entity: "; }
};

extern exception_script_entity_name_invalid ex_ent_invalid_name;
extern exception_script_entity_component_invalid ex_ent_invalid_comp;

// ---------------------------------------------------------------------------
// Binding error log
//
// A failing binding called from update() fails on EVERY frame, so logging from
// the catch block directly buries the rest of the log under one line per frame
// per script. logScriptIdError keeps the first line for each (function, id)
// pair and counts the rest; the count is reported by clearScriptIdErrorLog,
// which a scene load calls so the next scene starts with a clean slate.
//
// It also recognises a prop handle (see Types.h) and says so, because the most
// common cause is an entity script attached to a static prop.
// ---------------------------------------------------------------------------
void logScriptIdError(const char* what, entityid id, const char* fn);
void clearScriptIdErrorLog();
