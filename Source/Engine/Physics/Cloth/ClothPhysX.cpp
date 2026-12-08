#include "ClothPhysX.h"

#include <vector>

#include <spdlog/spdlog.h>

#include "Engine/Physics/PhysicsManager.h"   // RAYCAST_HIT_GROUP

using namespace physx;

namespace
{
	const PxU32 kMaxHits          = 256;    // shapes per overlap query
	const int   kStaticTriBudget  = 8192;   // triangles kept in one static cache
	const int   kDynamicTriBudget = 2048;   // triangles per tick from moving meshes
	const PxU32 kTriBatch         = 512;

	const PxU32 kCollideWords = RHG_STATIC | RHG_DYNAMIC | RHG_RAGDOLL;

	inline ClothVec3 cv(const PxVec3& v, const PxVec3& o) { return ClothVec3(v.x - o.x, v.y - o.y, v.z - o.z); }
	inline ClothVec3 cvDir(const PxVec3& v)              { return ClothVec3(v.x, v.y, v.z); }

	struct Ctx
	{
		PxVec3            origin;     // subtracted from every point
		PxBounds3         query;      // world box triangles are fetched for
		ClothColliderSet* out;
		uint32_t          motion;
		int*              triBudget;
	};

	void appendTriangles(const PxTriangle& tri, Ctx& c)
	{
		if (*c.triBudget <= 0)
			return;
		if (c.out->addTri(cv(tri.verts[0], c.origin), cv(tri.verts[1], c.origin), cv(tri.verts[2], c.origin), c.motion))
			--*c.triBudget;
	}

	void appendShape(const PxShape& shape, const PxRigidActor& actor, Ctx& c)
	{
		const PxTransform pose = PxShapeExt::getGlobalPose(shape, actor);
		const PxBounds3   wb   = PxShapeExt::getWorldBounds(shape, actor);
		const ClothVec3   lo   = cv(wb.minimum, c.origin);
		const ClothVec3   hi   = cv(wb.maximum, c.origin);

		const PxBoxGeometry queryGeom(c.query.getExtents());
		const PxTransform   queryPose(c.query.getCenter());

		switch (shape.getGeometryType())
		{
		case PxGeometryType::eSPHERE:
		{
			PxSphereGeometry g;
			shape.getSphereGeometry(g);
			c.out->addSphere(cv(pose.p, c.origin), g.radius, c.motion);
			break;
		}
		case PxGeometryType::eCAPSULE:
		{
			// PhysX capsules run along the shape's local X.
			PxCapsuleGeometry g;
			shape.getCapsuleGeometry(g);
			const PxVec3 axis = pose.q.rotate(PxVec3(1.0f, 0.0f, 0.0f)) * g.halfHeight;
			c.out->addCapsule(cv(pose.p - axis, c.origin), cv(pose.p + axis, c.origin), g.radius, c.motion);
			break;
		}
		case PxGeometryType::eBOX:
		{
			PxBoxGeometry g;
			shape.getBoxGeometry(g);
			c.out->addBox(cv(pose.p, c.origin),
			              cvDir(pose.q.rotate(PxVec3(1, 0, 0))), cvDir(pose.q.rotate(PxVec3(0, 1, 0))),
			              cvDir(pose.q.rotate(PxVec3(0, 0, 1))),
			              ClothVec3(g.halfExtents.x, g.halfExtents.y, g.halfExtents.z), c.motion);
			break;
		}
		case PxGeometryType::ePLANE:
		{
			// The plane's normal is the shape's local X.
			const PxVec3 n = pose.q.rotate(PxVec3(1.0f, 0.0f, 0.0f));
			c.out->addPlane(cvDir(n), -n.dot(pose.p - c.origin));
			break;
		}
		case PxGeometryType::eCONVEXMESH:
		{
			PxConvexMeshGeometry g;
			shape.getConvexMeshGeometry(g);
			if (!g.convexMesh)
				break;

			// Hull planes are n.x + d = 0 in MESH space; the vertex transform
			// is pose * scale, so normals take the inverse-transpose of the
			// scale matrix.
			const PxMat33 m   = g.scale.toMat33();
			const PxMat33 nmx = m.getInverse().getTranspose();

			std::vector<ClothColliderSet::Plane> planes;
			const PxU32 np = g.convexMesh->getNbPolygons();
			planes.reserve(np);
			for (PxU32 i = 0; i < np; ++i)
			{
				PxHullPolygon poly;
				if (!g.convexMesh->getPolygonData(i, poly))
					continue;
				const PxVec3 nm(poly.mPlane[0], poly.mPlane[1], poly.mPlane[2]);
				const PxVec3 onPlane = nm * -poly.mPlane[3];   // nm is unit length
				PxVec3 nw = pose.q.rotate(nmx * nm);
				const float len = nw.magnitude();
				if (!(len > 1e-9f))
					continue;
				nw /= len;
				const PxVec3 pw = pose.transform(m * onPlane);
				planes.push_back(ClothColliderSet::Plane{ cvDir(nw), -nw.dot(pw - c.origin) });
			}
			c.out->addConvex(planes, lo, hi, c.motion);
			break;
		}
		case PxGeometryType::eTRIANGLEMESH:
		{
			PxTriangleMeshGeometry g;
			shape.getTriangleMeshGeometry(g);
			PxU32 results[kTriBatch];
			PxU32 start = 0;
			bool  overflow = false;
			do
			{
				const PxU32 n = PxMeshQuery::findOverlapTriangleMesh(queryGeom, queryPose, g, pose,
				                                                     results, kTriBatch, start, overflow);
				for (PxU32 k = 0; k < n && *c.triBudget > 0; ++k)
				{
					PxTriangle tri;
					PxMeshQuery::getTriangle(g, pose, results[k], tri);
					appendTriangles(tri, c);
				}
				start += n;
				if (n == 0) break;
			} while (overflow && *c.triBudget > 0);
			break;
		}
		case PxGeometryType::eHEIGHTFIELD:
		{
			PxHeightFieldGeometry g;
			shape.getHeightFieldGeometry(g);
			PxU32 results[kTriBatch];
			PxU32 start = 0;
			bool  overflow = false;
			do
			{
				const PxU32 n = PxMeshQuery::findOverlapHeightField(queryGeom, queryPose, g, pose,
				                                                    results, kTriBatch, start, overflow);
				for (PxU32 k = 0; k < n && *c.triBudget > 0; ++k)
				{
					PxTriangle tri;
					PxMeshQuery::getTriangle(g, pose, results[k], tri);
					appendTriangles(tri, c);
				}
				start += n;
				if (n == 0) break;
			} while (overflow && *c.triBudget > 0);
			break;
		}
		default:
			break;
		}
	}

	bool collidable(const PxShape& shape)
	{
		const PxShapeFlags f = shape.getFlags();
		return (f & PxShapeFlag::eSIMULATION_SHAPE) && !(f & PxShapeFlag::eTRIGGER_SHAPE);
	}

	// One overlap query over 'box', static OR dynamic actors.
	PxU32 query(PxScene* scene, const PxBounds3& box, bool statics, PxOverlapHit* hits)
	{
		PxOverlapBuffer buf(hits, kMaxHits);
		PxQueryFilterData fd(PxFilterData(kCollideWords, 0, 0, 0),
		                     (statics ? PxQueryFlag::eSTATIC : PxQueryFlag::eDYNAMIC) | PxQueryFlag::eNO_BLOCK);
		scene->overlap(PxBoxGeometry(box.getExtents()), PxTransform(box.getCenter()), buf, fd);
		return buf.getNbTouches();
	}

	// Copies the static cache's primitives that touch 'query' into 'out',
	// re-expressed relative to 'origin'.
	void appendCulled(const ClothColliderSet& src, const PxBounds3& query, const PxVec3& origin, ClothColliderSet& out)
	{
		const ClothVec3 o(origin.x, origin.y, origin.z);
		const ClothVec3 qlo(query.minimum.x, query.minimum.y, query.minimum.z);
		const ClothVec3 qhi(query.maximum.x, query.maximum.y, query.maximum.z);
		auto touches = [&](const ClothVec3& lo, const ClothVec3& hi) {
			return !(hi.x < qlo.x || lo.x > qhi.x || hi.y < qlo.y || lo.y > qhi.y || hi.z < qlo.z || lo.z > qhi.z);
		};

		for (const auto& s : src.spheres)
			if (touches(s.lo, s.hi)) out.addSphere(s.c - o, s.r);
		for (const auto& c : src.capsules)
			if (touches(c.lo, c.hi)) out.addCapsule(c.a - o, c.b - o, c.r);
		for (const auto& b : src.boxes)
			if (touches(b.lo, b.hi)) out.addBox(b.c - o, b.ax, b.ay, b.az, b.half);
		for (const auto& p : src.planes)
			out.addPlane(p.n, p.d + p.n.dot(o));
		for (const auto& cvx : src.convexes)
		{
			if (!touches(cvx.lo, cvx.hi))
				continue;
			std::vector<ClothColliderSet::Plane> pl(src.convexPlanes.begin() + cvx.firstPlane,
			                                        src.convexPlanes.begin() + cvx.firstPlane + cvx.planeCount);
			for (auto& p : pl) p.d += p.n.dot(o);
			out.addConvex(pl, cvx.lo - o, cvx.hi - o);
		}
		for (const auto& t : src.tris)
			if (touches(t.lo, t.hi)) out.addTri(t.a - o, t.b - o, t.c - o);
	}
}

void ClothPhysXCollider::gather(PxScene* scene, const irr::core::aabbox3df& worldBox, float margin,
                                const irr::core::vector3df& originIrr, ClothColliderSet& out,
                                const PxRigidActor* const* ignore, size_t ignoreCount)
{
	out.clear();
	m_motionBody.assign(1, nullptr);   // motion 0 = static
	m_lastDynamicShapes = 0;
	if (!scene)
	{
		m_cacheValid = false;
		return;
	}

	const PxVec3 origin(originIrr.X, originIrr.Y, originIrr.Z);
	const PxVec3 pad(margin, margin, margin);
	const PxBounds3 queryBox(PxVec3(worldBox.MinEdge.X, worldBox.MinEdge.Y, worldBox.MinEdge.Z) - pad,
	                         PxVec3(worldBox.MaxEdge.X, worldBox.MaxEdge.Y, worldBox.MaxEdge.Z) + pad);

	PxOverlapHit hits[kMaxHits];
	m_overflow = false;

	// --- static cache ----------------------------------------------------------
	if (!m_cacheValid || m_cacheScene != scene || ++m_cacheAge > kStaticRefreshTicks ||
	    !m_cacheBox.contains(queryBox.minimum) || !m_cacheBox.contains(queryBox.maximum))
	{
		m_static.clear();
		m_cacheBox = PxBounds3(queryBox.minimum - PxVec3(kCachePad), queryBox.maximum + PxVec3(kCachePad));

		int budget = kStaticTriBudget;
		Ctx c{ PxVec3(0.0f), m_cacheBox, &m_static, 0, &budget };
		const PxU32 n = query(scene, m_cacheBox, true, hits);
		for (PxU32 i = 0; i < n; ++i)
			if (hits[i].shape && hits[i].actor && collidable(*hits[i].shape))
				appendShape(*hits[i].shape, *hits[i].actor, c);

		if (n >= kMaxHits || budget <= 0)
		{
			m_overflow = true;
			spdlog::warn("ClothPhysX: static cache hit its limit ({} shapes, {} triangles); some world geometry ignored",
			             n, kStaticTriBudget - budget);
		}

		m_cacheValid = true;
		m_cacheScene = scene;
		m_cacheAge   = 0;
	}
	appendCulled(m_static, queryBox, origin, out);

	// --- dynamic shapes, every tick -------------------------------------------------
	int budget = kDynamicTriBudget;
	const PxU32 n = query(scene, queryBox, false, hits);
	if (n >= kMaxHits)
		m_overflow = true;

	const PxRigidActor* lastActor = nullptr;
	uint32_t motion = 0;
	for (PxU32 i = 0; i < n; ++i)
	{
		const PxShape*      shape = hits[i].shape;
		const PxRigidActor* actor = hits[i].actor;
		if (!shape || !actor || !collidable(*shape))
			continue;

		bool ignored = false;
		for (size_t k = 0; k < ignoreCount && !ignored; ++k)
			ignored = ignore[k] == actor;
		if (ignored)
			continue;

		// One Motion per body (a compound reports once per shape, adjacently).
		if (actor != lastActor)
		{
			lastActor = actor;
			motion = 0;
			if (const PxRigidBody* body = actor->is<PxRigidBody>())
			{
				const PxVec3 com = actor->getGlobalPose().transform(body->getCMassLocalPose().p);
				motion = out.addMotion(cvDir(body->getLinearVelocity()), cvDir(body->getAngularVelocity()),
				                       cv(com, origin));
				m_motionBody.push_back(const_cast<PxRigidBody*>(body));
			}
		}

		Ctx c{ origin, queryBox, &out, motion, &budget };
		appendShape(*shape, *actor, c);
		++m_lastDynamicShapes;
	}
}

bool ClothPhysXCollider::movingBodyNear(PxScene* scene, const irr::core::aabbox3df& worldBox, float margin,
                                        const PxRigidActor* const* ignore, size_t ignoreCount)
{
	if (!scene)
		return false;
	const PxVec3 pad(margin, margin, margin);
	const PxBounds3 box(PxVec3(worldBox.MinEdge.X, worldBox.MinEdge.Y, worldBox.MinEdge.Z) - pad,
	                    PxVec3(worldBox.MaxEdge.X, worldBox.MaxEdge.Y, worldBox.MaxEdge.Z) + pad);

	PxOverlapHit hits[kMaxHits];
	const PxU32 n = query(scene, box, false, hits);

	std::vector<std::pair<const PxRigidActor*, PxTransform>> seen;
	bool moving = false;
	for (PxU32 i = 0; i < n; ++i)
	{
		const PxRigidActor* actor = hits[i].actor;
		if (!actor || !hits[i].shape || !collidable(*hits[i].shape))
			continue;
		bool ignored = false;
		for (size_t k = 0; k < ignoreCount && !ignored; ++k)
			ignored = ignore[k] == actor;
		if (ignored)
			continue;
		const PxRigidBody* body = actor->is<PxRigidBody>();
		if (!body)
			continue;

		if (body->getRigidBodyFlags() & PxRigidBodyFlag::eKINEMATIC)
		{
			// No velocity to read: compare with where it was last time.
			const PxTransform pose = actor->getGlobalPose();
			bool same = false;
			for (const auto& s : m_kinematicSeen)
			{
				if (s.first == actor)
				{
					same = (s.second.p - pose.p).magnitudeSquared() < 1.0e-8f &&
					       PxAbs(s.second.q.dot(pose.q)) > 0.999999f;
					break;
				}
			}
			seen.emplace_back(actor, pose);
			if (!same)
				moving = true;
			continue;
		}

		const PxRigidDynamic* dyn = actor->is<PxRigidDynamic>();
		if (dyn && dyn->isSleeping())
			continue;
		if (body->getLinearVelocity().magnitudeSquared() > kWakeSpeed * kWakeSpeed ||
		    body->getAngularVelocity().magnitudeSquared() > kWakeSpeed * kWakeSpeed)
			moving = true;
	}
	m_kinematicSeen.swap(seen);
	return moving;
}
