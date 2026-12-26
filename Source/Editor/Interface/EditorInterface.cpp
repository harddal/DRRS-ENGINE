#include "EditorInterface.h"
#include "EditorInterface_Internal.h"

#include "Editor/EditorState.h"
#include "Editor/ImGuiLogSink.h"

#include "Engine/Resource/FilePaths.h"
#include "Utility/Utility.h"

#include <IMGUI/imgui.h>
#include <IMGUI/imgui_internal.h>   // DockBuilder* for the default layout
#include "Engine/Interface/ImGuiExtensions.h"

#include "Shlwapi.h"

#include "Engine/Engine.h"
#include "Game/Components.h"

#include <spdlog/spdlog.h>

#include <string>
#include <vector>
#include <utility>     // std::pair, for the player-start name tally
#include <algorithm>   // std::find_if, same

// ---- Core cross-file state (extern'd in EditorInterface_Internal.h) ----
EditorWindowData m_windowData;

// Raised by View > Reset Layout. Acted on at the top of the next frame, because the
// DockBuilder API must run before DockSpace() and before the windows it docks are
// submitted — the menu bar is drawn after both.
bool g_resetDockLayout = false;
std::string g_currentScenePath;
std::vector<entityid> g_undoEntities;

void SetIMGUI_SceneEditorTheme()
{
	// Accent: steel blue  #1A6CB0 / hover #2580CC / active #105088
	// Base:   mid slate   #222530 / panel #2A2E3C / raised #313649

	// -- Text --
	ImGui::PushStyleColor(ImGuiCol_Text,                ImVec4(0.880f, 0.890f, 0.910f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_TextDisabled,        ImVec4(0.420f, 0.440f, 0.480f, 1.000f));

	// -- Backgrounds --
	ImGui::PushStyleColor(ImGuiCol_WindowBg,            ImVec4(0.165f, 0.176f, 0.220f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_PopupBg,             ImVec4(0.145f, 0.153f, 0.192f, 0.980f));
	ImGui::PushStyleColor(ImGuiCol_MenuBarBg,           ImVec4(0.118f, 0.125f, 0.157f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_Border,              ImVec4(0.255f, 0.267f, 0.325f, 1.000f));

	// -- Widget surfaces (inputs, checkboxes, combos) --
	ImGui::PushStyleColor(ImGuiCol_FrameBg,             ImVec4(0.200f, 0.212f, 0.263f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_FrameBgHovered,      ImVec4(0.235f, 0.247f, 0.306f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_FrameBgActive,       ImVec4(0.102f, 0.196f, 0.333f, 1.000f));

	// -- Headers (tree nodes, selectables, collapsing headers) --
	ImGui::PushStyleColor(ImGuiCol_Header,              ImVec4(0.102f, 0.224f, 0.400f, 0.600f));
	ImGui::PushStyleColor(ImGuiCol_HeaderHovered,       ImVec4(0.145f, 0.408f, 0.698f, 0.800f));
	ImGui::PushStyleColor(ImGuiCol_HeaderActive,        ImVec4(0.145f, 0.408f, 0.698f, 1.000f));

	// -- Title bars --
	ImGui::PushStyleColor(ImGuiCol_TitleBg,             ImVec4(0.118f, 0.125f, 0.157f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_TitleBgCollapsed,    ImVec4(0.118f, 0.125f, 0.157f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_TitleBgActive,       ImVec4(0.102f, 0.216f, 0.388f, 1.000f));

	// -- Buttons --
	ImGui::PushStyleColor(ImGuiCol_Button,              ImVec4(0.122f, 0.129f, 0.161f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_ButtonHovered,       ImVec4(0.145f, 0.408f, 0.698f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_ButtonActive,        ImVec4(0.102f, 0.314f, 0.565f, 1.000f));

	// -- Sliders & checkmarks --
	ImGui::PushStyleColor(ImGuiCol_SliderGrab,          ImVec4(0.145f, 0.408f, 0.698f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_SliderGrabActive,    ImVec4(0.200f, 0.490f, 0.800f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_CheckMark,           ImVec4(0.200f, 0.540f, 0.900f, 1.000f));

	// -- Scrollbar --
	ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab,       ImVec4(0.255f, 0.267f, 0.325f, 1.000f));

	// -- Separators --
	ImGui::PushStyleColor(ImGuiCol_Separator,           ImVec4(0.255f, 0.267f, 0.325f, 1.000f));

	// -- Tabs --
	ImGui::PushStyleColor(ImGuiCol_Tab,                 ImVec4(0.130f, 0.137f, 0.173f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_TabHovered,          ImVec4(0.118f, 0.314f, 0.553f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_TabActive,           ImVec4(0.102f, 0.224f, 0.416f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_TabUnfocused,        ImVec4(0.130f, 0.137f, 0.173f, 1.000f));
	ImGui::PushStyleColor(ImGuiCol_TabUnfocusedActive,  ImVec4(0.082f, 0.165f, 0.298f, 1.000f));

	// -- Docking --
	ImGui::PushStyleColor(ImGuiCol_DockingPreview,      ImVec4(0.145f, 0.408f, 0.698f, 0.700f));
	ImGui::PushStyleColor(ImGuiCol_DockingEmptyBg,      ImVec4(0.118f, 0.125f, 0.157f, 1.000f));
}

void EditorInterface::draw()
{
	SetIMGUI_SceneEditorTheme();

	detectKeyShortcuts();

	ImGuiIO& io = ImGui::GetIO();

	// Anchor the host to the main viewport, never to (0,0). Once panels can be torn
	// out of the main window, ImGui coordinates are desktop-absolute and (0,0) means
	// the top-left of the PRIMARY MONITOR — which would drag the whole editor UI off
	// onto the wrong screen whenever the window is not there.
	//
	// Pos/Size deliberately, not WorkPos/WorkSize: BeginMainMenuBar() already shrinks
	// the viewport's work rect, and menubar_h is subtracted manually below, so the
	// work rect would take the menu bar off twice.
	const ImGuiViewport* mainViewport = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(mainViewport->Pos);
	ImGui::SetNextWindowSize(mainViewport->Size);
	ImGui::SetNextWindowViewport(mainViewport->ID);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
	ImGui::Begin("editor_main_window", nullptr,
	             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
	             ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing |
	             ImGuiWindowFlags_NoNavFocus |
	             ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoMouseInputs);
	ImGui::PopStyleVar(2); // WindowPadding + WindowBorderSize — only needed for this host window
	{
		const float menubar_h   = ImGui::GetFrameHeight();
		const float toolbar_h   = m_windowData.draw_toolbar   ? ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y * 2.0f : 0.0f;
		const float statusbar_h = m_windowData.draw_statusbar ? ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.y        : 0.0f;

		ImGui::SetCursorPosY(menubar_h + toolbar_h);
		float ds_height = mainViewport->Size.y - menubar_h - toolbar_h - statusbar_h;
		// PassthruCentralNode is gone: the central node now holds a real Viewport panel
		// rather than a transparent hole onto the backbuffer, and Passthru would strip
		// the central node of its hit target.
		const ImGuiID dockspaceId = ImGui::GetID("MainDockSpace");

		// The DockBuilder calls must happen BEFORE DockSpace() submits the node, and
		// before any of the windows they reference are submitted. View > Reset Layout
		// raises the same flag, deferred to the next frame for the same reason.
		//
		// Two cases trigger an automatic rebuild: no dockspace node at all (fresh
		// install, or config/imgui.ini deleted), and an ini written before the Viewport
		// panel existed — that one has a perfectly good dockspace but no home for the
		// 3D view, which would otherwise show up floating over the editor.
		{
			static bool s_checkedViewportDocked = false;

			bool rebuild = g_resetDockLayout || ImGui::DockBuilderGetNode(dockspaceId) == nullptr;

			if (!rebuild && !s_checkedViewportDocked)
			{
				const ImGuiWindowSettings* vp = ImGui::FindWindowSettingsByID(ImHashStr("Viewport"));
				if (vp == nullptr || vp->DockId == 0)
					rebuild = true;

				s_checkedViewportDocked = true;
			}

			if (rebuild)
			{
				g_resetDockLayout = false;
				reset_dock_layout();
			}
		}

		ImGui::DockSpace(dockspaceId, ImVec2(0.0f, ds_height));

		// Restore opaque WindowBg for all child windows drawn inside this fullscreen container.
		ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.165f, 0.176f, 0.220f, 1.0f));

		draw_menubar_main();

		draw_window_spawn_entity();
		draw_window_spawn_prefab();
		draw_window_spawn_mesh();
		draw_window_spawn_prop();
		draw_window_vegetation_painter();
		draw_window_texture_painter();
		ensureExclusivePanel();
		draw_window_brush_editor();
		draw_window_hierarchy();
		draw_window_prop_ent();
		draw_window_prop_scene();
		draw_window_help_about();
		draw_window_scene_stats();
		draw_window_console();
		draw_window_log();
		draw_window_editor_settings();
		draw_window_texture_browser();
		draw_window_add_component();
		draw_window_entity_debug_info();
		draw_window_entity_builder();
		draw_window_script_editor();
		draw_window_particle_designer();
		draw_window_mixamo_importer();
		draw_window_run_tool();

		// Submitted last so it does not steal focus from the panels above on the first
		// frame. g_sceneInteractor.draw() now runs INSIDE this window — the gizmo binds
		// to the current window's draw list, so it has to be submitted there to be
		// clipped to the 3D view instead of drawing under every docked panel.
		draw_window_viewport();

		ImGui::PopStyleColor(); // opaque WindowBg for children
	}
	ImGui::End();
	ImGui::PopStyleColor(); // transparent host WindowBg — top-level windows below get the theme's opaque one

	// Toolbar and statusbar are submitted after the host window so they win
	// hit-testing over editor_main_window and receive mouse clicks correctly.
	draw_toolbar();
	draw_statusbar();

	// Top-level modals — submitted last so they render above everything.
	drawScriptEditorPopups();
	drawConstraintWindows();
	drawMaterialEditorWindow();
	draw_quit_prompt();
	draw_invalid_playerstart_prompt();

	ImGui::PopStyleColor(30); // theme colors
}

void EditorInterface::showExclusivePanel(ExclusivePanel panel)
{
	if (panel != ExclusivePanel::ENTITY)
		m_windowData.draw_window_prop_ent = false;
	if (panel != ExclusivePanel::BRUSH)
	{
		// The brush modes live in the Brush Editor: closing it ends them too,
		// or the Brush button would stay lit with its window shut.
		m_windowData.draw_window_brush_editor = false;
		g_sceneInteractor.getBrushTool().setMode(BrushToolMode::OFF);
	}
	if (panel != ExclusivePanel::CONSTRAINT)
		g_sceneInteractor.getConstraintTool().setActive(false);

	// Drop whatever the incoming mode cannot act on, so a pick made in the
	// previous mode can't be dragged by the shared gizmo behind its back.  Every
	// pick path sets its selection BEFORE switching panels, so this never eats
	// the selection that caused the switch.
	switch (panel)
	{
	case ExclusivePanel::ENTITY:
		// Props are edited in Entity Properties too, so they stay.
		g_sceneInteractor.keepOnlySelection(SceneInteractionManager::SEL_ENTITIES |
		                                    SceneInteractionManager::SEL_PROPS);
		break;
	case ExclusivePanel::BRUSH:
		g_sceneInteractor.keepOnlySelection(SceneInteractionManager::SEL_BRUSHES);
		break;
	case ExclusivePanel::CONSTRAINT:
		// The constraint tool picks its own endpoints by Shift+Click and reads
		// no selection at all.
		g_sceneInteractor.keepOnlySelection(SceneInteractionManager::SEL_NONE);
		break;
	}

	switch (panel)
	{
	case ExclusivePanel::ENTITY:     m_windowData.draw_window_prop_ent = true; break;
	case ExclusivePanel::BRUSH:      m_windowData.draw_window_brush_editor = true; break;
	case ExclusivePanel::CONSTRAINT: g_sceneInteractor.getConstraintTool().setActive(true); break;
	}
}

bool EditorInterface::isExclusivePanelOpen(ExclusivePanel panel)
{
	switch (panel)
	{
	case ExclusivePanel::ENTITY:     return m_windowData.draw_window_prop_ent;
	case ExclusivePanel::BRUSH:      return m_windowData.draw_window_brush_editor;
	case ExclusivePanel::CONSTRAINT: return g_sceneInteractor.getConstraintTool().isActive();
	}
	return false;
}

void EditorInterface::ensureExclusivePanel()
{
	// A brush mode running with its window shut still counts as Brush: the
	// toolbar lights it, and opening Entity here would cut the mode off.
	if (isExclusivePanelOpen(ExclusivePanel::ENTITY) ||
	    isExclusivePanelOpen(ExclusivePanel::BRUSH) ||
	    isExclusivePanelOpen(ExclusivePanel::CONSTRAINT) ||
	    g_sceneInteractor.getBrushTool().isActive())
		return;

	showExclusivePanel(ExclusivePanel::ENTITY);
}

void EditorInterface::detectKeyShortcuts()
{
	// Console toggle -- CTRL+TAB or the tilde key, the same key game mode uses.
	// Both reads pass ignore_process_flag: once the console's input line holds
	// keyboard focus, Engine::update() stops InputManager from processing keys
	// at all, so without it the console could be opened and never closed.
	// Reading the edges every frame keeps them from going stale. '`' and '~'
	// are filtered out of the console's input line (acceptInputChar), so the
	// tilde key can never be typed into it -- but it CAN be typed into the
	// editor's own text fields, hence the WantTextInput guard for the case
	// where the console is shut.
	{
		static bool key_console_tilde = false;
		static bool key_console_tab   = false;
		const bool ctrlHeld = InputManager::Get()->isKeyPressed(KEYBOARD_KEY::KEY_LCONTROL, true);
		const bool tabEdge   = InputManager::Get()->getKeyRelease(KEY_TAB,   &key_console_tab,   true) && ctrlHeld;
		const bool tildeEdge = InputManager::Get()->getKeyRelease(KEY_TILDE, &key_console_tilde, true);
		const bool typingElsewhere = ImGui::GetIO().WantTextInput && !m_windowData.draw_window_console;
		if ((tabEdge || tildeEdge) && !typingElsewhere)
			m_windowData.draw_window_console = !m_windowData.draw_window_console;
	}

	if (InputManager::Get()->isKeyPressed(KEYBOARD_KEY::KEY_DELETE) && !s_builderEntityCreated)
	{
		if (g_sceneInteractor.isPropSelected())
			g_sceneInteractor.deleteProp();
		else if (g_sceneInteractor.isBrushSelected())
			g_sceneInteractor.deleteSelectedBrushes();
		else
			g_sceneInteractor.deleteEntity();
	}

	auto control = false;
	if (InputManager::Get()->isKeyPressed(KEYBOARD_KEY::KEY_LCONTROL))
	{
		control = true;
	}

	{
		static bool key_o = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_O, &key_o))
			function_open_scene();

		static bool key_s = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_S, &key_s))
			funtion_save_scene();

		static bool key_b = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_B, &key_b))
			m_windowData.draw_window_entity_builder = true;

		static bool key_p = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_P, &key_p))
			showExclusivePanel(ExclusivePanel::ENTITY);

		static bool key_h = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_H, &key_h))
			m_windowData.draw_window_hiearchy = true;

		static bool key_g = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_G, &key_g))
			function_play_scene();

		static bool key_m = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_M, &key_m))
			function_showhide_menubar();

		// Shift+C: the Constraint Tool. Not while typing into a field.
		// The release is read every frame so its edge state never goes stale.
		static bool key_shift_c = false;
		const bool cReleased = InputManager::Get()->getKeyRelease(KEY_C, &key_shift_c);
		if (cReleased && !control && InputManager::Get()->isKeyPressed(KEYBOARD_KEY::KEY_LSHIFT)
			&& !ImGui::GetIO().WantTextInput)
		{
			showExclusivePanel(ExclusivePanel::CONSTRAINT);
		}

		static bool key_e = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_E, &key_e))
			m_windowData.draw_window_spawn_entity = true;

		static bool key_r = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_R, &key_r))
			m_windowData.draw_window_spawn_prefab = true;

		static bool key_q = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_Q, &key_q))
			m_windowData.draw_window_prop_scene = true;

		static bool key_t = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_T, &key_t))
			show_window_texture_browser("");
	}
	{
		static bool key_x = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_X, &key_x))
		{
			if (g_sceneInteractor.isPropSelected())       g_sceneInteractor.cutProp();
			else if (g_sceneInteractor.isBrushSelected()) g_sceneInteractor.cutBrushes();
			else                                          g_sceneInteractor.cutEntity();
		}

		static bool key_c = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_C, &key_c))
		{
			if (g_sceneInteractor.isPropSelected())       g_sceneInteractor.copyProp();
			else if (g_sceneInteractor.isBrushSelected()) g_sceneInteractor.copyBrushes();
			else                                          g_sceneInteractor.copyEntity();
		}

		static bool key_v = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_V, &key_v))
		{
			switch (g_sceneInteractor.lastClipboardKind())
			{
			case ClipboardKind::BRUSH:  g_sceneInteractor.pasteBrushes(); break;
			case ClipboardKind::PROP:   g_sceneInteractor.pasteProp();    break;
			case ClipboardKind::ENTITY: g_sceneInteractor.pasteEntity();  break;
			default: break;
			}
		}

		static bool key_z = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_Z, &key_z))
			g_sceneInteractor.undoTransform();

		static bool key_y = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_Y, &key_y))
			g_sceneInteractor.redoTransform();
	}

	{
		static bool key_num1 = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_NUM1, &key_num1))
			g_sceneInteractor.setTransformWidgetMode(TRANSFORM_WIDGET_MODE::TRANSLATE);

		static bool key_num2 = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_NUM2, &key_num2))
			g_sceneInteractor.setTransformWidgetMode(TRANSFORM_WIDGET_MODE::ROTATE);

		static bool key_num3 = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_NUM3, &key_num3))
			g_sceneInteractor.setTransformWidgetMode(TRANSFORM_WIDGET_MODE::SCALE);

		static bool key_num4 = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_NUM4, &key_num4))
			g_sceneInteractor.setTransformWidgetMode(TRANSFORM_WIDGET_MODE::LOCAL);

		static bool key_num5 = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_NUM5, &key_num5))
			g_sceneInteractor.setTransformWidgetMode(TRANSFORM_WIDGET_MODE::WORLD);

		static bool key_num6 = false;
		if (control && InputManager::Get()->getKeyRelease(KEY_NUM6, &key_num6))
			g_sceneInteractor.useSnap(!g_sceneInteractor.isSnap());
	}
}

void EditorInterface::function_open_scene()
{
	std::string path = Utility::OpenFileDialog(dialog_filter_scene_zip, "content\\scene");

	if (PathFileExistsA(path.c_str()))
	{
		g_currentScenePath = path;
		// Its working copy and Cancel snapshot belong to the old scene: drop
		// them, unreverted, since the new scene brings its own settings.
		m_windowData.draw_window_prop_scene = false;
		Engine::Get()->openScene();
		g_sceneInteractor.clearSelectedEntities();
		g_sceneInteractor.clearSelectedProp();
		WorldManager::Get()->importScene(path);
	}
}

static void syncSceneDescriptorFromCallbacks()
{
	auto desc = WorldManager::Get()->getCurrentSceneDescriptor();
	desc.ambient_light     = RenderManager::Get()->sceneManager()->getAmbientLight();
	desc.skydome_texture   = RenderManager::Get()->getCurrentSkydomeTexture();
	desc.envmap_texture    = RenderManager::Get()->getCurrentEnvMapTexture();
	desc.bloomThreshold    = RenderManager::Get()->bloomBrightCallback()->threshold;
	desc.bloomStrength     = RenderManager::Get()->bloomCompositeCallback()->strength;
	desc.tonemapExposure   = RenderManager::Get()->tonemapCallback()->exposure;
	desc.tonemapwhitePoint = RenderManager::Get()->tonemapCallback()->whitePoint;
	desc.sharpenStrength   = RenderManager::Get()->sharpenCallback()->strength;
	desc.pixelateSize      = RenderManager::Get()->pixelateCallback()->pixelSize;
	desc.usePixelate       = RenderManager::Get()->isPixelateEnabled();
	{
		auto* cb = RenderManager::Get()->mainShaderCallback();
		desc.fogDensity  = cb->fogDensity;
		desc.fogStart    = cb->fogStart;
		desc.fogTarget   = cb->fogTarget;
		desc.fogColor    = irr::video::SColorf(cb->fogColor[0], cb->fogColor[1], cb->fogColor[2], 1.0f);
	}
	desc.useColorGrade     = RenderManager::Get()->isColorGradeEnabled();
	desc.cgSaturation      = RenderManager::Get()->colorGradeCallback()->saturation;
	desc.cgBrightness      = RenderManager::Get()->colorGradeCallback()->brightness;
	desc.cgTintR           = RenderManager::Get()->colorGradeCallback()->colorTint[0];
	desc.cgTintG           = RenderManager::Get()->colorGradeCallback()->colorTint[1];
	desc.cgTintB           = RenderManager::Get()->colorGradeCallback()->colorTint[2];
	desc.usePosterize      = RenderManager::Get()->isPosterizeEnabled();
	desc.posterizeLevels   = RenderManager::Get()->posterizeCallback()->levels;
	desc.posterizeStrength = RenderManager::Get()->posterizeCallback()->strength;
	desc.useFilmGrain      = RenderManager::Get()->isFilmGrainEnabled();
	desc.filmGrainStrength = RenderManager::Get()->filmGrainCallback()->strength;
	desc.useSSAO           = RenderManager::Get()->isSSAOEnabled();
	if (auto* ssao = RenderManager::Get()->ssaoGenCallback())
	{
		desc.ssaoRadius    = ssao->radius;
		desc.ssaoIntensity = ssao->intensity;
	}
	WorldManager::Get()->setCurrentSceneDescriptor(desc);
}

static bool exportSceneToPath(const std::string& path)
{
	if (path.empty()) return false;

	// Non-blocking: problems go to the log and the status bar only.
	runConstraintCheck(false);

	syncSceneDescriptorFromCallbacks();
	if (WorldManager::Get()->exportScene(path))
		return true;

	Utility::Warning("The scene was NOT saved. Could not write:\n" + path);
	return false;
}

bool EditorInterface::funtion_save_scene()
{
	if (!g_currentScenePath.empty())
	{
		return exportSceneToPath(g_currentScenePath);
	}

	return function_save_scene_as();
}

bool EditorInterface::function_save_scene_as()
{
	std::string path = Utility::SaveFileDialog(dialog_filter_scene_zip, "content\\scene");
	if (path.empty()) { return false; }

	g_currentScenePath = path;
	return exportSceneToPath(path);
}

// Set by function_request_quit(), consumed by draw_quit_prompt() on the next
// frame — OpenPopup has to be called from inside the ImGui frame that also
// submits the matching BeginPopupModal.
static bool s_quitPromptPending = false;

bool EditorInterface::function_request_quit()
{
	// While play-testing the editor UI is not being submitted, so the modal
	// would never appear. Drop back to the editor state first — the same
	// transition the play-mode ESC handler uses, which restores the scene.
	if (Engine::Get()->stateManager()->current() == ESID_EDITORGAME)
		Engine::Get()->stateManager()->setStatePauseResume(ESID_EDITOR);

	s_quitPromptPending = true;
	return false; // veto — the prompt calls Engine::exit() if the user confirms
}

void EditorInterface::draw_quit_prompt()
{
	if (s_quitPromptPending)
	{
		ImGui::OpenPopup("Quit Editor##quit");
		s_quitPromptPending = false;
	}

	ImVec2 center = ImGui::GetMainViewport()->GetCenter();
	ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	if (!ImGui::BeginPopupModal("Quit Editor##quit", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		return;

	if (g_currentScenePath.empty())
		ImGui::Text("The current scene has never been saved.");
	else
		ImGui::Text("Save '%s' before quitting?", PathFindFileNameA(g_currentScenePath.c_str()));

	ImGui::Spacing();

	if (ImGui::Button("Save", ImVec2(100, 0)))
	{
		// A cancelled Save As leaves the modal up rather than losing the scene.
		if (funtion_save_scene())
		{
			ImGui::CloseCurrentPopup();
			Engine::Get()->exit();
		}
	}
	ImGui::SameLine();
	if (ImGui::Button("Don't Save", ImVec2(100, 0)))
	{
		ImGui::CloseCurrentPopup();
		Engine::Get()->exit();
	}
	ImGui::SameLine();
	if (ImGui::Button("Cancel", ImVec2(100, 0)))
	{
		ImGui::CloseCurrentPopup(); // Escape also dismisses — ImGui does that for modals
	}

	ImGui::EndPopup();
}

// The two ways function_play_scene() can veto entry — either tells
// draw_invalid_playerstart_prompt() which text/title to show.
enum class PlayerStartPromptReason { None, Zero, Duplicate };

// Set by function_play_scene() when it vetoes play mode over marker
// validation, consumed by draw_invalid_playerstart_prompt() on the next
// frame — same OpenPopup/BeginPopupModal split as the quit prompt above.
// s_invalidPlayerStartReason stays at the last-shown reason after the popup
// closes (harmless — draw_invalid_playerstart_prompt() only reads it while
// s_invalidPlayerStartPromptPending is true or the popup is still open), so
// it does not need resetting to None on close.
static bool s_invalidPlayerStartPromptPending = false;
static PlayerStartPromptReason s_invalidPlayerStartReason = PlayerStartPromptReason::None;
static std::string s_invalidPlayerStartDetail;

void EditorInterface::function_play_scene()
{
	// A scene may hold AS MANY player starts as it likes — level transitions
	// need one per door, and GameplaySystem's MT_PLAYER_START case picks between
	// them by NAME (WorldManager::pendingSpawnTarget()). What it cannot resolve
	// is two starts answering to the SAME name: doesEntityExist()/getEntityByName()
	// match on the first hit, so a duplicate makes the arrival point a coin flip.
	// Hence the only two vetoes here: none at all, and a name used twice.
	//
	// Every marker profile ("fps", "tps", ...) still lowers to MT_PLAYER_START —
	// see PlayerProfile.h — so a first-person start and a third-person start share
	// the one namespace and collide on a shared name just the same.
	//
	// An unnamed start counts as a name too (the empty one): no transition can
	// target it, and two of them are indistinguishable to the lookup, so a second
	// unnamed start is reported exactly like any other duplicate.
	std::vector<std::string> playerStartNames;
	for (auto& e : WorldManager::Get()->world()->getEntities())
	{
		if (!e.hasComponent<MarkerComponent>())
			continue;

		if (e.getComponent<MarkerComponent>().type != MT_PLAYER_START)
			continue;

		playerStartNames.push_back(e.hasComponent<DescriptorComponent>() ?
			e.getComponent<DescriptorComponent>().name : std::string());
	}

	if (playerStartNames.empty())
	{
		spdlog::error("function_play_scene(): scene has no player start marker");

		s_invalidPlayerStartReason = PlayerStartPromptReason::Zero;
		s_invalidPlayerStartPromptPending = true;
		return;
	}

	// Count by name rather than sort-and-adjacent-compare so the popup can report
	// how many markers share each offending name, in first-seen order. Exact,
	// case-sensitive comparison on purpose — it is the same comparison
	// ManagerSystem::doesEntityExist() makes, and a check kinder than the lookup
	// would pass scenes the lookup still gets wrong.
	std::vector<std::pair<std::string, int>> nameCounts;
	for (const auto& name : playerStartNames)
	{
		auto it = std::find_if(nameCounts.begin(), nameCounts.end(),
			[&name](const std::pair<std::string, int>& entry) { return entry.first == name; });

		if (it == nameCounts.end())
			nameCounts.emplace_back(name, 1);
		else
			++it->second;
	}

	s_invalidPlayerStartDetail.clear();
	for (const auto& entry : nameCounts)
	{
		if (entry.second < 2)
			continue;

		const std::string label = entry.first.empty() ? "(unnamed entity)" : entry.first;
		s_invalidPlayerStartDetail += "  - " + label + "  (x" + std::to_string(entry.second) + ")\n";
	}

	if (!s_invalidPlayerStartDetail.empty())
	{
		spdlog::error("function_play_scene(): scene has {} player start markers sharing names, "
			"each start needs its own: {}", playerStartNames.size(), s_invalidPlayerStartDetail);

		s_invalidPlayerStartReason = PlayerStartPromptReason::Duplicate;
		s_invalidPlayerStartPromptPending = true;
		return;
	}

	syncSceneDescriptorFromCallbacks();

	// Entering play clears the live scene, so never do it without a copy.
	if (!EditorState::writeScratchScene())
	{
		Utility::Warning("Cannot start play: the working copy of the scene could not be written to "
			"content\\scene\\editor.\n\nYour scene is still open and unchanged.");
		return;
	}

	Engine::Get()->stateManager()->setStatePauseResume(ESID_EDITORGAME);
}

void EditorInterface::draw_invalid_playerstart_prompt()
{
	if (s_invalidPlayerStartReason == PlayerStartPromptReason::None)
		return;

	// The ID half (after "##") stays fixed across both reasons so ImGui treats
	// them as the same modal; only the visible label half changes.
	const char* title = s_invalidPlayerStartReason == PlayerStartPromptReason::Zero ?
		"No Player Start##playerstart" : "Duplicate Player Start Names##playerstart";

	if (s_invalidPlayerStartPromptPending)
	{
		ImGui::OpenPopup(title);
		s_invalidPlayerStartPromptPending = false;
	}

	ImVec2 center = ImGui::GetMainViewport()->GetCenter();
	ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
	if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		return;

	if (s_invalidPlayerStartReason == PlayerStartPromptReason::Zero)
	{
		ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.45f, 1.0f),
			"This scene has no player start marker.");
		ImGui::Text("Play mode needs at least one, first- or third-person, to spawn the player.");
	}
	else
	{
		ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.45f, 1.0f),
			"Two or more player starts share the same name.");
		ImGui::Text("A scene may hold any number of player starts — level transitions arrive at");
		ImGui::Text("one by name — but every one of them needs its own. Rename these:");
		ImGui::Spacing();
		ImGui::TextUnformatted(s_invalidPlayerStartDetail.c_str());
	}
	ImGui::Spacing();

	if (ImGui::Button("OK", ImVec2(120, 0)))
		ImGui::CloseCurrentPopup();

	ImGui::EndPopup();
}

void EditorInterface::function_showhide_menubar()
{
	m_windowData.draw_menubar_main = !m_windowData.draw_menubar_main;
}
