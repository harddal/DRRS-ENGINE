#include "ConstraintTests.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <boost/filesystem.hpp>
#include <cereal/archives/xml.hpp>

#include "angelscript/sdk/add_on/scripthelper/scripthelper.h"

#include "Editor/EditorState.h"
#include "Editor/SceneInteractionManager.h"
#include "Engine/Engine.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Physics/Constraints/ConstraintManager.h"
#include "Engine/Physics/Constraints/ConstraintRules.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Script/ScriptManager.h"
#include "Engine/Brush/BrushManager.h"
#include "Game/Behavior/BehaviorFactory.h"
#include "Game/Components.h"
#include "Game/ConstraintAuthoringSystem.h"
#include "Game/EntityRefs.h"
#include "Game/GameplaySystem.h"
#include "Game/LogicLinks.h"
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
				spdlog::info("[constraint_test] PASS {}/{}{}", group, name, detail.empty() ? "" : "  (" + detail + ")");
			}
			else
			{
				++fail;
				spdlog::warn("[constraint_test] FAIL {}/{}{}", group, name, detail.empty() ? "" : "  (" + detail + ")");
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

	std::string v3(const PxVec3& v) { return "(" + f(v.x) + ", " + f(v.y) + ", " + f(v.z) + ")"; }

	bool approx(float a, float b, float tol) { return std::fabs(a - b) <= tol; }
	bool approx(const PxVec3& a, const PxVec3& b, float tol) { return (a - b).magnitude() <= tol; }

	PxVec3 toPx(const core::vector3df& v) { return PxVec3(v.X, v.Y, v.Z); }
	core::vector3df toIrr(const PxVec3& v) { return core::vector3df(v.x, v.y, v.z); }

	ConstraintManager& CM() { return ConstraintManager::get(); }
	ConstraintAuthoringSystem& AUTH() { return *WorldManager::Get()->constraintAuthoringSystem(); }

	// --- World helpers ---------------------------------------------------------------

	std::vector<entityid> s_spawned;

	entityid spawn(const std::string& ent, const std::string& name, const core::vector3df& pos,
	               const core::vector3df& rot = core::vector3df(0.0f), const core::vector3df& scale = core::vector3df(1.0f))
	{
		const entityid id = WorldManager::Get()->spawnEntity(_asset_ent(ent), name, false, pos, rot, scale);
		WorldManager::Get()->updateEntityQueues(); // deserialise + refresh: actors exist after this
		s_spawned.push_back(id);
		return id;
	}

	entityid cube(const std::string& name, const core::vector3df& pos,
	              const core::vector3df& rot = core::vector3df(0.0f), const core::vector3df& scale = core::vector3df(1.0f))
	{
		return spawn("prop/cube", name, pos, rot, scale);
	}

	anax::Entity& E(entityid id) { return WorldManager::Get()->managerSystem()->getEntityByID(id); }

	PxRigidDynamic* actor(entityid id)
	{
		anax::Entity& e = E(id);
		if (!e.isValid() || !e.hasComponent<PhysicsComponent>())
			return nullptr;
		PxRigidActor* a = reinterpret_cast<PxRigidActor*>(e.getComponent<PhysicsComponent>().actor);
		return a ? a->is<PxRigidDynamic>() : nullptr;
	}

	PxVec3 pos(entityid id)
	{
		PxRigidDynamic* a = actor(id);
		return a ? a->getGlobalPose().p : PxVec3(0.0f);
	}

	ConstraintComponent& CC(entityid id) { return E(id).getComponent<ConstraintComponent>(); }

	// A constraint entity from the shipped template, filled in place.
	entityid marker(const std::string& name, const core::vector3df& at, const PxQuat& q = PxQuat(PxIdentity))
	{
		const entityid id = spawn("physics/constraint", name, at, Math::QuaternionToEuler(q));
		return id;
	}

	void kill(entityid id)
	{
		WorldManager::Get()->killEntityByID(static_cast<int>(id));
		WorldManager::Get()->updateEntityQueues();
	}

	std::vector<ConstraintManager::Event> drain()
	{
		std::vector<ConstraintManager::Event> events;
		CM().drainEvents(events);
		return events;
	}

	bool hasEvent(const std::vector<ConstraintManager::Event>& events, ConstraintHandle h, int reason)
	{
		for (const auto& e : events)
			if (e.handle == h && e.reason == reason)
				return true;
		return false;
	}

	// One fixed step in WorldManager::update's order (the constraint parts of
	// it), then the physics step Engine::run does after it.
	void tick(int n = 1)
	{
		for (int i = 0; i < n; ++i)
		{
			CM().resolveStaged();
			AUTH().resolvePending();
			CM().step(kDt);
			AUTH().update();
			PhysicsManager::Get()->update(kDt);
		}
	}

	// Manager + physics only. The authoring system's update() drains the whole
	// event queue every tick, so a test that inspects events itself must not
	// run it.
	void tickManagerOnly(int n = 1)
	{
		for (int i = 0; i < n; ++i)
		{
			CM().step(kDt);
			PhysicsManager::Get()->update(kDt);
		}
	}

	void resetWorld()
	{
		CM().removeAll();
		for (entityid id : s_spawned)
			if (E(id).isValid())
				WorldManager::Get()->killEntityByID(static_cast<int>(id));
		s_spawned.clear();
		WorldManager::Get()->updateEntityQueues();
		drain();
	}

	// Angle in degrees between a body's local axis now and a world direction.
	float axisAngle(entityid id, const PxVec3& local, const PxVec3& world)
	{
		PxRigidDynamic* a = actor(id);
		if (!a)
			return -1.0f;
		PxVec3 now = a->getGlobalPose().q.rotate(local);
		now.normalize();
		PxVec3 w = world.getNormalized();
		return std::acos(std::max(-1.0f, std::min(1.0f, now.dot(w)))) * core::RADTODEG;
	}

	ConstraintManager::CreateOptions opts(bool enabled = true, int drive = 0, bool persistent = true,
	                                      entityid owner = _entity_null_value)
	{
		ConstraintManager::CreateOptions o;
		o.enabled    = enabled;
		o.drive      = drive;
		o.persistent = persistent;
		o.owner      = owner;
		return o;
	}

	// =============================================================================
	// 1. Serialisation (no physics)
	// =============================================================================

	// The fields ConstraintDesc had before 2026-10-15, under the same names: what
	// every constraints.sav written by the first tool gun build contains.
	struct LegacyDescV1
	{
		ConstraintDesc d;
		template <class A> void serialize(A& ar)
		{
			ar(cereal::make_nvp("type", d.type), cereal::make_nvp("frameA", d.frameA), cereal::make_nvp("frameB", d.frameB),
			   cereal::make_nvp("collide", d.collide), cereal::make_nvp("breakMult", d.breakMult),
			   cereal::make_nvp("friction", d.friction), cereal::make_nvp("length", d.length),
			   cereal::make_nvp("length2", d.length2), cereal::make_nvp("rigid", d.rigid),
			   cereal::make_nvp("stiffness", d.stiffness), cereal::make_nvp("damping", d.damping),
			   cereal::make_nvp("speed", d.speed), cereal::make_nvp("torque", d.torque),
			   cereal::make_nvp("keyFwd", d.keyFwd), cereal::make_nvp("keyBack", d.keyBack),
			   cereal::make_nvp("toggle", d.toggle), cereal::make_nvp("width", d.width));
		}
	};

	struct LegacySavedV1
	{
		LegacyDescV1 desc;
		int ordinalA = -1, ordinalB = -1;
		float curLength = 0.0f;
		int drive = 0;
		float phase = 0.0f;
		template <class A> void serialize(A& ar)
		{
			ar(cereal::make_nvp("desc", desc), cereal::make_nvp("ordinalA", ordinalA), cereal::make_nvp("ordinalB", ordinalB),
			   cereal::make_nvp("curLength", curLength), cereal::make_nvp("drive", drive), cereal::make_nvp("phase", phase));
		}
	};

	struct LegacySaveV1
	{
		int version = 1;
		std::vector<LegacySavedV1> constraints;
		std::vector<int> frozen;
		template <class A> void serialize(A& ar)
		{
			ar(cereal::make_nvp("version", version), cereal::make_nvp("constraints", constraints),
			   cereal::make_nvp("frozen", frozen));
		}
	};

	// A v1 desc followed by a sibling: proves the archive stays balanced.
	struct LegacyWrapped { LegacyDescV1 desc; int after = 77;
		template <class A> void serialize(A& ar) { ar(cereal::make_nvp("desc", desc), cereal::make_nvp("after", after)); } };
	struct CurrentWrapped { ConstraintDesc desc; int after = 0;
		template <class A> void serialize(A& ar) { ar(cereal::make_nvp("desc", desc), cereal::make_nvp("after", after)); } };

	template <class Out, class In>
	bool roundTrip(const Out& out, In& in, std::string& error)
	{
		try
		{
			std::ostringstream os;
			{
				cereal::XMLOutputArchive ar(os);
				ar(cereal::make_nvp("root", out));
			}
			std::istringstream is(os.str());
			cereal::XMLInputArchive ar(is);
			ar(cereal::make_nvp("root", in));
			return true;
		}
		catch (std::exception& ex)
		{
			error = ex.what();
			return false;
		}
	}

	void testSerialisation()
	{
		R.group = "serialise";
		std::string err;

		{
			LegacyWrapped legacy;
			legacy.desc.d.type     = CT_AXIS;
			legacy.desc.d.friction = 12.0f;
			legacy.desc.d.width    = 0.04f;
			CurrentWrapped now;
			now.desc.limited = true;          // must come back as the DEFAULT, not this
			now.desc.servoStiffness = 1.0f;   // ditto
			ConstraintDesc defaults;

			const bool ok = roundTrip(legacy, now, err);
			R.check(ok, "v1 desc loads", err);
			R.check(now.desc.type == CT_AXIS && approx(now.desc.friction, 12.0f, 1e-4f) && approx(now.desc.width, 0.04f, 1e-4f),
				"v1 desc keeps v1 fields");
			R.check(now.after == 77, "archive balanced after a v1 desc", "after=" + std::to_string(now.after));
			// cereal leaves a missing field untouched — it is the caller's value,
			// which for a fresh ConstraintDesc is the default.
			R.check(now.desc.limited == true && approx(now.desc.servoStiffness, 1.0f, 1e-6f),
				"missing v2 fields are left as the object had them (fresh object = defaults)",
				"limited=" + std::to_string(now.desc.limited) + " default limited=" + std::to_string(defaults.limited));
		}

		{
			LegacySaveV1 legacy;
			LegacySavedV1 a, b;
			a.ordinalA = 3; a.ordinalB = -1; a.desc.d.type = CT_ROPE; a.curLength = 2.5f;
			b.ordinalA = 5; b.ordinalB = 6;  b.desc.d.type = CT_WELD; b.drive = 1;
			legacy.constraints = { a, b };
			legacy.frozen = { 4, 9 };

			ConstraintSave now;
			const bool ok = roundTrip(legacy, now, err);
			R.check(ok, "v1 constraints.sav loads", err);
			R.check(now.version == 1 && now.constraints.size() == 2 && now.frozen.size() == 2, "v1 save shape",
				"version=" + std::to_string(now.version) + " n=" + std::to_string(now.constraints.size()));
			if (now.constraints.size() == 2)
			{
				const auto& s = now.constraints[1];
				R.check(s.ordinalA == 5 && s.ordinalB == 6 && s.desc.type == CT_WELD && s.drive == 1,
					"v1 second entry intact");
				R.check(s.ordinalOwner == -1 && s.enabled, "v1 entry reads as no owner, enabled");
			}
			R.check(!now.authoredResolved, "v1 save is not authoredResolved");
		}

		{
			ConstraintSave out;
			SavedConstraint s;
			s.desc.type = CT_MOTOR;
			s.desc.limited = true; s.desc.limitLo = -30.0f; s.desc.limitHi = 75.0f;
			s.desc.servo = true; s.desc.servoTarget = 33.0f; s.desc.servoStiffness = 4321.0f;
			s.desc.coneY = 12.0f; s.desc.coneZ = 34.0f;
			s.ordinalOwner = 3; s.enabled = false; s.drive = -1;
			out.constraints.push_back(s);
			out.authoredResolved = true;

			ConstraintSave in;
			R.check(roundTrip(out, in, err), "v2 save round trip", err);
			if (in.constraints.size() == 1)
			{
				const auto& t = in.constraints[0];
				R.check(t.desc.limited && approx(t.desc.limitLo, -30.0f, 1e-4f) && approx(t.desc.limitHi, 75.0f, 1e-4f)
					&& t.desc.servo && approx(t.desc.servoTarget, 33.0f, 1e-4f) && approx(t.desc.servoStiffness, 4321.0f, 1e-2f)
					&& approx(t.desc.coneY, 12.0f, 1e-4f) && approx(t.desc.coneZ, 34.0f, 1e-4f),
					"v2 desc fields");
				R.check(t.ordinalOwner == 3 && !t.enabled && t.drive == -1, "v2 owner / enabled / drive");
			}
			R.check(in.authoredResolved && in.version == ConstraintSave::kVersion, "v2 header");
		}

		{
			ConstraintComponent out;
			out.params = constraintDefaults(CT_WINCH, false);
			out.params.length = 1.5f;
			out.attachA = "crate a"; out.attachB = "";
			out.anchorA = { { 0.1f, 0.2f, 0.3f } };
			out.anchorB = { { 4.0f, 5.0f, 6.0f } };
			out.startEnabled = false; out.initialDrive = -1; out.signalAction = CSA_BREAK;
			out.receiver = "alarm,light 2";
			out.handle = 1234; out.state = CS_LIVE; // runtime: must NOT be written

			ConstraintComponent in;
			R.check(roundTrip(out, in, err), "component round trip", err);
			R.check(in.params.type == CT_WINCH && approx(in.params.length, 1.5f, 1e-4f) && in.attachA == "crate a"
				&& in.attachB.empty() && approx(in.anchorA[2], 0.3f, 1e-5f) && approx(in.anchorB[0], 4.0f, 1e-5f)
				&& !in.startEnabled && in.initialDrive == -1 && in.signalAction == CSA_BREAK && in.receiver == "alarm,light 2",
				"component fields");
			R.check(in.handle == 0 && in.state == CS_PENDING, "component runtime state not serialised");
		}

		{
			// The shipped template parses as a component (the editor spawns it).
			bool ok = false;
			std::string detail;
			try
			{
				std::ifstream ifs(_asset_ent("physics/constraint"));
				ok = ifs.good();
				detail = ok ? "" : "file missing";
			}
			catch (std::exception& ex) { detail = ex.what(); }
			R.check(ok, "constraint.ent present", detail);
		}
	}

	// =============================================================================
	// 2. Rules and frame maths (no physics)
	// =============================================================================

	void testRules()
	{
		R.group = "rules";

		// Euler round trip: marker frame -> Euler (editor) -> quaternion (resolve).
		// The X axis is what matters (axle, rail, cone axis).
		{
			const PxVec3 dirs[] = { PxVec3(1,0,0), PxVec3(-1,0,0), PxVec3(0,1,0), PxVec3(0,-1,0), PxVec3(0,0,1), PxVec3(0,0,-1),
			                        PxVec3(1,1,0), PxVec3(0.3f,-0.2f,0.93f), PxVec3(-0.7f,0.1f,-0.7f), PxVec3(0.0001f,0,1) };
			int bad = 0;
			std::string worst;
			for (const PxVec3& d : dirs)
			{
				const PxQuat q  = constraintRotationFromX(d);
				const PxQuat q2 = Math::EulerToQuaternion(Math::QuaternionToEuler(q));
				const PxVec3 x1 = q.rotate(PxVec3(1, 0, 0));
				const PxVec3 x2 = q2.rotate(PxVec3(1, 0, 0));
				const float  dot = std::fabs(q.dot(q2));
				if (!approx(x1, x2, 1e-3f) || dot < 0.9999f)
				{
					++bad;
					worst += " dir" + v3(d) + "->X" + v3(x2) + " dot " + f(dot);
				}
			}
			R.check(bad == 0, "Euler round trip keeps the frame (axis-aligned and oblique)", worst);
		}
		{
			// Arbitrary rotations, including near gimbal lock (pitch +-90).
			const float tests[][3] = { {10,20,30}, {-45,89.9f,10}, {0,90,0}, {0,-90,0}, {30,90,60}, {170,-80,-170}, {0,0,180} };
			int bad = 0;
			std::string worst;
			for (const auto& t : tests)
			{
				const PxQuat q  = Math::EulerToQuaternion(core::vector3df(t[0], t[1], t[2]));
				const PxQuat q2 = Math::EulerToQuaternion(Math::QuaternionToEuler(q));
				const float  dot = std::fabs(q.dot(q2));
				if (dot < 0.9999f)
				{
					++bad;
					worst += " (" + f(t[0]) + "," + f(t[1]) + "," + f(t[2]) + ") dot " + f(dot);
				}
			}
			R.check(bad == 0, "Euler round trip, arbitrary incl. gimbal lock", worst);
		}

		ConstraintAttach a, b;
		a.point = core::vector3df(1, 2, 3); a.normal = core::vector3df(0, 0, 1);
		b.point = core::vector3df(5, 2, 3); b.normal = core::vector3df(0, 1, 0);
		const PxVec3 bodyA(0, 2, 3);

		{
			ConstraintFrames fr = deriveFromClicks(constraintDefaults(CT_WELD, true), a, b, bodyA);
			R.check(approx(fr.worldA.p, PxVec3(3, 2, 3), 1e-4f) && approx(fr.worldB.p, fr.worldA.p, 1e-6f), "weld at the midpoint", v3(fr.worldA.p));
		}
		{
			ConstraintFrames fr = deriveFromClicks(constraintDefaults(CT_AXIS, true), a, b, bodyA);
			const PxVec3 x = fr.worldA.q.rotate(PxVec3(1, 0, 0));
			R.check(approx(fr.worldA.p, PxVec3(1, 2, 3), 1e-4f) && approx(x, PxVec3(0, 0, 1), 1e-4f), "axis: first click, axle = its normal", v3(x));
		}
		{
			ConstraintFrames fr = deriveFromClicks(constraintDefaults(CT_BALLSOCKET, true), a, b, bodyA);
			R.check(approx(fr.worldA.p, PxVec3(5, 2, 3), 1e-4f), "ballsocket pivot = second click");
		}
		{
			ConstraintFrames fr = deriveFromClicks(constraintDefaults(CT_SLIDER, true), a, b, bodyA);
			const PxVec3 x = fr.worldA.q.rotate(PxVec3(1, 0, 0));
			R.check(approx(x, PxVec3(1, 0, 0), 1e-4f) && approx(fr.worldB.p, PxVec3(5, 2, 3), 1e-4f), "slider along A->B");
		}
		{
			ConstraintDesc s = constraintDefaults(CT_ROPE, true);
			s.length = 1.5f;
			ConstraintFrames fr = deriveFromClicks(s, a, b, bodyA);
			R.check(approx(fr.desc.length, 5.5f, 1e-4f), "rope length = span + slack", f(fr.desc.length));
		}
		{
			ConstraintDesc s = constraintDefaults(CT_HYDRAULIC, true);
			s.length2 = 2.0f;
			ConstraintFrames fr = deriveFromClicks(s, a, b, bodyA);
			R.check(approx(fr.desc.length, 4.0f, 1e-4f) && approx(fr.desc.length2, 6.0f, 1e-4f), "hydraulic lengths",
				f(fr.desc.length) + " / " + f(fr.desc.length2));
		}
		{
			ConstraintFrames keyed   = deriveFromClicks(constraintDefaults(CT_MOTOR, true), a, b, bodyA);
			ConstraintFrames keyless = deriveFromClicks(constraintDefaults(CT_MOTOR, false), a, b, bodyA);
			R.check(keyed.drive == 0 && keyless.drive == 1, "keyless motor runs from the start, keyed does not");
		}
		{
			ConstraintFrames fr = deriveFromClicks(constraintDefaults(CT_KEEPUPRIGHT, true), a, a, bodyA);
			const PxVec3 x = fr.worldA.q.rotate(PxVec3(1, 0, 0));
			R.check(approx(fr.worldA.p, bodyA, 1e-4f) && approx(x, PxVec3(0, 1, 0), 1e-4f), "keep upright at the body, X = up");
		}
		{
			const ConstraintDesc tg = constraintDefaults(CT_WINCH, true);
			const ConstraintDesc ed = constraintDefaults(CT_WINCH, false);
			R.check(tg.keyFwd >= 0 && ed.keyFwd < 0 && ed.keyBack < 0 && approx(tg.speed, ed.speed, 1e-6f),
				"tool gun defaults have keys, authored defaults do not");
		}
	}

	// =============================================================================
	// 3. ConstraintManager with real PhysX
	// =============================================================================

	void testManager()
	{
		R.group = "manager";
		const core::vector3df origin(0, 100, 0);

		// Every type through the tool gun's create() path.
		{
			const entityid a = cube("t_a", core::vector3df(0, 100, 0));
			const entityid b = cube("t_b", core::vector3df(3, 100, 0));
			R.check(actor(a) && actor(b), "test cubes have actors");

			int made = 0;
			std::string failed;
			for (int t = 0; t < CT_COUNT; ++t)
			{
				ConstraintAttach ca, cb;
				ca.id = a; ca.point = core::vector3df(1, 100, 0); ca.normal = core::vector3df(1, 0, 0);
				cb.id = b; cb.point = core::vector3df(2, 100, 0); cb.normal = core::vector3df(-1, 0, 0);
				std::string error;
				const ConstraintHandle h = CM().create(constraintDefaults(t, true), ca, t == CT_KEEPUPRIGHT ? ca : cb, &error);
				if (h != kNoConstraint && CM().type(h) == t && CM().isEnabled(h) && CM().isPersistent(h))
					++made;
				else
					failed += std::string(" ") + constraintTypeName(t) + ":" + error;
			}
			R.check(made == CT_COUNT, "create() makes every type", std::to_string(made) + "/" + std::to_string(CT_COUNT) + failed);
			R.check(CM().count() == CT_COUNT, "count", std::to_string(CM().count()));
			tick(5);
			R.check(CM().count() == CT_COUNT, "all survive 5 steps", std::to_string(CM().count()));
			resetWorld();
		}

		// Hinge limits: a cube hinged at its side edge swings down ~90 degrees
		// unless limited.
		{
			const PxQuat axleZ = constraintRotationFromX(PxVec3(0, 0, 1));
			const PxTransform pivot(PxVec3(1, 100, 0), axleZ);

			const entityid c1 = cube("t_free", origin);
			ConstraintDesc free = constraintDefaults(CT_AXIS, false);
			const ConstraintHandle h1 = CM().createWorld(free, c1, _entity_null_value, pivot, pivot, opts());
			float maxFree = 0.0f;
			for (int i = 0; i < 120; ++i) { tick(); maxFree = std::max(maxFree, std::fabs(CM().angle(h1))); }
			R.check(h1 && maxFree > 45.0f, "unlimited hinge swings past 45 deg", "max " + f(maxFree));
			resetWorld();

			const entityid c2 = cube("t_limited", origin);
			ConstraintDesc lim = constraintDefaults(CT_AXIS, false);
			lim.limited = true; lim.limitLo = -20.0f; lim.limitHi = 20.0f;
			const ConstraintHandle h2 = CM().createWorld(lim, c2, _entity_null_value, pivot, pivot, opts());
			float maxLim = 0.0f;
			for (int i = 0; i < 180; ++i) { tick(); maxLim = std::max(maxLim, std::fabs(CM().angle(h2))); }
			R.check(h2 && maxLim <= 23.0f && maxLim >= 15.0f, "limited hinge stops at +-20 deg", "max " + f(maxLim));

			// Live setLimits on the same joint.
			CM().setLimits(h2, -5.0f, 5.0f);
			float maxAfter = 0.0f;
			tick(30);
			for (int i = 0; i < 60; ++i) { tick(); maxAfter = std::max(maxAfter, std::fabs(CM().angle(h2))); }
			R.check(maxAfter <= 7.0f, "setLimits tightens a live hinge", "max " + f(maxAfter));
			resetWorld();
		}

		// Slider limits: rail along world Y through the cube's centre.
		{
			const entityid c = cube("t_slide", origin);
			ConstraintDesc s = constraintDefaults(CT_SLIDER, false);
			s.limited = true; s.limitLo = -0.5f; s.limitHi = 0.5f;
			const PxTransform rail(PxVec3(0, 100, 0), constraintRotationFromX(PxVec3(0, 1, 0)));
			const ConstraintHandle h = CM().createWorld(s, c, _entity_null_value, rail, rail, opts());
			tick(120);
			const PxVec3 p = pos(c);
			R.check(h && approx(p.y, 99.5f, 0.1f) && approx(p.x, 0.0f, 0.05f) && approx(p.z, 0.0f, 0.05f),
				"slider stops 0.5 down the rail", v3(p) + " slide " + f(CM().slide(h)));
			R.check(approx(std::fabs(CM().slide(h)), 0.5f, 0.08f), "slide() reads the travel", f(CM().slide(h)));
			resetWorld();
		}

		// Ballsocket cone: pivot at the cube's side; free it would hang 90 deg over.
		{
			const PxTransform pivot(PxVec3(1, 100, 0));
			const entityid c1 = cube("t_ball_free", origin);
			CM().createWorld(constraintDefaults(CT_BALLSOCKET, false), c1, _entity_null_value, pivot, pivot, opts());
			float freeSwing = 0.0f;
			for (int i = 0; i < 150; ++i) { tick(); freeSwing = std::max(freeSwing, axisAngle(c1, PxVec3(1, 0, 0), PxVec3(1, 0, 0))); }
			R.check(freeSwing > 45.0f, "free ballsocket swings past 45 deg", "max " + f(freeSwing));
			resetWorld();

			const entityid c2 = cube("t_ball_cone", origin);
			ConstraintDesc s = constraintDefaults(CT_BALLSOCKET, false);
			s.limited = true; s.coneY = 20.0f; s.coneZ = 20.0f;
			const ConstraintHandle h = CM().createWorld(s, c2, _entity_null_value, pivot, pivot, opts());
			float maxSwing = 0.0f;
			for (int i = 0; i < 150; ++i) { tick(); maxSwing = std::max(maxSwing, axisAngle(c2, PxVec3(1, 0, 0), PxVec3(1, 0, 0))); }
			R.check(h && maxSwing <= 24.0f, "cone limit holds the swing to ~20 deg", "max " + f(maxSwing));
			resetWorld();
		}

		// Enable / disable round trip, with the body boost accounting.
		{
			const entityid c = cube("t_weld", origin);
			const PxTransform at(PxVec3(0, 100, 0));
			const float dampBefore = actor(c)->getLinearDamping();
			const ConstraintHandle h = CM().createWorld(constraintDefaults(CT_WELD, false), c, _entity_null_value, at, at, opts());
			tick(30);
			R.check(approx(pos(c).y, 100.0f, 0.05f), "weld holds", v3(pos(c)));
			R.check(actor(c)->getLinearDamping() >= ConstraintManager::linearDamping - 1e-4f, "damping floor while constrained",
				f(actor(c)->getLinearDamping()));

			R.check(CM().setEnabled(h, false) && CM().isValid(h) && !CM().isEnabled(h), "disable keeps the slot");
			R.check(approx(actor(c)->getLinearDamping(), dampBefore, 1e-4f), "disable restores the body's damping",
				f(actor(c)->getLinearDamping()) + " vs " + f(dampBefore));
			tick(30);
			const float fallen = pos(c).y;
			R.check(fallen < 98.0f, "disabled weld lets go", f(fallen));

			R.check(CM().setEnabled(h, true) && CM().isEnabled(h), "enable");
			tick(120);
			R.check(approx(pos(c), PxVec3(0, 100, 0), 0.25f), "enabled weld snaps back to its spawn-time frame", v3(pos(c)));
			resetWorld();
		}

		// Created disabled; drive state survives until enabled.
		{
			const entityid c = cube("t_off", origin);
			const PxTransform at(PxVec3(0, 100, 0));
			const ConstraintHandle h = CM().createWorld(constraintDefaults(CT_WELD, false), c, _entity_null_value, at, at, opts(false));
			R.check(h && CM().isValid(h) && !CM().isEnabled(h), "create disabled");
			tick(20);
			R.check(pos(c).y < 99.0f && CM().isValid(h), "disabled from birth: body falls, slot stays");
			std::vector<std::string> lines;
			CM().describe(lines);
			R.check(!lines.empty() && lines[0].find("[off]") != std::string::npos, "describe() marks it [off]",
				lines.empty() ? "" : lines[0]);
			resetWorld();
		}

		// breakNow / remove events.
		{
			const entityid c = cube("t_ev", origin);
			const PxTransform at(PxVec3(0, 100, 0));
			const ConstraintHandle h1 = CM().createWorld(constraintDefaults(CT_WELD, false), c, _entity_null_value, at, at, opts());
			drain();
			R.check(CM().breakNow(h1) && !CM().isValid(h1), "breakNow releases");
			auto ev = drain();
			R.check(hasEvent(ev, h1, CE_BROKEN), "breakNow pushes BROKEN");

			const ConstraintHandle h2 = CM().createWorld(constraintDefaults(CT_WELD, false), c, _entity_null_value, at, at, opts());
			drain();
			CM().remove(h2);
			ev = drain();
			R.check(hasEvent(ev, h2, CE_REMOVED) && !hasEvent(ev, h2, CE_BROKEN), "remove pushes REMOVED only");
			R.check(h1 != h2 || !CM().isValid(h1), "stale handle stays invalid after slot reuse",
				std::to_string(h1) + " vs " + std::to_string(h2));
			resetWorld();
		}

		// Break under load.
		{
			const entityid c = cube("t_weak", origin);
			const PxTransform at(PxVec3(0, 101, 0)); // above the centre: the weld carries the weight
			ConstraintDesc weak = constraintDefaults(CT_WELD, false);
			weak.breakMult = 0.3f;
			const ConstraintHandle hw = CM().createWorld(weak, c, _entity_null_value, at, at, opts());
			drain();
			int brokeAt = -1;
			std::vector<ConstraintManager::Event> ev;
			for (int i = 0; i < 60 && brokeAt < 0; ++i)
			{
				tickManagerOnly();
				auto more = drain();
				ev.insert(ev.end(), more.begin(), more.end());
				if (!CM().isValid(hw)) brokeAt = i;
			}
			R.check(brokeAt >= 0, "weld at 0.3x weight breaks", "tick " + std::to_string(brokeAt));
			R.check(hasEvent(ev, hw, CE_BROKEN), "overload break pushes BROKEN", std::to_string(ev.size()) + " event(s)");
			resetWorld();

			const entityid c2 = cube("t_strong", origin);
			ConstraintDesc strong = constraintDefaults(CT_WELD, false);
			strong.breakMult = 3.0f;
			const ConstraintHandle hs = CM().createWorld(strong, c2, _entity_null_value, at, at, opts());
			tick(60);
			R.check(CM().isValid(hs), "weld at 3x weight holds", "load " + f(CM().load(hs)));
			R.check(CM().load(hs) > 0.1f && CM().load(hs) < 0.6f, "load() reads ~1/3 of the break force", f(CM().load(hs)));
			resetWorld();
		}

		// Servo and velocity motor, axle Z through the centre (no gravity torque).
		{
			const PxTransform axle(PxVec3(0, 100, 0), constraintRotationFromX(PxVec3(0, 0, 1)));

			const entityid c = cube("t_servo", origin);
			const ConstraintHandle h = CM().createWorld(constraintDefaults(CT_MOTOR, false), c, _entity_null_value, axle, axle, opts());
			CM().setServo(h, 60.0f, 2000.0f, 100000.0f);
			tick(180);
			const float a = CM().angle(h);
			R.check(approx(a, 60.0f, 3.0f), "servo reaches +60 deg in 3 s", f(a) + (approx(a, -60.0f, 3.0f) ? " SIGN INVERTED" : ""));
			CM().setServo(h, -30.0f, 2000.0f, 100000.0f);
			tick(180);
			R.check(approx(CM().angle(h), -30.0f, 3.0f), "servo retargets to -30 deg", f(CM().angle(h)));
			resetWorld();

			const entityid c2 = cube("t_motor", origin);
			const ConstraintHandle m = CM().createWorld(constraintDefaults(CT_MOTOR, false), c2, _entity_null_value, axle, axle, opts());
			CM().setMotor(m, 90.0f, 100000.0f);
			tick(60);
			const float spun = CM().angle(m);
			R.check(approx(std::fabs(spun), 90.0f, 15.0f), "motor at 90 deg/s turns ~90 deg in 1 s", f(spun));
			R.check(CM().drive(m) == 1 && !CM().desc(m)->servo, "setMotor sets drive, clears servo");
			resetWorld();
		}

		// Keyless winch follows setDrive.
		{
			const entityid c = cube("t_winch", origin);
			const PxTransform pa(PxVec3(0, 101, 0)), pb(PxVec3(0, 105, 0));
			ConstraintDesc w = constraintDefaults(CT_WINCH, false);
			w.length = 4.0f; // resolved length (createWorld takes resolved lengths)
			const ConstraintHandle h = CM().createWorld(w, c, _entity_null_value, pa, pb, opts());
			const float l0 = CM().length(h);
			CM().setDrive(h, 1);
			tick(30);
			const float l1 = CM().length(h);
			R.check(l1 < l0 - 0.5f, "keyless winch reels in on setDrive(1)", f(l0) + " -> " + f(l1));
			CM().setDrive(h, 0);
			tick(30);
			R.check(approx(CM().length(h), l1, 1e-4f), "setDrive(0) stops it", f(CM().length(h)));
			resetWorld();
		}

		// Persistence flag and capture().
		{
			const entityid a = cube("t_pa", origin);
			const entityid b = cube("t_pb", core::vector3df(3, 100, 0));
			ConstraintAttach ca, cb;
			ca.id = a; ca.point = core::vector3df(1, 100, 0);
			cb.id = b; cb.point = core::vector3df(2, 100, 0);
			const ConstraintHandle tool   = CM().create(constraintDefaults(CT_ROPE, true), ca, cb, nullptr, true);
			const ConstraintHandle script = CM().create(constraintDefaults(CT_ROPE, true), ca, cb, nullptr, false);
			R.check(CM().isPersistent(tool) && !CM().isPersistent(script), "persistent flag");

			std::vector<entityid> order = { a, b };
			ConstraintSave save;
			CM().capture(save, [&](entityid id) { for (size_t i = 0; i < order.size(); ++i) if (order[i] == id) return int(i); return -1; });
			R.check(save.constraints.size() == 1 && save.authoredResolved, "capture skips non-persistent, marks authoredResolved",
				std::to_string(save.constraints.size()));
			CM().setPersistent(script, true);
			CM().capture(save, [&](entityid id) { for (size_t i = 0; i < order.size(); ++i) if (order[i] == id) return int(i); return -1; });
			R.check(save.constraints.size() == 2, "setPersistent opts in", std::to_string(save.constraints.size()));
			resetWorld();
		}

		// capture -> stage -> resolveStaged round trip.
		{
			const entityid a = cube("t_ra", origin);
			const entityid b = cube("t_rb", core::vector3df(3, 100, 0));
			const entityid own = marker("t_owner", core::vector3df(1.5f, 100, 0));
			const PxTransform mid(PxVec3(1.5f, 100, 0));
			const PxTransform axle(PxVec3(1.5f, 100, 0), constraintRotationFromX(PxVec3(0, 0, 1)));

			CM().createWorld(constraintDefaults(CT_WELD, false), a, b, mid, mid, opts(true, 0, true, own));
			const ConstraintHandle off = CM().createWorld(constraintDefaults(CT_AXIS, false), a, b, axle, axle, opts(false));
			CM().createWorld(constraintDefaults(CT_NOCOLLIDE, false), a, b, mid, mid, opts(true, 0, false)); // not saved
			(void)off;

			std::vector<entityid> order = { a, b, own };
			auto ordinalOf = [&](entityid id) { for (size_t i = 0; i < order.size(); ++i) if (order[i] == id) return int(i); return -1; };
			ConstraintSave save;
			CM().capture(save, ordinalOf);

			CM().removeAll();
			drain();
			R.check(CM().count() == 0, "cleared before restore");

			CM().stage(save, order);
			CM().resolveStaged();
			R.check(CM().count() == 2, "restored the 2 persistent constraints", std::to_string(CM().count()));
			const ConstraintHandle w = CM().findByOwner(own);
			R.check(w != kNoConstraint && CM().type(w) == CT_WELD && CM().isEnabled(w), "owner survives the round trip");
			std::vector<ConstraintHandle> onA;
			CM().findOn(a, onA);
			bool disabledFound = false;
			for (ConstraintHandle h : onA)
				if (CM().type(h) == CT_AXIS && !CM().isEnabled(h))
					disabledFound = true;
			R.check(disabledFound, "disabled constraint restored disabled");
			R.check(CM().consumeAuthoredResolved() && !CM().consumeAuthoredResolved(), "authoredResolved consumed once");
			resetWorld();
		}

		// A killed body takes its constraints with it.
		{
			const entityid c = cube("t_doomed", origin);
			const PxTransform at(PxVec3(0, 100, 0));
			const ConstraintHandle h = CM().createWorld(constraintDefaults(CT_WELD, false), c, _entity_null_value, at, at, opts());
			drain();
			kill(c); // PhysicsSystem::onEntityRemoved -> forgetActor, synchronously
			auto ev = drain();
			R.check(!CM().isValid(h), "body killed -> constraint released");
			R.check(hasEvent(ev, h, CE_REMOVED) && !hasEvent(ev, h, CE_BROKEN), "body killed -> REMOVED (not BROKEN)",
				std::to_string(ev.size()) + " event(s)");
			resetWorld();
		}
	}

	// =============================================================================
	// 4. Authoring: ConstraintComponent recipes (game mode)
	// =============================================================================

	void testAuthoring()
	{
		R.group = "authoring";
		const PxQuat axleZ = constraintRotationFromX(PxVec3(0, 0, 1));

		// Pivot recipe: the marker IS the joint frame.
		{
			const entityid door = cube("t_door", core::vector3df(0, 100, 0));
			const entityid m = marker("t_hinge", core::vector3df(1, 100, 0), axleZ);
			ConstraintComponent& cc = CC(m);
			cc.params = constraintDefaults(CT_AXIS, false);
			cc.params.limited = true; cc.params.limitLo = -20.0f; cc.params.limitHi = 20.0f;
			cc.attachA = "t_door";

			R.check(cc.state == CS_PENDING, "new component is PENDING");
			tick();
			R.check(cc.state == CS_LIVE && CM().isValid(cc.handle), "resolves LIVE", "state " + std::to_string(cc.state));
			R.check(CM().findByOwner(m) == cc.handle && CM().owner(cc.handle) == m, "owner recorded");
			R.check(CM().endA(cc.handle) == door && CM().endB(cc.handle) >= _entity_null_value, "ends: door and world");

			const ConstraintDesc* d = CM().desc(cc.handle);
			if (d)
			{
				// frameA is door-local; at creation the door sat at its spawn pose.
				const PxVec3 worldPivot = PxVec3(d->frameB[0], d->frameB[1], d->frameB[2]); // world end: world space
				const PxQuat qb(d->frameB[3], d->frameB[4], d->frameB[5], d->frameB[6]);
				R.check(approx(worldPivot, PxVec3(1, 100, 0), 1e-3f), "pivot = marker position", v3(worldPivot));
				R.check(approx(qb.rotate(PxVec3(1, 0, 0)), PxVec3(0, 0, 1), 1e-3f), "axle = marker +X", v3(qb.rotate(PxVec3(1, 0, 0))));
			}
			float maxA = 0.0f;
			for (int i = 0; i < 150; ++i) { tick(); maxA = std::max(maxA, std::fabs(CM().angle(cc.handle))); }
			R.check(maxA <= 23.0f && maxA > 10.0f, "authored hinge swings and stops at its limits", "max " + f(maxA));
			resetWorld();
		}

		// Start disabled.
		{
			cube("t_sd_body", core::vector3df(0, 100, 0));
			const entityid m = marker("t_sd", core::vector3df(0, 100, 0));
			CC(m).params = constraintDefaults(CT_WELD, false);
			CC(m).attachA = "t_sd_body";
			CC(m).startEnabled = false;
			tick();
			R.check(CC(m).state == CS_DISABLED && CM().isValid(CC(m).handle) && !CM().isEnabled(CC(m).handle), "startEnabled=false -> DISABLED");
			resetWorld();
		}

		// A missing body is waited for, then given up on.
		{
			const entityid m = marker("t_missing", core::vector3df(0, 100, 0));
			CC(m).params = constraintDefaults(CT_WELD, false);
			CC(m).attachA = "t_nobody";
			tick();
			R.check(CC(m).state == CS_PENDING && CC(m).retries == 1, "missing body: still PENDING after 1 tick");
			tick(30);
			R.check(CC(m).state == CS_GONE, "missing body: GONE after the retry budget", "retries " + std::to_string(CC(m).retries));
			resetWorld();
		}

		// A late body inside the retry window is picked up.
		{
			const entityid m = marker("t_late", core::vector3df(0, 100, 0));
			CC(m).params = constraintDefaults(CT_WELD, false);
			CC(m).attachA = "t_late_body";
			tick(5);
			cube("t_late_body", core::vector3df(0, 100, 0));
			tick();
			R.check(CC(m).state == CS_LIVE, "late-spawned body resolves within the retry window", "state " + std::to_string(CC(m).state));
			resetWorld();
		}

		// A named entity with no physics is the world.
		{
			const entityid c = cube("t_np_body", core::vector3df(0, 100, 0));
			spawn("marker/waypoint", "t_np_marker", core::vector3df(0, 104, 0));
			const entityid m = marker("t_np", core::vector3df(0, 101, 0));
			CC(m).params = constraintDefaults(CT_BALLSOCKET, false);
			CC(m).attachA = "t_np_body";
			CC(m).attachB = "t_np_marker";
			tick();
			R.check(CC(m).state == CS_LIVE && CM().endA(CC(m).handle) == c && CM().endB(CC(m).handle) >= _entity_null_value,
				"non-physics end becomes the world");
			std::vector<ConstraintAuthoringSystem::Issue> issues;
			ConstraintAuthoringSystem::validateOne(E(m), issues);
			bool warned = false;
			for (const auto& i : issues) warned |= !i.error && i.text.find("no Physics") != std::string::npos;
			R.check(warned, "validation warns about the non-physics end");
			resetWorld();
		}

		// Two-point rope: anchors in SCALED local space follow a resize.
		{
			const entityid crate = cube("t_crate", core::vector3df(10, 100, 0), core::vector3df(0, 90, 0), core::vector3df(2.0f));
			const entityid m = marker("t_rope", core::vector3df(10, 105, 0));
			ConstraintComponent& cc = CC(m);
			cc.params = constraintDefaults(CT_ROPE, false);
			cc.params.length = 1.0f; // slack
			cc.attachA = "t_crate";
			cc.anchorA = { { 0.0f, 1.0f, 0.0f } };       // top face centre at scale 1 -> (0,2,0) at scale 2
			cc.attachB = "";
			cc.anchorB = { { 10.0f, 110.0f, 0.0f } };    // world

			core::vector3df wa;
			ConstraintAuthoringSystem::anchorToWorld("t_crate", cc.anchorA, wa);
			R.check(approx(toPx(wa), PxVec3(10, 102, 0), 1e-3f), "anchorToWorld applies scale and rotation", v3(toPx(wa)));
			const std::array<float, 3> back = ConstraintAuthoringSystem::worldToAnchor(&E(crate), wa);
			R.check(approx(PxVec3(back[0], back[1], back[2]), PxVec3(0, 1, 0), 1e-3f), "worldToAnchor inverts it",
				v3(PxVec3(back[0], back[1], back[2])));

			tick();
			R.check(cc.state == CS_LIVE, "rope recipe resolves");
			R.check(approx(CM().length(cc.handle), 9.0f, 1e-3f), "rope length = span 8 + slack 1", f(CM().length(cc.handle)));
			const ConstraintDesc* d = CM().desc(cc.handle);
			if (d)
			{
				const PxVec3 tie = actor(crate)->getGlobalPose().transform(PxVec3(d->frameA[0], d->frameA[1], d->frameA[2]));
				R.check(approx(tie, PxVec3(10, 102, 0), 0.05f), "rope tied at the scaled anchor", v3(tie));
			}
			resetWorld();
		}

		// Decorative wire: no bodies at all, no joint, nothing held up.
		{
			const entityid m = marker("t_wire", core::vector3df(0, 103, 0));
			ConstraintComponent& cc = CC(m);
			cc.params = constraintDefaults(CT_DECOWIRE, false);
			cc.params.length = 2.0f; // sag
			cc.attachA = "";
			cc.attachB = "";
			cc.anchorA = { { -4.0f, 104.0f, 0.0f } };
			cc.anchorB = { {  4.0f, 104.0f, 0.0f } };

			tick();
			R.check(cc.state == CS_LIVE && CM().isValid(cc.handle), "wire with two world ends resolves",
				"state " + std::to_string(cc.state));
			R.check(CM().endA(cc.handle) >= _entity_null_value && CM().endB(cc.handle) >= _entity_null_value,
				"both ends are the world");
			R.check(approx(CM().length(cc.handle), 10.0f, 1e-3f), "wire length = span 8 + sag 2",
				f(CM().length(cc.handle)));
			R.check(approx(CM().load(cc.handle), 0.0f, 1e-6f), "no joint: no load", f(CM().load(cc.handle)));

			std::vector<ConstraintAuthoringSystem::Issue> issues;
			ConstraintAuthoringSystem::validateOne(E(m), issues);
			bool errored = false;
			for (const auto& i : issues) errored |= i.error;
			R.check(!errored, "two world ends are not an error for a decoration",
				issues.empty() ? std::string("none") : issues.front().text);

			tick(30);
			R.check(CM().isValid(cc.handle), "wire survives 30 ticks");
			resetWorld();
		}

		// The same wire tied to a prop: the prop is left completely alone - no
		// solver boost, no damping floor, nothing to fall towards.
		{
			const entityid c = cube("t_wire_body", core::vector3df(0, 100, 0));
			const PxReal linBefore = actor(c) ? actor(c)->getLinearDamping() : -1.0f;

			const entityid m = marker("t_wire2", core::vector3df(0, 102, 0));
			ConstraintComponent& cc = CC(m);
			cc.params = constraintDefaults(CT_DECOWIRE, false);
			cc.attachA = "t_wire_body";
			cc.anchorA = { { 0.0f, 0.5f, 0.0f } };
			cc.attachB = "";
			cc.anchorB = { { 0.0f, 104.0f, 0.0f } };

			tick();
			R.check(cc.state == CS_LIVE, "wire on a prop resolves");
			R.check(CM().endA(cc.handle) == c, "it keeps the prop end so the wire follows it");
			R.check(actor(c) && actor(c)->getLinearDamping() == linBefore,
				"the prop's damping is untouched (no joint was made)");

			// A real rope here would hold the crate up; this must not.
			const float y0 = pos(c).y;
			tick(60);
			R.check(pos(c).y < y0 - 0.2f, "the prop still falls freely", f(pos(c).y - y0));
			resetWorld();
		}

		// A wire has no joint, so "enabled" must not be read off one: it has to
		// switch off and on, and stay on through a save.
		{
			const entityid on  = marker("t_wire_on",  core::vector3df(0, 103, 0));
			const entityid off = marker("t_wire_off", core::vector3df(0, 103, 5));
			for (entityid id : { on, off })
			{
				CC(id).params = constraintDefaults(CT_DECOWIRE, false);
				CC(id).attachA = "";
				CC(id).attachB = "";
				CC(id).anchorA = { { -4.0f, 104.0f, 0.0f } };
				CC(id).anchorB = { {  4.0f, 104.0f, 0.0f } };
			}
			CC(off).startEnabled = false;

			tick();
			R.check(CM().isEnabled(CC(on).handle), "live wire reports enabled");
			R.check(CC(off).state == CS_DISABLED && !CM().isEnabled(CC(off).handle), "wire with startEnabled=false is off");

			auto* gp = WorldManager::Get()->gameplaySystem();
			auto fire = [&](int action) { CC(on).signalAction = action; gp->fireReceivers(_entity_null_value, "t_wire_on"); };
			fire(CSA_TOGGLE_ENABLED); R.check(!CM().isEnabled(CC(on).handle) && CC(on).state == CS_DISABLED, "Toggle enabled turns a wire off");
			fire(CSA_ENABLE);         R.check(CM().isEnabled(CC(on).handle) && CC(on).state == CS_LIVE, "Enable turns a wire on");

			const std::vector<entityid> order = s_spawned;
			auto ordinalOf = [&](entityid id) { for (size_t i = 0; i < order.size(); ++i) if (order[i] == id) return int(i); return -1; };
			ConstraintSave save;
			CM().capture(save, ordinalOf);

			CM().removeAll();
			drain();
			for (entityid id : { on, off }) { CC(id).handle = 0; CC(id).state = CS_PENDING; CC(id).retries = 0; }

			CM().stage(save, order);
			tick();
			R.check(CC(on).state == CS_LIVE && CM().isEnabled(CC(on).handle), "saved wire comes back on", "state " + std::to_string(CC(on).state));
			R.check(CC(off).state == CS_DISABLED, "saved disabled wire comes back off", "state " + std::to_string(CC(off).state));
			resetWorld();
		}

		// Keep Upright recipe.
		{
			const entityid c = cube("t_up", core::vector3df(0, 100, 0));
			const entityid m = marker("t_upright", core::vector3df(0, 100, 0));
			CC(m).params = constraintDefaults(CT_KEEPUPRIGHT, false);
			CC(m).attachA = "t_up";
			tick();
			R.check(CC(m).state == CS_LIVE && CM().endA(CC(m).handle) == c, "keep upright resolves on A");
			resetWorld();
		}

		// Signals into a motor.
		{
			cube("t_wheel", core::vector3df(0, 100, 0));
			const entityid m = marker("t_motor_sig", core::vector3df(0, 100, 0), axleZ);
			ConstraintComponent& cc = CC(m);
			cc.params = constraintDefaults(CT_MOTOR, false);
			cc.attachA = "t_wheel";
			cc.initialDrive = 0;
			tick();
			const ConstraintHandle h = cc.handle;
			auto* gp = WorldManager::Get()->gameplaySystem();
			auto fire = [&](int action) { cc.signalAction = action; gp->fireReceivers(_entity_null_value, "t_motor_sig"); };

			R.check(CM().drive(h) == 0, "initialDrive 0 -> idle");
			fire(CSA_TOGGLE_DRIVE);  R.check(CM().drive(h) == 1,  "Toggle drive starts it forward");
			fire(CSA_TOGGLE_DRIVE);  R.check(CM().drive(h) == 0,  "Toggle drive stops it");
			fire(CSA_REVERSE);       R.check(CM().drive(h) == -1, "Reverse from idle runs backwards", std::to_string(CM().drive(h)));
			fire(CSA_REVERSE);       R.check(CM().drive(h) == 1,  "Reverse flips");
			fire(CSA_BACK);          R.check(CM().drive(h) == -1, "Back");
			fire(CSA_STOP);          R.check(CM().drive(h) == 0,  "Stop");
			fire(CSA_FORWARD);       R.check(CM().drive(h) == 1,  "Forward");
			fire(CSA_TOGGLE_ENABLED); R.check(!CM().isEnabled(h) && cc.state == CS_DISABLED, "Toggle enabled off");
			fire(CSA_TOGGLE_ENABLED); R.check(CM().isEnabled(h) && cc.state == CS_LIVE, "Toggle enabled on");
			fire(CSA_DISABLE);       R.check(!CM().isEnabled(h), "Disable");
			fire(CSA_ENABLE);        R.check(CM().isEnabled(h), "Enable");
			fire(CSA_NONE);          R.check(CM().isEnabled(h) && CM().drive(h) == 1, "Nothing does nothing");
			fire(CSA_BREAK);
			tick();
			R.check(!CM().isValid(h) && cc.state == CS_GONE && cc.handle == 0, "Break -> GONE");
			resetWorld();
		}

		// OnBreak fires receivers; a plain removal does not.
		{
			cube("t_ob1", core::vector3df(0, 100, 0));
			cube("t_ob2", core::vector3df(5, 100, 0));
			const entityid w1 = marker("t_w1", core::vector3df(0, 100, 0));
			const entityid w2 = marker("t_w2", core::vector3df(5, 100, 0));
			CC(w1).params = constraintDefaults(CT_WELD, false); CC(w1).attachA = "t_ob1"; CC(w1).receiver = "t_w2";
			CC(w2).params = constraintDefaults(CT_WELD, false); CC(w2).attachA = "t_ob2"; CC(w2).signalAction = CSA_DISABLE;

			cube("t_ob3", core::vector3df(10, 100, 0));
			cube("t_ob4", core::vector3df(15, 100, 0));
			const entityid w3 = marker("t_w3", core::vector3df(10, 100, 0));
			const entityid w4 = marker("t_w4", core::vector3df(15, 100, 0));
			CC(w3).params = constraintDefaults(CT_WELD, false); CC(w3).attachA = "t_ob3"; CC(w3).receiver = "t_w4";
			CC(w4).params = constraintDefaults(CT_WELD, false); CC(w4).attachA = "t_ob4"; CC(w4).signalAction = CSA_DISABLE;
			tick();
			R.check(CC(w1).state == CS_LIVE && CC(w2).state == CS_LIVE && CC(w3).state == CS_LIVE && CC(w4).state == CS_LIVE,
				"four welds live");

			CM().breakNow(CC(w1).handle);
			tick();
			R.check(CC(w1).state == CS_GONE, "broken weld GONE");
			R.check(!CM().isEnabled(CC(w2).handle), "its OnBreak receiver got the signal (disabled)");

			CM().remove(CC(w3).handle);
			tick();
			R.check(CC(w3).state == CS_GONE, "removed weld GONE");
			R.check(CM().isEnabled(CC(w4).handle), "removal does NOT fire OnBreak");
			resetWorld();
		}

		// Killing the constraint entity frees the bodies.
		{
			cube("t_ok_body", core::vector3df(0, 100, 0));
			const entityid m = marker("t_ok", core::vector3df(0, 100, 0));
			CC(m).params = constraintDefaults(CT_WELD, false);
			CC(m).attachA = "t_ok_body";
			tick();
			const ConstraintHandle h = CC(m).handle;
			kill(m);
			R.check(!CM().isValid(h), "owner killed -> constraint removed");
			resetWorld();
		}

		// Game-save rule: a v2 save replaces the recipes.
		{
			cube("t_s1", core::vector3df(0, 100, 0));
			cube("t_s2", core::vector3df(5, 100, 0));
			cube("t_s3", core::vector3df(10, 100, 0));
			const entityid keep = marker("t_keep", core::vector3df(0, 100, 0));
			const entityid off  = marker("t_offsave", core::vector3df(5, 100, 0));
			const entityid gone = marker("t_gone", core::vector3df(10, 100, 0));
			CC(keep).params = constraintDefaults(CT_WELD, false); CC(keep).attachA = "t_s1";
			CC(off).params  = constraintDefaults(CT_WELD, false); CC(off).attachA  = "t_s2"; CC(off).startEnabled = false;
			CC(gone).params = constraintDefaults(CT_WELD, false); CC(gone).attachA = "t_s3";
			tick();
			CM().breakNow(CC(gone).handle);
			tick();

			const std::vector<entityid> order = s_spawned; // stands in for the scene.scn ordinals
			auto ordinalOf = [&](entityid id) { for (size_t i = 0; i < order.size(); ++i) if (order[i] == id) return int(i); return -1; };
			ConstraintSave save;
			CM().capture(save, ordinalOf);

			// "Load": nothing live, every component fresh.
			CM().removeAll();
			drain();
			for (entityid id : { keep, off, gone }) { CC(id).handle = 0; CC(id).state = CS_PENDING; CC(id).retries = 0; }

			CM().stage(save, order);
			tick();
			R.check(CC(keep).state == CS_LIVE && CM().findByOwner(keep) == CC(keep).handle, "saved weld bound to its restored slot");
			R.check(CC(off).state == CS_DISABLED, "saved disabled weld restored disabled", "state " + std::to_string(CC(off).state));
			R.check(CC(gone).state == CS_GONE && CM().findByOwner(gone) == kNoConstraint, "weld broken before the save stays broken");
			R.check(CM().count() == 2, "no duplicates from the recipes", std::to_string(CM().count()));

			// Fresh start (no save): the same recipe builds.
			CC(gone).state = CS_PENDING;
			tick();
			R.check(CC(gone).state == CS_LIVE, "without a save the recipe builds");
			resetWorld();
		}

		// Validation errors.
		{
			cube("t_dup", core::vector3df(0, 100, 0));
			cube("t_dup", core::vector3df(5, 100, 0));
			const entityid m1 = marker("t_v1", core::vector3df(0, 100, 0));
			CC(m1).params = constraintDefaults(CT_WELD, false);
			const entityid m2 = marker("t_v2", core::vector3df(0, 100, 0));
			CC(m2).params = constraintDefaults(CT_WELD, false); CC(m2).attachA = "t_missing_name";
			const entityid m3 = marker("t_v3", core::vector3df(0, 100, 0));
			CC(m3).params = constraintDefaults(CT_WELD, false); CC(m3).attachA = "t_dup"; CC(m3).attachB = "t_dup";

			auto issuesOf = [](entityid id)
			{
				std::vector<ConstraintAuthoringSystem::Issue> out;
				ConstraintAuthoringSystem::validateOne(E(id), out);
				std::string all;
				for (const auto& i : out) all += std::string(i.error ? "[E] " : "[W] ") + i.text + "; ";
				return all;
			};
			const std::string i1 = issuesOf(m1), i2 = issuesOf(m2), i3 = issuesOf(m3);
			R.check(i1.find("[E] both ends are the world") != std::string::npos, "both-world is an error", i1);
			R.check(i2.find("[E] Attach A: nothing is named") != std::string::npos, "unknown name is an error", i2);
			R.check(i3.find("[W] Attach A: 2 entities") != std::string::npos && i3.find("[E] A and B are the same") != std::string::npos,
				"duplicate name warns, same entity errors", i3);
			resetWorld();
		}
	}

	// =============================================================================
	// 5. Script bindings (physx::constraint*)
	// =============================================================================

	bool runScript(const std::string& code, void* ret, int typeId, std::string& error)
	{
		asIScriptEngine* engine = ScriptManager::Get() ? ScriptManager::Get()->getEngine() : nullptr;
		if (!engine)
		{
			error = "no script engine";
			return false;
		}
		asIScriptContext* ctx = engine->CreateContext();
		const int r = ExecuteString(engine, code.c_str(), ret, typeId, nullptr, ctx);
		if (r == asEXECUTION_EXCEPTION)
			error = std::string("exception: ") + ctx->GetExceptionString();
		else if (r < 0)
			error = "compile error " + std::to_string(r) + " (see the script log lines above)";
		ctx->Release();
		return r == asEXECUTION_FINISHED;
	}

	void testScripts()
	{
		R.group = "script";
		std::string err;

		const entityid c = cube("t_sc", core::vector3df(0, 100, 0));
		const entityid m = marker("t_sc_marker", core::vector3df(0, 100, 0));
		CC(m).params = constraintDefaults(CT_AXIS, false);
		CC(m).attachA = "t_sc";
		tick();

		asUINT h = 0;
		const std::string id = std::to_string(c);
		const bool okWeld = runScript("return physx::constraintWeld(" + id + ", -1, 0.0f);", &h, asTYPEID_UINT32, err);
		R.check(okWeld && h != 0 && CM().isValid(h), "constraintWeld from script", err);
		R.check(!CM().isPersistent(h), "script constraint is not persistent by default");

		asUINT named = 0;
		err.clear();
		R.check(runScript("return physx::constraintNamed(\"t_sc_marker\");", &named, asTYPEID_UINT32, err)
			&& named == CC(m).handle && named != 0, "constraintNamed finds the authored one", err + " got " + std::to_string(named));

		asUINT of = 0;
		err.clear();
		R.check(runScript("return physx::constraintOf(" + std::to_string(m) + ");", &of, asTYPEID_UINT32, err)
			&& of == CC(m).handle, "constraintOf", err);

		int n = -1;
		err.clear();
		R.check(runScript("array<uint>@ a = physx::constraintsOn(" + id + "); return int(a.length());", &n, asTYPEID_INT32, err)
			&& n == 2, "constraintsOn lists both", err + " n=" + std::to_string(n));

		int t = -2;
		err.clear();
		const std::string hs = std::to_string(h);
		R.check(runScript("physx::constraintSetEnabled(" + hs + ", false); return physx::constraintEnabled(" + hs + ") ? 1 : 0;",
			&t, asTYPEID_INT32, err) && t == 0 && !CM().isEnabled(h), "constraintSetEnabled / Enabled", err);

		err.clear();
		R.check(runScript("physx::constraintSetPersistent(" + hs + ", true); return physx::constraintType(" + hs + ");",
			&t, asTYPEID_INT32, err) && t == CT_WELD && CM().isPersistent(h), "constraintSetPersistent / Type", err);

		// The rest must at least compile and run against a live handle.
		const std::string ax = std::to_string(CC(m).handle);
		err.clear();
		const bool rest = runScript(
			"physx::constraintSetLimits(" + ax + ", -10.0f, 10.0f);"
			"physx::constraintSetBreak(" + ax + ", 50.0f);"
			"float a = physx::constraintAngle(" + ax + ") + physx::constraintSlide(" + ax + ") + physx::constraintLoad(" + ax + ")"
			" + physx::constraintLength(" + ax + ");"
			"int d = physx::constraintDrive(" + ax + ");"
			"physx::constraintSetServo(" + ax + ", 10.0f, 1000.0f, 5000.0f);"
			"physx::constraintBreak(" + hs + ");"
			"return 1;", &t, asTYPEID_INT32, err);
		R.check(rest && !CM().isValid(h), "remaining bindings compile and run; constraintBreak breaks", err);
		R.check(CM().desc(CC(m).handle) && CM().desc(CC(m).handle)->limited && approx(CM().desc(CC(m).handle)->breakMult, 50.0f, 1e-3f),
			"SetLimits / SetBreak reached the slot");
		resetWorld();
	}

	// =============================================================================
	// 6. Editor helpers (names)
	// =============================================================================

	void testEditorHelpers()
	{
		R.group = "editor";

		cube("t_plank", core::vector3df(0, 100, 0));
		R.check(editorUniqueEntityName("t_plank") == "t_plank_2", "unique name after a clash", editorUniqueEntityName("t_plank"));
		R.check(editorUniqueEntityName("t_free_name") == "t_free_name", "free name kept");
		cube("t_plank_2", core::vector3df(0, 103, 0));
		R.check(editorUniqueEntityName("t_plank_2") == "t_plank_3", "counts up from the stem", editorUniqueEntityName("t_plank_2"));
		resetWorld();

		// Paste remap: original plank + rope, then a pasted copy of both.
		cube("t_pp", core::vector3df(0, 100, 0));
		const entityid ropeA = marker("t_pp_rope", core::vector3df(0, 102, 0));
		CC(ropeA).params = constraintDefaults(CT_ROPE, false); CC(ropeA).attachA = "t_pp"; CC(ropeA).receiver = "t_pp,alarm";

		const entityid plankB = cube("t_pp", core::vector3df(5, 100, 0));
		const entityid ropeB  = marker("t_pp_rope", core::vector3df(5, 102, 0));
		CC(ropeB).params = constraintDefaults(CT_ROPE, false); CC(ropeB).attachA = "t_pp"; CC(ropeB).receiver = "t_pp,alarm";

		auto& tool = g_sceneInteractor.getConstraintTool();
		tool.remapPasted({ plankB, ropeB });
		tool.update(0.0f);

		const std::string newName = E(plankB).getComponent<DescriptorComponent>().name;
		R.check(newName == "t_pp_2", "pasted plank renamed", newName);
		R.check(CC(ropeB).attachA == newName, "pasted rope follows it", CC(ropeB).attachA);
		R.check(CC(ropeB).receiver == newName + ",alarm", "pasted OnBreak list rewritten", CC(ropeB).receiver);
		R.check(CC(ropeA).attachA == "t_pp", "original rope untouched", CC(ropeA).attachA);
		resetWorld();
	}

	// =============================================================================
	// 7. Entity links (EntityRefs): paste, cut + paste, rename, F8 sources
	// =============================================================================

	std::set<entityid> liveIds()
	{
		std::set<entityid> ids;
		for (auto e : WorldManager::Get()->world()->getEntities())
			if (e.hasComponent<DescriptorComponent>())
				ids.insert(e.getComponent<DescriptorComponent>().id);
		return ids;
	}

	void track(entityid id)
	{
		if (std::find(s_spawned.begin(), s_spawned.end(), id) == s_spawned.end())
			s_spawned.push_back(id);
	}

	std::string nameOf(entityid id) { return E(id).getComponent<DescriptorComponent>().name; }
	size_t      countNamed(const std::string& n) { return WorldManager::Get()->managerSystem()->getEntitiesByName(n).size(); }
	std::string& receiverOf(entityid id) { return E(id).getComponent<LogicComponent>().receiver; }

	void select(const std::vector<entityid>& ids)
	{
		g_sceneInteractor.clearSelectedEntities();
		for (entityid id : ids)
			g_sceneInteractor.addAnotherSelectedEntity(id);
	}

	// The real editor clipboard path: exportEntity to temp files, spawnEntity
	// back, then the paste remap the constraint tool applies once they land.
	std::vector<entityid> pasteClipboard()
	{
		const auto before = liveIds();
		g_sceneInteractor.pasteEntity();
		WorldManager::Get()->updateEntityQueues();
		g_sceneInteractor.getConstraintTool().update(0.0f);

		std::vector<entityid> pasted;
		for (entityid id : liveIds())
			if (!before.count(id))
			{
				pasted.push_back(id);
				track(id);
			}
		return pasted;
	}

	entityid pastedNamed(const std::vector<entityid>& pasted, const std::string& stem)
	{
		for (entityid id : pasted)
			if (nameOf(id).compare(0, stem.size(), stem) == 0)
				return id;
		return _entity_null_value;
	}

	entityid relay(const std::string& name, const std::string& receiver, const core::vector3df& at)
	{
		const entityid id = spawn("logic/relay_gate", name, at);
		receiverOf(id) = receiver;
		return id;
	}

	// A plain cube carrying a SuicideBomber BehaviorComponent, added WITHOUT
	// activate() so BehaviorSystem never sees it (no NPC init, no AI). 'live'
	// gives it a behaviour object as in game mode; otherwise only the serialized
	// blob exists, as in the editor.
	BehaviorComponent& bomber(const std::string& name, const std::string& route, bool live, const core::vector3df& at)
	{
		const entityid id = cube(name, at);
		auto& bc = E(id).addComponent<BehaviorComponent>();
		bc.behaviorType = "SuicideBomber";
		if (live)
		{
			bc.behavior = BehaviorFactory::Get().create("SuicideBomber");
			for (auto& p : bc.behavior->getProperties())
				if (p.name == "Patrol Route")
				{
					*static_cast<std::string*>(p.ptr) = route;
					bc.syncPropertyToMap(p);
				}
		}
		else
		{
			bc.setSerializedProp("Chain Fuse", "220.000000");
			bc.setSerializedProp("Patrol Route", route);
		}
		return bc;
	}

	ClothDef& clothHost(const std::string& name, const std::string& anchorA, const std::string& anchorB, const core::vector3df& at)
	{
		const entityid id = cube(name, at);
		auto& cloth = E(id).addComponent<ClothComponent>(); // not activated: no simulation
		cloth.def.anchorA = anchorA;
		cloth.def.anchorB = anchorB;
		return cloth.def;
	}

	// drawEntityLinkDebug's source collection as it was before EntityRefs
	// (verbatim field list and filters), to prove the port changed nothing.
	std::vector<EntityLinkSource> legacyLinkSources()
	{
		std::vector<EntityLinkSource> out;
		for (auto entity : WorldManager::Get()->world()->getEntities())
		{
			if (!entity.hasComponent<TransformComponent>() || !entity.hasComponent<DescriptorComponent>())
				continue;
			const auto pos = entity.getComponent<TransformComponent>().getPosition();

			if (entity.hasComponent<LogicComponent>())
			{
				auto& logic = entity.getComponent<LogicComponent>();
				if (!logic.receiver.empty())
					out.push_back({ pos, LogicLinks::splitNameList(logic.receiver), EntityLinkColors::logic });
			}
			if (entity.hasComponent<TriggerZoneComponent>())
			{
				auto& zone = entity.getComponent<TriggerZoneComponent>();
				if (!zone.triggered_entity.empty() && zone.triggered_entity != "null")
					out.push_back({ pos, LogicLinks::splitNameList(zone.triggered_entity), EntityLinkColors::triggered });
				if (!zone.entity.empty() && zone.entity != "null")
					out.push_back({ pos, std::vector<std::string>{ zone.entity }, EntityLinkColors::detect });
			}
		}
		if (BrushManager::Get())
			for (const auto& brush : BrushManager::Get()->getAllBrushes())
				if ((brush.contentFlags & CONTENT_TRIGGER) && brush.geometryValid && !brush.receiver.empty())
					out.push_back({ brush.bounds.getCenter(), LogicLinks::splitNameList(brush.receiver), EntityLinkColors::brush });
		return out;
	}

	std::string joinTokens(const std::vector<std::string>& t)
	{
		std::string s;
		for (size_t i = 0; i < t.size(); ++i)
			s += (i ? "," : "") + t[i];
		return s;
	}

	// Every legacy F8 source must reappear unchanged (minus empty list tokens,
	// which used to draw a bogus broken marker). Anything new must be a
	// behaviour-ref source. Returns the number of behaviour sources added.
	int compareLinkSources(const std::string& scene)
	{
		std::vector<EntityLinkSource> now;
		GameplaySystem::collectEntityLinkSources(now);
		const auto legacy = legacyLinkSources();

		std::vector<bool> used(now.size(), false);
		int missing = 0;
		for (const auto& L : legacy)
		{
			std::vector<std::string> want;
			for (const auto& t : L.tokens)
				if (!t.empty())
					want.push_back(t);
			if (want.empty())
				continue; // e.g. receiver "," -- nothing to draw now, only a bogus marker before

			bool found = false;
			for (size_t i = 0; i < now.size() && !found; ++i)
			{
				if (!used[i] && now[i].color == L.color && now[i].pos == L.pos && now[i].tokens == want)
					used[i] = found = true;
			}
			if (!found)
			{
				++missing;
				R.check(false, scene + ": legacy arrow source still drawn", "[" + joinTokens(L.tokens) + "]");
			}
		}

		int behaviour = 0, otherExtra = 0;
		for (size_t i = 0; i < now.size(); ++i)
		{
			if (used[i])
				continue;
			if (now[i].color == EntityLinkColors::behavior)
				++behaviour;
			else
			{
				++otherExtra;
				R.check(false, scene + ": no unexpected new arrow source", "[" + joinTokens(now[i].tokens) + "]");
			}
		}

		R.check(missing == 0 && otherExtra == 0, scene + ": F8 sources match pre-EntityRefs",
			std::to_string(legacy.size()) + " legacy, " + std::to_string(now.size()) + " now, " +
			std::to_string(behaviour) + " behaviour");
		return behaviour;
	}

	void testEntityLinks()
	{
		R.group = "links";
		auto* ms = WorldManager::Get()->managerSystem();

		// --- Logic-link paste ------------------------------------------------------
		{
			const entityid btn  = relay("t_btn", "t_door", core::vector3df(0, 100, 0));
			const entityid door = cube("t_door", core::vector3df(2, 100, 0));

			select({ btn, door });
			g_sceneInteractor.copyEntity();
			const auto pasted = pasteClipboard();

			R.check(pasted.size() == 2, "copy+paste made two entities", std::to_string(pasted.size()));
			const entityid pDoor = pastedNamed(pasted, "t_door");
			const entityid pBtn  = pastedNamed(pasted, "t_btn");
			if (pDoor < _entity_null_value && pBtn < _entity_null_value)
			{
				R.check(nameOf(pDoor) == "t_door_2", "pasted door renamed", nameOf(pDoor));
				R.check(receiverOf(pBtn) == nameOf(pDoor), "pasted button points at pasted door", receiverOf(pBtn));
				R.check(nameOf(pBtn) == "t_btn", "pasted button (unreferenced) keeps its name", nameOf(pBtn));
			}
			else
				R.check(false, "pasted door and button found");
			R.check(nameOf(door) == "t_door" && receiverOf(btn) == "t_door", "original pair untouched",
				nameOf(door) + " <- " + receiverOf(btn));
			R.check(countNamed("t_door") == 1 && countNamed("t_door_2") == 1, "one of each door name");
			resetWorld();
		}

		// --- Cut + paste -------------------------------------------------------------
		{
			const entityid outside = relay("t_outside", "t_door", core::vector3df(-3, 100, 0));
			const entityid btn     = relay("t_btn", "t_door", core::vector3df(0, 100, 0));
			const entityid door    = cube("t_door", core::vector3df(2, 100, 0));

			select({ btn, door });
			g_sceneInteractor.cutEntity();
			WorldManager::Get()->updateEntityQueues();
			R.check(countNamed("t_door") == 0 && countNamed("t_btn") == 0, "cut removed the pair");

			const auto pasted = pasteClipboard();
			R.check(pasted.size() == 2, "cut+paste made two entities", std::to_string(pasted.size()));
			const entityid pDoor = pastedNamed(pasted, "t_door");
			const entityid pBtn  = pastedNamed(pasted, "t_btn");
			if (pDoor < _entity_null_value && pBtn < _entity_null_value)
			{
				R.check(nameOf(pDoor) == "t_door", "cut+paste keeps the door's name", nameOf(pDoor));
				R.check(receiverOf(pBtn) == "t_door", "pasted button still points at it", receiverOf(pBtn));
				R.check(countNamed("t_door") == 1 && ms->getEntitiesByName("t_door")[0]->getComponent<DescriptorComponent>().id == pDoor,
					"outside link resolves to the pasted door");
			}
			else
				R.check(false, "pasted door and button found");
			R.check(receiverOf(outside) == "t_door", "outside link left alone", receiverOf(outside));
			(void)door;
			resetWorld();
		}

		// --- Rename: cloth anchors -------------------------------------------------------
		{
			cube("t_anchor", core::vector3df(0, 100, 0));
			ClothDef& def = clothHost("t_flag", "t_anchor", "t_anchor", core::vector3df(0, 103, 0));
			const entityid other = relay("t_relay", "t_anchor,t_x", core::vector3df(3, 100, 0));

			const int counted = EntityRefs::renameEverywhere("t_anchor", "t_anchor_b", false);
			R.check(counted == 3, "rename prompt counts cloth anchors + receiver", std::to_string(counted));
			R.check(def.anchorA == "t_anchor", "counting does not rewrite");
			const int applied = EntityRefs::renameEverywhere("t_anchor", "t_anchor_b", true);
			R.check(applied == 3 && def.anchorA == "t_anchor_b" && def.anchorB == "t_anchor_b",
				"cloth anchors rewritten", def.anchorA + "/" + def.anchorB);
			R.check(receiverOf(other) == "t_anchor_b,t_x", "receiver list rewritten, other token kept", receiverOf(other));
			R.check(EntityRefs::renameEverywhere("t_anchor", "zzz", false) == 0, "nothing left on the old name");
			resetWorld();
		}

		// --- Rename: patrol markers (editor blob + live behaviour) ---------------------
		{
			spawn("marker/waypoint", "t_wp1", core::vector3df(0, 100, 0));
			spawn("marker/waypoint", "t_wp2", core::vector3df(4, 100, 0));
			BehaviorComponent& ed   = bomber("t_bomber_ed",   "t_wp1, t_wp2", false, core::vector3df(0, 100, 4));
			BehaviorComponent& live = bomber("t_bomber_live", "t_wp2,t_wp1",  true,  core::vector3df(4, 100, 4));

			const int counted = EntityRefs::renameEverywhere("t_wp2", "t_wp2x", false);
			R.check(counted == 2, "rename prompt counts both patrol routes", std::to_string(counted));
			EntityRefs::renameEverywhere("t_wp2", "t_wp2x", true);

			R.check(ed.getSerializedProp("Patrol Route") == "t_wp1,t_wp2x", "editor (serialized) route rewritten, trimmed match",
				ed.getSerializedProp("Patrol Route"));
			R.check(ed.getSerializedProp("Chain Fuse") == "220.000000", "other serialized props untouched", ed.getSerializedProp("Chain Fuse"));

			std::string liveRoute;
			for (auto& p : live.behavior->getProperties())
				if (p.name == "Patrol Route")
					liveRoute = *static_cast<std::string*>(p.ptr);
			R.check(liveRoute == "t_wp2x,t_wp1", "live behaviour member rewritten", liveRoute);
			R.check(live.getSerializedProp("Patrol Route") == "t_wp2x,t_wp1", "live change synced to the save blob",
				live.getSerializedProp("Patrol Route"));
			resetWorld();
		}

		// --- Serialized-prop keys match exactly ------------------------------------------
		{
			BehaviorComponent bc;
			bc.setSerializedProp("Route", "zzz");
			bc.setSerializedProp("Patrol Route", "a,b");
			bc.setSerializedProp("Route", "yyy");
			bool found = false;
			R.check(bc.getSerializedProp("Route", &found) == "yyy" && found, "key 'Route' not confused with 'Patrol Route'");
			R.check(bc.getSerializedProp("Patrol Route") == "a,b", "'Patrol Route' intact after setting 'Route'");
			bc.getSerializedProp("Missing", &found);
			R.check(!found, "absent key reports not found");
		}

		// --- F8 sources ----------------------------------------------------------------
		{
			relay("t_btn", "t_door,,t_missing", core::vector3df(0, 100, 0));
			cube("t_door", core::vector3df(2, 100, 0));
			const entityid zone = spawn("zone/triggerzone", "t_zone", core::vector3df(0, 100, 6));
			E(zone).getComponent<TriggerZoneComponent>().entity           = "player";
			E(zone).getComponent<TriggerZoneComponent>().triggered_entity = "t_door";
			spawn("marker/waypoint", "t_wp1", core::vector3df(0, 100, 9));
			spawn("marker/waypoint", "t_wp2", core::vector3df(4, 100, 9));
			bomber("t_bomber", "t_wp1, t_wp2", false, core::vector3df(2, 100, 9));
			clothHost("t_flag", "t_door", "", core::vector3df(0, 104, 0));
			const entityid rope = marker("t_rope", core::vector3df(2, 104, 0));
			CC(rope).attachA = "t_door";

			R.check(compareLinkSources("test scene") == 1, "exactly one new (behaviour) source: the bomber");

			std::vector<EntityLinkSource> now;
			GameplaySystem::collectEntityLinkSources(now);
			bool route = false, ropeOrCloth = false;
			for (const auto& s : now)
			{
				if (s.color == EntityLinkColors::behavior && s.tokens == std::vector<std::string>{ "t_wp1", "t_wp2" })
					route = true;
				if (s.tokens.size() == 1 && s.tokens[0] == "t_door" && s.color != EntityLinkColors::triggered)
					ropeOrCloth = true;
			}
			R.check(route, "violet source from bomber to t_wp1, t_wp2 (trimmed)");
			R.check(!ropeOrCloth, "constraint ends / cloth anchors not arrowed");
			resetWorld();
		}

		g_sceneInteractor.clearSelectedEntities();
	}
}

namespace ConstraintTests
{
	int run(bool withScenes)
	{
		R = Report();
		s_spawned.clear();

		spdlog::info("[constraint_test] START (clearing the scene; it is not restored)");

		// F8 port check against REAL content, before the scene is cleared:
		// whatever level is loaded must produce the same arrows as before.
		R.group = "links";
		compareLinkSources("loaded scene");

		// ...and, opt-in, every shipped level, loaded the way the editor's Open
		// Scene loads one. Editor mode, so behaviours exist only as serialized
		// blobs -- the same path the editor's arrows take.
		if (withScenes)
		{
			std::vector<std::string> paks;
			try
			{
				for (boost::filesystem::directory_iterator it(g_scene_path), end; it != end; ++it)
					if (it->path().extension() == ".pak")
						paks.push_back(it->path().filename().string());
			}
			catch (const std::exception& ex)
			{
				R.check(false, "list content/scene", ex.what());
			}
			std::sort(paks.begin(), paks.end());

			for (const auto& pak : paks)
			{
				try
				{
					Engine::Get()->openScene();
					g_sceneInteractor.clearSelectedEntities();
					g_sceneInteractor.clearSelectedProp();
					WorldManager::Get()->importScene(g_scene_path + pak);
					compareLinkSources(pak);
				}
				catch (const std::exception& ex)
				{
					R.check(false, pak + ": load threw", ex.what());
				}
			}
		}

		// An isolated, empty scene: nothing in the level can interfere.
		Engine::Get()->openScene();

		const bool wasGame = Engine::Get()->isGameMode();
		Engine::Get()->setGameMode(true); // the authoring system resolves in game mode only

		const float gravity = PhysicsManager::Get()->scene()->getGravity().y;
		spdlog::info("[constraint_test] scene gravity {}", gravity);

		struct Group { const char* name; std::function<void()> fn; };
		const Group groups[] = {
			{ "serialise", testSerialisation },
			{ "rules",     testRules },
			{ "manager",   testManager },
			{ "authoring", testAuthoring },
			{ "script",    testScripts },
			{ "editor",    testEditorHelpers },
			{ "links",     testEntityLinks },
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

		Engine::Get()->setGameMode(wasGame);

		spdlog::info("[constraint_test] SUMMARY pass={} fail={}", R.pass, R.fail);
		spdlog::default_logger()->flush();
		return R.fail;
	}
}
