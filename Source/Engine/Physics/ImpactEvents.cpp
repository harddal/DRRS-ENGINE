#include "ImpactEvents.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <unordered_map>
#include <utility>

#include <spdlog/spdlog.h>

#include "Engine/Renderer/RenderManager.h"

#undef min
#undef max

using namespace physx;

float                ImpactEvents::s_minSpeed = 2.5f; // u/s: ~8 cm drop at 4x gravity
int                  ImpactEvents::s_debug    = 0;
ImpactEvents::Stats  ImpactEvents::s_stats;

namespace
{
	// --- Queue (main thread only: filled inside fetchResults, drained by dispatch) ---

	using PairKey = std::pair<const void*, const void*>;

	std::vector<ImpactEvent> s_pending;
	std::vector<PairKey>     s_keys;     // parallel to s_pending

	std::vector<std::pair<int, ImpactEvents::Listener>> s_listeners;
	int s_nextToken = 1;

	ImpactEvents::BodyResolver s_resolver;

	// Warm-up: consecutive dispatches, reset by clear() or a real-time gap.
	uint64_t s_warmTicks = 0;
	bool     s_haveLastDispatch = false;
	std::chrono::steady_clock::time_point s_lastDispatch;

	// Cooked triangle mesh -> per-buffer surface runs. Keyed by address: every
	// cook path registers, so a recycled address is overwritten, not misread.
	std::unordered_map<const PxTriangleMesh*, std::vector<ImpactEvents::SurfaceRun>> s_triangleSurfaces;

	// --- Debug overlay ---------------------------------------------------------------

	struct Mark
	{
		irr::core::vector3df point, normal;
		float speed;
		float expiresMs;
	};

	std::vector<Mark> s_marks;
	float             s_clockMs    = 0.0f;
	const float       kMarkLifeMs  = 1000.0f;
	const size_t      kMaxMarks    = 512;

	irr::core::vector3df irrv(const PxVec3& v) { return irr::core::vector3df(v.x, v.y, v.z); }

	// --- Contact resolution ----------------------------------------------------------

	// Velocity of 'actor' at world point 'p', from the given linear/angular
	// velocity of its centre of mass. Statics (and anything that is not a rigid
	// body) do not move.
	PxVec3 pointVelocity(const PxRigidActor* actor, const PxVec3& lin, const PxVec3& ang, const PxVec3& p)
	{
		const PxRigidBody* rb = actor ? actor->is<PxRigidBody>() : nullptr;
		if (!rb)
			return PxVec3(0.0f);
		const PxVec3 com = actor->getGlobalPose().transform(rb->getCMassLocalPose().p);
		return lin + ang.cross(p - com);
	}

	ImpactBody resolveBody(const PxShape* shape, const PxRigidActor* actor, const PxVec3& velocityAtPoint,
	                       PxU32 internalFaceIndex)
	{
		ImpactBody body;
		const PxFilterData fd = shape ? shape->getSimulationFilterData() : PxFilterData();

		if (fd.word1 != 0 && fd.word1 < static_cast<PxU32>(BodyKind::COUNT))
			body.kind = static_cast<BodyKind>(fd.word1);
		else
			body.kind = (actor && actor->is<PxRigidStatic>()) ? BodyKind::WORLD : BodyKind::UNKNOWN;

		body.entityId = fd.word2 != 0 ? static_cast<int>(fd.word2 - 1) : -1;
		body.surface  = static_cast<uint16_t>(fd.word3);

		// A cooked triangle mesh (brush chunk, prop): the triangle that was hit
		// says which texture, so which surface. 0xFFFFFFFF = not a mesh face.
		if (shape && internalFaceIndex != 0xFFFFFFFFu &&
		    shape->getGeometryType() == PxGeometryType::eTRIANGLEMESH)
		{
			PxTriangleMeshGeometry g;
			if (shape->getTriangleMeshGeometry(g) && g.triangleMesh)
				body.surface = ImpactEvents::triangleSurface(g.triangleMesh, internalFaceIndex, body.surface);
		}

		const PxRigidBody* rb = actor ? actor->is<PxRigidBody>() : nullptr;
		if (rb && !(rb->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC))
			body.mass = rb->getMass();
		else
			body.mass = 0.0f; // static or kinematic: infinite

		body.velocity = irrv(velocityAtPoint);
		return body;
	}
}

class ImpactContactCallback : public PxSimulationEventCallback
{
public:
		void onConstraintBreak(PxConstraintInfo*, PxU32) override {}
		void onWake(PxActor**, PxU32) override {}
		void onSleep(PxActor**, PxU32) override {}
		void onTrigger(PxTriggerPair*, PxU32) override {}
		void onAdvance(const PxRigidBody* const*, const PxTransform*, const PxU32) override {}

		// Runs inside PxScene::fetchResults, on the thread that called it (the
		// main thread). Resolve and queue ONLY: no scene writes, no gameplay.
		void onContact(const PxContactPairHeader& header, const PxContactPair* pairs, PxU32 nbPairs) override
		{
			ImpactEvents::Stats& st = ImpactEvents::s_stats;

			if (header.flags & (PxContactPairHeaderFlag::eREMOVED_ACTOR_0 | PxContactPairHeaderFlag::eREMOVED_ACTOR_1))
			{
				st.removed += nbPairs;
				return;
			}

			const PxRigidActor* actor[2] = { header.actors[0], header.actors[1] };

			// Pre-solver velocities. The velocity an actor reports NOW has had the
			// collision resolved already: a crate that just landed reads ~0.
			PxVec3 lin[2] = { PxVec3(0.0f), PxVec3(0.0f) };
			PxVec3 ang[2] = { PxVec3(0.0f), PxVec3(0.0f) };
			bool havePre = false;

			if (header.extraDataStream && header.extraDataStreamSize > 0)
			{
				PxContactPairExtraDataIterator it(header.extraDataStream, header.extraDataStreamSize);
				while (it.nextItemSet())
				{
					if (it.preSolverVelocity)
					{
						for (int k = 0; k < 2; ++k)
						{
							lin[k] = it.preSolverVelocity->linearVelocity[k];
							ang[k] = it.preSolverVelocity->angularVelocity[k];
						}
						havePre = true;
						break; // per ACTOR pair: identical for every shape pair below
					}
				}
			}

			if (!havePre)
			{
				++st.noPreVelocity;
				for (int k = 0; k < 2; ++k)
				{
					const PxRigidBody* rb = actor[k] ? actor[k]->is<PxRigidBody>() : nullptr;
					if (rb)
					{
						lin[k] = rb->getLinearVelocity();
						ang[k] = rb->getAngularVelocity();
					}
				}
			}

			const PxU32 kMaxPoints = 16;
			PxContactPairPoint points[kMaxPoints];

			for (PxU32 i = 0; i < nbPairs; ++i)
			{
				const PxContactPair& cp = pairs[i];
				if (!(cp.events & PxPairFlag::eNOTIFY_TOUCH_FOUND))
					continue;

				++st.touches;

				if (cp.flags & (PxContactPairFlag::eREMOVED_SHAPE_0 | PxContactPairFlag::eREMOVED_SHAPE_1))
				{
					++st.removed;
					continue;
				}

				const PxU32 n = cp.contactCount ? cp.extractContacts(points, kMaxPoints) : 0;
				if (n == 0)
					continue;

				// Normal: from the contact that took the biggest impulse (the
				// solver's view of the hit), deepest on a tie.
				// Point: the impulse-weighted centre of the patch. A flat landing
				// gives four equal corner contacts, and any single one of them
				// would put a decal or blood on the box's corner instead of under
				// its middle.
				PxU32  best = 0;
				float  bestImpulse = -1.0f;
				float  impulseSum  = 0.0f;
				PxVec3 weighted(0.0f), plain(0.0f);
				for (PxU32 k = 0; k < n; ++k)
				{
					const float m = points[k].impulse.magnitude();
					impulseSum += m;
					weighted   += points[k].position * m;
					plain      += points[k].position;
					if (m > bestImpulse + 1e-6f ||
					    (std::fabs(m - bestImpulse) <= 1e-6f && points[k].separation < points[best].separation))
					{
						best = k;
						bestImpulse = m;
					}
				}

				const PxVec3 p      = impulseSum > 1e-6f ? weighted / impulseSum : plain / static_cast<float>(n);
				const PxVec3 normal = points[best].normal; // from shape 1 towards shape 0

				const PxVec3 vA  = pointVelocity(actor[0], lin[0], ang[0], p);
				const PxVec3 vB  = pointVelocity(actor[1], lin[1], ang[1], p);
				const PxVec3 rel = vA - vB;
				const float  vn  = rel.dot(normal);
				const float  closing = -vn;

				if (closing < ImpactEvents::minSpeed())
				{
					++st.belowThreshold;
					continue;
				}

				ImpactEvent e;
				e.a            = resolveBody(cp.shapes[0], actor[0], vA, points[best].internalFaceIndex0);
				e.b            = resolveBody(cp.shapes[1], actor[1], vB, points[best].internalFaceIndex1);
				e.point        = irrv(p);
				e.normal       = irrv(normal);
				e.closingSpeed = closing;
				e.tangentSpeed = (rel - normal * vn).magnitude();
				e.impulse      = impulseSum;

				// Canonical order: 'a' is the moving body when only one side is.
				if (e.a.mass <= 0.0f && e.b.mass > 0.0f)
				{
					std::swap(e.a, e.b);
					e.normal = -e.normal;
				}

				ImpactEvents::push(e, cp.shapes[0], cp.shapes[1]);
			}
		}
};

namespace
{
	ImpactContactCallback s_callback;

	irr::video::SColor speedColor(float speed)
	{
		if (speed < 5.0f)  return irr::video::SColor(255, 80, 255, 80);
		if (speed < 10.0f) return irr::video::SColor(255, 255, 230, 60);
		return irr::video::SColor(255, 255, 70, 50);
	}

	void drawMarks()
	{
		RenderManager* rm = RenderManager::Get();
		if (!rm)
			return;

		const float s = 0.15f;
		for (const Mark& m : s_marks)
		{
			const irr::video::SColor c = speedColor(m.speed);
			const irr::core::vector3df& p = m.point;
			rm->renderLine3D(Line3D(irr::core::line3df(p - irr::core::vector3df(s, 0, 0), p + irr::core::vector3df(s, 0, 0)), c));
			rm->renderLine3D(Line3D(irr::core::line3df(p - irr::core::vector3df(0, s, 0), p + irr::core::vector3df(0, s, 0)), c));
			rm->renderLine3D(Line3D(irr::core::line3df(p - irr::core::vector3df(0, 0, s), p + irr::core::vector3df(0, 0, s)), c));

			const float len = std::min(1.5f, std::max(0.2f, m.speed * 0.05f));
			rm->renderLine3D(Line3D(irr::core::line3df(p, p + m.normal * len), irr::video::SColor(255, 255, 255, 255)));
		}
	}

	std::string num(float v)
	{
		char buf[32];
		snprintf(buf, sizeof(buf), "%.2f", v);
		return buf;
	}

	std::string num(const irr::core::vector3df& v)
	{
		return "(" + num(v.X) + ", " + num(v.Y) + ", " + num(v.Z) + ")";
	}

	std::string bodyText(const ImpactBody& b)
	{
		std::string s = bodyKindName(b.kind);
		if (b.entityId >= 0)
			s += "#" + std::to_string(b.entityId);
		s += b.mass > 0.0f ? " m=" + num(b.mass) : std::string(" m=inf");
		if (b.surface != 0)
			s += " surf=" + std::to_string(b.surface);
		return s;
	}
}

const char* bodyKindName(BodyKind kind)
{
	switch (kind)
	{
	case BodyKind::UNKNOWN:   return "UNKNOWN";
	case BodyKind::WORLD:     return "WORLD";
	case BodyKind::PROP:      return "PROP";
	case BodyKind::ENTITY:    return "ENTITY";
	case BodyKind::RAGDOLL:   return "RAGDOLL";
	case BodyKind::CHARACTER: return "CHARACTER";
	default:                  return "?";
	}
}

// ---------------------------------------------------------------------------
// Wiring
// ---------------------------------------------------------------------------

PxFilterFlags ImpactEvents::filterShader(
	PxFilterObjectAttributes attributes0, PxFilterData filterData0,
	PxFilterObjectAttributes attributes1, PxFilterData filterData1,
	PxPairFlags& pairFlags, const void* constantBlock, PxU32 constantBlockSize)
{
	PX_UNUSED(constantBlock);
	PX_UNUSED(constantBlockSize);

	// Runs on PhysX worker threads: read the filter data, nothing else.

	// Same as PxDefaultSimulationFilterShader. Its collision-group table and
	// groups-mask test are not reproduced: they read simulation filter data,
	// which was all zeros everywhere before this layer (nothing called PxSetGroup
	// / setGroupsMask / setSimulationFilterData), and with zeros both pass.
	if (PxFilterObjectIsTrigger(attributes0) || PxFilterObjectIsTrigger(attributes1))
	{
		pairFlags = PxPairFlag::eTRIGGER_DEFAULT;
		return PxFilterFlags();
	}

	pairFlags = PxPairFlag::eCONTACT_DEFAULT;

	if ((filterData0.word0 | filterData1.word0) & IMPACT_REPORT)
	{
		pairFlags |= PxPairFlag::eNOTIFY_TOUCH_FOUND
		          |  PxPairFlag::eNOTIFY_CONTACT_POINTS
		          |  PxPairFlag::ePRE_SOLVER_VELOCITY;
	}

	return PxFilterFlags();
}

PxSimulationEventCallback* ImpactEvents::callback()
{
	return &s_callback;
}

void ImpactEvents::tagActor(PxRigidActor* actor, BodyKind kind, int entityId,
                            uint32_t flags, uint16_t surface, bool refilter)
{
	if (!actor)
		return;

	const PxU32 entityWord = entityId >= 0 ? static_cast<PxU32>(entityId) + 1u : 0u;

	// Shapes first, then write: detaching (below) would shift getShapes' indices.
	std::vector<PxShape*> shapes(actor->getNbShapes());
	if (!shapes.empty())
		actor->getShapes(shapes.data(), static_cast<PxU32>(shapes.size()));

	bool tagged = false;
	for (PxShape* shape : shapes)
	{
		if (!shape)
			continue;

		// A surface the cook already wrote (per hull / per mesh) is kept unless
		// the caller names one.
		const PxU32 surf = surface ? surface : shape->getSimulationFilterData().word3;
		const PxFilterData fd(flags, static_cast<PxU32>(kind), entityWord, surf);

		if (shape->isExclusive())
		{
			shape->setSimulationFilterData(fd);
		}
		else
		{
			// A non-exclusive shape is not writable while attached to an actor
			// in a scene. The cooked convex/triangle shapes of an ENTITY (a
			// static breakable wall, a trimesh mover, a pressure plate) belong
			// to that one actor, so take it off, write, and put it back: without
			// this they read as WORLD and their entity never hears of a hit.
			shape->acquireReference();
			actor->detachShape(*shape, false);
			shape->setSimulationFilterData(fd);
			actor->attachShape(*shape);
			shape->release();
		}
		tagged = true;
	}

	if (refilter && tagged && actor->getScene())
		actor->getScene()->resetFiltering(*actor);
}

// ---------------------------------------------------------------------------
// Listeners + queue
// ---------------------------------------------------------------------------

int ImpactEvents::subscribe(Listener listener)
{
	const int token = s_nextToken++;
	s_listeners.emplace_back(token, std::move(listener));
	return token;
}

void ImpactEvents::unsubscribe(int token)
{
	s_listeners.erase(std::remove_if(s_listeners.begin(), s_listeners.end(),
		[token](const std::pair<int, Listener>& l) { return l.first == token; }), s_listeners.end());
}

void ImpactEvents::push(const ImpactEvent& event, const void* keyA, const void* keyB)
{
	// Order-independent: the same two shapes in either order are one pair.
	const PairKey key = (keyA < keyB) ? PairKey(keyA, keyB) : PairKey(keyB, keyA);

	for (size_t i = 0; i < s_keys.size(); ++i)
	{
		if (s_keys[i] == key)
		{
			++s_stats.merged;
			if (event.closingSpeed > s_pending[i].closingSpeed)
				s_pending[i] = event;
			return;
		}
	}

	if (s_pending.size() >= kMaxPerTick)
	{
		// Full: keep the fastest kMaxPerTick. Replace the slowest if this beats it.
		size_t slowest = 0;
		for (size_t i = 1; i < s_pending.size(); ++i)
			if (s_pending[i].closingSpeed < s_pending[slowest].closingSpeed)
				slowest = i;

		++s_stats.capped;
		if (event.closingSpeed > s_pending[slowest].closingSpeed)
		{
			s_pending[slowest] = event;
			s_keys[slowest]    = key;
		}
		return;
	}

	s_pending.push_back(event);
	s_keys.push_back(key);
	++s_stats.queued;
}

void ImpactEvents::setBodyResolver(BodyResolver resolver)
{
	s_resolver = std::move(resolver);
}

uint64_t ImpactEvents::warmTicks()
{
	return s_warmTicks;
}

float ImpactEvents::clockMs()
{
	return s_clockMs;
}

void ImpactEvents::dispatch(float dtMs)
{
	s_clockMs += dtMs;
	++s_stats.ticks;

	// Warm-up restarts after a long real-time gap: game mode was off, or a load
	// stalled the loop. Either way bodies are about to settle again. Not after
	// an ordinary hitch (a spawn compiling a script, a slow frame): a 0.5 s
	// threshold made those swallow real impacts -- damage included.
	const auto now = std::chrono::steady_clock::now();
	if (s_haveLastDispatch && now - s_lastDispatch > std::chrono::milliseconds(2000))
		s_warmTicks = 0;
	s_lastDispatch     = now;
	s_haveLastDispatch = true;
	++s_warmTicks;

	// Take the batch first: a listener may cause more physics work, and the
	// queue must be empty for the next simulate() regardless.
	std::vector<ImpactEvent> batch;
	batch.swap(s_pending);
	s_keys.clear();

	s_stats.peakPerTick = std::max(s_stats.peakPerTick, batch.size());

	if (!batch.empty())
	{
		// Copy: a listener may subscribe/unsubscribe while being called.
		const auto listeners = s_listeners;

		for (ImpactEvent& e : batch)
		{
			if (s_resolver)
			{
				s_resolver(e.a);
				s_resolver(e.b);
			}

			++s_stats.dispatched;

			if (s_debug >= 1 && s_marks.size() < kMaxMarks)
				s_marks.push_back({ e.point, e.normal, e.closingSpeed, s_clockMs + kMarkLifeMs });
			if (s_debug >= 2)
				spdlog::info("{}", describe(e));

			for (const auto& l : listeners)
				l.second(e);
		}
	}

	if (s_debug >= 1)
	{
		s_marks.erase(std::remove_if(s_marks.begin(), s_marks.end(),
			[](const Mark& m) { return m.expiresMs <= s_clockMs; }), s_marks.end());
		drawMarks();
	}
	else if (!s_marks.empty())
	{
		s_marks.clear();
	}

	// Keep the batch's capacity for next tick.
	batch.clear();
	if (s_pending.empty())
		s_pending.swap(batch);
}

void ImpactEvents::drain(std::vector<ImpactEvent>& out)
{
	s_stats.dispatched += s_pending.size();
	s_stats.peakPerTick = std::max(s_stats.peakPerTick, s_pending.size());
	for (ImpactEvent& e : s_pending)
	{
		if (s_resolver)
		{
			s_resolver(e.a);
			s_resolver(e.b);
		}
		out.push_back(e);
	}
	s_pending.clear();
	s_keys.clear();
}

void ImpactEvents::clear()
{
	s_pending.clear();
	s_keys.clear();
	s_marks.clear();
	s_warmTicks = 0;
	s_haveLastDispatch = false;
}

// ---------------------------------------------------------------------------
// Triangle surfaces
// ---------------------------------------------------------------------------

void ImpactEvents::setTriangleSurfaces(const PxTriangleMesh* mesh, std::vector<SurfaceRun> runs)
{
	if (!mesh)
		return;
	if (runs.empty())
		s_triangleSurfaces.erase(mesh);
	else
		s_triangleSurfaces[mesh] = std::move(runs);
}

uint16_t ImpactEvents::triangleSurface(const PxTriangleMesh* mesh, PxU32 internalFaceIndex, uint16_t fallback)
{
	auto it = s_triangleSurfaces.find(mesh);
	if (it == s_triangleSurfaces.end() || it->second.empty())
		return fallback;
	if (internalFaceIndex >= mesh->getNbTriangles())
		return fallback;

	// Cooking welds and reorders; the remap table gives the triangle's index in
	// the array the cook function built, which is what the runs describe.
	const PxU32* remap = mesh->getTrianglesRemap();
	const PxU32 original = remap ? remap[internalFaceIndex] : internalFaceIndex;

	const std::vector<SurfaceRun>& runs = it->second;
	auto after = std::upper_bound(runs.begin(), runs.end(), original,
		[](PxU32 tri, const SurfaceRun& r) { return tri < r.firstTriangle; });
	if (after == runs.begin())
		return fallback;
	return std::prev(after)->surface;
}

void ImpactEvents::forgetTriangleSurfaces()
{
	s_triangleSurfaces.clear();
}

size_t ImpactEvents::triangleSurfaceTables()
{
	return s_triangleSurfaces.size();
}

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

std::string ImpactEvents::describe(const ImpactEvent& e)
{
	return "[impact] " + bodyText(e.a) + "  vs  " + bodyText(e.b)
	     + "  v=" + num(e.closingSpeed) + " slide=" + num(e.tangentSpeed)
	     + " J=" + num(e.impulse) + " at " + num(e.point) + " n=" + num(e.normal);
}

std::string ImpactEvents::describeStats()
{
	const Stats& s = s_stats;
	return "touches " + std::to_string(s.touches)
	     + ", below " + num(s_minSpeed) + " u/s " + std::to_string(s.belowThreshold)
	     + ", removed " + std::to_string(s.removed)
	     + ", queued " + std::to_string(s.queued)
	     + ", merged " + std::to_string(s.merged)
	     + ", capped " + std::to_string(s.capped)
	     + ", dispatched " + std::to_string(s.dispatched)
	     + " over " + std::to_string(s.ticks) + " tick(s), peak " + std::to_string(s.peakPerTick) + "/tick"
	     + ", listeners " + std::to_string(s_listeners.size())
	     + (s.noPreVelocity ? ", NO PRE-SOLVE VELOCITY x" + std::to_string(s.noPreVelocity) : std::string());
}
