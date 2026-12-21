#pragma once

#include <iostream>
#include <string>
#include <vector>

#include "anax/anax.hpp"

#include "Engine/World/Components.h"

#include <unordered_map>
#include <ctime>

#define SCRIPT_EDIT_CONTINUE_SUPPORT  true
#define SCRIPT_EDIT_CONTINUE_REINIT   false

class ScriptManager;

class ScriptSystem
    : public anax::System<anax::Requires<DescriptorComponent, ScriptComponent>>
{
public:
    // NOTE: A more appropiate place for edit-continue functionality would be the ScriptManager
    /*class FileWatcherUpdateListener : public FW::FileWatchListener
    {
    public:
        FileWatcherUpdateListener() {}

        void handleFileAction(FW::WatchID watchid, const FW::String& dir, const FW::String& filename,
                              FW::Action action) override
        {
            m_fileHasChanged = true;
            m_modifiedFile = dir + filename;
        }
    };*/

    ScriptSystem();
    ~ScriptSystem();

    void onEntityAdded(anax::Entity& entity) override;
    void onEntityRemoved(anax::Entity& entity) override;

    void update();
	void updateHotReloadWatch();

	// The prop pass of update(). Props carry their own ScriptInstance list (see
	// StaticProp::scripts) because they are not ECS entities.
	void updateProps();

    // Items: module = file stem, no hot reload.
    void compile(ScriptInstance& script);

    // Entity instances: fresh module, and the file is registered for hot reload.
    // Returns ScriptManager::compile's result.
    int compileInstance(ScriptInstance& script);

    // destroy() if the instance has been initialised, then discard its module.
    // Used by onEntityRemoved and by the editor when an instance is removed or
    // its file changes.
    static void teardownInstance(ScriptInstance& script, int entid);

    // Logs and resets the compile count/time accumulated by compileInstance().
    // Called at the end of a scene load so the cost of one module per instance
    // stays visible.
    void logCompileStats(const std::string& context);

    //void exportScript(const std::string& path, const std::string& module);
   // void importScript(const std::string& path, const std::string& module);

private:
    //FW::FileWatcher m_fileWatcher;
    //FW::WatchID m_watchid;

    static bool m_fileHasChanged;
    static std::string m_modifiedFile;

    void watchFile(const std::string& path);

    std::unordered_map<std::string, std::time_t> m_scriptModTimes;
    double m_nextPollTime = 0.0;

    double m_compileMs    = 0.0;
    int    m_compileCount = 0;
};
