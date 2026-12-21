#include "EditorGameState.h"

#include "Engine/Engine.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Prop/PropManager.h"
#include "SceneInteractionManager.h"
#include "PropIconCache.h"

// Defined in Interface/EditorInterface_Assets.cpp. Declared here rather than
// pulling in EditorInterface_Internal.h, which drags the whole editor window
// state into a game state that needs exactly one function from it.
void shutdownTextureThumbnails();

void EditorGameState::init(std::string args)
{
	
}

void EditorGameState::update(float dt)
{
	if (InputManager::Get()->isKeyPressed(KEY_ESCAPE))
	{
		Engine::Get()->stateManager()->setStatePauseResume(ESID_EDITOR);
	}

	GameManager::Get()->update(dt, true);
}

void EditorGameState::updateUI(float dt)
{
	ImGui::SetNextWindowPos(ImVec2(0, 0));
	ImGui::SetNextWindowSize(DPI_SCALED_IMVEC2(260, 380));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	ImGui::Begin("Stats", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoBackground);
	ImGui::PopStyleVar();
	{
		// Refreshed on a 500 ms interval inside the accessor, so asking for it
		// every frame costs nothing.
		const RenderManager::VramStats& vram = RenderManager::Get()->vramStats();
		const double texMB = (double)vram.textureBytes / (1024.0 * 1024.0);
		const double rtMB  = (double)vram.targetBytes  / (1024.0 * 1024.0);

#ifndef EDITOR_GAME_DEBUG_ENHANCED
		ImGui::Text(
			"FPS: %i\n"
			"Triangles: %i\n\n"
			"Scene Nodes:   %i\n"
			"Entities:      %i\n"
			"PhysX Objects: %i\n\n"
			"Texture VRAM: %.1f MB (%u)\n"
			"Target VRAM:  %.1f MB (%u)\n",
			RenderManager::Get()->driver()->getFPS(),
			RenderManager::Get()->driver()->getPrimitiveCountDrawn(),
			RenderManager::Get()->sceneManager()->getRootSceneNode()->getChildren().size(),
			WorldManager::Get()->world()->getEntityCount(),
			PhysicsManager::Get()->scene()->getNbActors(physx::PxActorTypeFlags(physx::PxActorTypeFlag::eRIGID_DYNAMIC)),
			texMB, vram.textureCount, rtMB, vram.targetCount);
#endif
#ifdef EDITOR_GAME_DEBUG_ENHANCED
		ImGui::Text(
			"FPS: %i\n"
			"Triangles: %i\n\n"
			"Scene Nodes:   %i\n"
			"Entities:      %i\n"
			"PhysX Objects: %i\n\n"
			"Texture VRAM: %.1f MB (%u)\n"
			"Target VRAM:  %.1f MB (%u)\n\n"
			"Total Frame Time:     %i\n"
			"Physics Process Time: %i\n"
			"Render Process Time:  %i\n"
			"World Process Time:   %i\n"
			" - Camera:    %i\n"
			" - Manager:   %i\n"
			" - Physics:   %i\n"
			" - Render:    %i\n"
			" - Script:    %i\n"
			" - Sound:     %i\n"
			" - Transform: %i\n"
			" - Gameplay:  %i",
				RenderManager::Get()->driver()->getFPS(),
				RenderManager::Get()->driver()->getPrimitiveCountDrawn(),
				RenderManager::Get()->sceneManager()->getRootSceneNode()->getChildren().size(),
				WorldManager::Get()->world()->getEntityCount(),
				PhysicsManager::Get()->scene()->getNbActors(physx::PxActorTypeFlags(physx::PxActorTypeFlag::eRIGID_DYNAMIC)),
				texMB, vram.textureCount, rtMB, vram.targetCount,
				(irr::u32)(Engine::Get()->getDeltaTime()),
				(irr::u32)Engine::Get()->getPhysicsTime(),
				(irr::u32)Engine::Get()->getRenderTime(),
				(irr::u32)WorldManager::Get()->getWorldTime(),
				(irr::u32)WorldManager::Get()->getCameraTime(),
				(irr::u32)WorldManager::Get()->getManagerTime(),
				(irr::u32)WorldManager::Get()->getPhysicsTime(),
				(irr::u32)WorldManager::Get()->getRenderTime(),
				(irr::u32)WorldManager::Get()->getScriptTime(),
				(irr::u32)WorldManager::Get()->getSoundTime(),
				(irr::u32)WorldManager::Get()->getTransformTime(),
				(irr::u32)WorldManager::Get()->getGameplayTime());
#endif
		// NVIDIA reports total and free, AMD only free, Intel neither.
		if (vram.gpuFreeKB >= 0 && vram.gpuTotalKB > 0)
			ImGui::Text("GPU Free:     %i / %i MB",
				vram.gpuFreeKB / 1024, vram.gpuTotalKB / 1024);
		else if (vram.gpuFreeKB >= 0)
			ImGui::Text("GPU Free:     %i MB", vram.gpuFreeKB / 1024);

		ImGui::End();
	}

	GameManager::Get()->updateUI(dt);
}

void EditorGameState::destroy()
{
	// Before the driver goes: the icon cache owns a scene manager, an RTT and
	// possibly a half-finished bake holding a mesh and its textures, and a
	// texture-browser decode worker may be holding an IImage the driver made.
	PropIconCache::shutdown();
	shutdownTextureThumbnails();

	GameManager::Get()->destroy();
}

void EditorGameState::pause()
{
	PropManager::Get()->setVegetationBatched(false);

	Engine::Get()->setEditorMode(true);

	GameManager::Get()->destroy();

	Engine::Get()->clearScene();
}

void EditorGameState::resume()
{
	Engine::Get()->setEditorMode(false);

	ImGui::GetIO().MouseDrawCursor = false;
	InputManager::Get()->centerMouse();

	// g_editorScene: the scratch pak EditorState::pause() wrote. Re-entering
	// play after the previous run walked through a level_change zone must
	// restart the editor's scene, not the one that run happened to end in.
	GameManager::Get()->init(_asset_zip_scn(std::string("editor/") + g_editorScene));

	PropManager::Get()->setVegetationBatched(true);
}
