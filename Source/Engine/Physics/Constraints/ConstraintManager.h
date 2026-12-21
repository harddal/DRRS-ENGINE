#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <irrlicht.h>
#include <PxPhysicsAPI.h>

#include "Engine/Types.h"
#include "ConstraintTypes.h"
#include "ConstraintRules.h"

class RopeVisual;

// Handle to a live constraint: slot index in the low 16 bits, the slot's
// generation in the high 16. A handle kept past its constraint's removal — a
// script variable, the tool gun's undo list — therefore fails cleanly instead
// of addressing whatever reused the slot. 0 is never a valid handle.
typedef std::uint32_t ConstraintHandle;
const ConstraintHandle kNoConstraint = 0;

// ---------------------------------------------------------------------------
// ConstraintManager — Garry's Mod / Source style physics constraints between
// PhysicsComponent bodies, or between one and the world.
//
// Not an anax system: a constraint is not an entity, and its lifetime is tied
// to TWO of them. A singleton like Buoyancy, ticked from WorldManager's fixed
// step (resolveStaged() at the top of the game-mode block, step() before
// PhysicsManager::update) and once per rendered frame (updateVisuals(), from
// WorldManager::updateAnimation).
//
// Editor-authored constraints (ConstraintComponent) are still plain slots
// here, tagged with their owner entity; ConstraintAuthoringSystem builds them
// and turns this manager's events into OnBreak.
//
// LIFETIME. Releasing a PhysX actor does NOT release its joints — PhysX only
// detaches them (NpActor::releaseConstraints) and the PxJoint lives on with a
// null actor. forgetActor() must therefore run before every actor release;
// PhysicsSystem::onEntityRemoved calls it, and Engine::clearScene calls clear()
// before the scene goes. step() re-validates both ends every tick as a safety
// net, the way the gravity gun re-validates what it holds.
//
// A static actor (PCT_CONVEX, brush chunks, static props) is treated as the
// world: the joint gets a null actor and a world-space frame. Statics never
// move, so nothing is lost, and nothing has to track them.
// ---------------------------------------------------------------------------
class ConstraintManager
{
public:
	static ConstraintManager& get();

	// One end of a constraint as a tool or a script sees it. See ConstraintRules.h.
	typedef ConstraintAttach Attach;

	// Everything about a new constraint that is not the joint itself.
	struct CreateOptions
	{
		// The constraint entity (ConstraintComponent) that authored it, or null
		// for the tool gun and scripts. Found again with findByOwner().
		entityid owner = _entity_null_value;

		// A disabled constraint keeps its frames, ends and drive state but has
		// no PxJoint. Enabling it later snaps the bodies back into the
		// relationship they had at creation (Source's behaviour).
		bool enabled = true;

		// Starting drive state: -1, 0, +1. See Slot::drive.
		int drive = 0;

		// Whether a game save writes it to constraints.sav. Scripts pass false:
		// their init() makes the constraint again after a load, and saving it
		// as well doubled it.
		bool persistent = true;
	};

	// Builds the joint frames from world-space attach points by the click rules
	// (deriveFromClicks), then creates it. 'settings' supplies every tunable;
	// its frames and lengths are overwritten. The tool gun's entry point.
	// Returns kNoConstraint and fills 'error' (when given) if the pair cannot be
	// constrained.
	ConstraintHandle create(const ConstraintDesc& settings, const Attach& a, const Attach& b,
	                        std::string* error = nullptr, bool persistent = true);

	// Creates from explicit WORLD-space joint frames: converts each to its
	// body's actor space and installs. 'desc' is used as given — its lengths
	// must already be resolved (ConstraintFrames::desc). Keep Upright ignores
	// idB (the world).
	ConstraintHandle createWorld(const ConstraintDesc& desc, entityid idA, entityid idB,
	                             const physx::PxTransform& worldA, const physx::PxTransform& worldB,
	                             const CreateOptions& options, std::string* error = nullptr);

	bool remove(ConstraintHandle handle);
	int  removeAllOn(entityid id, int type = -1); // -1 = every type; returns the count
	int  removeAll();                             // gameplay removal; solver counts restored

	// Releases it as if it had snapped under load: spark, sound, and a
	// CE_BROKEN event (so an authored constraint fires its OnBreak receivers).
	bool breakNow(ConstraintHandle handle);

	// Scene teardown only (Engine::clearScene): drops everything, including the
	// player-frozen list, any staged save and any undrained events.
	void clear();

	bool isValid(ConstraintHandle handle) const;
	int  type(ConstraintHandle handle) const; // -1 when invalid
	int  count() const;

	// The live constraint an authored entity made, or kNoConstraint.
	ConstraintHandle findByOwner(entityid owner) const;

	// Every live constraint with an end on this body (enabled or not).
	void findOn(entityid body, std::vector<ConstraintHandle>& out) const;

	// Enable / disable. Disabling releases the PxJoint and the bodies' solver
	// boost; enabling rebuilds both from the frames fixed at creation. False if
	// the handle is invalid or PhysX refuses the joint.
	bool setEnabled(ConstraintHandle handle, bool enabled);
	bool isEnabled(ConstraintHandle handle) const;

	void setPersistent(ConstraintHandle handle, bool persistent);
	bool isPersistent(ConstraintHandle handle) const;

	// Script and console controls. Ignored for types they do not apply to.
	void setMotor(ConstraintHandle handle, float degreesPerSecond, float torque);
	void setLength(ConstraintHandle handle, float length);
	void setDrive(ConstraintHandle handle, int direction); // -1, 0, +1

	// Motor: hold 'targetDegrees' about the axle with a spring of this
	// stiffness, its torque capped at maxTorque. setMotor() switches it back to
	// a velocity drive.
	void setServo(ConstraintHandle handle, float targetDegrees, float stiffness, float maxTorque);

	// Decorative wires only (CT_DECOWIRE). Moves a WORLD end's anchor and the
	// wire's length in place, without tearing the tube mesh down and building
	// it again — what the editor calls every frame so a wire follows the points
	// it is being dragged between. An end tied to a live body is left alone: it
	// already follows that body. 'length' is the resolved full length (the span
	// plus the sag), not the slack. False if the handle is not a decoration.
	bool setDecorAnchors(ConstraintHandle handle, const irr::core::vector3df& a,
	                     const irr::core::vector3df& b, float length);

	// Axis / Motor in degrees, Slider in units, rebuilt on the live joint.
	// lo > hi is swapped. Ballsocket: the cone half-angles (Y, Z) in degrees.
	void setLimits(ConstraintHandle handle, float lo, float hi);
	void clearLimits(ConstraintHandle handle);

	// Break strength, as a multiple of the heavier body's weight (0 = never).
	void setBreakMult(ConstraintHandle handle, float mult);

	// --- Readback ---------------------------------------------------------------
	float length(ConstraintHandle handle) const; // the length currently applied (length types)
	int   drive(ConstraintHandle handle) const;  // -1, 0, +1
	float angle(ConstraintHandle handle) const;  // Axis / Motor twist, degrees
	float slide(ConstraintHandle handle) const;  // Slider travel along +X, units
	// Load as a fraction of the break force (0..1); for an unbreakable
	// constraint the raw linear force. 0 when disabled.
	float load(ConstraintHandle handle) const;
	entityid endA(ConstraintHandle handle) const; // null for a world end
	entityid endB(ConstraintHandle handle) const;
	entityid owner(ConstraintHandle handle) const;
	const ConstraintDesc* desc(ConstraintHandle handle) const;

	// MUST be called before an actor is released. See the class comment.
	void forgetActor(physx::PxRigidActor* actor);

	void step(float dtMs);
	void updateVisuals(float dtMs);

	// One line per constraint, for the console.
	void describe(std::vector<std::string>& lines) const;

	// --- Events -------------------------------------------------------------------
	struct Event
	{
		ConstraintHandle handle = kNoConstraint;
		entityid         owner  = _entity_null_value;
		int              reason = CE_REMOVED; // CONSTRAINT_EVENT
	};

	// Hands over (and empties) the queue of constraints that broke or were
	// removed since the last call. Drained once a tick by the authoring system.
	void drainEvents(std::vector<Event>& out);

	// --- Player-frozen props ---------------------------------------------------
	// Props the player froze with the gravity gun. Kept here rather than in the
	// gun so a save can carry them (constraints.sav) and so they outlive the
	// weapon being rebuilt. Only these may be grabbed or unfrozen by the gun;
	// a level-authored kinematic mover never is.
	void setPlayerFrozen(entityid id, bool frozen);
	bool isPlayerFrozen(entityid id) const;
	const std::vector<entityid>& playerFrozen() const { return m_frozen; }
	void clearPlayerFrozen() { m_frozen.clear(); }

	// --- Persistence -------------------------------------------------------------
	// 'ordinalOf' maps a live entity to its index among the <entity> nodes of
	// the scene.scn being written, or -1 if it is not being written.
	void capture(ConstraintSave& out, const std::function<int(entityid)>& ordinalOf) const;

	// 'importOrder' is the entity id created for each <entity> node of the
	// scene.scn just read (_entity_null_value where one failed). Applied by
	// resolveStaged() at the top of the first game-mode tick, once every
	// PhysicsComponent has its actor.
	void stage(const ConstraintSave& save, const std::vector<entityid>& importOrder);

	// Rebuilds a staged save. Runs at the top of every game-mode tick, BEFORE
	// the authored recipes and the scripts, so both see the restored handles.
	// A no-op when nothing is staged.
	void resolveStaged();

	// True once after resolveStaged() applied a save that already accounts for
	// every authored constraint (ConstraintSave::authoredResolved); reading it
	// clears it. The authoring system then binds its components to the
	// restored slots by owner instead of building them from their recipes.
	bool consumeAuthoredResolved();

	// --- Tunables (console) ---------------------------------------------------
	static bool  debugDraw;     // constraint_debug
	static int   solverPosIters; // constraint_iters: floor for constrained bodies
	static int   solverVelIters;
	static float maxMassRatio;  // constraint_mass_ratio: 0 disables the clamp

	// constraint_damping: floor for a constrained body's linear / angular
	// damping (1/s). Props are created with PhysX's defaults — linear 0 — so a
	// pendulum on a rope lost no energy at all and swung forever. Raised only
	// while a body has constraints; restored when its last one goes.
	static float linearDamping;
	static float angularDamping;

private:
	ConstraintManager() = default;

	// Runs at process exit (function-local static), after Irrlicht and PhysX
	// are gone. Touches neither: see the definition.
	~ConstraintManager();

	struct Endpoint
	{
		entityid              id    = _entity_null_value; // null = world
		physx::PxRigidActor*  actor = nullptr;             // null = world
	};

	struct Slot
	{
		std::uint16_t generation = 1;
		bool          used       = false;

		ConstraintDesc desc;
		Endpoint       a, b;

		// Null while disabled (PhysX 4.1 has no "disable joint" flag). EVERY
		// dereference must check it. The bodies are retained (solver boost,
		// damping floor) exactly while a joint exists.
		physx::PxJoint* joint = nullptr;

		entityid owner      = _entity_null_value;
		bool     enabled    = true;
		bool     persistent = true;

		// Runtime drive state
		float curLength = 0.0f; // the length currently applied to the joint
		int   drive     = 0;    // motor/winch direction, hydraulic/muscle on (1) or off (0)
		float phase     = 0.0f; // muscle
		float applied   = -1e30f; // last motor velocity pushed to the joint
		bool  fwdWas    = false;
		bool  backWas   = false;

		std::unique_ptr<RopeVisual> rope;
	};

	ConstraintHandle install(const ConstraintDesc& desc, const Endpoint& a, const Endpoint& b,
	                         float curLength, float phase, const CreateOptions& options, std::string* error);
	physx::PxJoint* buildJoint(const ConstraintDesc& desc, physx::PxRigidActor* a, physx::PxRigidActor* b);
	void applyLimits(physx::PxD6Joint* d6, const ConstraintDesc& desc);
	void applyBreakForce(Slot& slot);

	// Builds the slot's joint and retains its bodies (enable), or releases
	// both (disable). The slot's desc, ends and drive state are untouched.
	bool activate(Slot& slot, std::string* error);
	void deactivate(Slot& slot);

	void releaseSlot(Slot& slot, bool broken);
	void pushEvent(const Slot& slot, int reason);

	Slot*       slotFor(ConstraintHandle handle);
	const Slot* slotFor(ConstraintHandle handle) const;
	ConstraintHandle handleOf(size_t index) const;

	bool endpointValid(const Endpoint& e) const;
	bool resolve(entityid id, Endpoint& out, std::string* error) const;
	bool visualAnchor(const Endpoint& e, const std::array<float, 7>& frame, irr::core::vector3df& out) const;

	void applyDrives(Slot& slot, float dtSeconds);
	void applyDistance(Slot& slot);
	void drawDebug(const Slot& slot) const;

	void retainBody(physx::PxRigidActor* actor);
	void releaseBody(physx::PxRigidActor* actor);

	std::vector<Slot> m_slots;

	std::vector<Event> m_events;
	bool               m_authoredResolved = false;

	// Constrained dynamic bodies and the solver iteration counts and damping
	// they had before their first constraint raised them.
	struct BodyRef { int count; physx::PxU32 pos; physx::PxU32 vel; float linDamp; float angDamp; };
	std::unordered_map<physx::PxRigidActor*, BodyRef> m_bodies;

	std::vector<entityid> m_frozen;

	bool                  m_hasStaged = false;
	ConstraintSave        m_staged;
	std::vector<entityid> m_stagedOrder;
};
