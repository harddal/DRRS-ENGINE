#pragma once

#include <array>
#include <vector>

#include <cereal/cereal.hpp>
#include <cereal/types/array.hpp>
#include <cereal/types/vector.hpp>

// ---------------------------------------------------------------------------
// Garry's Mod / Source style physics constraints — the data half.
//
// A ConstraintDesc is everything a constraint IS: its type, its joint frames
// in each body's own space, and every tunable. ConstraintManager turns one
// into a live PxJoint; the save sidecar (constraints.sav) is a list of them.
// Keep it plain data so a future dupe file or a network message can carry it
// as it stands.
// ---------------------------------------------------------------------------

// THE ORDER IS A FILE FORMAT — constraints.sav stores the raw int. Append only,
// keep CT_COUNT last.
enum CONSTRAINT_TYPE
{
	CT_WELD,        // D6, all six axes locked
	CT_AXIS,        // D6, twist free about the frame's X (a hinge)
	CT_BALLSOCKET,  // D6, linear locked, angular free
	CT_SLIDER,      // D6, linear X free, the rest locked
	CT_ROPE,        // distance, max only (or min = max when rigid)
	CT_ELASTIC,     // distance, max = rest, spring
	CT_WINCH,       // rope whose length is driven by keys
	CT_HYDRAULIC,   // distance, min = max, length toggled between two values
	CT_MUSCLE,      // hydraulic whose length oscillates while on
	CT_MOTOR,       // axis with a twist velocity drive
	CT_NOCOLLIDE,   // D6, all axes free: a joint's only effect is no collision
	CT_KEEPUPRIGHT, // D6 to the world, swing drive back to vertical
	CT_DECOWIRE,    // NO joint at all: a hanging wire or rope that is only a picture
	CT_COUNT
};

// The look a rope or wire is drawn with: which texture the tube gets.
// THE ORDER IS A FILE FORMAT (ConstraintDesc::style stores the raw int).
// Append only, keep RS_COUNT last. See RopeVisual.cpp for the texture table.
enum ROPE_STYLE
{
	RS_ROPE,   // hemp rope (content/texture/rope/rope.png)
	RS_WIRE,   // bare / insulated power wire, thin and dark
	RS_CABLE,  // braided steel cable, lighter and shinier
	RS_COUNT
};

const char* ropeStyleName(int style);

const char* constraintTypeName(int type);

// Which types are drawn as a rope or rod between their two anchors.
bool constraintIsLengthType(int type);

// A decorative type: no PhysX joint is ever built, both ends may be the world,
// and it neither holds anything up nor breaks. Just a rope-shaped picture.
bool constraintIsDecorative(int type);

struct ConstraintDesc
{
	int type = CT_WELD;

	// Joint frames, each in its own body's actor space (world space for a world
	// end): px, py, pz, qx, qy, qz, qw. The D6 axis types use the frame's X.
	std::array<float, 7> frameA = { { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f } };
	std::array<float, 7> frameB = { { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f } };

	// Bodies joined by a constraint do not collide with each other unless this
	// is set. PhysX's default, and the stable one for parts that touch.
	bool collide = false;

	// Breaks under a load of this many times the heavier body's weight
	// (mass * |scene gravity|). A multiple rather than Newtons because this
	// project's gravity is 4x real, so raw forces would mean nothing to tune.
	// 0 = unbreakable.
	float breakMult = 0.0f;

	// Axis / motor: braking torque per rad/s of spin. 0 = spins freely.
	float friction = 0.0f;

	// Length types: current max length (rope, winch), rest length (elastic),
	// retracted length (hydraulic, muscle).
	float length = 0.0f;
	// Hydraulic / muscle: extended length.
	float length2 = 0.0f;
	// Rope: min = max, so it pushes as well as pulls (a rod).
	bool rigid = false;

	// Elastic spring, and hydraulic / muscle when non-zero (0 = rigid rod).
	float stiffness = 0.0f;
	float damping   = 0.0f;

	// Motor: degrees per second. Winch, hydraulic: units per second.
	// Muscle: seconds per full cycle.
	float speed  = 0.0f;
	// Motor: the most torque the drive may apply.
	float torque = 0.0f;

	// KEYBOARD_KEY values, or -1 for none. Motor and winch: forward/back (or
	// in/out) while held, or each press toggles when 'toggle' is set.
	// Hydraulic and muscle: keyFwd toggles. With no key at all a driven
	// constraint simply runs from the start (motor at +speed, muscle on).
	int  keyFwd  = -1;
	int  keyBack = -1;
	bool toggle  = false;

	// Visual thickness of a rope or rod, in units. 0 = not drawn.
	float width = 0.0f;

	// ROPE_STYLE: which texture the drawn tube gets. Purely cosmetic.
	int style = RS_ROPE;

	// --- Limits (added 2026-10-15) ---------------------------------------------
	// All default to "off", which is the FREE behaviour these types always had.
	//   Axis / Motor  twist about the frame's X, limitLo..limitHi in DEGREES,
	//                 clamped to (-359.9, 359.9)
	//   Slider        travel along the frame's X, limitLo..limitHi in UNITS
	//   Ballsocket    swing cone half-angles coneY / coneZ in degrees, clamped
	//                 to (0.1, 179.9)
	bool  limited = false;
	float limitLo = -45.0f;
	float limitHi =  45.0f;
	float coneY   =  45.0f;
	float coneZ   =  45.0f;

	// Motor only: hold an angle instead of spinning. A twist position drive of
	// this stiffness, its force capped by 'torque'. setMotor() clears it.
	bool  servo          = false;
	float servoTarget    = 0.0f;     // degrees
	float servoStiffness = 20000.0f;

	// Version 1 (constraints.sav v1) is the unguarded block. Everything after it
	// is APPEND ONLY, one try/catch per field, scalars only: a level file now
	// embeds this struct, and cereal's XML loader throws from startNode BEFORE
	// it pushes a node, so a missing scalar leaves the archive balanced. A
	// missing STRUCT would not — never guard a nested type this way.
	template <class Archive>
	void serialize(Archive& archive)
	{
		archive(CEREAL_NVP(type), CEREAL_NVP(frameA), CEREAL_NVP(frameB),
		        CEREAL_NVP(collide), CEREAL_NVP(breakMult), CEREAL_NVP(friction),
		        CEREAL_NVP(length), CEREAL_NVP(length2), CEREAL_NVP(rigid),
		        CEREAL_NVP(stiffness), CEREAL_NVP(damping),
		        CEREAL_NVP(speed), CEREAL_NVP(torque),
		        CEREAL_NVP(keyFwd), CEREAL_NVP(keyBack), CEREAL_NVP(toggle),
		        CEREAL_NVP(width));

		try { archive(CEREAL_NVP(limited));        } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(limitLo));        } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(limitHi));        } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(coneY));          } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(coneZ));          } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(servo));          } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(servoTarget));    } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(servoStiffness)); } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(style));          } catch (cereal::Exception&) {}
	}
};

// Pivot types take their joint frame from one point and axis (an authored
// constraint's marker transform). The rest are two-point types: each end is
// tied to its own body.
bool constraintIsPivotType(int type);

// Sensible starting values for a type: what the tool gun menu opens with and
// what the editor resets to when a constraint's type is changed. 'withKeys'
// gives the driven types the tool gun's numpad keys; an authored constraint
// starts with none (a level drives it through logic or a script).
ConstraintDesc constraintDefaults(int type, bool withKeys);

// --- Live-constraint events ---------------------------------------------------
// Pushed by ConstraintManager when a constraint goes away, drained once a tick
// by ConstraintAuthoringSystem (OnBreak). Plain data so the manager keeps no
// dependency on Game code.
enum CONSTRAINT_EVENT
{
	CE_BROKEN,  // overloaded, or broken on purpose (breakNow)
	CE_REMOVED  // removed by code, an end went away, or its owner died
};

// --- constraints.sav -------------------------------------------------------
// Entities are named by their ORDINAL in scene.scn (the n-th <entity> node),
// because entity ids are runtime-only and names repeat. -1 = the world.
struct SavedConstraint
{
	ConstraintDesc desc;
	int ordinalA = -1;
	int ordinalB = -1;

	// Runtime state worth keeping: a winch's paid-out length, whether a motor,
	// hydraulic or muscle was running and which way.
	float curLength = 0.0f;
	int   drive     = 0;    // -1, 0, +1
	float phase     = 0.0f; // muscle, 0..1

	// v2: the constraint entity that authored it (-1 = tool gun or script), and
	// whether it was switched on. A disabled one is saved with its spawn-time
	// frames, so enabling it after a load snaps exactly as it would have before.
	int  ordinalOwner = -1;
	bool enabled      = true;

	template <class Archive>
	void serialize(Archive& archive)
	{
		archive(CEREAL_NVP(desc), CEREAL_NVP(ordinalA), CEREAL_NVP(ordinalB),
		        CEREAL_NVP(curLength), CEREAL_NVP(drive), CEREAL_NVP(phase));

		// Appended in v2. A v1 file reads as "no owner, enabled" — what v1 meant.
		try { archive(CEREAL_NVP(ordinalOwner)); } catch (cereal::Exception&) {}
		try { archive(CEREAL_NVP(enabled));      } catch (cereal::Exception&) {}
	}
};

struct ConstraintSave
{
	static const int kVersion = 2;

	int version = kVersion;
	std::vector<SavedConstraint> constraints;

	// Props the player froze with the gravity gun. Their PhysicsComponent
	// already round-trips as kinematic through scene.scn; this is what lets the
	// gun grab and unfreeze them again after a load.
	std::vector<int> frozen;

	// v2: this save already accounts for every authored (ConstraintComponent)
	// constraint — the ones still alive are in 'constraints' with their owner,
	// and the ones missing broke or were removed before the save. The recipes
	// in scene.scn must then NOT be built again. False in a v1 file, which
	// predates authored constraints, so their recipes are built as on a fresh
	// start.
	bool authoredResolved = false;

	template <class Archive>
	void serialize(Archive& archive)
	{
		archive(CEREAL_NVP(version), CEREAL_NVP(constraints), CEREAL_NVP(frozen));

		try { archive(CEREAL_NVP(authoredResolved)); } catch (cereal::Exception&) {}
	}
};
