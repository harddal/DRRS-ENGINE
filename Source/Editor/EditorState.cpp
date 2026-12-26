#include "Editor/EditorState.h"

#include "Shlwapi.h"

#include "Engine/Engine.h"
#include "Engine/Resource/FilePaths.h"
#include "Interface/EditorInterface.h"
#include "Interface/EditorInterface_Internal.h" // g_currentScenePath

#include "Engine/Renderer/RenderManager.h"
#include "Editor/EditorViewport.h"

#include "Game/Components/MarkerComponent.h"

SceneInteractionManager g_sceneInteractor;

void EditorState::init(std::string args)
{
	ImGui::GetIO().MouseDrawCursor = false;
	RenderManager::Get()->device()->getCursorControl()->setVisible(true);
	RenderManager::Get()->device()->maximizeWindow();

	// The 3D view is a dock panel in the editor: the scene renders at panel resolution
	// and is copied into a texture the panel displays. Seed the pane with the window
	// size so frame 1 (before the panel has been submitted) has a sane rect.
	{
		const auto screen = RenderManager::Get()->driver()->getScreenSize();
		EditorViewport::initDefaults(ImVec2(static_cast<float>(screen.Width),
		                                    static_cast<float>(screen.Height)));
		RenderManager::Get()->useViewportPanel(true);
	}

    m_camera.init();

	InputManager::Get()->centerMouse();
	
	WorldManager::Get()->renderSystem()->setDebugSpriteVisible(true);

	Engine::Get()->openScene();
	
	g_sceneInteractor.init();

	// Take over quit requests (title-bar X, ALT+F4, File > Quit) so closing the
	// editor prompts about the current scene instead of dropping it.
	Engine::Get()->setQuitRequestHandler(&EditorInterface::function_request_quit);

	Engine::Get()->stateManager()->initState(ESID_EDITORGAME);

	// A user-configured startup scene (set via Tools > Editor Settings) overrides
	// the built-in default when present on disk. Either way the path becomes the
	// editor's current scene, so CTRL+S saves straight back over it instead of
	// opening a file dialog for a scene that is already loaded.
	const std::string& startupScenePath = g_sceneInteractor.getConfiguration().startupScenePath;
	if (!startupScenePath.empty() && PathFileExistsA(startupScenePath.c_str()))
		g_currentScenePath = startupScenePath;
	else
		g_currentScenePath = _asset_scn_pak("TempleDungeon");

	WorldManager::Get()->importScene(g_currentScenePath);
}

void EditorState::update(float dt)
{
	WorldManager::Get()->updateEntityQueues();
	WorldManager::Get()->transformSystem()->update();
	WorldManager::Get()->renderSystem()->forceTransformUpdate();

    m_camera.update();

	g_sceneInteractor.update(dt);

	if (BrushManager::Get())
		BrushManager::Get()->rebuildDirtyChunks();

	// Feed the 3D-skybox anchor from the MT_SKY_CAMERA marker so the editor
	// previews parallax live as the marker or camera moves. No marker → sky off.
	{
		bool found = false;
		for (auto e : WorldManager::Get()->world()->getEntities())
		{
			if (e.hasComponent<MarkerComponent>() && e.hasComponent<TransformComponent>())
			{
				auto& mk = e.getComponent<MarkerComponent>();
				if (mk.type == MT_SKY_CAMERA)
				{
					RenderManager::Get()->setSkyCamera(
						e.getComponent<TransformComponent>().getPosition(), mk.skyScale, true);
					found = true;
					break;
				}
			}
		}
		if (!found)
			RenderManager::Get()->setSkyCamera(irr::core::vector3df(0, 0, 0), 16.0f, false);
	}
}

void EditorState::updateUI(float dt)
{
	EditorInterface::draw();
}

void EditorState::destroy()
{
	m_camera.destroy();
	g_sceneInteractor.destroy();

	// The prompt cannot be drawn once the editor UI is gone — let quit requests
	// through unmodified again.
	Engine::Get()->setQuitRequestHandler(nullptr);

	Engine::Get()->closeScene();
}

bool EditorState::s_scratchWritten = false;

bool EditorState::writeScratchScene()
{
	// Pinned HERE, at the moment play starts, and read by resume() and by
	// EditorGameState. g_currentScene follows the GAME: walk through a
	// level_change zone during play and it becomes the destination's name, so
	// stop would look for a scratch pak that was never written and come back to
	// an empty editor. What the editor has open cannot change while the editor
	// is paused, so one capture is enough.
	g_editorScene = g_currentScene;

	SceneDescriptor scenedesc;
	scenedesc.ambient_light = RenderManager::Get()->sceneManager()->getAmbientLight();
	scenedesc.skydome_texture = RenderManager::Get()->getCurrentSkydomeTexture();
	scenedesc.envmap_texture  = RenderManager::Get()->getCurrentEnvMapTexture();
	scenedesc.name = g_editorScene;
	s_scratchWritten = WorldManager::Get()->exportScene(_asset_zip_scn(std::string("editor/") + g_editorScene));
	return s_scratchWritten;
}

void EditorState::pause()
{
	RenderManager::Get()->device()->getCursorControl()->setVisible(false);
	WorldManager::Get()->renderSystem()->setDebugSpriteVisible(false);

	// Play has just written it; any other way out of the editor has not.
	if (!s_scratchWritten)
		writeScratchScene();
	s_scratchWritten = false;

	Engine::Get()->closeScene();
}

void EditorState::resume()
{
    InputManager::Get()->centerMouse();

	ImGui::GetIO().MouseDrawCursor = false;
	RenderManager::Get()->device()->getCursorControl()->setVisible(true);
	WorldManager::Get()->renderSystem()->setDebugSpriteVisible(true);

	Engine::Get()->openScene();
	
	// g_editorScene, not g_currentScene — see pause().
	WorldManager::Get()->importScene(_asset_zip_scn(std::string("editor/") + g_editorScene));

	g_sceneInteractor.clearSelectedEntities();
	
	m_camera.reset();
}
