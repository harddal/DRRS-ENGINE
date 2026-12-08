#pragma once

// ---------------------------------------------------------------------------
// In-engine self-tests for the contact / impact event layer
// (Engine/Physics/ImpactEvents.h, To Do Lists/physics_contact_events_plan.md).
// Real PhysX, real ECS, no mocks -- same harness shape as ConstraintTests.
//
// Runs in an ISOLATED EMPTY SCENE: the current scene is cleared first and is
// NOT restored afterwards. Every line is logged as
// "[impact_test] PASS|FAIL group/name (detail)" and the run ends with an
// "[impact_test] SUMMARY" line.
//
// Triggers:
//   console:        impact_test confirm
//   command line:   Engine.exe -editor -runtests [-exitaftertests]
//
// Physics is stepped directly (fixed 1/60 s) and events are DRAINED, not
// dispatched, so no listener in the game sees test impacts.
// ---------------------------------------------------------------------------
namespace ImpactTests
{
	// Returns the number of failed checks (0 = all passed).
	int run();
}
