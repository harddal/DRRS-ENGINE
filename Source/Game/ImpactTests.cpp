#include "ImpactTests.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "Engine/Engine.h"
#include "Engine/Physics/ImpactEvents.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Resource/MaterialBuilder.h"
#include "Engine/World/Components/ScriptComponent.h"
#include "Game/Components.h"
#include "Game/Physics/ImpactDamage.h"
#include "Game/Physics/ImpactScript.h"
#include "Game/Physics/ImpactSounds.h"
#include "Game/Physics/PhysicsSurfaces.h"
#include "Utility/Utility.h"

#undef min
#undef max

using namespace irr;
using namespace physx;

namespace
{
	const float kDt = 1000.0f / 60.0f; // ms, as Engine::run steps

	// --- Reporting -----------------------------------------------------------------

	struct Report
	{
		int         pass = 0;
		int         fail = 0;
		std::string group;

		bool check(bool ok, const std::string& name, const std::string& detail = std::string())
		{
			if (ok)
			{
				++pass;
				spdlog::info("[impact_test] PASS {}/{}{}", group, name, detail.empty() ? "" : "  (" + detail + ")");
			}
			else
			{
				++fail;
				spdlog::warn("[impact_test] FAIL {}/{}{}", group, name, detail.empty() ? "" : "  (" + detail + ")");
			}
			return ok;
		}
	};

	Report R;

	std::string f(float v)
	{
		char buf[32];
		snprintf(buf, sizeof(buf), "%.3f", v);
		return buf;
	}

	std::string v3(const core::vector3df& v) { return "(" + f(v.X) + ", " + f(v.Y) + ", " + f(v.Z) + ")"; }

	bool approx(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

	// --- World helpers ---------------------------------------------------------------

	std::vector<entityid> s_spawned;
	PxRigidStatic*        s_floor = nullptr;

	anax::Entity& E(entityid id) { return WorldManager::Get()->managerSystem()->getEntityByID(id); }

	entityid cube(const std::string& name, const core::vector3df& pos)
	{
		const entityid id = WorldManager::Get()->spawnEntity(_asset_ent("prop/cube"), name, false, pos,
		                                                     core::vector3df(0.0f), core::vector3df(1.0f));
		WorldManager::Get()->updateEntityQueues(); // deserialise + refresh: actors exist after this
		s_spawned.push_back(id);
		return id;
	}

	PxRigidDynamic* actor(entityid id)
	{
		anax::Entity& e = E(id);
		if (!e.isValid() || !e.hasComponent<PhysicsComponent>())
			return nullptr;
		PxRigidActor* a = reinterpret_cast<PxRigidActor*>(e.getComponent<PhysicsComponent>().actor);
		return a ? a->is<PxRigidDynamic>() : nullptr;
	}

	PxShape* shapeOf(entityid id)
	{
		PxRigidDynamic* a = actor(id);
		PxShape* s = nullptr;
		if (a && a->getNbShapes() > 0)
			a->getShapes(&s, 1);
		return s;
	}

	float posY(entityid id)
	{
		PxRigidDynamic* a = actor(id);
		return a ? a->getGlobalPose().p.y : -9999.0f;
	}

	// Half height of the cube's box, read from PhysX rather than assumed.
	float halfHeight(entityid id)
	{
		PxShape* s = shapeOf(id);
		PxBoxGeometry g;
		if (s && s->getBoxGeometry(g))
			return g.halfExtents.y;
		return 1.0f;
	}

	void kill(entityid id)
	{
		WorldManager::Get()->killEntityByID(static_cast<int>(id));
		WorldManager::Get()->updateEntityQueues();
	}

	// Top face at y = 0. Untagged static: must read as WORLD.
	void makeFloor()
	{
		PhysicsManager* pm = PhysicsManager::Get();
		s_floor = pm->physics()->createRigidStatic(PxTransform(PxVec3(0.0f, -0.5f, 0.0f)));
		PxShape* shape = PxRigidActorExt::createExclusiveShape(*s_floor, PxBoxGeometry(200.0f, 0.5f, 200.0f),
		                                                      *pm->getDefaultMaterial());
		if (shape)
			shape->setQueryFilterData(PxFilterData(RHG_STATIC, 0, 0, 0));
		pm->scene()->addActor(*s_floor);
	}

	void removeFloor()
	{
		if (s_floor)
		{
			PhysicsManager::Get()->scene()->removeActor(*s_floor);
			s_floor->release();
			s_floor = nullptr;
		}
	}

	void resetWorld()
	{
		for (entityid id : s_spawned)
			if (E(id).isValid())
				WorldManager::Get()->killEntityByID(static_cast<int>(id));
		s_spawned.clear();
		WorldManager::Get()->updateEntityQueues();
		ImpactEvents::clear();
	}

	// Steps physics and DRAINS the queue after each step (as Engine::run
	// dispatches once per step), collecting everything.
	std::vector<ImpactEvent> step(int n)
	{
		std::vector<ImpactEvent> out;
		for (int i = 0; i < n; ++i)
		{
			PhysicsManager::Get()->update(kDt);
			ImpactEvents::drain(out);
		}
		return out;
	}

	bool involves(const ImpactEvent& e, entityid id)
	{
		return e.a.entityId == static_cast<int>(id) || e.b.entityId == static_cast<int>(id);
	}

	std::vector<ImpactEvent> involving(const std::vector<ImpactEvent>& all, entityid id)
	{
		std::vector<ImpactEvent> out;
		for (const ImpactEvent& e : all)
			if (involves(e, id))
				out.push_back(e);
		return out;
	}

	std::string list(const std::vector<ImpactEvent>& events)
	{
		std::string s = std::to_string(events.size()) + " event(s)";
		for (const ImpactEvent& e : events)
			s += "; " + ImpactEvents::describe(e);
		return s;
	}

	float gravity() { return std::fabs(PhysicsManager::Get()->scene()->getGravity().y); }

	// Landing speed of a free fall from height h, at this scene's gravity.
	float fallSpeed(float h) { return std::sqrt(2.0f * gravity() * h); }

	// Discrete stepping: the contact is found at the step boundary nearest
	// touchdown, inside the contact offset, so the speed is off by up to one
	// step of gravity (0.65 u/s at 60 Hz, 4x gravity) either way. Measured
	// 2026-12-03: 8.50 for a 1 m drop (sqrt(2gh) = 8.86), 8.67 at 4 substeps.
	bool landingSpeedOk(float measured, float expected)
	{
		return measured >= expected * 0.88f && measured <= expected * 1.12f;
	}

	// =============================================================================
	// 1. Queue: merge, cap, listeners (no physics)
	// =============================================================================

	const void* key(uintptr_t k) { return reinterpret_cast<const void*>(k); }

	ImpactEvent fake(float speed, int idA = 1, int idB = -1)
	{
		ImpactEvent e;
		e.a.kind = BodyKind::ENTITY;  e.a.entityId = idA; e.a.mass = 1.0f;
		e.b.kind = BodyKind::WORLD;   e.b.entityId = idB;
		e.closingSpeed = speed;
		e.normal = core::vector3df(0, 1, 0);
		return e;
	}

	void testQueue()
	{
		R.group = "queue";
		ImpactEvents::clear();

		{
			ImpactEvents::push(fake(3.0f), key(10), key(20));
			ImpactEvents::push(fake(7.0f), key(20), key(10)); // same pair, other order
			ImpactEvents::push(fake(5.0f), key(10), key(20));
			std::vector<ImpactEvent> out;
			ImpactEvents::drain(out);
			R.check(out.size() == 1 && approx(out[0].closingSpeed, 7.0f, 1e-6f),
			        "same shape pair merges to the fastest, either order", list(out));
		}
		{
			for (int i = 1; i <= 300; ++i)
				ImpactEvents::push(fake(static_cast<float>(i)), key(1000 + i), key(5));
			std::vector<ImpactEvent> out;
			ImpactEvents::drain(out);
			float slowest = 1e9f;
			for (const ImpactEvent& e : out)
				slowest = std::min(slowest, e.closingSpeed);
			R.check(out.size() == ImpactEvents::kMaxPerTick && approx(slowest, 45.0f, 1e-4f),
			        "cap keeps the fastest 256", std::to_string(out.size()) + " kept, slowest " + f(slowest));
		}
		{
			int seen = 0;
			const int token = ImpactEvents::subscribe([&seen](const ImpactEvent&) { ++seen; });
			ImpactEvents::push(fake(4.0f), key(1), key(2));
			ImpactEvents::push(fake(4.0f), key(3), key(4));
			ImpactEvents::push(fake(4.0f), key(5), key(6));
			ImpactEvents::dispatch(kDt);
			R.check(seen == 3, "dispatch calls the listener once per event", std::to_string(seen));
			ImpactEvents::dispatch(kDt);
			R.check(seen == 3, "queue is empty after dispatch", std::to_string(seen));
			ImpactEvents::unsubscribe(token);
			ImpactEvents::push(fake(4.0f), key(1), key(2));
			ImpactEvents::dispatch(kDt);
			R.check(seen == 3, "unsubscribe stops delivery", std::to_string(seen));
		}
		{
			// A listener that kills the entity must not hurt the next listener,
			// which sees an id that is no longer valid (events carry values).
			const entityid c = cube("q_victim", core::vector3df(0, 50, 0));
			bool killed = false, laterSawInvalid = false;
			const int t1 = ImpactEvents::subscribe([&](const ImpactEvent& e)
			{
				if (e.a.entityId == static_cast<int>(c) && E(c).isValid()) { kill(c); killed = true; }
			});
			const int t2 = ImpactEvents::subscribe([&](const ImpactEvent& e)
			{
				if (e.a.entityId == static_cast<int>(c)) laterSawInvalid = !E(c).isValid();
			});
			ImpactEvents::push(fake(9.0f, static_cast<int>(c)), key(7), key(8));
			ImpactEvents::dispatch(kDt);
			ImpactEvents::unsubscribe(t1);
			ImpactEvents::unsubscribe(t2);
			R.check(killed && laterSawInvalid, "listener kill is visible to later listeners, no crash");
		}

		ImpactEvents::clear();
	}

	// =============================================================================
	// 2. Tagging
	// =============================================================================

	void testTagging()
	{
		R.group = "tag";
		const entityid c = cube("t_cube", core::vector3df(0, 50, 0));
		PxRigidDynamic* a = actor(c);
		PxShape* s = shapeOf(c);
		R.check(a && s, "cube has an actor and a shape");
		if (!a || !s)
			return;

		R.check(static_cast<entityid>(reinterpret_cast<std::uintptr_t>(a->userData)) == c,
		        "actor->userData still holds the entity id (tool gun / gravity gun / constraints read it)");

		const PxFilterData fd = s->getSimulationFilterData();
		R.check((fd.word0 & IMPACT_REPORT) != 0, "free body asks for reports", "word0 " + std::to_string(fd.word0));
		R.check(fd.word1 == static_cast<PxU32>(BodyKind::ENTITY), "kind ENTITY", "word1 " + std::to_string(fd.word1));
		R.check(fd.word2 == static_cast<PxU32>(c) + 1u, "word2 = entity id + 1", "word2 " + std::to_string(fd.word2));
		R.check(s->getQueryFilterData().word0 == RHG_DYNAMIC, "query filter data untouched",
		        "query word0 " + std::to_string(s->getQueryFilterData().word0));
	}

	// =============================================================================
	// 3. Real contacts
	// =============================================================================

	void testDrop()
	{
		R.group = "drop";
		const uint64_t noPreBefore = ImpactEvents::stats().noPreVelocity;

		const entityid c = cube("d_cube", core::vector3df(0, 50, 0));
		const float hh = halfHeight(c);
		PxRigidDynamic* a = actor(c);
		if (!R.check(a != nullptr, "cube spawned"))
			return;
		a->setGlobalPose(PxTransform(PxVec3(0.0f, hh + 1.0f, 0.0f))); // bottom 1 m above the floor
		a->setLinearVelocity(PxVec3(0.0f));

		const std::vector<ImpactEvent> all = step(90);
		const std::vector<ImpactEvent> mine = involving(all, c);
		const float expected = fallSpeed(1.0f);

		R.check(mine.size() == 1, "1 m drop onto the floor gives exactly one event", list(mine));
		if (mine.size() >= 1)
		{
			const ImpactEvent& e = mine[0];
			R.check(landingSpeedOk(e.closingSpeed, expected), "closing speed is the PRE-solve landing speed",
			        f(e.closingSpeed) + " vs sqrt(2gh) " + f(expected));
			R.check(e.a.entityId == static_cast<int>(c) && e.a.kind == BodyKind::ENTITY && e.a.mass > 0.0f,
			        "a = the falling cube (finite mass)", "mass " + f(e.a.mass));
			R.check(e.b.kind == BodyKind::WORLD && e.b.entityId == -1 && e.b.mass == 0.0f,
			        "b = untagged static floor, infinite mass", bodyKindName(e.b.kind));
			R.check(e.normal.Y > 0.95f, "normal points from floor to cube (up)", v3(e.normal));
			R.check(approx(e.point.Y, 0.0f, 0.15f), "contact point on the floor face", v3(e.point));
			R.check(approx(e.point.X, 0.0f, 0.1f) && approx(e.point.Z, 0.0f, 0.1f),
			        "flat landing: point is the middle of the patch, not a corner", v3(e.point));
			R.check(e.tangentSpeed < 0.5f, "straight drop: no sliding speed", f(e.tangentSpeed));
		}

		R.check(approx(posY(c), hh, 0.05f), "cube rests ON the floor (filter shader still collides)",
		        "y " + f(posY(c)) + " vs " + f(hh));
		R.check(ImpactEvents::stats().noPreVelocity == noPreBefore, "pre-solver velocity was always available");
	}

	void testSubsteps()
	{
		R.group = "substeps";
		PhysicsManager* pm = PhysicsManager::Get();
		const PxU32 before = pm->getSubstepCount();
		pm->setSubstepCount(4);

		const entityid c = cube("s_cube", core::vector3df(0, 50, 0));
		const float hh = halfHeight(c);
		if (PxRigidDynamic* a = actor(c))
		{
			a->setGlobalPose(PxTransform(PxVec3(0.0f, hh + 1.0f, 0.0f)));
			a->setLinearVelocity(PxVec3(0.0f));
		}

		const std::vector<ImpactEvent> mine = involving(step(90), c);
		R.check(mine.size() == 1, "4 PhysX substeps per tick still give one event", list(mine));
		if (!mine.empty())
			R.check(landingSpeedOk(mine[0].closingSpeed, fallSpeed(1.0f)), "speed at 4 substeps",
			        f(mine[0].closingSpeed) + " vs " + f(fallSpeed(1.0f)));

		pm->setSubstepCount(before);
	}

	void testThreshold()
	{
		R.group = "threshold";
		const uint64_t belowBefore = ImpactEvents::stats().belowThreshold;

		const entityid c = cube("th_cube", core::vector3df(0, 50, 0));
		const float hh = halfHeight(c);
		const float h  = 0.05f; // lands at ~2 u/s, under the 2.5 default
		if (PxRigidDynamic* a = actor(c))
		{
			a->setGlobalPose(PxTransform(PxVec3(0.0f, hh + h, 0.0f)));
			a->setLinearVelocity(PxVec3(0.0f));
		}

		const std::vector<ImpactEvent> mine = involving(step(60), c);
		R.check(fallSpeed(h) < ImpactEvents::minSpeed(), "test premise: landing speed under the threshold",
		        f(fallSpeed(h)) + " < " + f(ImpactEvents::minSpeed()));
		R.check(mine.empty(), "a gentle touch is not an impact", list(mine));
		R.check(ImpactEvents::stats().belowThreshold > belowBefore, "counted as below threshold");
	}

	void testCubeOnCube()
	{
		R.group = "stack";
		const entityid bottom = cube("k_bottom", core::vector3df(0, 50, 0));
		const entityid top    = cube("k_top", core::vector3df(10, 50, 0));
		const float hh = halfHeight(bottom);

		if (PxRigidDynamic* a = actor(bottom))
		{
			a->setGlobalPose(PxTransform(PxVec3(0.0f, hh, 0.0f)));
			a->setLinearVelocity(PxVec3(0.0f));
		}
		if (PxRigidDynamic* a = actor(top)) // parked far above until the bottom settles
		{
			a->setGlobalPose(PxTransform(PxVec3(0.0f, 500.0f, 0.0f)));
			a->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, true);
			a->setLinearVelocity(PxVec3(0.0f));
		}
		step(60);

		if (PxRigidDynamic* a = actor(top))
		{
			a->setActorFlag(PxActorFlag::eDISABLE_GRAVITY, false);
			a->setGlobalPose(PxTransform(PxVec3(0.0f, 3.0f * hh + 1.0f, 0.0f))); // 1 m above the bottom cube
			a->setLinearVelocity(PxVec3(0.0f));
			a->wakeUp();
		}

		const std::vector<ImpactEvent> mine = involving(step(90), top);
		R.check(mine.size() == 1, "cube dropped on a cube: one event", list(mine));
		if (!mine.empty())
		{
			const ImpactEvent& e = mine[0];
			const bool pair = (e.a.entityId == static_cast<int>(top) && e.b.entityId == static_cast<int>(bottom)) ||
			                  (e.b.entityId == static_cast<int>(top) && e.a.entityId == static_cast<int>(bottom));
			R.check(pair && e.a.mass > 0.0f && e.b.mass > 0.0f, "both sides are the cubes, both finite mass");
			R.check(landingSpeedOk(e.closingSpeed, fallSpeed(1.0f)), "closing speed",
			        f(e.closingSpeed) + " vs " + f(fallSpeed(1.0f)));
		}

		// Settled stack: nothing more, ever.
		step(180);
		const std::vector<ImpactEvent> later = step(300);
		R.check(later.empty(), "a settled stack produces no events", list(later));
		R.check(approx(posY(top), 3.0f * hh, 0.1f), "stack stands", "top y " + f(posY(top)));
	}

	// =============================================================================
	// 4. Surfaces (phase 2)
	// =============================================================================

	const char* kWoodTex  = "content/texture/terrain/Delven Pack/dlv_wood1a.png";
	const char* kMetalTex = "content/texture/terrain/Delven Pack/dlv_litmetal1a.png";
	const char* kStoneTex = "content/texture/terrain/concretewall03a.png";

	uint16_t classify(const char* path)
	{
		return static_cast<uint16_t>(Engine::Get()->getMaterialBuilder()
			.getMaterialFromTexture(Utility::FilenameFromPath(path)));
	}

	// Two textured quads side by side at height y: x in [-20, 0] and [0, 20].
	scene::SMesh* twoTextureFloor(float y, const char* texLeft, const char* texRight)
	{
		video::IVideoDriver* driver = RenderManager::Get()->driver();
		scene::SMesh* mesh = new scene::SMesh();

		auto quad = [&](float x0, float x1, const char* tex)
		{
			scene::SMeshBuffer* buf = new scene::SMeshBuffer();
			const float z0 = -20.0f, z1 = 20.0f;
			const video::SColor white(255, 255, 255, 255);
			// Wound so the right-hand normal is +Y (engine front-face convention).
			buf->Vertices.push_back(video::S3DVertex(x0, y, z0, 0, 1, 0, white, 0, 0));
			buf->Vertices.push_back(video::S3DVertex(x0, y, z1, 0, 1, 0, white, 0, 1));
			buf->Vertices.push_back(video::S3DVertex(x1, y, z1, 0, 1, 0, white, 1, 1));
			buf->Vertices.push_back(video::S3DVertex(x1, y, z0, 0, 1, 0, white, 1, 0));
			const u16 idx[] = { 0, 1, 2, 0, 2, 3 };
			for (u16 i : idx)
				buf->Indices.push_back(i);
			buf->getMaterial().setTexture(0, driver->getTexture(tex));
			buf->recalculateBoundingBox();
			mesh->addMeshBuffer(buf);
			buf->drop();
		};

		quad(-20.0f, 0.0f, texLeft);
		quad(0.0f, 20.0f, texRight);
		mesh->recalculateBoundingBox();
		return mesh;
	}

	// Drops a fresh cube from 1 m above 'top' at (x, z) and returns its events.
	std::vector<ImpactEvent> dropOn(const std::string& name, float x, float z, float top)
	{
		const entityid c = cube(name, core::vector3df(x, 300.0f, z));
		const float hh = halfHeight(c);
		if (PxRigidDynamic* a = actor(c))
		{
			a->setGlobalPose(PxTransform(PxVec3(x, top + hh + 1.0f, z)));
			a->setLinearVelocity(PxVec3(0.0f));
		}
		return involving(step(90), c);
	}

	// The surface of the side that is NOT the dropped cube.
	int floorSurface(const std::vector<ImpactEvent>& events)
	{
		if (events.empty())
			return -1;
		return events[0].b.kind == BodyKind::WORLD ? events[0].b.surface : events[0].a.surface;
	}

	void testSurfaces()
	{
		R.group = "surfaces";
		PhysicsManager* pm = PhysicsManager::Get();

		const bool premise = classify(kWoodTex) == MAT_WOOD && classify(kMetalTex) == MAT_METAL &&
		                     classify(kStoneTex) == MAT_STONE;
		R.check(premise, "test premise: MaterialBuilder classifies the test textures wood / metal / stone",
		        std::to_string(classify(kWoodTex)) + " " + std::to_string(classify(kMetalTex)) + " " +
		        std::to_string(classify(kStoneTex)));
		if (!premise)
			return;

		// One cooked triangle mesh, two textures: the hit triangle picks the surface.
		{
			scene::SMesh* mesh = twoTextureFloor(10.0f, kWoodTex, kMetalTex);
			PxRigidStatic* floor = nullptr;
			pm->cookStaticTriangleMeshFromMemory(mesh, floor);
			mesh->drop();
			R.check(floor != nullptr, "two-texture floor cooked");

			const std::vector<ImpactEvent> left  = dropOn("sf_left", -8.0f, 0.0f, 10.0f);
			const std::vector<ImpactEvent> right = dropOn("sf_right", 8.0f, 0.0f, 10.0f);

			R.check(left.size() == 1 && floorSurface(left) == MAT_WOOD, "trimesh: landing on the wood half reads wood",
			        list(left));
			R.check(right.size() == 1 && floorSurface(right) == MAT_METAL, "trimesh: landing on the metal half reads metal",
			        list(right));

			if (floor)
			{
				pm->scene()->removeActor(*floor);
				floor->release();
			}
		}

		// Convex compound (static props, PCT_CONVEX): one hull per buffer,
		// surface set on the shape before it is attached.
		{
			scene::IMesh* box = RenderManager::Get()->sceneManager()->getGeometryCreator()
				->createCubeMesh(core::vector3df(6.0f, 1.0f, 6.0f));
			box->getMeshBuffer(0)->getMaterial().setTexture(0, RenderManager::Get()->driver()->getTexture(kStoneTex));
			PxRigidStatic* slab = nullptr;
			pm->cookConvexMeshFromMemory(box, slab, PxVec3(60.0f, 20.0f, 0.0f));
			box->drop();
			R.check(slab != nullptr && slab->getNbShapes() == 1, "convex slab cooked");

			const std::vector<ImpactEvent> hit = dropOn("sf_slab", 60.0f, 0.0f, 20.5f);
			R.check(hit.size() == 1 && floorSurface(hit) == MAT_STONE, "convex: landing on the stone slab reads stone",
			        list(hit));

			if (slab)
			{
				pm->scene()->removeActor(*slab);
				slab->release();
			}
		}

		// The plain box floor (untagged, no texture) stays default.
		{
			const std::vector<ImpactEvent> plain = dropOn("sf_plain", 120.0f, 0.0f, 0.0f);
			R.check(plain.size() == 1 && floorSurface(plain) == MAT_INVALID, "untextured static reads default (0)",
			        list(plain));
		}
	}

	void testResolver()
	{
		R.group = "resolver";

		ImpactBody gone;
		gone.kind = BodyKind::RAGDOLL;
		gone.entityId = 999999;
		PhysicsSurfaces::resolveBody(gone);
		R.check(gone.surface == MAT_FLESH, "ragdoll limb with nothing to go on is flesh", std::to_string(gone.surface));

		ImpactBody mover;
		mover.kind = BodyKind::ENTITY;
		mover.entityId = 999998;
		mover.surface = MAT_METAL; // as a cooked trimesh triangle would say
		PhysicsSurfaces::resolveBody(mover);
		R.check(mover.surface == MAT_METAL, "geometry's surface stands without an explicit override",
		        std::to_string(mover.surface));

		ImpactBody world;
		world.kind = BodyKind::WORLD;
		world.surface = MAT_WOOD;
		PhysicsSurfaces::resolveBody(world);
		R.check(world.surface == MAT_WOOD, "world bodies are not touched");

		// prop/cube's texture (color/green.png) classifies as nothing: stays default.
		const entityid c = cube("rs_cube", core::vector3df(0, 50, 0));
		ImpactBody plain;
		plain.kind = BodyKind::ENTITY;
		plain.entityId = static_cast<int>(c);
		PhysicsSurfaces::resolveBody(plain);
		R.check(plain.surface == MAT_INVALID, "entity with an unclassified texture stays default",
		        std::to_string(plain.surface));
	}

	// =============================================================================
	// 5. Impact sounds: choose() only (no audio)
	// =============================================================================

	ImpactEvent soundEvent(float speed, uint16_t surfA, uint16_t surfB, float massA = 8.0f)
	{
		ImpactEvent e;
		e.a.kind = BodyKind::ENTITY; e.a.entityId = 1; e.a.mass = massA; e.a.surface = surfA;
		e.a.velocity = core::vector3df(0.0f, -speed, 0.0f);
		e.b.kind = BodyKind::WORLD;  e.b.surface = surfB;
		e.normal = core::vector3df(0.0f, 1.0f, 0.0f);
		e.closingSpeed = speed;
		return e;
	}

	std::string plays(const std::vector<ImpactSoundPlay>& p)
	{
		std::string s = std::to_string(p.size()) + " play(s)";
		for (const ImpactSoundPlay& x : p)
			s += "; " + x.file + " vol " + f(x.volume) + " pitch " + f(x.pitch);
		return s;
	}

	void testSounds()
	{
		R.group = "sounds";
		const SurfacesConfig& cfg = PhysicsSurfaces::config();

		const bool premise = !PhysicsSurfaces::sounds(0, false).empty() && !PhysicsSurfaces::sounds(0, true).empty();
		R.check(premise, "default light + heavy sets found in content/sound/physics/");
		if (!premise)
			return;

		// Two surfaces that both fall back to default share one set: play once.
		const bool metalOwn = PhysicsSurfaces::hasOwnSounds(MAT_METAL, true);
		const bool stoneOwn = PhysicsSurfaces::hasOwnSounds(MAT_STONE, true);
		const size_t expectHeavy = (metalOwn || stoneOwn) ? 2u : 1u;

		std::vector<ImpactSoundPlay> p;
		ImpactSounds::choose(soundEvent(10.0f, MAT_METAL, MAT_STONE), p, false);
		R.check(p.size() == expectHeavy, "metal on stone at 10 u/s: one play per distinct set", plays(p));
		R.check(!p.empty() && p[0].heavy && p[0].file.find("_impact_heavy_") != std::string::npos,
		        "at/above hardSpeed: heavy set", plays(p));
		if (!metalOwn && !p.empty())
			R.check(p[0].file.find("default_impact_heavy_") != std::string::npos,
			        "metal has no heavy set of its own yet: default heavy plays", plays(p));

		p.clear();
		ImpactSounds::choose(soundEvent(5.0f, MAT_METAL, MAT_STONE), p, false);
		R.check(!p.empty() && !p[0].heavy && p[0].file.find("_impact_light_") != std::string::npos,
		        "below hardSpeed: light set", plays(p));

		p.clear();
		ImpactSounds::choose(soundEvent(cfg.soundMinSpeed - 0.5f, MAT_METAL, MAT_STONE), p, false);
		R.check(p.empty(), "below soundMinSpeed: silent", plays(p));

		std::vector<ImpactSoundPlay> soft, loud;
		ImpactSounds::choose(soundEvent(8.0f, MAT_INVALID, MAT_INVALID), soft, false);
		ImpactSounds::choose(soundEvent(13.0f, MAT_INVALID, MAT_INVALID), loud, false);
		R.check(soft.size() == 1 && loud.size() == 1 && loud[0].volume > soft[0].volume,
		        "faster is louder", plays(soft) + " | " + plays(loud));

		std::vector<ImpactSoundPlay> light, heavy;
		ImpactSounds::choose(soundEvent(13.0f, MAT_INVALID, MAT_INVALID, 1.0f), light, false);
		ImpactSounds::choose(soundEvent(13.0f, MAT_INVALID, MAT_INVALID, 30.0f), heavy, false);
		R.check(light.size() == 1 && heavy.size() == 1 && heavy[0].volume > light[0].volume &&
		        heavy[0].pitch < light[0].pitch, "heavier body: louder and lower", plays(light) + " | " + plays(heavy));

		// Characters: walking into a resting crate is not an impact...
		{
			ImpactEvent walk = soundEvent(8.0f, MAT_WOOD, 0);
			walk.a.velocity = core::vector3df(0.0f);            // the crate, at rest
			walk.b.kind = BodyKind::CHARACTER; walk.b.entityId = 2;
			walk.b.velocity = core::vector3df(0.0f, -8.0f, 0.0f); // the capsule doing the moving
			p.clear();
			ImpactSounds::choose(walk, p, false);
			R.check(p.empty(), "player walking into a resting crate: silent", plays(p));
		}
		// ...a crate falling on the player is, and only the crate's side plays.
		{
			ImpactEvent fall = soundEvent(9.0f, MAT_WOOD, 0);
			fall.b.kind = BodyKind::CHARACTER; fall.b.entityId = 2;
			fall.b.velocity = core::vector3df(0.0f);
			p.clear();
			ImpactSounds::choose(fall, p, false);
			R.check(p.size() == 1 && p[0].surface == MAT_WOOD, "crate landing on the player: crate side only", plays(p));
		}
	}

	// =============================================================================
	// 6. Impact damage: evaluate() (pure), then live drops through damageEntity
	// =============================================================================

	ImpactEvent hitEvent(float speed, BodyKind kindA, float massA, BodyKind kindB, float massB,
	                     uint16_t surfA = 0, uint16_t surfB = 0)
	{
		// a lands on b from above: n (b -> a) is up, a moves down at 'speed'.
		ImpactEvent e;
		e.a.kind = kindA; e.a.entityId = 10; e.a.mass = massA; e.a.surface = surfA;
		e.a.velocity = core::vector3df(0.0f, -speed, 0.0f);
		e.b.kind = kindB; e.b.entityId = kindB == BodyKind::WORLD ? -1 : 20; e.b.mass = massB; e.b.surface = surfB;
		e.normal = core::vector3df(0.0f, 1.0f, 0.0f);
		e.point  = core::vector3df(1.0f, 2.0f, 3.0f);
		e.closingSpeed = speed;
		return e;
	}

	std::string hitStr(const ImpactHit& h)
	{
		return "v " + f(h.speed) + " m " + f(h.mass) + " E " + f(h.energy) + " dmg " + std::to_string(h.damage);
	}

	void testDamage()
	{
		R.group = "damage";
		const SurfacesConfig& cfg = PhysicsSurfaces::config();
		const ImpactReceiver npc{ true, false, false };
		const ImpactReceiver player{ true, false, true };
		const ImpactReceiver selfish{ true, true, false };
		ImpactHit h;

		// A 8 kg crate falling at 17 u/s onto a character (b, immovable capsule).
		const ImpactEvent onHead = hitEvent(17.0f, BodyKind::ENTITY, 8.0f, BodyKind::CHARACTER, 0.0f);
		const unsigned dNpc = ImpactDamage::evaluate(onHead, 1, npc, -1, h);
		R.check(dNpc > 0 && approx(h.mass, 8.0f, 1e-4f) && approx(h.speed, 17.0f, 1e-4f),
		        "crate on an NPC's head: hurts; immovable capsule -> the crate's mass", hitStr(h));
		R.check(h.normal.Y > 0.99f && h.direction.Y < -0.99f && h.point == onHead.point,
		        "context: normal out of the receiver towards the crate, direction = the crate's travel",
		        v3(h.normal) + " " + v3(h.direction));
		const unsigned dPlayer = ImpactDamage::evaluate(onHead, 1, player, -1, h);
		R.check(dPlayer < dNpc, "the player's threshold is higher",
		        std::to_string(dPlayer) + " < " + std::to_string(dNpc));
		const float eHead = 0.5f * 8.0f * 17.0f * 17.0f;
		R.check(eHead > cfg.damagePlayerMinEnergy ? dPlayer > 0 : dPlayer == 0,
		        "player damage follows damagePlayerMinEnergy", "E " + f(eHead) + " dmg " + std::to_string(dPlayer));

		// The striker itself is not hurt by its own fall.
		// (Each evaluate() is sequenced before its check: argument evaluation
		// order is unspecified, and MSVC would format a stale 'h'.)
		unsigned dmg = ImpactDamage::evaluate(onHead, 0, npc, -1, h);
		R.check(dmg == 0, "the falling crate takes nothing (no opt-in)", hitStr(h));
		// No receiver component: nothing.
		R.check(ImpactDamage::evaluate(onHead, 1, ImpactReceiver(), -1, h) == 0, "no DamageReceiverComponent: nothing");

		// The player walking into a resting crate.
		{
			ImpactEvent walk = hitEvent(0.0f, BodyKind::ENTITY, 8.0f, BodyKind::CHARACTER, 0.0f);
			walk.b.velocity = core::vector3df(0.0f, 12.0f, 0.0f); // capsule moving into the crate
			walk.closingSpeed = 12.0f;
			dmg = ImpactDamage::evaluate(walk, 1, player, -1, h);
			R.check(dmg == 0, "player running into a resting crate: nothing", hitStr(h));
			dmg = ImpactDamage::evaluate(walk, 0, npc, -1, h);
			R.check(dmg == 0, "...and the crate isn't hurt either (characters deal no impact damage)", hitStr(h));
		}

		// Characters vs the world / each other.
		{
			ImpactEvent wall = hitEvent(30.0f, BodyKind::CHARACTER, 0.0f, BodyKind::WORLD, 0.0f);
			wall.b.velocity = core::vector3df(0.0f);
			R.check(ImpactDamage::evaluate(wall, 0, player, -1, h) == 0, "character vs world: never (fall damage's job)");
			ImpactEvent two = hitEvent(30.0f, BodyKind::CHARACTER, 0.0f, BodyKind::CHARACTER, 0.0f);
			R.check(ImpactDamage::evaluate(two, 1, npc, -1, h) == 0, "character vs character: never");
		}

		// Ragdoll limbs are corpses.
		{
			const ImpactEvent limb = hitEvent(40.0f, BodyKind::ENTITY, 8.0f, BodyKind::RAGDOLL, 5.0f);
			R.check(ImpactDamage::evaluate(limb, 1, npc, -1, h) == 0, "ragdoll receiver: never");
		}

		// Self-damage opt-in: a crate dropped on the floor.
		{
			const ImpactEvent drop = hitEvent(17.0f, BodyKind::ENTITY, 8.0f, BodyKind::WORLD, 0.0f, 0, MAT_STONE);
			R.check(ImpactDamage::evaluate(drop, 0, npc, -1, h) == 0, "crate dropped on the floor: no damage by default");
			const unsigned onStone = ImpactDamage::evaluate(drop, 0, selfish, -1, h);
			R.check(onStone > 0, "...but it hurts itself with impactSelfDamage", hitStr(h));
			const float eStone = h.energy;
			const ImpactEvent soft = hitEvent(17.0f, BodyKind::ENTITY, 8.0f, BodyKind::WORLD, 0.0f, 0, MAT_CARPET);
			ImpactDamage::evaluate(soft, 0, selfish, -1, h);
			R.check(approx(h.energy, eStone * PhysicsSurfaces::surface(MAT_CARPET).damageScale /
			               PhysicsSurfaces::surface(MAT_STONE).damageScale, 1.0f),
			        "the striking surface's damageScale (carpet vs stone)", f(h.energy) + " vs " + f(eStone));
		}

		// Reduced mass: onto a resting 8 kg crate vs onto an immovable body.
		{
			ImpactEvent ontoCrate = hitEvent(17.0f, BodyKind::ENTITY, 8.0f, BodyKind::ENTITY, 8.0f);
			ImpactDamage::evaluate(ontoCrate, 1, npc, -1, h);
			const float eCrate = h.energy;
			ImpactEvent ontoStatic = hitEvent(17.0f, BodyKind::ENTITY, 8.0f, BodyKind::ENTITY, 0.0f);
			ImpactDamage::evaluate(ontoStatic, 1, npc, -1, h);
			R.check(approx(eCrate, 0.5f * h.energy, 0.5f), "equal masses: half the energy of hitting an immovable one",
			        f(eCrate) + " vs " + f(h.energy));
		}

		// Gravity gun: the held prop neither deals nor takes.
		R.check(ImpactDamage::evaluate(onHead, 1, npc, 10, h) == 0, "held striker deals nothing");
		{
			ImpactEvent intoHeld = hitEvent(40.0f, BodyKind::ENTITY, 8.0f, BodyKind::ENTITY, 8.0f);
			R.check(ImpactDamage::evaluate(intoHeld, 1, npc, 20, h) == 0, "held receiver takes nothing");
		}

		// Cap.
		{
			const ImpactEvent huge = hitEvent(500.0f, BodyKind::ENTITY, 100.0f, BodyKind::CHARACTER, 0.0f);
			dmg = ImpactDamage::evaluate(huge, 1, npc, -1, h);
			R.check(dmg == static_cast<unsigned>(cfg.damageMaxPerHit), "one impact never exceeds damageMaxPerHit", hitStr(h));
		}
	}

	// A static ENTITY built the way the cook functions build one: a
	// NON-exclusive shape carrying its surface in word3. tagActor must still
	// give it the entity's id (by detaching, writing, re-attaching), or a
	// breakable static wall / pressure plate never hears of a hit.
	void testTagShared()
	{
		R.group = "tag_shared";
		PhysicsManager* pm = PhysicsManager::Get();

		PxRigidStatic* slab = pm->physics()->createRigidStatic(PxTransform(PxVec3(-40.0f, 0.5f, 0.0f)));
		PxShape* shape = pm->physics()->createShape(PxBoxGeometry(3.0f, 0.5f, 3.0f), *pm->getDefaultMaterial());
		shape->setQueryFilterData(PxFilterData(RHG_STATIC, 0, 0, 0));
		shape->setSimulationFilterData(PxFilterData(0, 0, 0, MAT_METAL));
		slab->attachShape(*shape);
		shape->release();
		pm->scene()->addActor(*slab);

		const bool premise = !shape->isExclusive();
		R.check(premise, "test premise: the shape is non-exclusive, as cooked shapes are");

		ImpactEvents::tagActor(slab, BodyKind::ENTITY, 77, 0);
		PxShape* after = nullptr;
		const PxU32 n = slab->getNbShapes();
		if (n == 1)
			slab->getShapes(&after, 1);
		const PxFilterData fd = after ? after->getSimulationFilterData() : PxFilterData();
		R.check(n == 1 && after == shape, "still exactly one shape, the same one, after tagging", std::to_string(n));
		R.check(fd.word1 == static_cast<PxU32>(BodyKind::ENTITY) && fd.word2 == 78u,
		        "non-exclusive shape tagged ENTITY #77", "word1 " + std::to_string(fd.word1) + " word2 " + std::to_string(fd.word2));
		R.check(fd.word3 == MAT_METAL, "the cook's surface (word3) is kept", "word3 " + std::to_string(fd.word3));
		R.check(after && after->getQueryFilterData().word0 == RHG_STATIC, "query filter data untouched");

		// A cube landing on it names the entity.
		const entityid c = cube("ts_cube", core::vector3df(0, 50, 0));
		const float hh = halfHeight(c);
		if (PxRigidDynamic* a = actor(c))
		{
			a->setGlobalPose(PxTransform(PxVec3(-40.0f, 1.0f + hh + 1.0f, 0.0f)));
			a->setLinearVelocity(PxVec3(0.0f));
		}
		const std::vector<ImpactEvent> mine = involving(step(40), c);
		R.check(mine.size() == 1 && mine[0].b.kind == BodyKind::ENTITY && mine[0].b.entityId == 77 &&
		        mine[0].b.mass == 0.0f && mine[0].b.surface == MAT_METAL,
		        "cube on the tagged static: other side is ENTITY #77, immovable, metal", list(mine));

		pm->scene()->removeActor(*slab);
		slab->release();
	}

	// Steps physics and DISPATCHES (listeners run), as Engine::run does.
	void stepDispatch(int n)
	{
		for (int i = 0; i < n; ++i)
		{
			PhysicsManager::Get()->update(kDt);
			ImpactEvents::dispatch(kDt);
		}
	}

	DamageReceiverComponent* makeDamageable(entityid id, bool selfDamage)
	{
		anax::Entity& e = E(id);
		if (!e.isValid())
			return nullptr;
		if (!e.hasComponent<DamageReceiverComponent>())
		{
			e.addComponent<DamageReceiverComponent>();
			e.activate(); // anax: addComponent alone does not re-filter systems
			WorldManager::Get()->updateEntityQueues();
		}
		DamageReceiverComponent& d = E(id).getComponent<DamageReceiverComponent>();
		d.threshold = 100000; // survive: the test reads damageReceived
		d.health = d.threshold;
		d.impactSelfDamage = selfDamage;
		return &d;
	}

	void place(entityid id, float x, float bottomY)
	{
		if (PxRigidDynamic* a = actor(id))
		{
			a->setGlobalPose(PxTransform(PxVec3(x, bottomY + halfHeight(id), 0.0f)));
			a->setLinearVelocity(PxVec3(0.0f));
			a->setAngularVelocity(PxVec3(0.0f));
			a->wakeUp();
		}
	}

	void testDamageLive()
	{
		R.group = "damage_live";
		const bool wasEnabled = ImpactDamage::enabled();
		ImpactDamage::setEnabled(true);
		const bool soundsWere = ImpactSounds::enabled();
		ImpactSounds::setEnabled(false);

		// target rests on the floor, striker falls 4 u onto it; 'self' (opted in)
		// and 'plain' (not) fall 4 u onto the floor.
		const entityid target  = cube("dl_target",  core::vector3df(0, 50, 0));
		const entityid striker = cube("dl_striker", core::vector3df(0, 60, 0));
		const entityid self    = cube("dl_self",    core::vector3df(0, 70, 0));
		const entityid plain   = cube("dl_plain",   core::vector3df(0, 80, 0));
		DamageReceiverComponent* dt = makeDamageable(target, false);
		DamageReceiverComponent* ds = makeDamageable(striker, false);
		DamageReceiverComponent* dself = makeDamageable(self, true);
		DamageReceiverComponent* dplain = makeDamageable(plain, false);
		if (!R.check(dt && ds && dself && dplain && actor(target) && actor(self), "four damageable cubes"))
		{
			ImpactDamage::setEnabled(wasEnabled);
			ImpactSounds::setEnabled(soundsWere);
			return;
		}

		// Warm up first (impacts in the first 30 ticks are ignored on purpose);
		// the cubes are 10 u apart in the air, falling together, meanwhile.
		stepDispatch(static_cast<int>(ImpactSounds::kWarmupTicks) + 5);
		R.check(ImpactEvents::warmTicks() >= ImpactSounds::kWarmupTicks, "test premise: past warm-up",
		        std::to_string(ImpactEvents::warmTicks()));

		const float hh = halfHeight(target);
		place(target, 0.0f, 0.0f);
		place(striker, 0.0f, 2.0f * hh + 4.0f);
		place(self, 20.0f, 4.0f);
		place(plain, 40.0f, 4.0f);

		ImpactDamage::resetStats();
		stepDispatch(60); // the 4 u fall takes ~0.45 s (27 ticks)

		auto received = [](entityid id) { return E(id).getComponent<DamageReceiverComponent>().damageReceived; };
		auto lastType = [](entityid id) { return E(id).getComponent<DamageReceiverComponent>().lastReceivedType; };
		R.check(received(target) > 0 && lastType(target) == DAMAGE_TYPE::CRUSH,
		        "a cube dropped 4 u onto a damageable cube hurts it (CRUSH)", std::to_string(received(target)));
		R.check(received(striker) == 0, "the falling cube is not hurt (no opt-in)", std::to_string(received(striker)));
		R.check(received(self) > 0, "an opted-in cube hurts itself landing on the floor", std::to_string(received(self)));
		R.check(received(plain) == 0, "a cube without the opt-in lands unhurt", std::to_string(received(plain)));
		spdlog::info("[impact_test] damage stats: {}", ImpactDamage::describeStats());

		ImpactDamage::setEnabled(wasEnabled);
		ImpactSounds::setEnabled(soundsWere);
	}

	// =============================================================================
	// 7. Hard-impact particles (chooseFx, pure) and the script context
	// =============================================================================

	void testFxAndScript()
	{
		R.group = "fx";
		const SurfaceDef& metal = PhysicsSurfaces::surface(MAT_METAL);
		const bool premise = metal.fx == "spark" && PhysicsSurfaces::surface(MAT_WOOD).fx.empty();
		R.check(premise, "defaults: metal throws 'spark', wood nothing", "metal fx '" + metal.fx + "'");

		std::vector<ImpactFxPlay> fx;
		ImpactSounds::chooseFx(hitEvent(metal.hardSpeed + 3.0f, BodyKind::ENTITY, 8.0f, BodyKind::WORLD, 0.0f, MAT_WOOD, MAT_METAL), fx);
		R.check(fx.size() == (premise ? 1u : fx.size()) && (fx.empty() || (fx[0].effect == metal.fx && fx[0].direction.Y > 0.99f)),
		        "wood crate hard onto a metal floor: one spark, out of the floor",
		        std::to_string(fx.size()) + (fx.empty() ? "" : " " + fx[0].effect + " " + v3(fx[0].direction)));

		fx.clear();
		ImpactSounds::chooseFx(hitEvent(metal.hardSpeed - 1.0f, BodyKind::ENTITY, 8.0f, BodyKind::WORLD, 0.0f, MAT_WOOD, MAT_METAL), fx);
		R.check(fx.empty(), "below the surface's hardSpeed: no particle");

		fx.clear();
		ImpactSounds::chooseFx(hitEvent(metal.hardSpeed + 3.0f, BodyKind::ENTITY, 0.5f * PhysicsSurfaces::config().fxMinMass,
		                                BodyKind::WORLD, 0.0f, MAT_WOOD, MAT_METAL), fx);
		R.check(fx.empty(), "lighter than fxMinMass: no particle");

		fx.clear();
		ImpactSounds::chooseFx(hitEvent(metal.hardSpeed + 3.0f, BodyKind::ENTITY, 8.0f, BodyKind::ENTITY, 8.0f, MAT_METAL, MAT_METAL), fx);
		R.check(fx.size() <= 1, "metal on metal: the same effect once", std::to_string(fx.size()));

		R.group = "script";
		R.check(!ImpactScript::active() && ImpactScript::speed() == 0.0f && ImpactScript::other() == -1 &&
		        ImpactScript::mass() == 0.0f, "outside an onImpact call the getters return defaults");
		R.check(std::string(scriptHookDecl(ScriptHook::Impact)) == "void onImpact(int)", "hook declaration");
	}

	void testRemoval()
	{
		R.group = "removal";
		const entityid c = cube("r_cube", core::vector3df(0, 50, 0));
		const float hh = halfHeight(c);
		if (PxRigidDynamic* a = actor(c))
		{
			a->setGlobalPose(PxTransform(PxVec3(0.0f, hh + 1.0f, 0.0f)));
			a->setLinearVelocity(PxVec3(0.0f));
		}

		// Lands at ~0.23 s = ~13.5 steps: remove it just before.
		std::vector<ImpactEvent> all = step(12);
		kill(c);
		const std::vector<ImpactEvent> after = step(30);
		all.insert(all.end(), after.begin(), after.end());

		R.check(involving(all, c).empty(), "removed before landing: no event, no crash", list(involving(all, c)));
	}
}

namespace ImpactTests
{
	int run()
	{
		R = Report();
		s_spawned.clear();

		spdlog::info("[impact_test] START (clearing the scene; it is not restored)");

		Engine::Get()->clearScene();
		PhysicsManager::Get()->createScene();
		ImpactEvents::clear();

		spdlog::info("[impact_test] scene gravity {}, min speed {}", PhysicsManager::Get()->scene()->getGravity().y,
		             ImpactEvents::minSpeed());

		const int debugBefore = ImpactEvents::debug();
		ImpactEvents::setDebug(0);
		PhysicsSurfaces::load(); // table, sound sets, resolver (editor mode may not have run GameplaySystem::init)
		makeFloor();

		struct Group { const char* name; std::function<void()> fn; };
		const Group groups[] = {
			{ "queue",     testQueue },
			{ "tag",       testTagging },
			{ "drop",      testDrop },
			{ "substeps",  testSubsteps },
			{ "threshold", testThreshold },
			{ "stack",     testCubeOnCube },
			{ "removal",   testRemoval },
			{ "surfaces",  testSurfaces },
			{ "resolver",  testResolver },
			{ "sounds",    testSounds },
			{ "tag_shared", testTagShared },
			{ "damage",    testDamage },
			{ "damage_live", testDamageLive },
			{ "fx",        testFxAndScript },
		};

		for (const Group& g : groups)
		{
			try
			{
				g.fn();
			}
			catch (std::exception& ex)
			{
				R.group = g.name;
				R.check(false, "group threw", ex.what());
			}
			resetWorld();
		}

		removeFloor();
		ImpactEvents::clear();
		ImpactEvents::setDebug(debugBefore);

		spdlog::info("[impact_test] stats: {}", ImpactEvents::describeStats());
		spdlog::info("[impact_test] SUMMARY pass={} fail={}", R.pass, R.fail);
		spdlog::default_logger()->flush();
		return R.fail;
	}
}
