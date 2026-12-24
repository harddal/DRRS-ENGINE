#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "anax/Component.hpp"

#include "cereal/cereal.hpp"
#include "cereal/types/array.hpp"
#include "cereal/types/string.hpp"

#include "Engine/Physics/Constraints/ConstraintTypes.h"

// What an incoming logic pulse does to an authored constraint.
// THE ORDER IS A FILE FORMAT (scene.scn stores the raw int). Append only.
enum CONSTRAINT_SIGNAL_ACTION
{
	CSA_NONE,
	CSA_TOGGLE_ENABLED, // default
	CSA_ENABLE,
	CSA_DISABLE,
	CSA_BREAK,
	CSA_TOGGLE_DRIVE,   // motor on/off in its initialDrive direction (or +1); hydraulic extend/retract; muscle run/stop
	CSA_REVERSE,        // flips a motor's direction or a hydraulic's target
	CSA_FORWARD,
	CSA_BACK,
	CSA_STOP,
	CSA_COUNT
};

// Runtime only, never serialised.
enum CONSTRAINT_STATE
{
	CS_PENDING,  // not resolved yet (edit mode, or the first game tick hasn't run)
	CS_LIVE,     // a live, enabled constraint
	CS_DISABLED, // a live slot that is switched off ("Start enabled" off, or turned off since)
	CS_GONE      // broke, was removed, or could not be built
};

// ---------------------------------------------------------------------------
// ConstraintComponent — a constraint authored in the editor, Source style
// (phys_hinge, phys_lengthconstraint): an ET_MARKER entity carrying the RECIPE.
//
// Nothing about the live joint lives here. ConstraintAuthoringSystem builds it
// through ConstraintManager at the top of the first game-mode tick, before any
// script runs, and keeps 'handle' and 'state' in step with it.
//
// Two frame rules (see To Do Lists/physx_constraints_editor_plan.md, 2.2):
//   PIVOT types (weld, axis, motor, ballsocket, slider, no collide) take their
//     joint frame from THIS entity's transform: position = pivot, local +X =
//     axle / travel / cone axis. Moving a body leaves the pivot where it is.
//   TWO-POINT types (rope, elastic, winch, hydraulic, muscle) tie each end at
//     anchorA / anchorB, stored in that body's SCALED LOCAL space (so they
//     follow a move or a resize in the editor). A world end (empty name) stores
//     a world-space point. The marker is only an icon there.
//   Keep Upright holds attachA's spawn orientation; it has no frame of its own.
//
// 'params' has the TOOL GUN's semantics — a rope's length is the slack added to
// the span, a hydraulic's length2 how far it extends — so one settings widget
// serves both. Its frames are ignored and derived at start.
// ---------------------------------------------------------------------------
struct ConstraintComponent : anax::Component
{
	static const int kVersion = 1;

	int version = kVersion;

	ConstraintDesc params;

	// Entity NAMES. Empty = the world. Keep Upright ignores B.
	std::string attachA;
	std::string attachB;

	// Two-point types only. See the class comment.
	std::array<float, 3> anchorA = { { 0.0f, 0.0f, 0.0f } };
	std::array<float, 3> anchorB = { { 0.0f, 0.0f, 0.0f } };

	// Source's "Start inactive", inverted.
	bool startEnabled = true;

	// -1 / 0 / +1: a motor's direction, a hydraulic extended, a muscle running.
	int initialDrive = 0;

	int signalAction = CSA_TOGGLE_ENABLED; // CONSTRAINT_SIGNAL_ACTION

	// CSV of entity names fired when it BREAKS (Source's OnBreak). Not fired
	// when it is merely removed.
	std::string receiver;

	// --- Runtime only ------------------------------------------------------------
	std::uint32_t handle  = 0;          // ConstraintHandle
	int           state   = CS_PENDING; // CONSTRAINT_STATE
	int           retries = 0;          // ticks spent waiting for a named body

	// A decorative wire (CT_DECOWIRE) is drawn in the EDITOR too, so it can be
	// strung by eye — see ConstraintAuthoringSystem::resolveDecorative(). These
	// are the look the live preview was built with; the anchors are pushed into
	// it every frame instead (setDecorAnchors), so only a change of look has to
	// rebuild the tube. -1 = nothing built yet.
	float previewWidth = -1.0f;
	int   previewStyle = -1;

	// Version 1 is the unguarded block below. Every field added later is
	// appended with its own try/catch (scalars and strings only: a nested
	// struct cannot be guarded safely — see ConstraintDesc::serialize).
	template <class Archive>
	void serialize(Archive& archive)
	{
		archive(CEREAL_NVP(version),
		        CEREAL_NVP(params),
		        CEREAL_NVP(attachA), CEREAL_NVP(attachB),
		        CEREAL_NVP(anchorA), CEREAL_NVP(anchorB),
		        CEREAL_NVP(startEnabled), CEREAL_NVP(initialDrive),
		        CEREAL_NVP(signalAction), CEREAL_NVP(receiver));
	}
};
