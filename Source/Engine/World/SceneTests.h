#pragma once

// In-engine self-tests for the level lifecycle (Engine::openScene / closeScene,
// Engine/World/Scene.h). CLEARS the current level and leaves an empty one open.
// Every line is logged as "[scene_test] PASS|FAIL name", then a SUMMARY.
//
// Trigger: Engine.exe -editor -runtests [-exitaftertests]
namespace SceneTests
{
	// Returns the number of failed checks (0 = all passed).
	int run();
}
