#pragma once

#include "Engine/World/Components/ScriptComponent.h"

#include "angelscript.h"

#include "Engine/Script/Bindings.h"

class ScriptManager
{
public:
    ScriptManager();
    ~ScriptManager();

	static void destroy() {
		delete s_Instance;
		s_Instance = nullptr;
	}

    int execute(std::string module, std::string function, int entid = 0xFFFF);

    // Runs one hook of one instance. Returns 0; a hook the instance does not
    // define is a no-op.
    int execute(const ScriptInstance& s, ScriptHook h, int entid = 0xFFFF);

    // For a script function declared to return bool, e.g. canUse. 'fallback' is
    // returned when the hook is missing or the call does not complete, so a broken
    // script fails OPEN rather than making an item permanently unusable.
    bool executeBool(const ScriptInstance& s, ScriptHook h, int entid = 0xFFFF, bool fallback = true);

    // Every ENABLED, INITIALIZED instance that defines h, in list order.
    void dispatch(ScriptComponent& c, ScriptHook h, int entid);

    // AND across every enabled, initialized instance that defines h; short-circuits
    // on the first false. No instance defines it -> fallback.
    bool all(ScriptComponent& c, ScriptHook h, int entid, bool fallback = true);

    // "ent_mod_<n>" from a monotonic counter. Every entity script instance gets one.
    std::string newModuleName() { return "ent_mod_" + std::to_string(m_moduleCounter++); }

    int compile(std::string filename, std::string module);

    // Builds s.file into s.module (a fresh name if empty), collects globals, applies
    // pending script_data and resolves hooks. A live instance must be discard()ed
    // first. Returns < 0 on failure and sets s.compileFailed.
    int compile(ScriptInstance& s);

    // DiscardModule + null hooks + clear globals and the module name. Does NOT run
    // destroy(); that is the caller's decision.
    void discard(ScriptInstance& s);

    int removeModule(std::string module) const { return m_engine->DiscardModule(module.c_str()); }

    asIScriptEngine* getEngine() { return m_engine; }

    static ScriptManager* Get() { return s_Instance; }

private:
    static ScriptManager* s_Instance;

    static void MessageCallback(const asSMessageInfo* msg, void* param);

    void ConfigureEngine(asIScriptEngine* engine);

    // Prepare + run 'func' on the shared context. Nests via PushState when a hook
    // is already running (scene::load tears the world down synchronously, which
    // now runs destroy() from inside the calling hook). 'ret' receives the low
    // byte of the return value when non-null. Returns the Execute() result, or a
    // negative AS error code if the call could not be set up.
    int run(asIScriptFunction* func, const std::string& module, int entid, bool* ret);

    static void LineCallback(asIScriptContext* ctx, unsigned long* timeOut) { if (*timeOut < 1000/*timeGetTime()*/) { ctx->Abort(); } };

    asIScriptEngine* m_engine;
    asIScriptContext* m_executionContext;

    unsigned long m_moduleCounter = 0;
};
