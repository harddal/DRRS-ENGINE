#pragma once

#include "Engine/EngineState.h"

#include "Editor/EditorCamera.h"
#include "Editor/SceneInteractionManager.h"

extern SceneInteractionManager g_sceneInteractor;

class EditorState : public EngineState
{
public:
	explicit EditorState(ENGINE_STATE_ID id) : EngineState(id) {}

	void init(std::string args = "") override;
	void update(float dt) override;
	void updateUI(float dt) override;
	void destroy() override;

	void pause() override;
	void resume() override;

	// Writes the open scene to the scratch pak that play mode loads and stop
	// restores. Play calls it BEFORE switching state: pause() clears the live
	// scene, so by then it is too late to find out the copy failed.
	static bool writeScratchScene();

private:
    EditorCamera m_camera;
    static bool s_scratchWritten;   // by writeScratchScene(), consumed by pause()
	
};
