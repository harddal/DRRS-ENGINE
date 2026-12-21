#pragma once

#include <array>
#include <string>
#include <vector>

#include <anax/anax.hpp>
#include <irrlicht.h>
#include <PxPhysicsAPI.h>

#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Game/Components/ConstraintComponent.h"

// ---------------------------------------------------------------------------
// ConstraintAuthoringSystem — turns editor-authored ConstraintComponent
// recipes into live ConstraintManager constraints, and back again.
//
// GAME MODE ONLY for anything live. Nothing resolves in the editor: PhysX
// actors exist there but nothing simulates, and the editor must never own a
// joint. The editor only reads the recipes (gizmos, validation) through the
// static helpers below.
//
// The ONE exception is CT_DECOWIRE, which owns no joint by definition: a
// decorative wire is built in edit mode as well (resolveDecorative()) so it can
// be strung by eye. Nothing of it is ever saved — constraints.sav is written in
// game mode only — and entering or leaving play clears the scene, which takes
// the previews with it.
//
// Tick order (WorldManager::update, both build branches):
//   ConstraintManager::resolveStaged()   game-save constraints first
//   resolvePending()                     then recipes — BEFORE the scripts, so
//                                        a script's init() sees live handles
//   ...scripts, behaviours...
//   ConstraintManager::step()
//   update()                             drain events: OnBreak receivers, state
//
// Logic signals reach a constraint entity through
// GameplaySystem::propagateLogicSignal -> onSignal(), and a break fires the
// entity's receiver list (Source's OnBreak) from update().
// ---------------------------------------------------------------------------
class ConstraintAuthoringSystem
	: public anax::System<anax::Requires<ConstraintComponent, DescriptorComponent, TransformComponent>>
{
public:
	void onEntityAdded(anax::Entity& entity) override;
	void onEntityRemoved(anax::Entity& entity) override;

	// Game mode. See the class comment for where each runs.
	void resolvePending();
	void update();

	// EDIT MODE: keeps the decorative wires' visuals in step with their recipes.
	// Runs outside the game-mode gate, once a frame. A no-op in game mode, where
	// resolvePending() has already built them for real.
	void resolveDecorative();

	// A logic pulse arrived at this constraint entity: apply its signalAction.
	void onSignal(anax::Entity& entity);

	// --- Editor -------------------------------------------------------------------

	// Viewport overlay. Edit mode only (in game mode constraint_debug covers
	// it). Draws every constraint when 'showAll' (F8 link view, or the "Show
	// constraints" toggle), otherwise only the selected ones and those naming a
	// selected body. Call at UI time (overlay lines are same-frame).
	void drawEditorGizmos(const std::vector<entityid>& selected, bool showAll);

	struct Issue
	{
		entityid    id    = _entity_null_value; // the constraint entity
		bool        error = false;              // false = warning
		std::string text;
	};

	// Tools -> Check Constraints, and on save. Appends one Issue per problem.
	void validate(std::vector<Issue>& out);
	static void validateOne(anax::Entity& constraintEntity, std::vector<Issue>& out);

	// Constraint entities whose attachA or attachB is this name.
	void constraintsNaming(const std::string& bodyName, std::vector<entityid>& out);

	// --- Shared frame helpers (editor tool, inspector, resolve) ---------------------

	// An entity's pose as PhysicsSystem builds its actor: transform position
	// and Math::EulerToQuaternion(rotation), plus its scale.
	static bool entityPose(anax::Entity& entity, physx::PxTransform& pose, irr::core::vector3df& scale);

	// The marker's own frame — the joint frame of a pivot type.
	static physx::PxTransform markerFrame(anax::Entity& marker);

	// Writes a frame back as the marker's position and Euler rotation, through
	// the exact inverse of Math::EulerToQuaternion (Math::QuaternionToEuler).
	static void setMarkerFrame(anax::Entity& marker, const physx::PxTransform& frame);

	// First entity with this name (and how many share it). Null if none.
	static anax::Entity* findNamed(const std::string& name, size_t* count = nullptr);

	// anchor (scaled-local, or world for an empty name) -> world point. False
	// if the name does not resolve.
	static bool anchorToWorld(const std::string& bodyName, const std::array<float, 3>& anchor,
	                          irr::core::vector3df& out);

	// world point -> anchor in that body's scaled-local space (world for an
	// empty name / null entity).
	static std::array<float, 3> worldToAnchor(anax::Entity* body, const irr::core::vector3df& world);

	// Does this entity end count as a physics body (else the world)?
	static bool isPhysicsBody(anax::Entity& entity);

private:
	// Builds one recipe. Returns true when finished (built, or failed for good);
	// false asks for a retry next tick (a named body not there yet).
	bool build(anax::Entity& entity, ConstraintComponent& cc);

	void drawGizmo(anax::Entity& entity, bool emphasised);
};
