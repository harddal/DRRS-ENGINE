#pragma once

// ---------------------------------------------------------------------------
// Headless self-tests for the cloth solver (cloth_solver_plan.md, Phase 0).
//
// Pure solver: no scene, no PhysX, no rendering. Safe to run at any time;
// unlike constraint_test it does NOT touch the current scene.
//
// Every line is logged as "[cloth_test] PASS|FAIL name (detail)" and the run
// ends with a "[cloth_test] SUMMARY" line, so log/output.log can be read by a
// script.
//
// Triggers:
//   console:        cloth_test
//   command line:   Engine.exe -editor -runtests [-exitaftertests]
//                   (runs alongside the constraint tests)
// ---------------------------------------------------------------------------
namespace ClothTests
{
	// Headless solver tests. Returns the number of failed checks (0 = all passed).
	int run();

	// ENGINE integration (ClothEngineTests.cpp, not part of the headless
	// harness): spawns content/entity/cloth/banner.ent as a real entity and
	// checks the ClothComponent -> ClothSystem -> ClothManager -> mesh path --
	// build, placement, move, live edit, rebuild, removal. Adds one entity to
	// the current scene and removes it again. Lines are "[cloth_test] ..." too.
	int runEngine();
}
