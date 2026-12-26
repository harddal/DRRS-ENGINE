#include "ScriptManager.h"

#include <memory>

#include <spdlog/spdlog.h>

#include "angelscript/sdk/add_on/scriptstdstring/scriptstdstring.h"
#include "angelscript/sdk/add_on/scriptarray/scriptarray.h"
#include "angelscript/sdk/add_on/scriptbuilder/scriptbuilder.h"
#include "angelscript/sdk/add_on/scriptmath/scriptmath.h"
#include "angelscript/sdk/add_on/scriptmath/scriptmathcomplex.h"
#include "angelscript/sdk/add_on/scriptfile/scriptfile.h"
#include "angelscript/sdk/add_on/scriptfile/scriptfilesystem.h"

#include "Engine/Resource/FilePaths.h"

#include "Engine/World/Components/ScriptComponent.h"
#include "Engine/World/Components/TransformComponent.h"


//#define AS_SCRIPT_FULL_OPTIMIZE

using namespace std;

ScriptManager* ScriptManager::s_Instance = nullptr;

ScriptManager::ScriptManager()
{
    if (s_Instance) { Utility::Error("Pointer to class \'ScriptManager\' is invalid"); }
    s_Instance = this;

    m_engine = asCreateScriptEngine(ANGELSCRIPT_VERSION);
    if (!m_engine) { Utility::Error("Failed to create the script engine"); }
    spdlog::info("AngelScript Version {}", ANGELSCRIPT_VERSION_STRING);

    m_engine->SetMessageCallback(asFUNCTION(MessageCallback), nullptr, asCALL_CDECL);

    ConfigureEngine(m_engine);

    m_executionContext = m_engine->CreateContext();
    if (!m_executionContext) { Utility::Error("Failed to create the global script context"); }
}

ScriptManager::~ScriptManager()
{
    m_executionContext->Release();
    m_engine->ShutDownAndRelease();

    s_Instance = nullptr;
}

// May not work at all, need to refactor
int ScriptManager::execute(std::string module, std::string function, int entid)
{
    int r = 0;

    asIScriptFunction* func = m_engine->GetModule(module.c_str())->GetFunctionByDecl(function.c_str());
    /*if (func == 0) {

		spdlog::warn("ScriptManager - Script Compile Error: Main entry point not defined in script module [" + module + "]", LOG_WARNING);
        return 0;
    }*/

    r = m_executionContext->Prepare(func);
    if (r < 0)
    {
        spdlog::warn("Failed to prepare the script context");
        return 0;
    }
    m_executionContext->SetArgDWord(0, entid);
    r = m_executionContext->Execute();
    if (r != asEXECUTION_FINISHED)
    {
        if (r == asEXECUTION_ABORTED)
        {
            spdlog::error("--> The script module [" + module + "] was aborted before it could finish");
        }
        else if (r == asEXECUTION_EXCEPTION)
        {
            spdlog::error("The script module [" + module + "] ended with an exception");

            func = m_executionContext->GetExceptionFunction();
            spdlog::debug("    func: " + string(func->GetDeclaration()));
            spdlog::debug("    modl: " + string(func->GetModuleName()));
            spdlog::debug("    sect: " + string(func->GetScriptSectionName()));
            spdlog::debug("    line: " + to_string(m_executionContext->GetExceptionLineNumber()));
            spdlog::debug("    desc: " + string(m_executionContext->GetExceptionString()));
        }
        else
            spdlog::error(
                "--> The script module [" + module + "] ended for some unforeseen reason (" + to_string(r) +
                string(")"));
    }
    else { auto returnValue = m_executionContext->GetReturnFloat(); }

    m_executionContext->Release();

    return 0;
}

int ScriptManager::run(asIScriptFunction* func, const std::string& module, int entid, bool* ret)
{
    if (!func)
        return asNO_FUNCTION;

    // A hook is already running on the shared context: this call came from inside
    // it. Save its state, run ours, then restore it.
    const bool nested = m_executionContext->GetState() == asEXECUTION_ACTIVE;
    if (nested)
    {
        const int pr = m_executionContext->PushState();
        if (pr < 0)
        {
            spdlog::error("ScriptManager - Could not nest a call into module '{}' ({})", module, pr);
            return pr;
        }
    }

    auto r = m_executionContext->Prepare(func);
    if (r < 0)
    {
        switch (r)
        {
        case asCONTEXT_ACTIVE:
            spdlog::error("ScriptManager - Failed to prepare a call in module '{}'. Context is already active/suspended", module); break;
        case asINVALID_ARG:
            spdlog::error("ScriptManager - Failed to prepare a call in module '{}'. Invalid function argument", module); break;
        case asOUT_OF_MEMORY:
            spdlog::error("ScriptManager - Failed to prepare a call in module '{}'. Out of memory allocating the call stack", module); break;
        default:
            spdlog::error("ScriptManager - Failed to prepare a call in module '{}' ({})", module, r); break;
        }

        if (nested) m_executionContext->PopState();
        return r;
    }

    m_executionContext->SetArgDWord(0, entid);
    r = m_executionContext->Execute();

    if (r == asEXECUTION_FINISHED)
    {
        // AngelScript returns bool in the low byte of the return register.
        if (ret) *ret = m_executionContext->GetReturnByte() != 0;
    }
    else if (r == asEXECUTION_ABORTED)
    {
        spdlog::debug("--> The script module [" + module + "] was aborted before it could finish");
    }
    else if (r == asEXECUTION_EXCEPTION)
    {
        spdlog::warn("--> The script module [" + module + "] ended with an exception");

        auto exFunc = m_executionContext->GetExceptionFunction();
        if (exFunc)
        {
            spdlog::debug("    func: " + string(exFunc->GetDeclaration()));
            spdlog::debug("    modl: " + string(exFunc->GetModuleName() ? exFunc->GetModuleName() : ""));
            spdlog::debug("    sect: " + string(exFunc->GetScriptSectionName() ? exFunc->GetScriptSectionName() : ""));
        }
        spdlog::debug("    line: " + to_string(m_executionContext->GetExceptionLineNumber()));
        spdlog::debug("    desc: " + string(m_executionContext->GetExceptionString()));
    }
    else
    {
        spdlog::debug(
            "--> The script module [" + module + "] ended for some unforeseen reason (" + to_string(r) + ")");
    }

    if (nested) m_executionContext->PopState();
    return r;
}

int ScriptManager::execute(const ScriptInstance& s, ScriptHook h, int entid)
{
    run(s.hook(h), s.module, entid, nullptr);
    return 0;
}

bool ScriptManager::executeBool(const ScriptInstance& s, ScriptHook h, int entid, bool fallback)
{
    if (!s.hook(h))
        return fallback;

    bool result = fallback;
    if (run(s.hook(h), s.module, entid, &result) != asEXECUTION_FINISHED)
    {
        spdlog::warn("ScriptManager - predicate in module [" + s.module + "] did not complete");
        return fallback;
    }

    return result;
}

void ScriptManager::dispatch(ScriptComponent& c, ScriptHook h, int entid)
{
    // By index, re-reading size() each step. Kills are deferred, so a hook should
    // never change the list -- this is cheap insurance.
    for (size_t i = 0; i < c.scripts.size(); ++i)
    {
        const ScriptInstance& s = c.scripts[i];
        if (!s.enabled || !s.initialized || !s.hook(h)) continue;

        execute(s, h, entid);
    }
}

bool ScriptManager::all(ScriptComponent& c, ScriptHook h, int entid, bool fallback)
{
    bool any = false;

    for (size_t i = 0; i < c.scripts.size(); ++i)
    {
        const ScriptInstance& s = c.scripts[i];
        if (!s.enabled || !s.initialized || !s.hook(h)) continue;

        any = true;
        if (!executeBool(s, h, entid, fallback))
            return false;
    }

    return any ? true : fallback;
}

void ScriptManager::MessageCallback(const asSMessageInfo* msg, void* param)
{
    const char* type = "Script Exception";
    if (msg->type == asMSGTYPE_WARNING) { type = "Script Warning"; }
    else
        if (msg->type == asMSGTYPE_INFORMATION) { type = "Script Info"; }

    spdlog::error(
        string(msg->section) + "(" + to_string(msg->row) + ", " + to_string(msg->col) + ") : " + string(type) + " : " +
        string(msg->message));
}

void ScriptManager::ConfigureEngine(asIScriptEngine* engine)
{
#ifdef AS_SCRIPT_FULL_OPTIMIZE
	engine->SetEngineProperty(asEP_BUILD_WITHOUT_LINE_CUES, true);
#endif

    RegisterScriptArray(engine, true);

    RegisterScriptMath(engine);
    RegisterScriptMathComplex(engine);

    RegisterStdString(engine);
    RegisterStdStringUtils(engine);

    RegisterScriptFile(engine);
    RegisterScriptFileSystem(engine);

    ScriptBindings::RegisterBindings(engine);
}

int ScriptManager::compile(std::string filename, std::string module)
{
    int r;

    CScriptBuilder builder;

    r = builder.StartNewModule(m_engine, module.c_str());
    if (r < 0)
    {
        spdlog::warn("ScriptManager - Failed to start new module [" + module + "]");
        return r;
    }

    r = builder.AddSectionFromFile(filename.c_str());
    if (r < 0)
    {
        spdlog::warn("ScriptManager - Failed to add script file " + filename);
        return r;
    }

    r = builder.BuildModule();
    if (r < 0)
    {
        spdlog::warn("ScriptManager - Failed to build the module [" + module + "]");
        return r;
    }

    return r;
}

static AS_DATA_TYPE dataTypeFromDecl(const std::string& decl)
{
    const auto type = decl.substr(0, decl.find_first_of(' '));

    if (type == "int")      return AS_DATA_TYPE::INT;
    if (type == "bool")     return AS_DATA_TYPE::BOOL;
    if (type == "float")    return AS_DATA_TYPE::FLOAT;
    if (type == "string")   return AS_DATA_TYPE::STRING;
    if (type == "vector2d") return AS_DATA_TYPE::VECTOR2;
    if (type == "vector3d") return AS_DATA_TYPE::VECTOR3;

    // uint, double, arrays, handles, const ... -- not editable, never saved
    return AS_DATA_TYPE::NO_TYPE;
}

// Text of the quoted string(s) in a tag's argument, adjacent strings joined.
// False if there is no string in it at all.
static bool quotedText(const std::string& arg, std::string& out)
{
    bool found  = false;
    bool inside = false;

    for (size_t i = 0; i < arg.size(); ++i)
    {
        const char c = arg[i];

        if (c == '"')
        {
            inside = !inside;
            found  = true;
        }
        else if (inside && c == '\\' && i + 1 < arg.size())
        {
            const char e = arg[++i];
            if (e == 'n')      out += '\n';
            else if (e == 't') out += '\t';
            else               out += e;      // an escaped quote or backslash
        }
        else if (inside)
        {
            out += c;
        }
    }

    return found;
}

// Reads the [..] tags in front of one global. Returns whether it is [export]ed;
// tags this does not know are ignored, as they always were.
static bool parseExportTags(const std::vector<std::string>& tags, const std::string& file,
    const std::string& decl, ExportInfo& info)
{
    static const char* const space = " \t\r\n";
    bool exported = false;

    for (const auto& tag : tags)
    {
        const size_t begin = tag.find_first_not_of(space);
        if (begin == std::string::npos) continue;

        const size_t      end  = tag.find_first_of(" \t\r\n\"", begin);
        const std::string name = tag.substr(begin, end == std::string::npos ? end : end - begin);

        if (name == "export")
            exported = true;
        else if (name == "hidden")
            info.hidden = true;
        else if (name == "tooltip")
        {
            info.tooltip.clear();
            if (end == std::string::npos || !quotedText(tag.substr(end), info.tooltip))
                spdlog::warn("{}: [tooltip] on '{}' needs its text in quotes", file, ScriptInstance::declName(decl));
        }
    }

    return exported;
}

int ScriptManager::compile(ScriptInstance& s)
{
    if (s.module.empty())
        s.module = newModuleName();

    s.built = false;
    s.compileFailed = true;
    s.hooks.fill(nullptr);
    s.globals.clear();
    s.global_values.clear();
    s.exposed_global_indexes.clear();
    s.exposed_info.clear();

    int r;

    CScriptBuilder builder;

    r = builder.StartNewModule(m_engine, s.module.c_str());
    if (r < 0)
    {
        spdlog::warn("ScriptManager - Failed to start new module [" + s.module + "]");
        return r;
    }

    r = builder.AddSectionFromFile(s.file.c_str());
    if (r < 0)
    {
        spdlog::warn("ScriptManager - Failed to add script file " + s.file);
        return r;
    }

    r = builder.BuildModule();
    if (r < 0)
    {
        spdlog::warn("ScriptManager - Failed to build the module [" + s.module + "] from " + s.file);
        return r;
    }

    asIScriptModule* mod = builder.GetModule();

    // Populate the list of global vars index and names
    const int count = mod->GetGlobalVarCount();
    for (auto n = 0; n < count; n++)
    {
        auto decl = string(mod->GetGlobalVarDeclaration(n));
        s.globals.emplace_back(n, decl);

        ExportInfo info;
        if (parseExportTags(builder.GetMetadataForVar(n), s.file, decl, info))
        {
            s.exposed_global_indexes.emplace_back(n);
            s.exposed_info.emplace_back(std::move(info));
        }

        s.global_values.emplace_back(dataTypeFromDecl(decl), mod->GetAddressOfGlobalVar(n));
    }

    // Apply pending exposed values. By name for v2 data, by position for v1 data;
    // either way only onto a global that is still [export] and of the same type.
    for (const auto& ex : s.script_data)
    {
        int target = -1;

        if (!ex.name.empty())
        {
            for (int idx : s.exposed_global_indexes)
            {
                if (ScriptInstance::declName(s.globals[idx].second) == ex.name) { target = idx; break; }
            }

            if (target < 0)
            {
                spdlog::debug("{}: exposed '{}' no longer exists, value dropped", s.file, ex.name);
                continue;
            }
        }
        else if (ex.legacyIndex >= 0 && size_t(ex.legacyIndex) < s.global_values.size() && s.isExposed(ex.legacyIndex))
        {
            target = ex.legacyIndex;
        }
        else
        {
            continue;
        }

        const auto& gv = s.global_values[target];
        if (gv.first == AS_DATA_TYPE::NO_TYPE)
            continue;

        if (gv.first != ex.type)
        {
            spdlog::warn("{}: exposed '{}' changed type, value dropped",
                s.file, ScriptInstance::declName(s.globals[target].second));
            continue;
        }

        decodeScriptValue(gv.first, ex.data, gv.second);
    }
    s.script_data.clear();

    for (size_t h = 0; h < size_t(ScriptHook::Count); ++h)
        s.hooks[h] = mod->GetFunctionByDecl(scriptHookDecl(static_cast<ScriptHook>(h)));

    s.built = true;
    s.compileFailed = false;

    return r;
}

void ScriptManager::discard(ScriptInstance& s)
{
    // Null the hooks first -- do NOT Release() them, the module owns them.
    s.hooks.fill(nullptr);
    s.globals.clear();
    s.global_values.clear();
    s.exposed_global_indexes.clear();
    s.exposed_info.clear();
    s.built = false;

    if (!s.module.empty())
        m_engine->DiscardModule(s.module.c_str());

    s.module.clear();
}
