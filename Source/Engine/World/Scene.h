#pragma once

// One loaded level. Constructing it opens the level (creates the PhysX scene);
// destroying it is the ONLY way to tear a level down.
//
// Owned by Engine: use Engine::openScene() / Engine::closeScene(). The calls
// that used to be combined by hand at each call site (WorldManager::
// killAllEntities, PhysicsManager::createScene / destroyScene) are private to
// this class, so a menu or a test cannot do half a teardown and leak decals,
// joints or cvars into the next level.
//
// During ~Scene(), Engine::hasScene() already reads false.
class Scene
{
public:
	Scene();
	~Scene();

	Scene(const Scene&) = delete;
	Scene& operator=(const Scene&) = delete;
};
