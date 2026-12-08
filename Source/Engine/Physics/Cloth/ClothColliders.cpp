#include "ClothColliders.h"

// No std::max/std::min: windows.h macros (no NOMINMAX in this project).

namespace
{
	inline float clamp01(float t) { return t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t); }

	inline bool nearBox(const ClothVec3& p, const ClothVec3& lo, const ClothVec3& hi, float r)
	{
		return p.x >= lo.x - r && p.x <= hi.x + r &&
		       p.y >= lo.y - r && p.y <= hi.y + r &&
		       p.z >= lo.z - r && p.z <= hi.z + r;
	}

	ClothVec3 vmin(const ClothVec3& a, const ClothVec3& b)
	{
		return ClothVec3(a.x < b.x ? a.x : b.x, a.y < b.y ? a.y : b.y, a.z < b.z ? a.z : b.z);
	}
	ClothVec3 vmax(const ClothVec3& a, const ClothVec3& b)
	{
		return ClothVec3(a.x > b.x ? a.x : b.x, a.y > b.y ? a.y : b.y, a.z > b.z ? a.z : b.z);
	}

	// Ericson, Real-Time Collision Detection 5.1.5.
	ClothVec3 closestOnTriangle(const ClothVec3& p, const ClothVec3& a, const ClothVec3& b, const ClothVec3& c)
	{
		const ClothVec3 ab = b - a, ac = c - a, ap = p - a;
		const float d1 = ab.dot(ap), d2 = ac.dot(ap);
		if (d1 <= 0.0f && d2 <= 0.0f) return a;

		const ClothVec3 bp = p - b;
		const float d3 = ab.dot(bp), d4 = ac.dot(bp);
		if (d3 >= 0.0f && d4 <= d3) return b;

		const float vc = d1 * d4 - d3 * d2;
		if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
			return a + ab * (d1 / (d1 - d3));

		const ClothVec3 cp = p - c;
		const float d5 = ab.dot(cp), d6 = ac.dot(cp);
		if (d6 >= 0.0f && d5 <= d6) return c;

		const float vb = d5 * d2 - d1 * d6;
		if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
			return a + ac * (d2 / (d2 - d6));

		const float va = d3 * d6 - d5 * d4;
		if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f)
			return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));

		const float denom = 1.0f / (va + vb + vc);
		return a + ab * (vb * denom) + ac * (vc * denom);
	}

	// Is q (on the triangle's plane) inside the triangle?
	bool insideTriangle(const ClothVec3& q, const ClothColliderSet::Tri& t)
	{
		const ClothVec3 c0 = (t.b - t.a).cross(q - t.a);
		const ClothVec3 c1 = (t.c - t.b).cross(q - t.b);
		const ClothVec3 c2 = (t.a - t.c).cross(q - t.c);
		return c0.dot(t.n) >= 0.0f && c1.dot(t.n) >= 0.0f && c2.dot(t.n) >= 0.0f;
	}

	// --- volume signed distances (negative inside); n = outward unit gradient ---

	float sdSphere(const ClothColliderSet::Sphere& s, const ClothVec3& p, ClothVec3& n)
	{
		const ClothVec3 d = p - s.c;
		const float len = d.length();
		n = len > 1e-9f ? d * (1.0f / len) : ClothVec3(0.0f, 1.0f, 0.0f);
		return len - s.r;
	}

	float sdCapsule(const ClothColliderSet::Capsule& c, const ClothVec3& p, ClothVec3& n)
	{
		const ClothVec3 ab = c.b - c.a;
		const float len2 = ab.lengthSq();
		const float t = len2 > 1e-12f ? clamp01((p - c.a).dot(ab) / len2) : 0.0f;
		const ClothVec3 d = p - (c.a + ab * t);
		const float len = d.length();
		n = len > 1e-9f ? d * (1.0f / len) : ClothVec3(0.0f, 1.0f, 0.0f);
		return len - c.r;
	}

	// 'from' (optional): where the particle was at the start of the substep.
	// Deep inside, the face of least penetration flips between faces near an
	// edge -- a particle pulled into a box corner by the constraints popped
	// out of the SIDE one substep and the TOP the next, and those jumps are
	// velocity. Inside, the face is chosen from 'from': out the way it came.
	float sdBox(const ClothColliderSet::Box& b, const ClothVec3& p, ClothVec3& n, const ClothVec3* from = nullptr)
	{
		const ClothVec3 d = p - b.c;
		const float q[3]  = { d.dot(b.ax), d.dot(b.ay), d.dot(b.az) };
		const float hh[3] = { b.half.x, b.half.y, b.half.z };
		const ClothVec3* axes[3] = { &b.ax, &b.ay, &b.az };

		float out[3];
		bool outside = false;
		for (int k = 0; k < 3; ++k)
		{
			out[k] = (q[k] < 0.0f ? -q[k] : q[k]) - hh[k];
			if (out[k] > 0.0f) outside = true;
		}

		if (outside)
		{
			ClothVec3 g;
			float len2 = 0.0f;
			for (int k = 0; k < 3; ++k)
			{
				if (out[k] > 0.0f)
				{
					const float s = q[k] < 0.0f ? -out[k] : out[k];
					g += *axes[k] * s;
					len2 += out[k] * out[k];
				}
			}
			const float len = std::sqrt(len2);
			n = g * (1.0f / len);
			return len;
		}

		// Inside: out along the face of least penetration -- judged where the
		// particle came from, when known.
		float pick[3] = { out[0], out[1], out[2] };
		float side[3] = { q[0], q[1], q[2] };
		if (from)
		{
			const ClothVec3 d0 = *from - b.c;
			const float q0[3] = { d0.dot(b.ax), d0.dot(b.ay), d0.dot(b.az) };
			for (int j = 0; j < 3; ++j)
			{
				pick[j] = (q0[j] < 0.0f ? -q0[j] : q0[j]) - hh[j];
				side[j] = q0[j];
			}
		}
		int k = 0;
		if (pick[1] > pick[k]) k = 1;
		if (pick[2] > pick[k]) k = 2;
		const float sgn = side[k] < 0.0f ? -1.0f : 1.0f;
		n = *axes[k] * sgn;
		// Signed distance of p to that face (negative: p is inside).
		return q[k] * sgn - hh[k];
	}

	// Max over the planes: exact over faces and inside, a slight under-estimate
	// of the distance near edges/corners outside -- which only pushes cloth a
	// touch further than needed there.
	float sdConvex(const ClothColliderSet& set, const ClothColliderSet::Convex& c, const ClothVec3& p, ClothVec3& n,
	               const ClothVec3* from = nullptr)
	{
		float best = -3.0e38f;
		n = ClothVec3(0.0f, 1.0f, 0.0f);
		for (uint32_t i = 0; i < c.planeCount; ++i)
		{
			const ClothColliderSet::Plane& pl = set.convexPlanes[c.firstPlane + i];
			const float d = pl.n.dot(p) + pl.d;
			if (d > best) { best = d; n = pl.n; }
		}
		// Inside: the plane chosen where the particle came from (see sdBox).
		if (best < 0.0f && from && c.planeCount > 0)
		{
			float best0 = -3.0e38f;
			uint32_t bi = 0;
			for (uint32_t i = 0; i < c.planeCount; ++i)
			{
				const ClothColliderSet::Plane& pl = set.convexPlanes[c.firstPlane + i];
				const float d0 = pl.n.dot(*from) + pl.d;
				if (d0 > best0) { best0 = d0; bi = i; }
			}
			const ClothColliderSet::Plane& pl = set.convexPlanes[c.firstPlane + bi];
			n = pl.n;
			best = pl.n.dot(p) + pl.d;
		}
		return best;
	}

	ClothVec3 pointVelocity(const ClothColliderSet& set, uint32_t motion, const ClothVec3& p)
	{
		if (motion == 0 || motion >= set.motions.size())
			return ClothVec3();
		const ClothColliderSet::Motion& m = set.motions[motion];
		return m.linVel + m.angVel.cross(p - m.com);
	}

	struct Contact
	{
		float     depth = 0.0f;   // total push this substep
		ClothVec3 n;              // normal of the deepest push
		float     best  = 0.0f;
		uint32_t  motion = 0;

		void add(float push, const ClothVec3& nrm, uint32_t m)
		{
			depth += push;
			if (push > best) { best = push; n = nrm; motion = m; }
		}
	};

	inline void pushVolume(float d, const ClothVec3& n, float radius, uint32_t motion, ClothVec3& p, Contact& c)
	{
		if (d >= radius)
			return;
		const float push = radius - d;
		p += n * push;
		c.add(push, n, motion);
	}
}

// --- builders -----------------------------------------------------------------

void ClothColliderSet::addSphere(const ClothVec3& c, float r, uint32_t motion)
{
	const ClothVec3 e(r, r, r);
	spheres.push_back(Sphere{ c, r, c - e, c + e, motion });
}

void ClothColliderSet::addCapsule(const ClothVec3& a, const ClothVec3& b, float r, uint32_t motion)
{
	const ClothVec3 e(r, r, r);
	capsules.push_back(Capsule{ a, b, r, vmin(a, b) - e, vmax(a, b) + e, motion });
}

void ClothColliderSet::addBox(const ClothVec3& c, const ClothVec3& ax, const ClothVec3& ay, const ClothVec3& az,
                              const ClothVec3& half, uint32_t motion)
{
	// World-axis extent of an oriented box: sum of |axis component| * half.
	const ClothVec3 e(
		std::fabs(ax.x) * half.x + std::fabs(ay.x) * half.y + std::fabs(az.x) * half.z,
		std::fabs(ax.y) * half.x + std::fabs(ay.y) * half.y + std::fabs(az.y) * half.z,
		std::fabs(ax.z) * half.x + std::fabs(ay.z) * half.y + std::fabs(az.z) * half.z);
	boxes.push_back(Box{ c, ax, ay, az, half, c - e, c + e, motion });
}

void ClothColliderSet::addPlane(const ClothVec3& n, float d)
{
	planes.push_back(Plane{ n, d });
}

bool ClothColliderSet::addTri(const ClothVec3& a, const ClothVec3& b, const ClothVec3& c, uint32_t motion)
{
	ClothVec3 n = (b - a).cross(c - a);
	const float len = n.length();
	if (!(len > 1e-10f))
		return false;
	n *= 1.0f / len;
	tris.push_back(Tri{ a, b, c, n, vmin(vmin(a, b), c), vmax(vmax(a, b), c), motion });
	return true;
}

void ClothColliderSet::addConvex(const std::vector<Plane>& pl, const ClothVec3& lo, const ClothVec3& hi, uint32_t motion)
{
	if (pl.empty())
		return;
	const uint32_t first = static_cast<uint32_t>(convexPlanes.size());
	convexPlanes.insert(convexPlanes.end(), pl.begin(), pl.end());
	convexes.push_back(Convex{ first, static_cast<uint32_t>(pl.size()), lo, hi, motion });
}

void ClothColliderSet::translate(const ClothVec3& d)
{
	for (auto& m : motions)  m.com -= d;
	for (auto& s : spheres)  { s.c -= d; s.lo -= d; s.hi -= d; }
	for (auto& c : capsules) { c.a -= d; c.b -= d; c.lo -= d; c.hi -= d; }
	for (auto& b : boxes)    { b.c -= d; b.lo -= d; b.hi -= d; }
	for (auto& c : convexes) { c.lo -= d; c.hi -= d; }
	// n.(x + d) + D = 0  ->  n.x + (D + n.d) = 0
	for (auto& p : convexPlanes) p.d += p.n.dot(d);
	for (auto& p : planes)       p.d += p.n.dot(d);
	for (auto& t : tris)     { t.a -= d; t.b -= d; t.c -= d; t.lo -= d; t.hi -= d; }
}

// --- resolve --------------------------------------------------------------------

int clothResolveCollisions(const ClothColliderSet& set, ClothVec3* x, const ClothVec3* prev,
                           const float* invMass, size_t count, float radius, float friction, float h,
                           ClothVec3* motionLin, ClothVec3* motionAng)
{
	if (set.empty())
		return 0;

	int contacts = 0;
	ClothVec3 n;

	for (size_t i = 0; i < count; ++i)
	{
		if (invMass[i] == 0.0f)
			continue;

		ClothVec3 p = x[i];
		const ClothVec3 p0 = prev[i];
		Contact c;

		for (const auto& s : set.spheres)
			if (nearBox(p, s.lo, s.hi, radius))
				pushVolume(sdSphere(s, p, n), n, radius, s.motion, p, c);

		for (const auto& cap : set.capsules)
			if (nearBox(p, cap.lo, cap.hi, radius))
				pushVolume(sdCapsule(cap, p, n), n, radius, cap.motion, p, c);

		for (const auto& b : set.boxes)
			if (nearBox(p, b.lo, b.hi, radius))
				pushVolume(sdBox(b, p, n, &p0), n, radius, b.motion, p, c);

		for (const auto& cv : set.convexes)
			if (nearBox(p, cv.lo, cv.hi, radius))
				pushVolume(sdConvex(set, cv, p, n, &p0), n, radius, cv.motion, p, c);

		for (const auto& pl : set.planes)
			pushVolume(pl.n.dot(p) + pl.d, pl.n, radius, 0, p, c);

		// Triangles: stay on the side the particle started the substep on.
		for (const auto& t : set.tris)
		{
			// Cull by the box swept from p0 to p (a fast particle may cross a
			// triangle whose box contains neither end point).
			const ClothVec3 lo = vmin(p0, p), hi = vmax(p0, p);
			if (hi.x < t.lo.x - radius || lo.x > t.hi.x + radius ||
			    hi.y < t.lo.y - radius || lo.y > t.hi.y + radius ||
			    hi.z < t.lo.z - radius || lo.z > t.hi.z + radius)
				continue;

			const float s0 = (p0 - t.a).dot(t.n);
			const float s1 = (p - t.a).dot(t.n);
			const float side = s0 >= 0.0f ? 1.0f : -1.0f;

			// Crossed the plane this substep, through the triangle: back to the
			// starting side, `radius` off the surface.
			if (s0 * s1 < 0.0f)
			{
				const ClothVec3 q = p0 + (p - p0) * (s0 / (s0 - s1));
				if (insideTriangle(q, t))
				{
					const float push = side * radius - s1;
					p += t.n * push;
					c.add(push * side, t.n * side, t.motion);
					continue;
				}
			}

			// Close to it on the original side: out to `radius`.
			if (s1 * side < radius)
			{
				const ClothVec3 cp = closestOnTriangle(p, t.a, t.b, t.c);
				ClothVec3 d = p - cp;
				float len = d.length();
				if (len >= radius)
					continue;
				// On (or numerically through) the face: push along the face
				// normal toward the starting side, not along a noisy d.
				ClothVec3 dir = (len > 1e-6f && d.dot(t.n) * side > 0.0f) ? d * (1.0f / len) : t.n * side;
				if (dir.dot(t.n) * side <= 0.0f)
				{
					dir = t.n * side;
					len = s1 * side;   // signed distance on the right side (may be < 0)
				}
				const float push = radius - len;
				p += dir * push;
				c.add(push, dir, t.motion);
			}
		}

		if (c.depth > 0.0f)
		{
			++contacts;

			// Positional friction relative to the collider's motion.
			if (friction > 0.0f)
			{
				const ClothVec3 vc = pointVelocity(set, c.motion, p);
				const ClothVec3 rel = (p - p0) - vc * h;
				const ClothVec3 tangential = rel - c.n * rel.dot(c.n);
				const float lt = tangential.length();
				if (lt > 1e-9f)
				{
					const float limit = friction * c.depth;
					p -= (lt <= limit) ? tangential : tangential * (limit / lt);
				}
			}

			// Newton's third law for the body behind the deepest contact:
			// the particle gained m * correction / h, the body loses it.
			if (motionLin && c.motion != 0 && c.motion < set.motions.size() && h > 0.0f)
			{
				const ClothVec3 j = (p - x[i]) * (-1.0f / (invMass[i] * h));
				motionLin[c.motion] += j;
				if (motionAng)
					motionAng[c.motion] += (p - set.motions[c.motion].com).cross(j);
			}
			x[i] = p;
		}
	}
	return contacts;
}

float clothVolumeDistance(const ClothColliderSet& set, const ClothVec3& p)
{
	float best = 3.0e38f;
	ClothVec3 n;
	for (const auto& s : set.spheres)    { const float d = sdSphere(s, p, n);        if (d < best) best = d; }
	for (const auto& c : set.capsules)   { const float d = sdCapsule(c, p, n);       if (d < best) best = d; }
	for (const auto& b : set.boxes)      { const float d = sdBox(b, p, n);           if (d < best) best = d; }
	for (const auto& c : set.convexes)   { const float d = sdConvex(set, c, p, n);   if (d < best) best = d; }
	for (const auto& pl : set.planes)    { const float d = pl.n.dot(p) + pl.d;       if (d < best) best = d; }
	return best;
}
