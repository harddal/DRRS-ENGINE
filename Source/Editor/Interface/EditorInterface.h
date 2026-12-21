#pragma once

#include <string>
#include <vector>
#include "Editor/SceneInteractionManager.h"

enum class ENTITY_COMPONENT;
struct ScriptInstance;

struct EditorWindowData
{
	bool draw_menubar_main = true;

	bool draw_window_hiearchy          = true;
	bool draw_window_prop_ent          = true;
	bool draw_window_prop_scene        = false; // closed by its Save/Cancel only
	bool draw_window_help_about        = false;
	bool draw_window_spawn_entity      = true;
    bool draw_window_spawn_prefab      = false;
    bool draw_window_spawn_mesh        = false;
    bool draw_window_texture_browser   = false;
    bool draw_window_scene_stats       = false;
    bool draw_window_console           = false;
    bool draw_window_log               = true;
    bool draw_window_editor_settings   = false;
    bool draw_window_add_component     = false;
	bool draw_window_entity_debug_info = false;
	bool draw_window_entity_builder    = false;
    bool draw_window_spawn_prop        = true;
    bool draw_window_prop_prop         = false;
    bool draw_window_vegetation_painter = false;
    bool draw_window_texture_painter    = false;
    bool draw_window_brush_editor       = false;
    bool draw_window_viewport           = true;
    bool draw_window_script_editor      = false;
    bool draw_window_particle_designer  = false;
    bool draw_window_mixamo_importer    = false;
    bool draw_window_run_tool           = false;

    bool draw_toolbar    = true;
    bool draw_statusbar  = true;
};

namespace EditorInterface
{
    void draw();

    void detectKeyShortcuts();

    void loadEntityList();
    void loadPrefabList();
    void loadMeshList();
    void loadTextureList();

	void function_open_scene();

	// Return true only when the scene actually reached disk — a cancelled
	// Save As dialog reports false so callers (the quit prompt) can stay put.
	bool funtion_save_scene();
	bool function_save_scene_as();

	void function_play_scene();
	void function_showhide_menubar();

	// Installed as Engine's quit-request handler for the lifetime of the editor
	// state. Always vetoes the immediate quit and raises draw_quit_prompt().
	bool function_request_quit();
	void draw_quit_prompt();

	// Raised by function_play_scene() when the scene has no MT_PLAYER_START
	// marker at all, or when two of them share a name — any number of starts is
	// fine as long as the names differ, since a transition arrives at one BY name.
	// Consumed the next frame, same as draw_quit_prompt().
	void draw_invalid_playerstart_prompt();

	void draw_menubar_main();
	void draw_window_viewport();

	// Lays out the dock nodes from scratch. Runs automatically when MainDockSpace
	// has no saved layout (fresh install, deleted imgui.ini) and from View > Reset Layout.
	void reset_dock_layout();
	void draw_window_spawn_entity();
    void draw_window_spawn_prefab();
    void draw_window_spawn_mesh();
	void draw_window_hierarchy();
	void draw_window_prop_scene();
	void draw_window_prop_ent(bool display_override = false);
    void draw_window_texture_browser();
	void draw_window_help_about();
    void draw_window_scene_stats();
    void draw_window_console();
    void draw_window_log();
    void draw_window_editor_settings();
    void draw_window_add_component();
	void draw_window_entity_debug_info();
	void draw_window_entity_builder();
    void draw_window_spawn_prop();
    void draw_window_prop_prop();
    void draw_window_vegetation_painter();
    void draw_window_texture_painter();
    void draw_window_brush_editor();
    void draw_window_script_editor();
    void open_script_in_editor(const std::string& path);
    void draw_window_particle_designer();
    void draw_window_mixamo_importer();
    void draw_window_run_tool();          // EditorInterface_RunTool.cpp
    void draw_menu_run_tool();            // Tools > Run Tool submenu
    void show_run_tool(const char* id);   // open the window on a tool (nullptr = keep current)
    void draw_toolbar();
    void draw_statusbar();

    // Entity Properties, Brush Editor and Constraint Tool: exactly one is open.
    // Every way in (toolbar, shortcut, menu, hierarchy click) goes through
    // showExclusivePanel; nothing switches one off except selecting another.
    // Closing the Brush Editor or leaving the Constraint Tool any other way
    // (window X, Esc, a painter taking over) falls back to Entity.
    enum class ExclusivePanel { ENTITY, BRUSH, CONSTRAINT };
    void showExclusivePanel(ExclusivePanel panel);   // on, and the other two off
    bool isExclusivePanelOpen(ExclusivePanel panel);
    void ensureExclusivePanel();                     // per frame: none open -> Entity

    // requestId identifies the calling field; the caller polls g_textureBrowserRequestID
    // against its own id and reads g_currentSelectedTexture (full "content/texture/....ext"
    // path) once the browser closes with a selection.
    void show_window_texture_browser(const std::string& requestId);

	bool draw_component_properties(ENTITY_COMPONENT component, anax::Entity &entity);

	// The attached-script list UI, shared by an entity's ScriptComponent and a
	// static prop's own list. ownerId is the id the hooks are dispatched with:
	// an entity id, or propHandleFromId(prop.id) for a prop.
	void draw_script_list(std::vector<ScriptInstance>& scripts, int ownerId);
	void add_component(ENTITY_COMPONENT component, anax::Entity &entity);
	bool has_component(ENTITY_COMPONENT component, anax::Entity &entity);
};
