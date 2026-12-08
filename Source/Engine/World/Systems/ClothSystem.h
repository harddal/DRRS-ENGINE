#pragma once

#include <anax/anax.hpp>
#include <irrlicht.h>

#include "Engine/World/Components/ClothComponent.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/TransformComponent.h"

// Drives every entity with a ClothComponent (cloth_solver_plan.md, Phase 1).
//
// Like ParticleSystem, nothing is spawned in onEntityAdded: reconcile() runs
// once per RENDERED frame (ClothManager::frame) and fixes whatever differs
// between what the component describes and what ClothManager holds:
//   - no live instance (new entity, scene clear, mode switch) -> build one
//   - shape / mass / pin mode edited                            -> rebuild
//   - stiffness, damping, tethers, look edited                  -> apply in place
//   - entity moved                                              -> move the pins
//     (simulating: the sheet follows physically; editor with preview off:
//      rebuild at rest in the new place, so the gizmo drags it exactly)
//   - RenderComponent hidden                                    -> hide the mesh
//
// Owned by ClothManager (not WorldManager) and registered with the anax world
// in WorldManager's constructor; keeping it out of WorldManager's layout keeps
// a header change from forcing (and half-missing) a rebuild of every file
// that includes WorldManager.h.
class ClothSystem : public anax::System<anax::Requires<
	DescriptorComponent,
	TransformComponent,
	ClothComponent>>
{
public:
	void onEntityAdded(anax::Entity& entity) override;
	void onEntityRemoved(anax::Entity& entity) override;

	// 'simulating' = the cloth is being stepped (game mode, or editor preview).
	void reconcile(bool simulating);

	// Rotation + translation of the entity in world space (no scale).
	static irr::core::matrix4 entityFrame(const TransformComponent& tc);
};
