#include "Engine/World/Scene.h"

#include "Engine/Engine.h"
#include "Engine/Physics/Cloth/ClothManager.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Engine/Renderer/DecalManager.h"
#include "Engine/Renderer/Lightmapper/ReflectionProbes.h"
#include "Game/AI/AICoordinator.h"
#include "Game/Behavior/HeldProp.h"
#include "Game/Gore/FractureManager.h"
#include "Game/Gore/GoreManager.h"
#include "Game/Player/HangingRope.h"
#include "Game/Player/Lockpicking.h"
#include "Game/Player/ThrownDynamite.h"

Scene::Scene() = default;

// Empty on purpose: the members do the work, in the order Scene.h lists them.
Scene::~Scene() = default;

// Listed in the order they run at teardown.

Scene::Particles::~Particles()
{
	ParticleManager::Get()->clear();
}

Scene::Decals::~Decals()
{
	if (RenderManager::Get()->decals())
		RenderManager::Get()->decals()->clear();
}

// Gibs are raw scene nodes owned by no entity, so killing the entities leaves
// them hanging in space across a scene load or a mode switch.
Scene::Gore::~Gore()
{
	if (GoreManager::Get())
		GoreManager::Get()->clearScene();
}

// Shards are raw nodes too, and need retiring for the same reason.
Scene::Fracture::~Fracture()
{
	if (FractureManager::Get())
		FractureManager::Get()->clearScene();
}

// Cloth belongs to the level being torn down, and holds PhysX actor pointers.
Scene::Cloth::~Cloth()
{
	ClothManager::get().clear();
}

// Squads hold anax handles into the level. They would prune themselves as
// members stopped asking, but there is no reason to carry a level's worth of
// them across a mode switch.
Scene::Squads::~Squads()
{
	AICoordinator::Get()->clear();
}

// Articulations live in the PhysX scene and hold handles to the entities.
Scene::Ragdolls::~Ragdolls()
{
	WorldManager::Get()->ragdollSystem()->clear();
}

// Joints, rope nodes and the player-frozen list, while every joint's actors are
// still alive to release it against.
Scene::Constraints::~Constraints()
{
	ConstraintManager::get().clear();
}

Scene::Entities::~Entities()
{
	WorldManager::Get()->killAllEntities();
}

Scene::Props::~Props()
{
	if (PropManager::Get())
		PropManager::Get()->clearAll();
}

Scene::Brushes::~Brushes()
{
	if (BrushManager::Get())
		BrushManager::Get()->clearAll();
}

// A navmesh belongs to the level that baked it: otherwise one with no
// navmesh.nav inherits the previous one and reports a false "Baked".
Scene::NavMesh::~NavMesh()
{
	if (NavigationManager::Get())
		NavigationManager::Get()->destroyNavMesh();
}

// Baked reflections belong to the level being left, for the same reason.
Scene::Probes::~Probes()
{
	ReflectionProbes::get().clear();
}

// Rifles and dynamite dropped by dead NPCs: raw root nodes owned by no entity,
// like gibs. Their bodies are released against the PhysX scene.
Scene::DroppedProps::~DroppedProps()
{
	HeldProp::clearDropped();
}

// Gives the player their hands back.
Scene::LockpickGame::~LockpickGame()
{
	Lockpicking::cancel("scene cleared");
}

// Rope bolts' ropes. A player still holding one finds it gone and lets go.
Scene::RopesHung::~RopesHung()
{
	HangingRopes::clearAll();
}

// Lit sticks the player threw: same kind of raw node + PhysX body.
Scene::LitDynamite::~LitDynamite()
{
	ThrownDynamite::clearAll();
}

// Safety net: any viewmodel/LDR-effect registration still alive here points at
// a node deleted with the level. Drop them before the next render pass.
Scene::RenderHooks::~RenderHooks()
{
	RenderManager::Get()->clearEffectNodeRegistrations();
	RenderManager::clearTriangleTextureCache();
}

Scene::CVars::~CVars()
{
	WorldManager::Get()->clearCVars();
}

// stopAllVoices, never soloud().stopAll(): the raw call also kills the world
// reverb bus and nothing would restart it. This also resets underwater/reverb.
Scene::Voices::~Voices()
{
	SoundManager::Get()->sound()->stopAllVoices();
}

Scene::PhysicsScene::PhysicsScene()  { PhysicsManager::Get()->createScene(); }
Scene::PhysicsScene::~PhysicsScene() { PhysicsManager::Get()->destroyScene(); }
