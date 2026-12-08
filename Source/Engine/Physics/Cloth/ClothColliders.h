#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "ClothMath.h"

// ---------------------------------------------------------------------------
// What a cloth collides with, in the cloth's LOCAL coordinates
// (cloth_solver_plan.md section 3, Phase 2).
//
// Pure maths, like ClothSolver: ClothPhysXCollider fills one of these from the
// PhysX scene once per tick, the solver resolves against it every substep, and
// ClothTests builds them by hand to test the maths headless.
//
// VOLUMES (sphere, capsule, box, convex, plane) push a particle out along the
// signed-distance gradient until it is `radius` clear of the surface. A volume
// is assumed thick enough that a particle never crosses it in one substep.
//
// TRIANGLES are surfaces with no inside (the static world is triangle meshes),
// so they are resolved relative to where the particle WAS at the start of the
// substep: it stays on that side. A particle that crossed the triangle's plane
// inside the triangle during the substep is put back on its original side --
// that is the tunnelling guard for thin world surfaces, and why the solver
// needs no speed cap. Both faces collide (cloth can lie on a floor or press
// against a ceiling).
//
// FRICTION is positional (Macklin et al. 2014): after the push-out, the
// particle's tangential motion RELATIVE TO THE COLLIDER this substep is removed
// up to friction x push depth (stick), or scaled down past it (slide). Each
// primitive refers to a Motion so cloth can ride a moving prop.
// ---------------------------------------------------------------------------
struct ClothColliderSet
{
	// Velocity field of the body a primitive belongs to (index 0 = static).
	struct Motion
	{
		ClothVec3 linVel;   // units/s at the centre of mass
		ClothVec3 angVel;   // rad/s
		ClothVec3 com;      // centre of mass, LOCAL coordinates
	};

	struct Sphere  { ClothVec3 c; float r; ClothVec3 lo, hi; uint32_t motion; };
	struct Capsule { ClothVec3 a, b; float r; ClothVec3 lo, hi; uint32_t motion; };
	// Oriented box: unit axes, half extents along each.
	struct Box     { ClothVec3 c, ax, ay, az, half; ClothVec3 lo, hi; uint32_t motion; };
	// Convex hull as the planes in [firstPlane, firstPlane + planeCount).
	struct Convex  { uint32_t firstPlane, planeCount; ClothVec3 lo, hi; uint32_t motion; };
	// n.x + d = 0; outside where > 0. n is unit length.
	struct Plane   { ClothVec3 n; float d; };
	// n = unit normal of (b-a) x (c-a); either side collides.
	struct Tri     { ClothVec3 a, b, c, n; ClothVec3 lo, hi; uint32_t motion; };

	std::vector<Motion>  motions = std::vector<Motion>(1);   // [0] = static
	std::vector<Sphere>  spheres;
	std::vector<Capsule> capsules;
	std::vector<Box>     boxes;
	std::vector<Convex>  convexes;
	std::vector<Plane>   convexPlanes;   // shared storage for Convex
	std::vector<Plane>   planes;         // infinite ground planes (static)
	std::vector<Tri>     tris;

	void clear()
	{
		motions.assign(1, Motion());
		spheres.clear(); capsules.clear(); boxes.clear();
		convexes.clear(); convexPlanes.clear(); planes.clear(); tris.clear();
	}

	bool empty() const
	{
		return spheres.empty() && capsules.empty() && boxes.empty() &&
		       convexes.empty() && planes.empty() && tris.empty();
	}

	size_t primitiveCount() const
	{
		return spheres.size() + capsules.size() + boxes.size() + convexes.size() +
		       planes.size() + tris.size();
	}

	uint32_t addMotion(const ClothVec3& linVel, const ClothVec3& angVel, const ClothVec3& com)
	{
		motions.push_back(Motion{ linVel, angVel, com });
		return static_cast<uint32_t>(motions.size() - 1);
	}

	// The owner moved its local origin by +delta: shift everything by -delta.
	void translate(const ClothVec3& delta);

	// Convenience builders (tests, and anything placing colliders by hand).
	// Bounds are computed here; motion defaults to static.
	void addSphere(const ClothVec3& c, float r, uint32_t motion = 0);
	void addCapsule(const ClothVec3& a, const ClothVec3& b, float r, uint32_t motion = 0);
	void addBox(const ClothVec3& c, const ClothVec3& ax, const ClothVec3& ay, const ClothVec3& az,
	            const ClothVec3& half, uint32_t motion = 0);
	void addPlane(const ClothVec3& n, float d);
	// False (and nothing added) for a degenerate triangle.
	bool addTri(const ClothVec3& a, const ClothVec3& b, const ClothVec3& c, uint32_t motion = 0);
	// Planes must enclose a bounded volume; lo/hi are its bounds.
	void addConvex(const std::vector<Plane>& planes, const ClothVec3& lo, const ClothVec3& hi,
	               uint32_t motion = 0);
};

// Resolves every free particle (invMass != 0) against 'set'. x = positions
// after this substep's constraints, prev = positions at the start of the
// substep, h = substep length (s). Returns the number of particles touching
// something.
//
// motionLin / motionAng (optional, sized set.motions.size()): ACCUMULATE the
// impulse the cloth puts on each moving body -- minus the momentum each
// collision correction gave a particle (push and friction), linear and about
// the body's centre of mass. Index 0 (static) is never written.
int clothResolveCollisions(const ClothColliderSet& set, ClothVec3* x, const ClothVec3* prev,
                           const float* invMass, size_t n, float radius, float friction, float h,
                           ClothVec3* motionLin = nullptr, ClothVec3* motionAng = nullptr);

// Signed distance from p to the set's nearest VOLUME surface (negative inside).
// Triangles are skipped (no inside). For tests and debugging.
float clothVolumeDistance(const ClothColliderSet& set, const ClothVec3& p);
