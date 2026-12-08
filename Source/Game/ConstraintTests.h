#pragma once

// ---------------------------------------------------------------------------
// In-engine self-tests for physics constraints and their editor authoring
// (To Do Lists/physx_constraints_editor_plan.md). Same idea as brush_test:
// real PhysX, real ECS, no mocks.
//
// Runs in an ISOLATED EMPTY SCENE: the current scene is cleared first and is
// NOT restored afterwards, so reload the level when it is done. Every line is
// logged as "[constraint_test] PASS|FAIL group/name (detail)" and the run ends
// with a "[constraint_test] SUMMARY" line, so log/output.log can be read by a
// script.
//
// Triggers:
//   console:        constraint_test confirm
//   command line:   Engine.exe -editor -runtests [-testscenes] [-exitaftertests]
//                   (runs once the editor has loaded; then quits if asked)
//
// The tests drive physics themselves (fixed 1/60 s steps), flipping the engine
// into game mode for the duration so the authoring system resolves recipes.
// ---------------------------------------------------------------------------
namespace ConstraintTests
{
	// Returns the number of failed checks (0 = all passed).
	//
	// withScenes: first load every content/scene/*.pak in turn (as the editor's
	// Open Scene does) and check its F8 link arrows against the pre-EntityRefs
	// algorithm -- real-content regression for the link registry. Slow; opt-in
	// via -testscenes on the command line or "constraint_test confirm scenes".
	int run(bool withScenes = false);
}
