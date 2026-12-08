#include "ClothSolver.h"

#include <algorithm>
#include <functional>
#include <queue>
#include <unordered_map>
#include <utility>

// No std::max/std::min in this file: windows.h's max/min macros leak in
// through other headers in this project (no NOMINMAX). Plain comparisons.

void ClothSolver::clear()
{
	m_x.clear();
	m_prev.clear();
	m_v.clear();
	m_mass.clear();
	m_invMass.clear();
	m_pinFrom.clear();
	m_pinTarget.clear();
	m_rest.clear();
	m_pinImpulse.clear();
	m_contactLin.clear();
	m_contactAng.clear();
	m_dist.clear();
	m_tethers.clear();
	m_overstrained.clear();
	m_tris.clear();
	m_selfPairs.clear();
	m_selfX.clear();
	m_maxStretch = 1.0f;
	m_finite     = true;
}

uint32_t ClothSolver::addParticle(const ClothVec3& position, float mass)
{
	if (!(mass > 0.0f))
		mass = 1.0e-4f;

	m_x.push_back(position);
	m_prev.push_back(position);
	m_v.push_back(ClothVec3());
	m_mass.push_back(mass);
	m_invMass.push_back(1.0f / mass);
	m_pinFrom.push_back(position);
	m_pinTarget.push_back(position);
	m_rest.push_back(position);
	m_pinImpulse.push_back(ClothVec3());
	return static_cast<uint32_t>(m_x.size() - 1);
}

void ClothSolver::setPinned(uint32_t i, bool pinned)
{
	if (i >= m_x.size())
		return;

	m_invMass[i] = pinned ? 0.0f : 1.0f / m_mass[i];
	m_selfX.clear();   // which pairs can move changed: gather afresh
	m_v[i]       = ClothVec3();
	m_pinFrom[i] = m_x[i];
	m_pinTarget[i] = m_x[i];
}

void ClothSolver::setMass(uint32_t i, float mass)
{
	if (i >= m_x.size())
		return;
	if (!(mass > 0.0f))
		mass = 1.0e-4f;
	m_mass[i] = mass;
	if (m_invMass[i] != 0.0f)
		m_invMass[i] = 1.0f / mass;
}

void ClothSolver::compact(const std::vector<char>& keep, std::vector<uint32_t>& remap)
{
	const size_t n = m_x.size();
	remap.assign(n, UINT32_MAX);
	size_t w = 0;
	for (size_t i = 0; i < n; ++i)
	{
		if (i >= keep.size() || !keep[i])
			continue;
		remap[i] = static_cast<uint32_t>(w);
		m_x[w]          = m_x[i];
		m_prev[w]       = m_prev[i];
		m_v[w]          = m_v[i];
		m_mass[w]       = m_mass[i];
		m_invMass[w]    = m_invMass[i];
		m_pinFrom[w]    = m_pinFrom[i];
		m_pinTarget[w]  = m_pinTarget[i];
		m_rest[w]       = m_rest[i];
		m_pinImpulse[w] = m_pinImpulse[i];
		++w;
	}
	m_x.resize(w);
	m_prev.resize(w);
	m_v.resize(w);
	m_mass.resize(w);
	m_invMass.resize(w);
	m_pinFrom.resize(w);
	m_pinTarget.resize(w);
	m_rest.resize(w);
	m_pinImpulse.resize(w);

	m_dist.clear();
	m_tethers.clear();
	m_overstrained.clear();
	m_tris.clear();
	m_selfPairs.clear();
	m_selfX.clear();
}

void ClothSolver::buildFromTriangles(const std::vector<uint32_t>& tris)
{
	m_rest = m_x;
	rebuildTopology(tris);
}

void ClothSolver::rebuildTopology(const std::vector<uint32_t>& tris)
{
	m_dist.clear();
	m_overstrained.clear();
	m_tris.clear();
	m_selfPairs.clear();
	m_selfX.clear();

	// edge key -> opposite vertex of the first triangle that used the edge.
	// A second triangle on the same edge turns it into a bend constraint
	// between the two opposite vertices. A third (non-manifold) is ignored.
	struct EdgeInfo { uint32_t opposite; int uses; };
	std::unordered_map<uint64_t, EdgeInfo> edges;
	edges.reserve(tris.size() * 2);

	auto restLength = [this](uint32_t a, uint32_t b) { return (m_rest[b] - m_rest[a]).length(); };

	const size_t n = m_x.size();
	for (size_t t = 0; t + 2 < tris.size(); t += 3)
	{
		const uint32_t v[3] = { tris[t], tris[t + 1], tris[t + 2] };
		if (v[0] >= n || v[1] >= n || v[2] >= n)
			continue;
		m_tris.insert(m_tris.end(), v, v + 3);

		for (int e = 0; e < 3; ++e)
		{
			uint32_t a = v[e];
			uint32_t b = v[(e + 1) % 3];
			const uint32_t opp = v[(e + 2) % 3];
			if (a > b) { const uint32_t s = a; a = b; b = s; }

			const uint64_t key = (static_cast<uint64_t>(a) << 32) | b;
			auto it = edges.find(key);
			if (it == edges.end())
			{
				edges.emplace(key, EdgeInfo{ opp, 1 });
				m_dist.push_back(Distance{ a, b, restLength(a, b), CK_STRETCH, 0 });
			}
			else if (it->second.uses == 1)
			{
				it->second.uses = 2;
				const uint32_t o = it->second.opposite;
				if (o != opp)
					m_dist.push_back(Distance{ o, opp, restLength(o, opp), CK_BEND, 0 });
			}
		}
	}

	rebuildPinData();
}

void ClothSolver::rebuildPinData()
{
	m_tethers.clear();

	const size_t n = m_x.size();
	if (n == 0)
		return;

	// Adjacency over stretch edges, weighted by rest length.
	std::vector<std::vector<std::pair<uint32_t, float>>> adj(n);
	for (const Distance& d : m_dist)
	{
		if (d.kind != CK_STRETCH)
			continue;
		adj[d.i].emplace_back(d.j, d.rest);
		adj[d.j].emplace_back(d.i, d.rest);
	}

	const float kInf = 3.0e38f;
	std::vector<float>    dist(n, kInf);
	std::vector<uint32_t> source(n, UINT32_MAX);   // nearest PIN; stays MAX in pinless islands

	typedef std::pair<float, uint32_t> QItem;
	std::priority_queue<QItem, std::vector<QItem>, std::greater<QItem>> queue;

	auto flood = [&]() {
		while (!queue.empty())
		{
			const QItem top = queue.top();
			queue.pop();
			if (top.first > dist[top.second])
				continue;

			for (const auto& edge : adj[top.second])
			{
				const float nd = top.first + edge.second;
				if (nd < dist[edge.first])
				{
					dist[edge.first]   = nd;
					source[edge.first] = source[top.second];
					queue.emplace(nd, edge.first);
				}
			}
		}
	};

	for (uint32_t i = 0; i < n; ++i)
	{
		if (m_invMass[i] == 0.0f)
		{
			dist[i]   = 0.0f;
			source[i] = i;
			queue.emplace(0.0f, i);
		}
	}
	flood();

	// Tethers: pinned islands only.
	for (uint32_t i = 0; i < n; ++i)
	{
		if (m_invMass[i] == 0.0f || source[i] == UINT32_MAX)
			continue;
		m_tethers.push_back(Tether{ i, source[i], dist[i] });
	}

	// Pinless islands still need a sane solve order: flood each one from its
	// lowest-index particle (source stays MAX, so no tethers come of it).
	// Their distances are offset past every pinned island's, which keeps
	// pinned cloth first; the order BETWEEN islands does not matter.
	float maxPinned = 0.0f;
	for (uint32_t i = 0; i < n; ++i)
		if (dist[i] < kInf && dist[i] > maxPinned)
			maxPinned = dist[i];

	float base = maxPinned + 1.0f;
	for (uint32_t i = 0; i < n; ++i)
	{
		if (dist[i] < kInf)
			continue;
		dist[i] = base;
		queue.emplace(base, i);
		flood();
		for (uint32_t k = 0; k < n; ++k)
			if (dist[k] < kInf && dist[k] > base)
				base = dist[k];
		base += 1.0f;
	}

	// Solve order: stretch before bend, each outward from the pins. See the
	// header -- the triangle order this replaces is a resonance.
	//
	// TIES are broken by a hash of the constraint's ends, NOT by insertion
	// order. On a grid many constraints share a distance (a whole column when
	// the pins are a column), and insertion order sweeps every such band the
	// same way, top to bottom: a directional bias that acts as a torque. A
	// sheet pinned along its left edge (flag on a pole) spun about the pole
	// FOREVER at 1.3 J -- 100% rigid rotation, damping balanced by the bias.
	auto key = [&dist](const Distance& c) { return dist[c.i] < dist[c.j] ? dist[c.i] : dist[c.j]; };
	auto tie = [](const Distance& c) {
		uint32_t h = c.i * 0x9E3779B1u ^ (c.j + 0x7F4A7C15u) * 0x85EBCA77u;
		h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
		return h;
	};
	std::sort(m_dist.begin(), m_dist.end(), [&key, &tie](const Distance& a, const Distance& b) {
		if (a.kind != b.kind)
			return a.kind < b.kind;
		const float ka = key(a), kb = key(b);
		if (ka != kb)
			return ka < kb;
		const uint32_t ta = tie(a), tb = tie(b);
		if (ta != tb)
			return ta < tb;
		return a.i != b.i ? a.i < b.i : a.j < b.j;   // total order: deterministic
	});
}

void ClothSolver::translate(const ClothVec3& delta)
{
	for (size_t i = 0; i < m_x.size(); ++i)
	{
		m_x[i]         -= delta;
		m_prev[i]      -= delta;
		m_pinFrom[i]   -= delta;
		m_pinTarget[i] -= delta;
	}
	for (ClothVec3& g : m_selfX)
		g -= delta;
}

void ClothSolver::step(float dtSeconds)
{
	const size_t n = m_x.size();
	if (n == 0 || !(dtSeconds > 0.0f))
		return;

	const int   substeps = m_params.substeps < 1 ? 1 : m_params.substeps;
	const float h        = dtSeconds / static_cast<float>(substeps);
	const float invH     = 1.0f / h;
	const float invH2    = invH * invH;

	// alpha~ = alpha / h^2, per kind.
	const float alphaStretch = m_params.stretchCompliance * invH2;
	const float alphaBend    = m_params.bendCompliance    * invH2;

	float damp = 1.0f - m_params.damping * h;
	if (damp < 0.0f) damp = 0.0f;
	if (damp > 1.0f) damp = 1.0f;

	const ClothVec3 gh = m_params.gravity * h;
	const float slack  = m_params.tetherSlack < 1.0f ? 1.0f : m_params.tetherSlack;

	for (size_t i = 0; i < n; ++i)
		if (m_invMass[i] == 0.0f)
			m_pinFrom[i] = m_x[i];

	// Coupling accumulators: summed over this step's substeps.
	for (ClothVec3& j : m_pinImpulse)
		j = ClothVec3();
	const size_t motions = m_colliders ? m_colliders->motions.size() : 0;
	m_contactLin.assign(motions, ClothVec3());
	m_contactAng.assign(motions, ClothVec3());

	if (m_params.selfCollision && !m_tris.empty())
	{
		predictSelfMotion(dtSeconds);
		if (!selfListValid())
			gatherSelfPairs(dtSeconds);
	}
	else
	{
		m_selfPairs.clear();
		m_selfX.clear();
	}

	for (int s = 0; s < substeps; ++s)
	{
		const float t = static_cast<float>(s + 1) / static_cast<float>(substeps);

		// --- predict ---------------------------------------------------------
		for (size_t i = 0; i < n; ++i)
		{
			m_prev[i] = m_x[i];
			if (m_invMass[i] == 0.0f)
			{
				m_x[i] = m_pinFrom[i] + (m_pinTarget[i] - m_pinFrom[i]) * t;
			}
			else
			{
				m_v[i] += gh;
				m_x[i] += m_v[i] * h;
			}
		}

		// --- distance constraints (one Gauss-Seidel pass) --------------------
		for (const Distance& c : m_dist)
		{
			const float wi = m_invMass[c.i];
			const float wj = m_invMass[c.j];
			const float alpha = (c.kind == CK_STRETCH) ? alphaStretch : alphaBend;
			const float wsum = wi + wj + alpha;
			if (wsum <= 0.0f)
				continue;

			ClothVec3 d = m_x[c.j] - m_x[c.i];
			const float len = d.length();
			if (len < 1.0e-9f)
				continue;

			// Lambda starts at 0 every substep (one iteration), so
			// dLambda = -C / (wi + wj + alpha~).
			const float dLambda = -(len - c.rest) / wsum;
			d *= dLambda / len;          // gradient wrt x_j is +n, wrt x_i is -n
			m_x[c.i] -= d * wi;
			m_x[c.j] += d * wj;

			// A pinned end takes the reaction to what the constraint did to
			// the free end: the free particle's momentum changed by +-d/h.
			if (wi == 0.0f && wj != 0.0f)
				m_pinImpulse[c.i] -= d * invH;
			else if (wj == 0.0f && wi != 0.0f)
				m_pinImpulse[c.j] += d * invH;
		}

		// --- tethers (inequality, anchor is kinematic) -------------------------
		if (m_params.tethers)
		{
			for (const Tether& tt : m_tethers)
			{
				const float maxLen = tt.geodesic * slack;
				ClothVec3 d = m_x[tt.particle] - m_x[tt.anchor];
				const float lenSq = d.lengthSq();
				if (lenSq <= maxLen * maxLen)
					continue;
				const float len = std::sqrt(lenSq);
				const ClothVec3 moved = m_x[tt.anchor] + d * (maxLen / len);
				// The tether's anchor is a pin: it takes the reaction.
				m_pinImpulse[tt.anchor] -= (moved - m_x[tt.particle]) * (m_mass[tt.particle] * invH);
				m_x[tt.particle] = moved;
			}
		}

		// --- self-collision -------------------------------------------------
		// After the distance constraints, before the world. Tried first in
		// the sweep (so inextensibility has the last word): 68 crossings over
		// a 32-segment crumple instead of 0, and the pile never settled.
		m_lastSelfContacts = m_selfPairs.empty() ? 0 : resolveSelf(h);

		// --- collisions (last, so nothing is left inside a surface) ------------
		if (m_colliders && !m_colliders->empty())
		{
			m_lastContacts = clothResolveCollisions(*m_colliders, m_x.data(), m_prev.data(),
			                                        m_invMass.data(), n, m_params.thickness,
			                                        m_params.friction, h,
			                                        m_contactLin.data(), m_contactAng.data());
		}
		else
		{
			m_lastContacts = 0;
		}

		// --- velocities ------------------------------------------------------
		for (size_t i = 0; i < n; ++i)
		{
			if (m_invMass[i] == 0.0f)
			{
				m_v[i] = ClothVec3();
				continue;
			}
			m_v[i] = (m_x[i] - m_prev[i]) * invH;
			m_v[i] *= damp;
		}
	}

	// --- bookkeeping -----------------------------------------------------------
	// Max stretch, and the tear test on the same ratio: an edge must stay over
	// the limit for tearTicks consecutive steps, so one violent substep (a
	// fast collision) never rips a sheet that would have recovered.
	m_overstrained.clear();
	const float tearAt    = m_params.tearStretch;
	const int   tearTicks = m_params.tearTicks < 1 ? 1 : (m_params.tearTicks > 250 ? 250 : m_params.tearTicks);
	float maxStretch = 1.0f;
	for (Distance& c : m_dist)
	{
		if (c.kind != CK_STRETCH || c.rest <= 0.0f)
			continue;
		const float r = (m_x[c.j] - m_x[c.i]).length() / c.rest;
		if (r > maxStretch)
			maxStretch = r;

		if (tearAt > 1.0f && r > tearAt)
		{
			if (c.strainTicks < 255)
				++c.strainTicks;
			if (c.strainTicks >= tearTicks)
			{
				m_overstrained.push_back(c.i);
				m_overstrained.push_back(c.j);
			}
		}
		else
		{
			c.strainTicks = 0;
		}
	}
	m_maxStretch = maxStretch;

	// One running sum instead of a branch per particle in the hot loops; a NaN
	// anywhere poisons it.
	float sum = 0.0f;
	for (size_t i = 0; i < n; ++i)
		sum += m_x[i].x + m_x[i].y + m_x[i].z;
	m_finite = std::isfinite(sum);
}

float ClothSolver::kineticEnergy() const
{
	float e = 0.0f;
	for (size_t i = 0; i < m_x.size(); ++i)
		if (m_invMass[i] != 0.0f)
			e += 0.5f * m_mass[i] * m_v[i].lengthSq();
	return e;
}

size_t ClothSolver::countKind(ConstraintKind k) const
{
	size_t c = 0;
	for (const Distance& d : m_dist)
		if (d.kind == k)
			++c;
	return c;
}

// --- self-collision -------------------------------------------------------------

namespace
{
	// Squared distance from p to triangle abc (Ericson, Real-Time Collision
	// Detection 5.1.5). Degenerate triangles fall back to the nearest corner.
	float pointTriangleDistSq(const ClothVec3& p, const ClothVec3& a, const ClothVec3& b, const ClothVec3& c)
	{
		const ClothVec3 ab = b - a, ac = c - a, ap = p - a;
		const float d1 = ab.dot(ap), d2 = ac.dot(ap);
		if (d1 <= 0.0f && d2 <= 0.0f)
			return ap.lengthSq();
		const ClothVec3 bp = p - b;
		const float d3 = ab.dot(bp), d4 = ac.dot(bp);
		if (d3 >= 0.0f && d4 <= d3)
			return bp.lengthSq();
		const float vc = d1 * d4 - d3 * d2;
		if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
			return (p - (a + ab * (d1 / (d1 - d3)))).lengthSq();
		const ClothVec3 cp = p - c;
		const float d5 = ab.dot(cp), d6 = ac.dot(cp);
		if (d6 >= 0.0f && d5 <= d6)
			return cp.lengthSq();
		const float vb = d5 * d2 - d1 * d6;
		if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
			return (p - (a + ac * (d2 / (d2 - d6)))).lengthSq();
		const float va = d3 * d6 - d5 * d4;
		if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f)
			return (p - (b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6))))).lengthSq();
		const float sum = va + vb + vc;
		if (!(sum > 1.0e-30f))
		{
			float m = ap.lengthSq();
			if (bp.lengthSq() < m) m = bp.lengthSq();
			if (cp.lengthSq() < m) m = cp.lengthSq();
			return m;
		}
		return (p - (a + ab * (vb / sum) + ac * (vc / sum))).lengthSq();
	}

	inline uint32_t cellHash(int x, int y, int z, uint32_t mask)
	{
		return (static_cast<uint32_t>(x) * 92837111u ^ static_cast<uint32_t>(y) * 689287499u ^
		        static_cast<uint32_t>(z) * 283923481u) & mask;
	}
	inline int cellOf(float v, float inv) { return static_cast<int>(std::floor(v * inv)); }
}

void ClothSolver::predictSelfMotion(float dt)
{
	const size_t n = m_x.size();
	// Where each particle is headed this step, in the frame of the cloth's
	// mean motion. Only RELATIVE motion closes a gap: a sheet falling at 4
	// units/s otherwise "travels" 7 cm a tick and gathers 300k pairs before
	// it touches anything. Predicted from the velocity alone (gravity is
	// common to every free particle; pins, which don't share it, get it as
	// margin below).
	m_disp.resize(n);
	ClothVec3 mean;
	for (size_t i = 0; i < n; ++i)
	{
		m_disp[i] = m_invMass[i] == 0.0f ? (m_pinTarget[i] - m_x[i]) : m_v[i] * dt;
		mean += m_disp[i];
	}
	mean *= 1.0f / static_cast<float>(n);
	for (size_t i = 0; i < n; ++i)
		m_disp[i] -= mean;

}

bool ClothSolver::selfListValid() const
{
	// The list holds every pair that was within th + margin + skin at the
	// gather. It still holds every pair that can come within th + margin by
	// the END of this step while no particle has drifted (relative to the
	// sheet) more than half the skin since then -- two particles' drifts add.
	const size_t n = m_x.size();
	if (m_selfX.size() != n || m_selfTh != m_params.selfThickness || n == 0)
		return false;
	ClothVec3 meanDrift;
	for (size_t i = 0; i < n; ++i)
		meanDrift += m_x[i] - m_selfX[i];
	meanDrift *= 1.0f / static_cast<float>(n);
	const float limit   = 0.5f * kSelfSkin * m_params.selfThickness;
	const float limitSq = limit * limit;
	for (size_t i = 0; i < n; ++i)
	{
		// Where it will be by the end of the step (1.5 x: prediction margin).
		const ClothVec3 d = (m_x[i] - m_selfX[i]) - meanDrift + m_disp[i] * 1.5f;
		if (d.lengthSq() > limitSq)
			return false;
	}
	return true;
}

void ClothSolver::gatherSelfPairs(float dt)
{
	m_selfPairs.clear();
	const size_t n = m_x.size();
	const size_t triCount = m_tris.size() / 3;
	m_selfX = m_x;
	m_selfTh = m_params.selfThickness;
	++m_selfGathers;
	if (n == 0 || triCount == 0)
		return;

	double edgeSum = 0.0;
	size_t edges = 0;
	for (const Distance& d : m_dist)
		if (d.kind == CK_STRETCH)
		{
			edgeSum += d.rest;
			++edges;
		}
	const float meanEdge = edges ? static_cast<float>(edgeSum / edges) : 0.0f;
	const float th = m_params.selfThickness > 1.0e-4f ? m_params.selfThickness : 1.0e-4f;

	const float gTerm  = 0.5f * m_params.gravity.length() * dt * dt;
	const float skin   = kSelfSkin * th;
	const float margin = 0.25f * th;
	const float band   = th + margin + skin;   // how near a pair must be able to get to be kept

	// A particle's path is sampled every half edge (so a sample is never more
	// than a quarter edge from any point of it). The hash cell is an edge PLUS
	// the band on both sides: a triangle's grown box then spans 2-3 cells a
	// side instead of 4-5 (with a one-edge cell at 48 segments the fixed band,
	// ~3.4 cm, was nearly a cell itself: ~100 lookups a triangle, most of a
	// 4 ms gather).
	const float sampleStep = edges ? 0.5f * meanEdge : 2.0f * th;
	const float cs  = (edges ? meanEdge : 4.0f * th) + 2.0f * band;
	const float inv = 1.0f / cs;

	// Particles into a dense hash (count, prefix-sum, fill). A slow particle
	// sits in one cell; a fast one is sampled along its predicted path every
	// half cell, so a triangle's query box finds it wherever it passes.
	const uint32_t tableSize = [n]() { uint32_t s = 64; while (s < 2 * n) s <<= 1; return s; }();
	const uint32_t mask = tableSize - 1;
	m_hashStart.assign(tableSize + 1, 0);

	auto forEachCell = [&](size_t i, auto&& fn) {
		const ClothVec3& x0 = m_x[i];
		const ClothVec3& d = m_disp[i];   // path relative to the sheet
		const float len = d.length();
		int steps = len > 0.0f ? static_cast<int>(std::ceil(len / sampleStep)) : 0;
		if (steps > 64) steps = 64;   // > 32 edges in a tick: sample sparser (the grow below then under-covers it)
		int lx = INT32_MIN, ly = 0, lz = 0;
		for (int k = 0; k <= steps; ++k)
		{
			const float t = steps ? static_cast<float>(k) / steps : 0.0f;
			const ClothVec3 p = x0 + d * t;
			const int cx = cellOf(p.x, inv), cy = cellOf(p.y, inv), cz = cellOf(p.z, inv);
			if (cx == lx && cy == ly && cz == lz)
				continue;
			lx = cx; ly = cy; lz = cz;
			fn(cellHash(cx, cy, cz, mask));
		}
	};

	for (size_t i = 0; i < n; ++i)
		forEachCell(i, [&](uint32_t h) { ++m_hashStart[h]; });
	for (uint32_t k = 1; k <= tableSize; ++k)
		m_hashStart[k] += m_hashStart[k - 1];
	m_hashItems.resize(m_hashStart[tableSize]);
	for (size_t i = 0; i < n; ++i)
		forEachCell(i, [&](uint32_t h) { m_hashItems[--m_hashStart[h]] = static_cast<uint32_t>(i); });

	// Each triangle queries the cells its SWEPT box touches (its corners now
	// and where they are headed), grown by the band, a margin, and half a cell
	// for the path sampling. A pair is kept when the particle can get within
	// the band of the triangle this step, judged by THEIR relative motion
	// (x 1.5 + a floor: the constraints bend paths the prediction can't see).
	m_seen.assign(n, UINT32_MAX);
	const float restBandSq = (2.0f * th) * (2.0f * th);
	for (uint32_t t = 0; t < triCount; ++t)
	{
		const uint32_t a = m_tris[t * 3], b = m_tris[t * 3 + 1], c = m_tris[t * 3 + 2];
		if (a == b || b == c || a == c)
			continue;
		const ClothVec3& xa = m_x[a];
		const ClothVec3& xb = m_x[b];
		const ClothVec3& xc = m_x[c];
		const ClothVec3 avg = (m_disp[a] + m_disp[b] + m_disp[c]) * (1.0f / 3.0f);
		float spread = (m_disp[a] - avg).lengthSq();
		const float sb = (m_disp[b] - avg).lengthSq(), sc = (m_disp[c] - avg).lengthSq();
		if (sb > spread) spread = sb;
		if (sc > spread) spread = sc;
		spread = std::sqrt(spread);
		const bool triPinned = m_invMass[a] == 0.0f || m_invMass[b] == 0.0f || m_invMass[c] == 0.0f;
		// Bounding sphere: a cheap reject before the exact distance.
		const ClothVec3 cen = (xa + xb + xc) * (1.0f / 3.0f);
		float rad = (xa - cen).lengthSq();
		const float rb = (xb - cen).lengthSq(), rc = (xc - cen).lengthSq();
		if (rb > rad) rad = rb;
		if (rc > rad) rad = rc;
		rad = std::sqrt(rad);

		ClothVec3 lo = xa, hi = xa;
		const ClothVec3 pts[5] = { xb, xc, xa + m_disp[a], xb + m_disp[b], xc + m_disp[c] };
		for (const ClothVec3& q : pts)
		{
			if (q.x < lo.x) lo.x = q.x; if (q.x > hi.x) hi.x = q.x;
			if (q.y < lo.y) lo.y = q.y; if (q.y > hi.y) hi.y = q.y;
			if (q.z < lo.z) lo.z = q.z; if (q.z > hi.z) hi.z = q.z;
		}
		const float grow = band + 0.5f * spread + 0.5f * sampleStep + (triPinned ? gTerm : 0.0f);
		const int x0 = cellOf(lo.x - grow, inv), x1 = cellOf(hi.x + grow, inv);
		const int y0 = cellOf(lo.y - grow, inv), y1 = cellOf(hi.y + grow, inv);
		const int z0 = cellOf(lo.z - grow, inv), z1 = cellOf(hi.z + grow, inv);

		for (int cx = x0; cx <= x1; ++cx)
			for (int cy = y0; cy <= y1; ++cy)
				for (int cz = z0; cz <= z1; ++cz)
				{
					const uint32_t h = cellHash(cx, cy, cz, mask);
					for (uint32_t k = m_hashStart[h]; k < m_hashStart[h + 1]; ++k)
					{
						const uint32_t p = m_hashItems[k];
						if (m_seen[p] == t)
							continue;
						m_seen[p] = t;
						if (p == a || p == b || p == c)
							continue;
						const bool pPinned = m_invMass[p] == 0.0f;
						if (pPinned && m_invMass[a] == 0.0f && m_invMass[b] == 0.0f && m_invMass[c] == 0.0f)
							continue;
						// Can they meet this step?
						const float rel   = (m_disp[p] - avg).length() + spread;
						const float reach = band + 1.5f * rel + ((pPinned != triPinned) ? gTerm : 0.0f);
						const float sphere = reach + rad;
						if ((m_x[p] - cen).lengthSq() > sphere * sphere)
							continue;
						if (pointTriangleDistSq(m_x[p], xa, xb, xc) > reach * reach)
							continue;
						// Already this close in the rest shape: a neighbour across
						// a fold, which the bend constraints own.
						if (pointTriangleDistSq(m_rest[p], m_rest[a], m_rest[b], m_rest[c]) < restBandSq)
							continue;
						m_selfPairs.push_back(SelfPair{ p, t, 0.0f, 0 });
					}
				}
	}
}

int ClothSolver::resolveSelf(float h)
{
	const float th      = m_params.selfThickness > 1.0e-4f ? m_params.selfThickness : 1.0e-4f;
	const float mu      = m_params.selfFriction > 0.0f ? m_params.selfFriction : 0.0f;
	const float recover = kSelfRecoverSpeed * h;
	const float tol     = -0.01f;   // barycentric slack: no crack along shared edges
	const float trackSq = (kSelfTrackBand * th) * (kSelfTrackBand * th);
	int contacts = 0;

	for (SelfPair& sp : m_selfPairs)
	{
		const uint32_t p = sp.p;
		const uint32_t a = m_tris[sp.t * 3], b = m_tris[sp.t * 3 + 1], c = m_tris[sp.t * 3 + 2];

		const ClothVec3 xa = m_x[a];
		const ClothVec3 e0 = m_x[b] - xa, e1 = m_x[c] - xa, ep = m_x[p] - xa;
		ClothVec3 nrm = e0.cross(e1);
		const float nl2 = nrm.lengthSq();
		if (nl2 < 1.0e-20f)
		{
			sp.side = 0;
			continue;
		}

		// Outside the tracking band (kSelfTrackBand x th), on either side:
		// nothing to push, and the side is forgotten -- it is read again from
		// the substep's start state when the particle comes back in, which is
		// just as reliable. Most pairs end here, before any division or root.
		// The band is wider than the thickness so a fast crossing (a coarse
		// sheet whipping on impact moves > th per substep) still lands inside
		// it with its side known: at 1 x th, 16 segments let 17 through.
		const float sdU = ep.dot(nrm);   // signed distance x |n|
		if (sdU * sdU >= trackSq * nl2)
		{
			sp.side = 0;
			continue;
		}

		// Over the triangle? (barycentrics of the projection)
		const float d00 = e0.dot(e0), d01 = e0.dot(e1), d11 = e1.dot(e1);
		const float den = d00 * d11 - d01 * d01;
		if (den < 1.0e-24f)
		{
			sp.side = 0;
			continue;
		}
		const float d20 = ep.dot(e0), d21 = ep.dot(e1);
		const float id = 1.0f / den;
		float bb = (d11 * d20 - d01 * d21) * id;
		float bc = (d00 * d21 - d01 * d20) * id;
		float ba = 1.0f - bb - bc;
		if (ba < tol || bb < tol || bc < tol)
		{
			sp.side = 0;   // off the triangle: its side is no longer known
			continue;
		}
		const float inl = 1.0f / std::sqrt(nl2);
		nrm *= inl;
		const float sd = sdU * inl;

		// The triangle at the substep's start (the last resolved state).
		const ClothVec3 pa = m_prev[a];
		ClothVec3 pn = (m_prev[b] - pa).cross(m_prev[c] - pa);
		const float pl = pn.length();
		pn = pl > 1.0e-10f ? pn * (1.0f / pl) : nrm;

		if (sp.side == 0)
		{
			// Just came in: which side was it on?
			const float psd = (m_prev[p] - pa).dot(pn);
			sp.side = psd >= 0.0f ? 1 : -1;
			sp.gap  = psd >= 0.0f ? psd : -psd;
		}
		else if (pn.dot(nrm) <= 0.0f)
		{
			// The triangle flipped over within the substep (collapsed while
			// whipping): its normal no longer means what the side was read
			// against. Pushing the particle to the remembered side would
			// throw it the whole way through -- the 48-segment crumple blew
			// up exactly so. Take the side it is on now.
			sp.side = sd >= 0.0f ? 1 : -1;
			sp.gap  = sd >= 0.0f ? sd : -sd;
			continue;
		}

		const float gap = sd * static_cast<float>(sp.side);
		// Never closer than last substep left it, recovering toward the full
		// thickness at kSelfRecoverSpeed (a deep first contact eases out).
		float target = (sp.gap > 0.0f ? sp.gap : 0.0f) + recover;
		if (target > th)
			target = th;
		if (gap >= target)
		{
			sp.gap = gap;
			continue;
		}

		// Clamp the weights onto the triangle (tol lets them dip below 0).
		if (ba < 0.0f) ba = 0.0f;
		if (bb < 0.0f) bb = 0.0f;
		if (bc < 0.0f) bc = 0.0f;
		const float bs = 1.0f / (ba + bb + bc);
		ba *= bs; bb *= bs; bc *= bs;

		const float wp = m_invMass[p], wa = m_invMass[a], wb = m_invMass[b], wc = m_invMass[c];
		const float wsum = wp + ba * ba * wa + bb * bb * wb + bc * bc * wc;
		if (wsum <= 0.0f)
			continue;

		const float depth = target - gap;   // > 0
		const float s = depth / wsum;
		const ClothVec3 dir = nrm * static_cast<float>(sp.side);
		m_x[p] += dir * (s * wp);
		m_x[a] -= dir * (s * ba * wa);
		m_x[b] -= dir * (s * bb * wb);
		m_x[c] -= dir * (s * bc * wc);
		sp.gap = target;
		++contacts;

		// Positional friction on the motion relative to the triangle this
		// substep: stick up to mu x the push, slide past it.
		if (mu > 0.0f)
		{
			ClothVec3 rel = (m_x[p] - m_prev[p]) - ((m_x[a] - m_prev[a]) * ba + (m_x[b] - m_prev[b]) * bb +
			                                        (m_x[c] - m_prev[c]) * bc);
			rel -= dir * rel.dot(dir);
			const float tl = rel.length();
			if (tl > 1.0e-9f)
			{
				const float limit = mu * depth;
				const float k = (tl <= limit ? 1.0f : limit / tl) / wsum;
				const ClothVec3 corr = rel * k;
				m_x[p] -= corr * wp;
				m_x[a] += corr * (ba * wa);
				m_x[b] += corr * (bb * wb);
				m_x[c] += corr * (bc * wc);
			}
		}
	}
	return contacts;
}
