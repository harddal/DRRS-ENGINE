#include "Engine/World/Scene.h"

#include "Engine/Engine.h"
#include "Engine/Physics/Cloth/ClothManager.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Engine/Renderer/DecalManager.h"
#include "Game/AI/AICoordinator.h"
#include "Game/Behavior/HeldProp.h"
#include "Game/Gore/FractureManager.h"
#include "Game/Gore/GoreManager.h"
#include "Game/Player/ThrownDynamite.h"

Scene::Scene()
{
	PhysicsManager::Get()->createScene();
}

// The order matters; each step says why.
Scene::~Scene()
{
	ParticleManager::Get()->clear();

	if (RenderManager::Get()->decals())
		RenderManager::Get()->decals()->clear();

	// Gibs are raw scene nodes owned by no entity, so killAllEntities() below
	// leaves them hanging in space across a scene load or a mode switch.
	if (GoreManager::Get())
		GoreManager::Get()->clearScene();

	// Fracture shards are raw nodes for the same reason, and need retiring for
	// the same reason.
	if (FractureManager::Get())
		FractureManager::Get()->clearScene();

	// Cloth instances own no scene nodes yet (Phase 0), but they belong to the
	// level being torn down, and from Phase 3 they hold PhysX actor pointers.
	ClothManager::get().clear();

	// Squads hold anax handles into the scene being torn down. They would prune
	// themselves as members stopped asking, but there is no reason to carry a
	// level's worth of them across a mode switch.
	AICoordinator::Get()->clear();

	// Ragdoll articulations live in the PhysX scene destroyed at the bottom of
	// this function, and hold handles to the entities killed just below.
	WorldManager::Get()->ragdollSystem()->clear();

	// Joints, rope nodes and the player-frozen list. Before the entities die,
	// while every joint's actors are still alive to release it against.
	ConstraintManager::get().clear();

	WorldManager::Get()->killAllEntities();

	// Rifles and dynamite dropped by dead NPCs: raw root nodes owned by no
	// entity, like gibs. After the entities die (a carrier dying in teardown
	// can still drop one), before the PhysX scene goes (their bodies are
	// released against it).
	HeldProp::clearDropped();

	// Lit sticks the player threw: same kind of raw node + PhysX body, same
	// ordering rule (before the scene they were added to goes).
	ThrownDynamite::clearAll();

	// Safety net: any viewmodel/LDR-effect registration still alive here points
	// at a node deleted with the scene — drop them before the next render pass.
	RenderManager::Get()->clearEffectNodeRegistrations();
	RenderManager::clearTriangleTextureCache();

	WorldManager::Get()->clearCVars();

	// stopAllVoices, never soloud().stopAll(): the raw call also kills the world
	// reverb bus and nothing would restart it. This also resets underwater/reverb.
	SoundManager::Get()->sound()->stopAllVoices();

	PhysicsManager::Get()->destroyScene();
}
