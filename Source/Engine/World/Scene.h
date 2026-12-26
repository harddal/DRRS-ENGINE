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

private:
	// One member per kind of per-level state. Each only clears its manager for
	// now; the state itself still lives there. Defined in Scene.cpp.
	struct PhysicsScene  { PhysicsScene(); ~PhysicsScene(); };
	struct Voices        { ~Voices(); };
	struct CVars         { ~CVars(); };
	struct RenderHooks   { ~RenderHooks(); };
	struct LitDynamite   { ~LitDynamite(); };
	struct LockpickGame  { ~LockpickGame(); };
	struct RopesHung     { ~RopesHung(); };
	struct DroppedProps  { ~DroppedProps(); };
	struct Probes        { ~Probes(); };
	struct NavMesh       { ~NavMesh(); };
	struct Brushes       { ~Brushes(); };
	struct Props         { ~Props(); };
	struct Entities      { ~Entities(); };
	struct Constraints   { ~Constraints(); };
	struct Ragdolls      { ~Ragdolls(); };
	struct Squads        { ~Squads(); };
	struct Cloth         { ~Cloth(); };
	struct Fracture      { ~Fracture(); };
	struct Gore          { ~Gore(); };
	struct Decals        { ~Decals(); };
	struct Particles     { ~Particles(); };

	// THE ORDER IS THE TEARDOWN ORDER, read BOTTOM TO TOP: C++ destroys members
	// in reverse. Something that uses another entry while clearing itself goes
	// BELOW it. New per-level state gets a line here, not a call at a call site.
	PhysicsScene  m_physics;       // last: the rest release their bodies and joints against it
	Voices        m_voices;
	CVars         m_cvars;
	RenderHooks   m_renderHooks;   // after every node that could be registered
	LitDynamite   m_litDynamite;   // raw nodes + bodies: before the PxScene
	LockpickGame  m_lockpicking;
	RopesHung     m_ropesHung;     // raw nodes, hung from this level's brushes
	DroppedProps  m_droppedProps;  // after entities: a dying carrier can still drop one
	Probes        m_probes;
	NavMesh       m_navMesh;
	Brushes       m_brushes;
	Props         m_props;
	Entities      m_entities;
	Constraints   m_constraints;   // before entities: joints need live actors
	Ragdolls      m_ragdolls;      // before entities: holds handles to them
	Squads        m_squads;        // same
	Cloth         m_cloth;
	Fracture      m_fracture;
	Gore          m_gore;
	Decals        m_decals;
	Particles     m_particles;     // first
};
