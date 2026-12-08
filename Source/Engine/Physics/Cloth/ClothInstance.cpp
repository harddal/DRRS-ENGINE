#include "ClothInstance.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <unordered_map>

// No std::max/std::min: windows.h macros (no NOMINMAX in this project).

namespace
{
	ClothVec3 toCloth(const irr::core::vector3df& v) { return ClothVec3(v.X, v.Y, v.Z); }
	irr::core::vector3df toIrr(const ClothVec3& v) { return irr::core::vector3df(v.x, v.y, v.z); }

	// Closest point on triangle abc to p (Ericson, Real-Time Collision
	// Detection 5.1.5).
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

	// Segment o + t*d, t in [0,1], against triangle abc, both faces
	// (Moller-Trumbore). False if parallel or outside.
	//
	// The barycentric test is widened by kEdgeSlack: Moller-Trumbore is not
	// watertight, and exactly on a shared edge rounding can put the point just
	// outside BOTH triangles, letting the ray slip through the sheet. Defensive
	// -- not observed (tear/raycast_on_shared_edges_hits_once passes without
	// it). The price is that a ray on an edge can hit both triangles;
	// raycastAll merges those.
	bool segmentTriangle(const ClothVec3& o, const ClothVec3& d,
	                     const ClothVec3& a, const ClothVec3& b, const ClothVec3& c, float& t)
	{
		const float kEdgeSlack = 1.0e-4f;
		const ClothVec3 e1 = b - a, e2 = c - a;
		const ClothVec3 pv = d.cross(e2);
		const float det = e1.dot(pv);
		if (std::fabs(det) < 1.0e-12f)
			return false;
		const float inv = 1.0f / det;
		const ClothVec3 tv = o - a;
		const float u = tv.dot(pv) * inv;
		if (u < -kEdgeSlack || u > 1.0f + kEdgeSlack)
			return false;
		const ClothVec3 qv = tv.cross(e1);
		const float v = d.dot(qv) * inv;
		if (v < -kEdgeSlack || u + v > 1.0f + kEdgeSlack)
			return false;
		t = e2.dot(qv) * inv;
		return t >= 0.0f && t <= 1.0f;
	}

	// Squared distance between segments p1q1 and p2q2 (Ericson 5.1.9).
	float segmentSegmentDistSq(const ClothVec3& p1, const ClothVec3& q1, const ClothVec3& p2, const ClothVec3& q2)
	{
		const ClothVec3 d1 = q1 - p1, d2 = q2 - p2, r = p1 - p2;
		const float a = d1.dot(d1), e = d2.dot(d2), f = d2.dot(r);
		const float kEps = 1.0e-12f;
		auto clamp01 = [](float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); };
		float s, t;
		if (a <= kEps && e <= kEps)
			return r.lengthSq();
		if (a <= kEps)
		{
			s = 0.0f;
			t = clamp01(f / e);
		}
		else
		{
			const float c = d1.dot(r);
			if (e <= kEps)
			{
				t = 0.0f;
				s = clamp01(-c / a);
			}
			else
			{
				const float b = d1.dot(d2);
				const float denom = a * e - b * b;
				s = denom > kEps ? clamp01((b * f - c * e) / denom) : 0.0f;
				t = (b * s + f) / e;
				if (t < 0.0f)      { t = 0.0f; s = clamp01(-c / a); }
				else if (t > 1.0f) { t = 1.0f; s = clamp01((b - c) / a); }
			}
		}
		return ((p1 + d1 * s) - (p2 + d2 * t)).lengthSq();
	}

	uint32_t hash32(uint32_t x)
	{
		x ^= x >> 16; x *= 0x7feb352du;
		x ^= x >> 15; x *= 0x846ca68bu;
		x ^= x >> 16;
		return x;
	}

	// Barycentric coordinates of p's projection onto triangle abc's plane
	// (outside the triangle they go negative: extrapolation, used near it).
	void barycentric(const ClothVec3& p, const ClothVec3& a, const ClothVec3& b, const ClothVec3& c,
	                 float& l0, float& l1, float& l2)
	{
		const ClothVec3 v0 = b - a, v1 = c - a, v2 = p - a;
		const float d00 = v0.dot(v0), d01 = v0.dot(v1), d11 = v1.dot(v1);
		const float d20 = v2.dot(v0), d21 = v2.dot(v1);
		const float den = d00 * d11 - d01 * d01;
		if (std::fabs(den) < 1.0e-20f)
		{
			l0 = 1.0f; l1 = l2 = 0.0f;
			return;
		}
		l1 = (d11 * d20 - d01 * d21) / den;
		l2 = (d00 * d21 - d01 * d20) / den;
		l0 = 1.0f - l1 - l2;
	}

	// Segment pq (d = q - p, dd = |d|^2) within sqrt(r2) of triangle abc?
	// Bounding-sphere reject, then exact: crossing, or the nearest of the
	// segment's ends to the face and of the segment to each edge.
	bool segmentNearTriangle(const ClothVec3& p, const ClothVec3& q, const ClothVec3& d, float dd, float radius,
	                         const ClothVec3& a, const ClothVec3& b, const ClothVec3& c)
	{
		const ClothVec3 cen = (a + b + c) * (1.0f / 3.0f);
		float bound = (a - cen).lengthSq();
		if ((b - cen).lengthSq() > bound) bound = (b - cen).lengthSq();
		if ((c - cen).lengthSq() > bound) bound = (c - cen).lengthSq();
		bound = std::sqrt(bound) + radius;
		float s = dd > 0.0f ? (cen - p).dot(d) / dd : 0.0f;
		s = s < 0.0f ? 0.0f : (s > 1.0f ? 1.0f : s);
		if ((p + d * s - cen).lengthSq() > bound * bound)
			return false;

		float hitT;
		if (segmentTriangle(p, d, a, b, c, hitT))
			return true;
		const float r2 = radius * radius;
		if ((closestOnTriangle(p, a, b, c) - p).lengthSq() <= r2) return true;
		if ((closestOnTriangle(q, a, b, c) - q).lengthSq() <= r2) return true;
		if (segmentSegmentDistSq(p, q, a, b) <= r2) return true;
		if (segmentSegmentDistSq(p, q, b, c) <= r2) return true;
		return segmentSegmentDistSq(p, q, c, a) <= r2;
	}

	// Union-find with path halving.
	uint32_t findRoot(std::vector<uint32_t>& parent, uint32_t i)
	{
		while (parent[i] != i)
		{
			parent[i] = parent[parent[i]];
			i = parent[i];
		}
		return i;
	}
}

bool ClothInstance::buildGrid(const ClothGridDesc& desc)
{
	m_solver.clear();
	m_tris.clear();
	m_pinIndices.clear();
	m_pinRestWorld.clear();
	m_pinSlot.clear();
	m_pinCustom.clear();
	m_uv.clear();
	m_pinOffset.set(0.0f, 0.0f, 0.0f);
	for (auto& t : m_slotTransform)
		t.makeIdentity();
	m_doomed.clear();
	m_doomedList.clear();
	m_pieces.clear();
	m_tornTotal = 0;
	m_cutTotal = 0;
	m_splitTotal = 0;
	m_mask.reset();
	m_pendingHoles.clear();
	m_holeCount = 0;
	wake();
	++m_topologyVersion;
	++m_motionVersion;

	const int resU = desc.resU < 1 ? 1 : (desc.resU > 128 ? 128 : desc.resU);
	const int resV = desc.resV < 1 ? 1 : (desc.resV > 128 ? 128 : desc.resV);
	if (!(desc.width > 0.0f) || !(desc.height > 0.0f))
		return false;
	m_sheetW   = desc.width;
	m_sheetH   = desc.height;
	m_cellSize = desc.width / resU < desc.height / resV ? desc.width / resU : desc.height / resV;
	m_resolution = resU > resV ? resU : resV;

	irr::core::vector3df u = desc.axisU;
	irr::core::vector3df v = desc.axisV;
	u.normalize();
	v.normalize();

	const int cols = resU + 1;
	const int rows = resV + 1;

	// Positions are LOCAL to m_origin (the grid corner) from here on.
	m_origin = desc.origin;

	// Positions first; masses are filled in from triangle areas below, so
	// start every particle at a placeholder mass.
	std::vector<ClothVec3> pos;
	pos.reserve(static_cast<size_t>(cols) * rows);
	m_uv.reserve(static_cast<size_t>(cols) * rows);
	for (int r = 0; r < rows; ++r)
	{
		for (int c = 0; c < cols; ++c)
		{
			const float fu = static_cast<float>(c) / static_cast<float>(resU);
			const float fv = static_cast<float>(r) / static_cast<float>(resV);
			pos.push_back(toCloth(u * (desc.width * fu) + v * (desc.height * fv)));
			m_uv.emplace_back(fu, fv);
		}
	}

	auto idx = [cols](int r, int c) { return static_cast<uint32_t>(r * cols + c); };

	// Alternate the diagonal per quad (checkerboard). A single diagonal
	// direction makes the sheet stiffer one way than the other, and it shows:
	// a uniformly triangulated banner drapes visibly lopsided.
	m_tris.reserve(static_cast<size_t>(resU) * resV * 6);
	for (int r = 0; r < resV; ++r)
	{
		for (int c = 0; c < resU; ++c)
		{
			const uint32_t a = idx(r, c),     b = idx(r, c + 1);
			const uint32_t d = idx(r + 1, c), e = idx(r + 1, c + 1);
			if (((r + c) & 1) == 0)
			{
				m_tris.insert(m_tris.end(), { a, d, e });
				m_tris.insert(m_tris.end(), { a, e, b });
			}
			else
			{
				m_tris.insert(m_tris.end(), { a, d, b });
				m_tris.insert(m_tris.end(), { b, d, e });
			}
		}
	}

	// Mass: each triangle hands a third of (area * massPerArea) to each corner.
	std::vector<float> mass(pos.size(), 0.0f);
	const float density = desc.massPerArea > 0.0f ? desc.massPerArea : 0.25f;
	m_massPerArea = density;
	for (size_t t = 0; t + 2 < m_tris.size(); t += 3)
	{
		const ClothVec3& p0 = pos[m_tris[t]];
		const ClothVec3& p1 = pos[m_tris[t + 1]];
		const ClothVec3& p2 = pos[m_tris[t + 2]];
		const float area = 0.5f * (p1 - p0).cross(p2 - p0).length();
		const float share = area * density / 3.0f;
		mass[m_tris[t]]     += share;
		mass[m_tris[t + 1]] += share;
		mass[m_tris[t + 2]] += share;
	}

	for (size_t i = 0; i < pos.size(); ++i)
		m_solver.addParticle(pos[i], mass[i]);

	// Pins: the mode's set, then the hand-placed ones; each particle once.
	std::vector<char> isPin(pos.size(), 0);
	auto addPin = [&](uint32_t p, bool custom) {
		if (isPin[p])
			return;
		isPin[p] = 1;
		m_pinIndices.push_back(p);
		m_pinCustom.push_back(custom ? 1 : 0);
	};
	auto row    = [&](int r) { for (int c = 0; c < cols; ++c) addPin(idx(r, c), false); };
	auto column = [&](int c) { for (int r = 0; r < rows; ++r) addPin(idx(r, c), false); };

	switch (desc.pin)
	{
	case CPM_TOP_EDGE:     row(0); break;
	case CPM_TOP_CORNERS:  addPin(idx(0, 0), false); addPin(idx(0, resU), false); break;
	case CPM_LEFT_EDGE:    column(0); break;
	case CPM_FOUR_CORNERS:
		addPin(idx(0, 0), false);    addPin(idx(0, resU), false);
		addPin(idx(resV, 0), false); addPin(idx(resV, resU), false);
		break;
	case CPM_BOTTOM_EDGE:  row(resV); break;
	case CPM_SIDE_EDGES:   column(0); column(resU); break;
	case CPM_ALL_EDGES:    row(0); row(resV); column(0); column(resU); break;
	case CPM_NONE:
	default:
		break;
	}

	for (const irr::core::vector2df& uv : desc.customPins)
	{
		const float fu = uv.X < 0.0f ? 0.0f : (uv.X > 1.0f ? 1.0f : uv.X);
		const float fv = uv.Y < 0.0f ? 0.0f : (uv.Y > 1.0f ? 1.0f : uv.Y);
		addPin(idx(static_cast<int>(fv * resV + 0.5f), static_cast<int>(fu * resU + 0.5f)), true);
	}

	for (uint32_t p : m_pinIndices)
	{
		m_solver.setPinned(p, true);
		m_pinRestWorld.push_back(m_origin + irr::core::vector3df(pos[p].x, pos[p].y, pos[p].z));
		m_pinSlot.push_back(static_cast<uint8_t>(kSlotSelf));
	}

	// Builds stretch + bend from the triangles, then the tethers.
	m_solver.buildFromTriangles(m_tris);
	m_doomed.assign(m_tris.size() / 3, 0);

	// Break the symmetry. A perfectly flat sheet whose load lies in its own
	// plane (a flag pinned along a vertical edge) can never leave that plane:
	// every correction is in-plane, so it hangs as a rigid board instead of
	// folding down the pole. A tiny out-of-plane velocity per particle lets it
	// buckle the way real fabric does. Velocity, not position, so the built
	// shape stays exact; deterministic, so a level looks the same every load.
	const irr::core::vector3df nrm = u.crossProduct(v).normalize();
	const float seed = 1.0e-3f * (desc.width < desc.height ? desc.width : desc.height);   // units/s
	for (size_t i = 0; i < pos.size(); ++i)
	{
		const uint32_t h = static_cast<uint32_t>(i) * 2654435761u;
		const float r = static_cast<float>((h >> 8) & 0xFFFF) / 65535.0f * 2.0f - 1.0f;
		m_solver.setVelocity(static_cast<uint32_t>(i), toCloth(nrm * (seed * r)));
	}
	return true;
}

ClothGridDesc ClothInstance::gridFromDef(const ClothDef& def, const irr::core::matrix4& frame)
{
	irr::core::vector3df across(1.0f, 0.0f, 0.0f);
	irr::core::vector3df down = def.flat ? irr::core::vector3df(0.0f, 0.0f, 1.0f)
	                                     : irr::core::vector3df(0.0f, -1.0f, 0.0f);
	frame.rotateVect(across);
	frame.rotateVect(down);
	across.normalize();
	down.normalize();

	ClothGridDesc d;
	d.axisU       = across;
	d.axisV       = down;
	d.width       = def.width;
	d.height      = def.height;
	d.resU        = def.segmentsU;
	d.resV        = def.segmentsV;
	d.massPerArea = def.massPerArea;
	d.pin         = static_cast<ClothPinMode>(def.pin);
	for (const auto& p : ClothDef::parsePins(def.customPins))
		d.customPins.emplace_back(p.first, p.second);
	d.origin      = frame.getTranslation() - across * (def.width * 0.5f);
	return d;
}

void ClothInstance::updatePins()
{
	for (size_t k = 0; k < m_pinIndices.size(); ++k)
	{
		irr::core::vector3df w = m_pinRestWorld[k];
		m_slotTransform[m_pinSlot[k]].transformVect(w);
		const ClothVec3 target = toCloth(w + m_pinOffset - m_origin);
		// A pin sits exactly where its last step put it: any move is its
		// anchor (entity, body, follow offset) moving -- wake if asleep, and
		// either way full rate (LOD: slow motion under a moving pin was
		// measured to wreck the sheet, stretch 2.5 and 83 crossings).
		if ((m_solver.positions()[m_pinIndices[k]] - target).lengthSq() > kPinWake * kPinWake)
			wake();
		m_solver.setPinTarget(m_pinIndices[k], target);
	}
}

void ClothInstance::step(float dtSeconds)
{
	const auto t0 = std::chrono::steady_clock::now();

	updatePins();
	if (m_asleep)
	{
		const ClothVec3 g = m_solver.params().gravity;
		if (!m_doomedList.empty() || !m_pendingHoles.empty() || (g - m_sleepGravity).lengthSq() > 1.0e-8f)
			wake();
	}
	if (m_asleep)
	{
		m_lastStepMs = 0.0f;
		return;
	}

	m_solver.step(dtSeconds);
	++m_motionVersion;

	// Re-centre when the cloth has wandered (a free cloth falling, a pin
	// dragged across the level), so precision stays what it was at spawn.
	const auto& x = m_solver.positions();
	if (!x.empty())
	{
		ClothVec3 c;
		for (const ClothVec3& p : x)
			c += p;
		c *= 1.0f / static_cast<float>(x.size());
		if (c.lengthSq() > kRebaseDistance * kRebaseDistance && c.finite())
		{
			m_solver.translate(c);
			m_colliders.translate(c);
			m_origin += irr::core::vector3df(c.x, c.y, c.z);
		}
	}

	// Tearing, after the re-centre so split-off pieces inherit the new origin.
	if (m_tearable && !m_solver.overstrained().empty())
		splitOverstrained();
	if (!m_pendingHoles.empty())
		carve();
	if (!m_doomedList.empty())
		applyTears();

	updateSleep();

	const auto t1 = std::chrono::steady_clock::now();
	m_lastStepMs = std::chrono::duration<float, std::milli>(t1 - t0).count();
}

void ClothInstance::updateSleep()
{
	if (!m_sleepEnabled || !m_doomedList.empty() || !m_pendingHoles.empty())
	{
		m_quietTicks = 0;
		return;
	}
	// RMS speed over the free particles, not the max: a sheet resting on a
	// box corner keeps a few particles jittering there (measured up to 0.8
	// units/s), and that must not keep a whole curtain awake.
	const auto& v = m_solver.velocities();
	double sum = 0.0;
	size_t n = 0;
	for (uint32_t i = 0; i < v.size(); ++i)
	{
		if (m_solver.isPinned(i))
			continue;
		sum += v[i].lengthSq();
		++n;
	}
	const float rms = n ? static_cast<float>(std::sqrt(sum / static_cast<double>(n))) : 0.0f;
	m_quietTicks = rms < kSleepSpeed ? m_quietTicks + 1 : 0;
	if (m_quietTicks < kSleepTicks)
		return;

	// Asleep: dead still, so it wakes from rest rather than resuming a creep.
	for (uint32_t i = 0; i < v.size(); ++i)
		m_solver.setVelocity(i, ClothVec3());
	m_sleepGravity = m_solver.params().gravity;
	m_asleep = true;
}

int ClothInstance::releaseSlot(int slot)
{
	int released = 0;
	size_t keep = 0;
	for (size_t k = 0; k < m_pinIndices.size(); ++k)
	{
		if (m_pinSlot[k] == slot)
		{
			m_solver.setPinned(m_pinIndices[k], false);
			++released;
			continue;
		}
		m_pinIndices[keep]   = m_pinIndices[k];
		m_pinRestWorld[keep] = m_pinRestWorld[k];
		m_pinSlot[keep]      = m_pinSlot[k];
		m_pinCustom[keep]    = m_pinCustom[k];
		++keep;
	}
	m_pinIndices.resize(keep);
	m_pinRestWorld.resize(keep);
	m_pinSlot.resize(keep);
	m_pinCustom.resize(keep);

	if (released)
	{
		m_solver.rebuildPinData();   // tethers + solve order depend on the pins
		wake();
	}
	return released;
}

irr::core::aabbox3df ClothInstance::bounds() const
{
	const auto& x = m_solver.positions();
	if (x.empty())
		return irr::core::aabbox3df(0, 0, 0, 0, 0, 0);

	irr::core::aabbox3df box(x[0].x, x[0].y, x[0].z, x[0].x, x[0].y, x[0].z);
	for (const ClothVec3& p : x)
		box.addInternalPoint(p.x, p.y, p.z);
	box.MinEdge += m_origin;
	box.MaxEdge += m_origin;
	return box;
}

// --- tearing (Phase 4a) ---------------------------------------------------------

bool ClothInstance::buildFromPiece(const ClothPiece& piece, float massPerArea)
{
	m_solver.clear();
	m_tris.clear();
	m_pinIndices.clear();
	m_pinRestWorld.clear();
	m_pinSlot.clear();
	m_pinCustom.clear();
	m_uv.clear();
	m_pinOffset.set(0.0f, 0.0f, 0.0f);
	for (auto& t : m_slotTransform)
		t.makeIdentity();
	m_doomedList.clear();
	m_pieces.clear();
	m_tornTotal = 0;
	m_cutTotal = 0;
	m_splitTotal = 0;
	m_pendingHoles.clear();
	m_holeCount = 0;
	wake();
	++m_motionVersion;
	m_mask     = piece.mask;
	m_sheetW   = piece.sheetW;
	m_sheetH   = piece.sheetH;
	m_cellSize = piece.cellSize;
	m_resolution = piece.resolution;
	++m_topologyVersion;

	const size_t n = piece.x.size();
	if (n == 0 || piece.tris.size() < 3 || piece.v.size() != n || piece.rest.size() != n)
		return false;

	m_origin      = piece.origin;
	m_massPerArea = massPerArea > 0.0f ? massPerArea : 0.25f;
	m_tris        = piece.tris;
	m_uv          = piece.uv;
	m_uv.resize(n, irr::core::vector2df(0.0f, 0.0f));

	for (size_t i = 0; i < n; ++i)
		m_solver.addParticle(piece.x[i], 1.0f);
	m_solver.setRestPositions(piece.rest);
	recomputeMasses();
	m_solver.rebuildTopology(m_tris);
	for (size_t i = 0; i < n; ++i)
		m_solver.setVelocity(static_cast<uint32_t>(i), piece.v[i]);

	m_doomed.assign(m_tris.size() / 3, 0);
	return true;
}

void ClothInstance::recomputeMasses()
{
	const auto& rest = m_solver.restPositions();
	std::vector<float> mass(rest.size(), 0.0f);
	for (size_t t = 0; t + 2 < m_tris.size(); t += 3)
	{
		const ClothVec3& p0 = rest[m_tris[t]];
		const ClothVec3& p1 = rest[m_tris[t + 1]];
		const ClothVec3& p2 = rest[m_tris[t + 2]];
		const float share = 0.5f * (p1 - p0).cross(p2 - p0).length() * m_massPerArea / 3.0f;
		mass[m_tris[t]]     += share;
		mass[m_tris[t + 1]] += share;
		mass[m_tris[t + 2]] += share;
	}
	for (size_t i = 0; i < mass.size(); ++i)
		m_solver.setMass(static_cast<uint32_t>(i), mass[i]);
}

int ClothInstance::doomTriangle(uint32_t tri)
{
	if (!m_tearable || tri >= m_doomed.size() || m_doomed[tri])
		return 0;
	wake();
	m_doomed[tri] = 1;
	m_doomedList.push_back(tri);
	return 1;
}

int ClothInstance::doomSphere(const irr::core::vector3df& centre, float radius)
{
	if (!m_tearable || !(radius > 0.0f))
		return 0;
	const ClothVec3 c = toCloth(centre - m_origin);
	const float r2 = radius * radius;
	const auto& x = m_solver.positions();
	int n = 0;
	for (uint32_t t = 0; t < m_doomed.size(); ++t)
	{
		if (m_doomed[t])
			continue;
		const ClothVec3 q = closestOnTriangle(c, x[m_tris[3 * t]], x[m_tris[3 * t + 1]], x[m_tris[3 * t + 2]]);
		if ((q - c).lengthSq() <= r2)
			n += doomTriangle(t);
	}
	return n;
}

int ClothInstance::doomCapsule(const irr::core::vector3df& from, const irr::core::vector3df& to, float radius)
{
	if (!m_tearable || !(radius > 0.0f) || m_tris.empty())
		return 0;

	irr::core::aabbox3df box = bounds();
	box.MinEdge -= irr::core::vector3df(radius, radius, radius);
	box.MaxEdge += irr::core::vector3df(radius, radius, radius);
	if (!box.intersectsWithLine(irr::core::line3df(from, to)))
		return 0;

	const ClothVec3 p = toCloth(from - m_origin);
	const ClothVec3 q = toCloth(to - m_origin);
	const ClothVec3 d = q - p;
	const float dd = d.lengthSq();
	const float r2 = radius * radius;
	const auto& x = m_solver.positions();

	int n = 0;
	for (uint32_t t = 0; t < m_doomed.size(); ++t)
	{
		if (m_doomed[t])
			continue;
		const ClothVec3& a = x[m_tris[3 * t]];
		const ClothVec3& b = x[m_tris[3 * t + 1]];
		const ClothVec3& c = x[m_tris[3 * t + 2]];

		// Cheap reject: the triangle's bounding sphere against the segment.
		const ClothVec3 cen = (a + b + c) * (1.0f / 3.0f);
		float bound = (a - cen).lengthSq();
		if ((b - cen).lengthSq() > bound) bound = (b - cen).lengthSq();
		if ((c - cen).lengthSq() > bound) bound = (c - cen).lengthSq();
		bound = std::sqrt(bound) + radius;
		float s = dd > 0.0f ? (cen - p).dot(d) / dd : 0.0f;
		s = s < 0.0f ? 0.0f : (s > 1.0f ? 1.0f : s);
		if ((p + d * s - cen).lengthSq() > bound * bound)
			continue;

		// Exact segment-triangle distance: zero if it crosses, else the
		// nearest of its ends to the face and of the segment to each edge.
		float hitT;
		bool close = segmentTriangle(p, d, a, b, c, hitT);
		if (!close)
		{
			float best = (closestOnTriangle(p, a, b, c) - p).lengthSq();
			const float dq = (closestOnTriangle(q, a, b, c) - q).lengthSq();
			if (dq < best) best = dq;
			const float e0 = segmentSegmentDistSq(p, q, a, b);
			if (e0 < best) best = e0;
			const float e1 = segmentSegmentDistSq(p, q, b, c);
			if (e1 < best) best = e1;
			const float e2 = segmentSegmentDistSq(p, q, c, a);
			if (e2 < best) best = e2;
			close = best <= r2;
		}
		if (close)
			n += doomTriangle(t);
	}
	return n;
}

int ClothInstance::doomBlast(const irr::core::vector3df& centre, float radius, float coreFraction,
                             float chance, uint32_t seed)
{
	if (!m_tearable || !(radius > 0.0f))
		return 0;
	const ClothVec3 c = toCloth(centre - m_origin);
	const float core = radius * coreFraction;
	const auto& x = m_solver.positions();
	int n = 0;
	for (uint32_t t = 0; t < m_doomed.size(); ++t)
	{
		if (m_doomed[t])
			continue;
		const ClothVec3 q = closestOnTriangle(c, x[m_tris[3 * t]], x[m_tris[3 * t + 1]], x[m_tris[3 * t + 2]]);
		const float d = (q - c).length();
		if (d >= radius)
			continue;
		if (d > core)
		{
			const float f = 1.0f - d / radius;
			const float roll = static_cast<float>(hash32(seed ^ (t * 2654435761u)) & 0xFFFFFF) / 16777215.0f;
			if (roll >= chance * f * f)
				continue;
		}
		n += doomTriangle(t);
	}
	return n;
}

void ClothInstance::pushSphere(const irr::core::vector3df& centre, float radius, const irr::core::vector3df& dv)
{
	if (!(radius > 0.0f))
		return;
	wake();
	const ClothVec3 c = toCloth(centre - m_origin);
	const ClothVec3 kick = toCloth(dv);
	const auto& x = m_solver.positions();
	for (uint32_t i = 0; i < x.size(); ++i)
	{
		const float d = (x[i] - c).length();
		if (d < radius)
			m_solver.addVelocity(i, kick * (1.0f - d / radius));
	}
}

void ClothInstance::pushRadial(const irr::core::vector3df& centre, float radius, float speed)
{
	if (!(radius > 0.0f))
		return;
	wake();
	const ClothVec3 c = toCloth(centre - m_origin);
	const auto& x = m_solver.positions();

	// Pressure acts along the SURFACE NORMAL. A plain radial push from a blast
	// just in front of a sheet is almost all in-plane, which inextensible
	// fabric simply absorbs: measured, a 10 units/s blast left a banner
	// hanging still. Normals per particle, area-weighted, only near the blast.
	std::vector<ClothVec3> nrm(x.size());
	const float r2 = radius * radius;
	for (size_t t = 0; t + 2 < m_tris.size(); t += 3)
	{
		const uint32_t a = m_tris[t], b = m_tris[t + 1], e = m_tris[t + 2];
		if ((x[a] - c).lengthSq() >= r2 && (x[b] - c).lengthSq() >= r2 && (x[e] - c).lengthSq() >= r2)
			continue;
		const ClothVec3 fn = (x[b] - x[a]).cross(x[e] - x[a]);
		nrm[a] += fn; nrm[b] += fn; nrm[e] += fn;
	}

	for (uint32_t i = 0; i < x.size(); ++i)
	{
		const ClothVec3 off = x[i] - c;
		const float d = off.length();
		if (d >= radius)
			continue;
		// Away from the blast: the normal flipped to the far side, plus a
		// little of the radial direction so edge-on cloth still moves. Dead
		// centre: straight up rather than a NaN direction.
		const ClothVec3 radial = d > 1.0e-4f ? off * (1.0f / d) : ClothVec3(0.0f, 1.0f, 0.0f);
		ClothVec3 dir = radial * 0.3f;
		const float nl = nrm[i].length();
		if (nl > 1.0e-12f)
		{
			ClothVec3 n = nrm[i] * (1.0f / nl);
			if (n.dot(off) < 0.0f)
				n = -n;
			dir += n;
		}
		const float len = dir.length();
		dir = len > 1.0e-6f ? dir * (1.0f / len) : radial;
		m_solver.addVelocity(i, dir * (speed * (1.0f - d / radius)));
	}
}

bool ClothInstance::raycast(const irr::core::vector3df& from, const irr::core::vector3df& to, RayHit& out) const
{
	std::vector<RayHit> hits;
	if (raycastAll(from, to, hits, 1) == 0)
		return false;
	out = hits.front();
	return true;
}

size_t ClothInstance::raycastAll(const irr::core::vector3df& from, const irr::core::vector3df& to,
                                 std::vector<RayHit>& out, size_t maxHits) const
{
	out.clear();
	if (maxHits == 0 || m_tris.empty())
		return 0;

	// Reject on the bounds first: most shots miss most cloth.
	irr::core::aabbox3df box = bounds();
	const float pad = m_solver.params().thickness + 1.0e-3f;
	box.MinEdge -= irr::core::vector3df(pad, pad, pad);
	box.MaxEdge += irr::core::vector3df(pad, pad, pad);
	if (!box.intersectsWithLine(irr::core::line3df(from, to)))
		return 0;

	const ClothVec3 o = toCloth(from - m_origin);
	const ClothVec3 d = toCloth(to - from);
	const auto& x = m_solver.positions();

	for (uint32_t t = 0; t < m_doomed.size(); ++t)
	{
		if (m_doomed[t])
			continue;   // already a hole, just not cut yet
		const ClothVec3& a = x[m_tris[3 * t]];
		const ClothVec3& b = x[m_tris[3 * t + 1]];
		const ClothVec3& c = x[m_tris[3 * t + 2]];
		float s;
		if (!segmentTriangle(o, d, a, b, c, s))
			continue;
		if (m_mask)
		{
			// Through a painted hole (one too small to have been carved out
			// of this triangle, or the frayed rim of one): no hit.
			float l0, l1, l2;
			barycentric(o + d * s, a, b, c, l0, l1, l2);
			const irr::core::vector2df uv = m_uv[m_tris[3 * t]] * l0 + m_uv[m_tris[3 * t + 1]] * l1 +
			                                m_uv[m_tris[3 * t + 2]] * l2;
			if (m_mask->coverage(uv.X, uv.Y) < 0.5f)
				continue;
		}

		RayHit h;
		h.t     = s;
		h.tri   = t;
		h.point = from + (to - from) * s;
		ClothVec3 nrm = (b - a).cross(c - a);
		const float len = nrm.length();
		nrm = len > 0.0f ? nrm * (1.0f / len) : ClothVec3(0.0f, 1.0f, 0.0f);
		if (nrm.dot(d) > 0.0f)
			nrm = -nrm;
		h.normal = toIrr(nrm);
		out.push_back(h);
	}

	std::sort(out.begin(), out.end(), [](const RayHit& l, const RayHit& r) { return l.t < r.t; });

	// One crossing reported by two triangles (the ray met their shared edge
	// or vertex): keep the first. A real fold is never this close.
	const float sameT = 1.0e-4f / (d.length() > 1.0e-6f ? d.length() : 1.0e-6f);   // 0.1 mm along the ray
	size_t w = 0;
	for (size_t k = 0; k < out.size(); ++k)
		if (w == 0 || out[k].t - out[w - 1].t > sameT)
			out[w++] = out[k];
	out.resize(w);

	if (out.size() > maxHits)
		out.resize(maxHits);
	return out.size();
}

void ClothInstance::applyTears()
{
	if (m_doomedList.empty())
		return;

	const size_t triCount = m_tris.size() / 3;

	// 1. This step's share of the doomed triangles, oldest first.
	std::vector<char> remove(triCount, 0);
	size_t taken = 0;
	size_t removed = 0;
	for (; taken < m_doomedList.size() && removed < static_cast<size_t>(m_tearBudget); ++taken)
	{
		const uint32_t t = m_doomedList[taken];
		if (t < triCount && !remove[t])
		{
			remove[t] = 1;
			++removed;
		}
	}
	m_doomedList.erase(m_doomedList.begin(), m_doomedList.begin() + static_cast<std::ptrdiff_t>(taken));
	if (removed == 0)
		return;

	finishTopologyEdit(remove);
	m_tornTotal += static_cast<int>(removed);
}

void ClothInstance::finishTopologyEdit(const std::vector<char>& remove)
{
	const size_t triCount = m_tris.size() / 3;
	const size_t n = m_solver.particleCount();

	// 2. Islands over the surviving triangles.
	std::vector<uint32_t> parent(n);
	for (uint32_t i = 0; i < n; ++i)
		parent[i] = i;
	std::vector<int> used(n, 0);
	for (size_t t = 0; t < triCount; ++t)
	{
		if (remove[t])
			continue;
		const uint32_t a = m_tris[3 * t], b = m_tris[3 * t + 1], c = m_tris[3 * t + 2];
		++used[a]; ++used[b]; ++used[c];
		const uint32_t ra = findRoot(parent, a);
		parent[findRoot(parent, b)] = ra;
		parent[findRoot(parent, c)] = ra;
	}

	std::vector<uint32_t> root(n, UINT32_MAX);
	std::vector<int>      islandSize(n, 0);
	std::vector<char>     islandPinned(n, 0);
	for (uint32_t i = 0; i < n; ++i)
	{
		if (!used[i])
			continue;
		root[i] = findRoot(parent, i);
		++islandSize[root[i]];
		if (m_solver.isPinned(i))
			islandPinned[root[i]] = 1;
	}

	// 3. Which islands stay. With no pins anywhere the largest stays (a free
	// tarp cut in two keeps its id and its bigger half).
	bool anyPinned = false;
	uint32_t largest = UINT32_MAX;
	for (uint32_t i = 0; i < n; ++i)
	{
		if (root[i] != i)
			continue;
		anyPinned = anyPinned || islandPinned[i];
		if (largest == UINT32_MAX || islandSize[i] > islandSize[largest])
			largest = i;
	}
	auto stays = [&](uint32_t r) { return anyPinned ? islandPinned[r] != 0 : r == largest; };

	// Pinless islands big enough to be worth simulating become pieces.
	const auto& x    = m_solver.positions();
	const auto& v    = m_solver.velocities();
	const auto& rest = m_solver.restPositions();
	std::vector<uint32_t> pieceIndex(n, UINT32_MAX);   // island root -> m_pieces slot
	std::vector<uint32_t> local(n, UINT32_MAX);        // particle -> index inside its piece
	for (uint32_t i = 0; i < n; ++i)
	{
		const uint32_t r = root[i];
		if (r == UINT32_MAX || stays(r) || islandSize[r] < kMinPieceParticles)
			continue;
		if (pieceIndex[r] == UINT32_MAX)
		{
			pieceIndex[r] = static_cast<uint32_t>(m_pieces.size());
			m_pieces.emplace_back();
			m_pieces.back().origin   = m_origin;
			m_pieces.back().mask     = m_mask;
			m_pieces.back().sheetW   = m_sheetW;
			m_pieces.back().sheetH   = m_sheetH;
			m_pieces.back().cellSize = m_cellSize;
			m_pieces.back().resolution = m_resolution;
		}
		ClothPiece& p = m_pieces[pieceIndex[r]];
		local[i] = static_cast<uint32_t>(p.x.size());
		p.x.push_back(x[i]);
		p.v.push_back(v[i]);
		p.rest.push_back(rest[i]);
		p.uv.push_back(i < m_uv.size() ? m_uv[i] : irr::core::vector2df(0.0f, 0.0f));
	}

	// 4. Triangles: survivors in kept islands stay, those in pieces move,
	// the rest (debris islands) are dropped.
	std::vector<char> keep(n, 0);
	for (uint32_t i = 0; i < n; ++i)
		keep[i] = (root[i] != UINT32_MAX && stays(root[i])) ? 1 : 0;

	std::vector<uint32_t> keptTris;
	std::vector<char>     keptDoomed;
	std::vector<uint32_t> triRemap(triCount, UINT32_MAX);   // old -> new, kept only
	keptTris.reserve(m_tris.size());
	for (size_t t = 0; t < triCount; ++t)
	{
		if (remove[t])
			continue;
		const uint32_t a = m_tris[3 * t], b = m_tris[3 * t + 1], c = m_tris[3 * t + 2];
		if (keep[a])
		{
			triRemap[t] = static_cast<uint32_t>(keptDoomed.size());
			keptTris.push_back(a);
			keptTris.push_back(b);
			keptTris.push_back(c);
			keptDoomed.push_back(m_doomed[t]);
		}
		else if (pieceIndex[root[a]] != UINT32_MAX)
		{
			std::vector<uint32_t>& pt = m_pieces[pieceIndex[root[a]]].tris;
			pt.push_back(local[a]);
			pt.push_back(local[b]);
			pt.push_back(local[c]);
		}
	}

	// 5. Compact the particles; remap everything indexed by them.
	std::vector<uint32_t> remap;
	m_solver.compact(keep, remap);

	for (uint32_t& i : keptTris)
		i = remap[i];
	m_tris.swap(keptTris);

	std::vector<irr::core::vector2df> uv;
	uv.reserve(m_solver.particleCount());
	for (uint32_t i = 0; i < n && i < m_uv.size(); ++i)
		if (remap[i] != UINT32_MAX)
			uv.push_back(m_uv[i]);
	m_uv.swap(uv);

	size_t w = 0;
	for (size_t k = 0; k < m_pinIndices.size(); ++k)
	{
		const uint32_t p = remap[m_pinIndices[k]];
		if (p == UINT32_MAX)
			continue;   // the cloth around it is gone
		m_pinIndices[w]   = p;
		m_pinRestWorld[w] = m_pinRestWorld[k];
		m_pinSlot[w]      = m_pinSlot[k];
		m_pinCustom[w]    = m_pinCustom[k];
		++w;
	}
	m_pinIndices.resize(w);
	m_pinRestWorld.resize(w);
	m_pinSlot.resize(w);
	m_pinCustom.resize(w);

	// Doomed triangles that did not make this step's budget, renumbered.
	// Only kept ones can still be cut; a piece starts clean.
	m_doomed.swap(keptDoomed);
	std::vector<uint32_t> pending;
	pending.reserve(m_doomedList.size());
	for (uint32_t t : m_doomedList)
		if (t < triRemap.size() && triRemap[t] != UINT32_MAX)
			pending.push_back(triRemap[t]);
	m_doomedList.swap(pending);

	recomputeMasses();
	m_solver.rebuildTopology(m_tris);

	++m_topologyVersion;
	++m_motionVersion;
}

// --- tearing (Phase 4b: cuts and splits) ------------------------------------------

uint32_t ClothInstance::addParticleLike(uint32_t a, uint32_t b, float s)
{
	// A new free particle at fraction s along a->b: position, velocity, rest
	// shape and texture all interpolated, so the cloth neither jumps nor
	// changes its natural size, and the texture runs on across the new point.
	const auto& x    = m_solver.positions();
	const auto& v    = m_solver.velocities();
	const auto& rest = m_solver.restPositions();
	const ClothVec3 px = x[a] + (x[b] - x[a]) * s;
	const ClothVec3 pv = v[a] + (v[b] - v[a]) * s;
	const ClothVec3 pr = rest[a] + (rest[b] - rest[a]) * s;
	const irr::core::vector2df uv = m_uv[a] + (m_uv[b] - m_uv[a]) * s;

	const uint32_t i = m_solver.addParticle(px, 1.0f);   // mass recomputed by the finish pass
	m_solver.setRestPosition(i, pr);
	m_solver.setVelocity(i, pv);
	m_uv.push_back(uv);
	return i;
}

uint32_t ClothInstance::duplicateParticle(uint32_t a)
{
	const uint32_t i = addParticleLike(a, a, 0.0f);
	// A pinned point stays pinned on both sides of the split: the cloth is
	// held there either way. Same anchor, same slot.
	if (m_solver.isPinned(a))
	{
		for (size_t k = 0, n = m_pinIndices.size(); k < n; ++k)
		{
			if (m_pinIndices[k] != a)
				continue;
			m_solver.setPinned(i, true);
			m_pinIndices.push_back(i);
			m_pinRestWorld.push_back(m_pinRestWorld[k]);
			m_pinSlot.push_back(m_pinSlot[k]);
			m_pinCustom.push_back(m_pinCustom[k]);
			break;
		}
	}
	return i;
}

int ClothInstance::cut(const irr::core::vector3df& a0, const irr::core::vector3df& b0,
                       const irr::core::vector3df& a1, const irr::core::vector3df& b1)
{
	const irr::core::vector3df quad[6] = { a0, b0, b1, a0, b1, a1 };
	return cutSurface(quad, 6);
}

int ClothInstance::cutSurface(const irr::core::vector3df* blade, size_t count)
{
	if (!m_tearable || m_tris.empty() || !blade || count < 3)
		return 0;

	// Cheap reject: the blade's bounds against the cloth's.
	{
		irr::core::aabbox3df q(blade[0]);
		for (size_t k = 1; k < count; ++k)
			q.addInternalPoint(blade[k]);
		const float pad = 1.0e-3f;
		q.MinEdge -= irr::core::vector3df(pad, pad, pad);
		q.MaxEdge += irr::core::vector3df(pad, pad, pad);
		if (!q.intersectsWithBox(bounds()))
			return 0;
	}

	// The blade in local coordinates; degenerate triangles (the second half
	// of a fan wedge's quad) are dropped.
	std::vector<ClothVec3> surf;
	surf.reserve(count);
	for (size_t k = 0; k + 2 < count; k += 3)
	{
		const ClothVec3 p0 = toCloth(blade[k] - m_origin), p1 = toCloth(blade[k + 1] - m_origin),
		                p2 = toCloth(blade[k + 2] - m_origin);
		if ((p1 - p0).cross(p2 - p0).lengthSq() < 1.0e-12f)
			continue;
		surf.push_back(p0); surf.push_back(p1); surf.push_back(p2);
	}
	if (surf.empty())
		return 0;
	const auto& x = m_solver.positions();

	// 1. Every edge of a live triangle, with the (up to two) triangles on it.
	struct Edge
	{
		uint32_t u, w;          // u < w
		uint32_t tri[2];        // UINT32_MAX = none
		float    s;             // crossing, fraction u -> w; < 0 = not crossed
		uint32_t pu, pw;        // the new point on u's side / w's side (equal when closed)
	};
	const size_t triCount = m_tris.size() / 3;
	std::vector<Edge> edges;
	edges.reserve(triCount * 2);
	std::unordered_map<uint64_t, uint32_t> edgeIndex;
	edgeIndex.reserve(triCount * 2);
	std::vector<uint32_t> triEdge(triCount * 3, UINT32_MAX);   // tri*3 + k -> edge of (k, k+1)
	for (uint32_t t = 0; t < triCount; ++t)
	{
		if (m_doomed[t])
			continue;   // about to go anyway
		for (int k = 0; k < 3; ++k)
		{
			uint32_t u = m_tris[3 * t + k], w = m_tris[3 * t + (k + 1) % 3];
			if (u > w) { const uint32_t s = u; u = w; w = s; }
			const uint64_t key = (static_cast<uint64_t>(u) << 32) | w;
			auto it = edgeIndex.find(key);
			uint32_t e;
			if (it == edgeIndex.end())
			{
				e = static_cast<uint32_t>(edges.size());
				edgeIndex.emplace(key, e);
				edges.push_back(Edge{ u, w, { t, UINT32_MAX }, -1.0f, UINT32_MAX, UINT32_MAX });
			}
			else
			{
				e = it->second;
				if (edges[e].tri[1] == UINT32_MAX)
					edges[e].tri[1] = t;   // a third triangle on one edge (non-manifold) is left out
			}
			triEdge[3 * t + k] = e;
		}
	}

	// 2. Which edges the blade crosses, and where. A crossing is kept off the
	// ends of its edge (kMinFraction): a point right next to a vertex would
	// make a sliver triangle -- tiny mass, needle-thin constraints. The cut
	// line moves by at most that fraction of an edge.
	const float kMinFraction = 0.15f;
	int crossed = 0;
	for (Edge& e : edges)
	{
		const ClothVec3 o = x[e.u], d = x[e.w] - x[e.u];
		float s = 2.0f;
		for (size_t k = 0; k < surf.size(); k += 3)
		{
			float sk;
			if (segmentTriangle(o, d, surf[k], surf[k + 1], surf[k + 2], sk) && sk < s)
				s = sk;   // a folded blade crossing one edge twice: the first
		}
		if (s <= 1.0f)
		{
			e.s = s < kMinFraction ? kMinFraction : (s > 1.0f - kMinFraction ? 1.0f - kMinFraction : s);
			++crossed;
		}
	}
	if (crossed == 0)
		return 0;
	wake();

	// 3. Per triangle: how many of its edges are crossed. Two = the blade
	// went right through it, the cut line runs across it. One = the cut ends
	// inside it (or the blade only clipped a corner). Three = a twisted or
	// folded case; it is subdivided without opening.
	std::vector<uint8_t> crossings(triCount, 0);
	for (uint32_t t = 0; t < triCount; ++t)
		for (int k = 0; k < 3; ++k)
			if (triEdge[3 * t + k] != UINT32_MAX && edges[triEdge[3 * t + k]].s >= 0.0f)
				++crossings[t];

	// 4. A crossed edge OPENS (one new point per side) only when the blade
	// went through every triangle on it; otherwise it is the tip of the cut
	// and gets one shared point, so the slit closes there instead of leaving
	// a crack.
	for (Edge& e : edges)
	{
		if (e.s < 0.0f)
			continue;
		bool open = true;
		for (int k = 0; k < 2; ++k)
			if (e.tri[k] != UINT32_MAX && crossings[e.tri[k]] != 2)
				open = false;
		e.pu = addParticleLike(e.u, e.w, e.s);
		e.pw = open ? addParticleLike(e.u, e.w, e.s) : e.pu;
	}

	// 5. Re-triangulate every crossed triangle, keeping its winding. Its first
	// piece reuses its slot; the others are appended.
	auto pointOn = [&](uint32_t t, int k, uint32_t side) -> uint32_t
	{
		const Edge& e = edges[triEdge[3 * t + k]];
		return side == e.u ? e.pu : e.pw;
	};
	auto emit = [&](uint32_t t, bool first, uint32_t i0, uint32_t i1, uint32_t i2)
	{
		if (first)
		{
			m_tris[3 * t] = i0; m_tris[3 * t + 1] = i1; m_tris[3 * t + 2] = i2;
			return;
		}
		m_tris.push_back(i0); m_tris.push_back(i1); m_tris.push_back(i2);
		m_doomed.push_back(0);
	};

	for (uint32_t t = 0; t < triCount; ++t)
	{
		const int n = crossings[t];
		if (n == 0)
			continue;
		const uint32_t v[3] = { m_tris[3 * t], m_tris[3 * t + 1], m_tris[3 * t + 2] };
		auto crossedEdge = [&](int k) { return edges[triEdge[3 * t + k]].s >= 0.0f; };

		if (n == 2)
		{
			// The corner between the two crossed edges is alone on its side.
			// Edge k runs v[k] -> v[k+1], so corner r sits between edges r-1 and r.
			int r = 0;
			for (; r < 3; ++r)
				if (crossedEdge(r) && crossedEdge((r + 2) % 3))
					break;
			const uint32_t a = v[r], b = v[(r + 1) % 3], c = v[(r + 2) % 3];
			const int eab = r, eca = (r + 2) % 3;
			emit(t, true,  a, pointOn(t, eab, a), pointOn(t, eca, a));
			emit(t, false, pointOn(t, eab, b), b, c);
			emit(t, false, pointOn(t, eab, b), c, pointOn(t, eca, c));
		}
		else if (n == 1)
		{
			int k = 0;
			while (!crossedEdge(k))
				++k;
			const uint32_t a = v[k], b = v[(k + 1) % 3], c = v[(k + 2) % 3];
			const uint32_t p = pointOn(t, k, a);   // closed: one point
			emit(t, true,  a, p, c);
			emit(t, false, p, b, c);
		}
		else
		{
			const uint32_t p = pointOn(t, 0, v[0]), q = pointOn(t, 1, v[1]), r = pointOn(t, 2, v[2]);
			emit(t, true,  v[0], p, r);
			emit(t, false, p, v[1], q);
			emit(t, false, r, q, v[2]);
			emit(t, false, p, q, r);
		}
	}

	// 6. Whatever the cut set free falls away; constraints and masses rebuilt.
	finishTopologyEdit(std::vector<char>(m_tris.size() / 3, 0));
	m_cutTotal += crossed;
	return crossed;
}

int ClothInstance::splitAt(uint32_t i, uint32_t j)
{
	// Mueller et al. 2007 (PBD, section 4.4): split the vertex where an edge
	// gave way. A plane through it, perpendicular to the edge; the triangles
	// on one side move to a copy. The crack runs ACROSS the load, the way
	// fabric rips, and nothing is removed.
	const size_t n = m_solver.particleCount();
	if (i >= n || j >= n)
		return 0;
	const auto& x = m_solver.positions();

	// Split the free end; a pin split stays pinned on both sides and frees
	// nothing. Both pinned: nothing to tear.
	uint32_t v = i, other = j;
	if (m_solver.isPinned(v)) { v = j; other = i; }
	if (m_solver.isPinned(v))
		return 0;

	ClothVec3 nrm = x[other] - x[v];
	const float len = nrm.length();
	if (!(len > 1.0e-6f))
		return 0;
	nrm = nrm * (1.0f / len);

	// The triangles on v, split by side of the plane (centroid).
	std::vector<uint32_t> farSide, nearSide;
	for (uint32_t t = 0; t < m_tris.size() / 3; ++t)
	{
		if (m_doomed[t])
			continue;
		int corner = -1;
		for (int k = 0; k < 3; ++k)
			if (m_tris[3 * t + k] == v)
				corner = k;
		if (corner < 0)
			continue;
		const ClothVec3 c = (x[m_tris[3 * t]] + x[m_tris[3 * t + 1]] + x[m_tris[3 * t + 2]]) * (1.0f / 3.0f);
		((c - x[v]).dot(nrm) > 0.0f ? farSide : nearSide).push_back(3 * t + static_cast<uint32_t>(corner));
	}
	if (farSide.empty() || nearSide.empty())
		return 0;   // all on one side: the edge is on a border, nothing to open

	// The far side (towards the other end of the broken edge) gets the copy.
	const uint32_t dup = duplicateParticle(v);
	for (uint32_t slot : farSide)
		m_tris[slot] = dup;

	// A fan the plane cut into more than two runs (a folded cloth) would leave
	// a copy holding two flaps by one point: separate those too.
	splitFans(v);
	splitFans(dup);
	return 1;
}

void ClothInstance::splitFans(uint32_t v)
{
	// The triangles around v, grouped by the edges (v, k) they share. More
	// than one group = v is a hinge between separate flaps: every group
	// after the first gets its own copy of v.
	std::vector<uint32_t> slots;   // tri*3 + corner
	for (uint32_t t = 0; t < m_tris.size() / 3; ++t)
	{
		if (m_doomed[t])
			continue;
		for (int k = 0; k < 3; ++k)
			if (m_tris[3 * t + k] == v)
				slots.push_back(3 * t + static_cast<uint32_t>(k));
	}
	if (slots.size() < 2)
		return;

	std::vector<uint32_t> parent(slots.size());
	for (uint32_t a = 0; a < parent.size(); ++a)
		parent[a] = a;
	auto neighbours = [&](uint32_t slot, uint32_t out[2])
	{
		const uint32_t t = slot / 3, k = slot % 3;
		out[0] = m_tris[3 * t + (k + 1) % 3];
		out[1] = m_tris[3 * t + (k + 2) % 3];
	};
	for (uint32_t a = 0; a < slots.size(); ++a)
	{
		uint32_t na[2];
		neighbours(slots[a], na);
		for (uint32_t b = a + 1; b < slots.size(); ++b)
		{
			uint32_t nb[2];
			neighbours(slots[b], nb);
			if (na[0] == nb[0] || na[0] == nb[1] || na[1] == nb[0] || na[1] == nb[1])
				parent[findRoot(parent, b)] = findRoot(parent, a);
		}
	}

	const uint32_t firstRoot = findRoot(parent, 0);
	std::vector<uint32_t> copyOf(slots.size(), UINT32_MAX);   // group root -> its copy of v
	for (uint32_t a = 0; a < slots.size(); ++a)
	{
		const uint32_t r = findRoot(parent, a);
		if (r == firstRoot)
			continue;
		if (copyOf[r] == UINT32_MAX)
			copyOf[r] = duplicateParticle(v);
		m_tris[slots[a]] = copyOf[r];
	}
}

void ClothInstance::splitOverstrained()
{
	// Each broken edge splits one vertex. Edges whose triangles an earlier
	// split this pass already parted are skipped: if the load is still
	// there, they show up again next tick.
	const auto& edges = m_solver.overstrained();
	int splits = 0;
	for (size_t k = 0; k + 1 < edges.size() && splits < m_tearBudget; k += 2)
	{
		const uint32_t a = edges[k], b = edges[k + 1];
		bool joined = false;
		for (size_t t = 0; t + 2 < m_tris.size() && !joined; t += 3)
		{
			const bool ha = m_tris[t] == a || m_tris[t + 1] == a || m_tris[t + 2] == a;
			const bool hb = m_tris[t] == b || m_tris[t + 1] == b || m_tris[t + 2] == b;
			joined = ha && hb && !m_doomed[t / 3];
		}
		if (joined)
			splits += splitAt(a, b);
	}
	if (splits == 0)
		return;

	finishTopologyEdit(std::vector<char>(m_tris.size() / 3, 0));
	m_splitTotal += splits;
}

// --- holes (the damage mask) -------------------------------------------------------

ClothDamageMask& ClothInstance::ensureMask()
{
	if (!m_mask)
		m_mask = std::make_shared<ClothDamageMask>(m_sheetW, m_sheetH);
	return *m_mask;
}

uint32_t ClothInstance::addParticleBary(uint32_t a, uint32_t b, uint32_t c, float l0, float l1, float l2)
{
	const auto& x    = m_solver.positions();
	const auto& v    = m_solver.velocities();
	const auto& rest = m_solver.restPositions();
	const ClothVec3 px = x[a] * l0 + x[b] * l1 + x[c] * l2;
	const ClothVec3 pv = v[a] * l0 + v[b] * l1 + v[c] * l2;
	const ClothVec3 pr = rest[a] * l0 + rest[b] * l1 + rest[c] * l2;
	const irr::core::vector2df uv = m_uv[a] * l0 + m_uv[b] * l1 + m_uv[c] * l2;

	const uint32_t i = m_solver.addParticle(px, 1.0f);   // mass recomputed by the finish pass
	m_solver.setRestPosition(i, pr);
	m_solver.setVelocity(i, pv);
	m_uv.push_back(uv);
	return i;
}

int ClothInstance::shootHole(const irr::core::vector3df& from, const irr::core::vector3df& to, float radius)
{
	if (!m_tearable || !(radius > 0.0f) || m_tris.empty())
		return 0;

	irr::core::aabbox3df box = bounds();
	box.MinEdge -= irr::core::vector3df(radius, radius, radius);
	box.MaxEdge += irr::core::vector3df(radius, radius, radius);
	if (!box.intersectsWithLine(irr::core::line3df(from, to)))
		return 0;

	ClothDamageMask& mask = ensureMask();
	const float kFray = 0.2f, kScorch = 0.35f;
	const int   kMaxHolesPerShot = 8;   // a fold is two; a crumpled heap a few more
	const float reach = ClothDamageMask::reach(radius, kFray);

	const ClothVec3 p = toCloth(from - m_origin);
	const ClothVec3 q = toCloth(to - m_origin);
	const ClothVec3 d = q - p;
	const float dd = d.lengthSq();
	const auto& x = m_solver.positions();

	// Where the round meets the cloth: for every triangle within its radius,
	// the point where its path crosses that triangle's plane -- or, if the
	// path runs along the sheet, the point of the path nearest it. A round
	// through the middle of an old hole still finds the rim's triangles, so
	// it widens the hole (the fat ray). Hits on the same layer of cloth land
	// on the same spot and are painted once.
	std::vector<ClothVec3> centres;
	int holes = 0;
	for (uint32_t t = 0; t < m_doomed.size() && holes < kMaxHolesPerShot; ++t)
	{
		if (m_doomed[t])
			continue;
		const ClothVec3& a = x[m_tris[3 * t]];
		const ClothVec3& b = x[m_tris[3 * t + 1]];
		const ClothVec3& c = x[m_tris[3 * t + 2]];
		if (!segmentNearTriangle(p, q, d, dd, radius, a, b, c))
			continue;

		ClothVec3 n = (b - a).cross(c - a);
		const float nl = n.length();
		if (!(nl > 1.0e-12f))
			continue;
		n = n * (1.0f / nl);

		float s;
		const float den = n.dot(d);
		if (std::fabs(den) > 1.0e-3f * std::sqrt(dd))
			s = n.dot(a - p) / den;
		else
			s = dd > 0.0f ? (((a + b + c) * (1.0f / 3.0f)) - p).dot(d) / dd : 0.0f;
		s = s < 0.0f ? 0.0f : (s > 1.0f ? 1.0f : s);
		const ClothVec3 hit = p + d * s;

		// The hole has to reach this triangle at all.
		if ((closestOnTriangle(hit, a, b, c) - hit).lengthSq() > radius * radius)
			continue;

		bool seen = false;
		for (const ClothVec3& o : centres)
			if ((o - hit).lengthSq() < 0.09f * radius * radius)
				seen = true;
		if (seen)
			continue;
		centres.push_back(hit);

		float l0, l1, l2;
		barycentric(hit, a, b, c, l0, l1, l2);
		const irr::core::vector2df uv = m_uv[m_tris[3 * t]] * l0 + m_uv[m_tris[3 * t + 1]] * l1 +
		                                m_uv[m_tris[3 * t + 2]] * l2;
		mask.paintHole(uv.X, uv.Y, radius, kFray, kScorch, hash32(m_id * 7919u + static_cast<uint32_t>(m_holeCount) * 104729u));
		wake();

		const float ru = reach / m_sheetW, rv = reach / m_sheetH;
		m_pendingHoles.push_back(PendingHole{ uv.X - ru, uv.Y - rv, uv.X + ru, uv.Y + rv, uv.X, uv.Y });
		++m_holeCount;
		++holes;
	}
	return holes;
}

int ClothInstance::blastHole(const irr::core::vector3df& centre, float radius, float coreFraction,
                             float chance, uint32_t seed)
{
	if (!m_tearable || !(radius > 0.0f) || m_tris.empty())
		return 0;

	ClothDamageMask& mask = ensureMask();
	const float kFray = 0.45f, kScorch = 0.8f;
	const ClothVec3 cl = toCloth(centre - m_origin);
	const float core = radius * coreFraction;
	const auto& x = m_solver.positions();

	// One frayed hole over each triangle the blast takes, sized to cover it:
	// in the core they overlap into one ragged hole, out in the fringe they
	// are scattered tears. Centred on each triangle's point nearest the blast,
	// so a folded cloth is holed on every layer.
	int holes = 0;
	for (uint32_t t = 0; t < m_doomed.size(); ++t)
	{
		if (m_doomed[t])
			continue;
		const ClothVec3& a = x[m_tris[3 * t]];
		const ClothVec3& b = x[m_tris[3 * t + 1]];
		const ClothVec3& c = x[m_tris[3 * t + 2]];
		const ClothVec3 q = closestOnTriangle(cl, a, b, c);
		const float dist = (q - cl).length();
		if (dist >= radius)
			continue;

		const uint32_t h = hash32(seed ^ (t * 2654435761u));
		if (dist > core)
		{
			const float f = 1.0f - dist / radius;
			const float roll = static_cast<float>(h & 0xFFFFFF) / 16777215.0f;
			if (roll >= chance * f * f)
				continue;
		}

		float l0, l1, l2;
		barycentric(q, a, b, c, l0, l1, l2);
		const irr::core::vector2df uv = m_uv[m_tris[3 * t]] * l0 + m_uv[m_tris[3 * t + 1]] * l1 +
		                                m_uv[m_tris[3 * t + 2]] * l2;
		if (mask.coverage(uv.X, uv.Y) < 0.1f)
			continue;   // already open

		const ClothVec3 cen = (a + b + c) * (1.0f / 3.0f);
		float circ = (a - cen).lengthSq();
		if ((b - cen).lengthSq() > circ) circ = (b - cen).lengthSq();
		if ((c - cen).lengthSq() > circ) circ = (c - cen).lengthSq();
		circ = std::sqrt(circ);
		const float r = dist <= core ? circ * 1.3f : circ * (0.6f + 0.6f * static_cast<float>(h >> 24) / 255.0f);

		mask.paintHole(uv.X, uv.Y, r, kFray, kScorch, h);
		wake();
		const float reach = ClothDamageMask::reach(r, kFray);
		const float ru = reach / m_sheetW, rv = reach / m_sheetH;
		m_pendingHoles.push_back(PendingHole{ uv.X - ru, uv.Y - rv, uv.X + ru, uv.Y + rv, uv.X, uv.Y });
		++m_holeCount;
		++holes;
	}
	return holes;
}

void ClothInstance::carve()
{
	std::vector<PendingHole> holes;
	holes.swap(m_pendingHoles);
	if (!m_mask || holes.empty() || m_tris.empty())
		return;

	const ClothDamageMask& mask = *m_mask;
	const float kOutline = 0.5f;   // coverage at the drawn edge (the renderer's alpha test)

	// EDGE FLOOR. Every operation below keeps every edge it makes at least
	// half of minEdge long: dip splits only edges of 4 x minEdge, at 25..75%;
	// the outline cuts only edges of 2.5 x minEdge, at 20..80%; a snap is
	// refused if it would pull the vertex within that of a neighbour. Without
	// it, overlapping holes refined the same spot again and again (measured:
	// 0.1 mm edges after 300 rounds, stuck at 3.5x their length).
	const float minEdge   = m_cellSize * kMinCellFraction;
	const float floorLen2 = 0.25f * minEdge * minEdge;            // (minEdge / 2)^2
	const float cutLen2   = 6.25f * minEdge * minEdge;            // (2.5 x minEdge)^2

	// Only triangles whose UV box touches a painted hole are looked at.
	float bu0 = holes[0].u0, bv0 = holes[0].v0, bu1 = holes[0].u1, bv1 = holes[0].v1;
	for (const PendingHole& h : holes)
	{
		if (h.u0 < bu0) bu0 = h.u0;
		if (h.v0 < bv0) bv0 = h.v0;
		if (h.u1 > bu1) bu1 = h.u1;
		if (h.v1 > bv1) bv1 = h.v1;
	}
	auto touches = [&](uint32_t t) -> bool
	{
		const irr::core::vector2df& A = m_uv[m_tris[3 * t]];
		const irr::core::vector2df& B = m_uv[m_tris[3 * t + 1]];
		const irr::core::vector2df& C = m_uv[m_tris[3 * t + 2]];
		float u0 = A.X, u1 = A.X, v0 = A.Y, v1 = A.Y;
		if (B.X < u0) u0 = B.X; if (B.X > u1) u1 = B.X; if (B.Y < v0) v0 = B.Y; if (B.Y > v1) v1 = B.Y;
		if (C.X < u0) u0 = C.X; if (C.X > u1) u1 = C.X; if (C.Y < v0) v0 = C.Y; if (C.Y > v1) v1 = C.Y;
		if (u1 < bu0 || u0 > bu1 || v1 < bv0 || v0 > bv1)
			return false;
		for (const PendingHole& h : holes)
			if (!(u1 < h.u0 || u0 > h.u1 || v1 < h.v0 || v0 > h.v1))
				return true;
		return false;
	};

	std::vector<char> affected(m_tris.size() / 3, 0);
	for (uint32_t t = 0; t < affected.size(); ++t)
		affected[t] = !m_doomed[t] && touches(t);

	auto covUV = [&](const irr::core::vector2df& uv) { return mask.coverage(uv.X, uv.Y); };
	auto covP  = [&](uint32_t i) { return covUV(m_uv[i]); };
	auto rest2 = [&](uint32_t i, uint32_t j) { return (m_solver.restPositions()[i] - m_solver.restPositions()[j]).lengthSq(); };
	auto room  = [&](size_t more) { return m_solver.particleCount() + more <= kMaxParticles; };
	// A new point at fraction s along u -> w keeps the floor to the far
	// corner of every triangle on that edge (a thin triangle's altitude).
	auto clearOfOpposites = [&](uint32_t u, uint32_t w, float s) -> bool
	{
		const auto& r = m_solver.restPositions();
		const ClothVec3 rp = r[u] + (r[w] - r[u]) * s;
		for (size_t k = 0; k + 2 < m_tris.size(); k += 3)
		{
			for (int j = 0; j < 3; ++j)
			{
				const uint32_t a = m_tris[k + j], b = m_tris[k + (j + 1) % 3];
				if ((a == u && b == w) || (a == w && b == u))
				{
					if ((r[m_tris[k + (j + 2) % 3]] - rp).lengthSq() < floorLen2)
						return false;
					break;
				}
			}
		}
		return true;
	};
	auto setTri = [&](uint32_t t, uint32_t a, uint32_t b, uint32_t c)
	{
		m_tris[3 * t] = a; m_tris[3 * t + 1] = b; m_tris[3 * t + 2] = c;
	};
	auto addTri = [&](uint32_t a, uint32_t b, uint32_t c)
	{
		m_tris.push_back(a); m_tris.push_back(b); m_tris.push_back(c);
		m_doomed.push_back(0);
		affected.push_back(1);
	};
	bool changed = false;

	// 1. A hole smaller than its triangle: a point at its centre, so there is
	// something inside the hole to carve around.
	for (const PendingHole& h : holes)
	{
		if (!room(1) || covUV(irr::core::vector2df(h.u, h.v)) >= kOutline)
			continue;
		for (uint32_t t = 0; t < affected.size(); ++t)
		{
			if (!affected[t])
				continue;
			const uint32_t a = m_tris[3 * t], b = m_tris[3 * t + 1], c = m_tris[3 * t + 2];
			// 2D barycentric of the centre in UV.
			const irr::core::vector2df e0 = m_uv[b] - m_uv[a], e1 = m_uv[c] - m_uv[a];
			const irr::core::vector2df e2 = irr::core::vector2df(h.u, h.v) - m_uv[a];
			const float den = e0.X * e1.Y - e1.X * e0.Y;
			if (std::fabs(den) < 1.0e-14f)
				continue;
			const float l1 = (e2.X * e1.Y - e1.X * e2.Y) / den;
			const float l2 = (e0.X * e2.Y - e2.X * e0.Y) / den;
			const float l0 = 1.0f - l1 - l2;
			if (l0 < -1.0e-6f || l1 < -1.0e-6f || l2 < -1.0e-6f)
				continue;
			// Hard against an edge: the edge-bite split below handles it
			// without a needle-thin triangle.
			if (l0 < 0.1f || l1 < 0.1f || l2 < 0.1f)
				break;

			// A corner already in the hole: the outline cut takes it from here.
			if (covP(a) < kOutline || covP(b) < kOutline || covP(c) < kOutline)
				break;
			const float lim = 4.0f * minEdge * minEdge;   // (2 x minEdge)^2
			if (rest2(a, b) < lim || rest2(b, c) < lim || rest2(c, a) < lim)
				break;
			{
				const auto& r = m_solver.restPositions();
				const ClothVec3 rp = r[a] * l0 + r[b] * l1 + r[c] * l2;
				if ((r[a] - rp).lengthSq() < floorLen2 || (r[b] - rp).lengthSq() < floorLen2 ||
				    (r[c] - rp).lengthSq() < floorLen2)
					break;
			}
			const uint32_t p = addParticleBary(a, b, c, l0, l1, l2);
			setTri(t, a, b, p);
			addTri(b, c, p);
			addTri(c, a, p);
			changed = true;
			break;
		}
	}

	// 2. Edges the hole bites into between two ends that are still cloth:
	// split at the deepest point, so the outline cut below sees it.
	{
		struct Split { uint32_t u, w; float s; };
		std::vector<Split> splits;
		std::unordered_map<uint64_t, char> seen;
		for (uint32_t t = 0; t < affected.size(); ++t)
		{
			if (!affected[t])
				continue;
			for (int k = 0; k < 3; ++k)
			{
				uint32_t u = m_tris[3 * t + k], w = m_tris[3 * t + (k + 1) % 3];
				if (u > w) { const uint32_t s = u; u = w; w = s; }
				if (!seen.emplace((static_cast<uint64_t>(u) << 32) | w, 1).second)
					continue;
				if (covP(u) < kOutline || covP(w) < kOutline || rest2(u, w) < 16.0f * minEdge * minEdge)
					continue;
				float best = 1.0f, bestS = 0.5f;
				for (int j = 1; j < 8; ++j)
				{
					const float s = j / 8.0f;
					const float cv = covUV(m_uv[u] + (m_uv[w] - m_uv[u]) * s);
					if (cv < best) { best = cv; bestS = s; }
				}
				if (best < kOutline)
					splits.push_back(Split{ u, w, bestS < 0.25f ? 0.25f : (bestS > 0.75f ? 0.75f : bestS) });
			}
		}
		for (const Split& sp : splits)
		{
			if (!room(1))
				break;
			if (!clearOfOpposites(sp.u, sp.w, sp.s))
				continue;
			const uint32_t p = addParticleLike(sp.u, sp.w, sp.s);
			const uint32_t count = static_cast<uint32_t>(affected.size());
			for (uint32_t t = 0; t < count; ++t)
			{
				if (m_doomed[t])
					continue;
				for (int k = 0; k < 3; ++k)
				{
					const uint32_t a = m_tris[3 * t + k], b = m_tris[3 * t + (k + 1) % 3], c = m_tris[3 * t + (k + 2) % 3];
					if ((a == sp.u && b == sp.w) || (a == sp.w && b == sp.u))
					{
						setTri(t, a, p, c);
						addTri(p, b, c);
						affected[t] = 1;
						changed = true;
						break;
					}
				}
			}
		}
	}

	// 3. The outline cut: every edge from a point in the hole to one out of
	// it gets a point where the drawn edge crosses it (one point, not one
	// per side as in cut(): the inside is about to go).
	//
	// Points are IN, OUT or ON the outline. ON = an earlier carve's outline
	// point, or a vertex SNAPPED onto the outline: where the outline passes
	// within kSnap of an edge's end, that end moves onto it (position, rest
	// shape and UV together) instead of a new point going in beside it -- a
	// point 1 cm from a vertex makes a 1 cm edge the solver cannot hold
	// straight (measured: rim edges stuck 22% long). Only IN-OUT edges cut.
	{
		const float kSnap = 0.2f;
		const size_t n = m_solver.particleCount();
		enum : char { OUT = 0, IN = 1, ON = 2 };
		std::vector<char> st(n, OUT);
		for (uint32_t i = 0; i < n; ++i)
		{
			const float c = covP(i);
			st[i] = std::fabs(c - kOutline) < 0.08f ? ON : (c < kOutline ? IN : OUT);
		}

		// Where the outline crosses lo -> hi, as a fraction from lo.
		auto crossAt = [&](uint32_t lo, uint32_t hi) -> float
		{
			float s0 = 0.0f, s1 = 1.0f;
			const bool inLo = st[lo] == IN;
			for (int k = 0; k < 14; ++k)
			{
				const float m = 0.5f * (s0 + s1);
				const bool inM = covUV(m_uv[lo] + (m_uv[hi] - m_uv[lo]) * m) < kOutline;
				if (inM == inLo) s0 = m; else s1 = m;
			}
			return 0.5f * (s0 + s1);
		};

		// Unique IN-OUT edges of the affected triangles.
		std::vector<std::pair<uint32_t, uint32_t>> cutEdges;
		{
			std::unordered_map<uint64_t, char> seen;
			for (uint32_t t = 0; t < affected.size(); ++t)
			{
				if (!affected[t])
					continue;
				for (int k = 0; k < 3; ++k)
				{
					uint32_t u = m_tris[3 * t + k], w = m_tris[3 * t + (k + 1) % 3];
					if (u > w) { const uint32_t sw = u; u = w; w = sw; }
					if (!seen.emplace((static_cast<uint64_t>(u) << 32) | w, 1).second)
						continue;
					if (((st[u] == IN && st[w] == OUT) || (st[u] == OUT && st[w] == IN)) && rest2(u, w) >= cutLen2)
						cutEdges.emplace_back(u, w);
				}
			}
		}

		// Snaps: each vertex moves at most once, by its shortest candidate.
		{
			std::vector<float>    best(n, 1.0e30f);
			std::vector<uint32_t> toward(n, UINT32_MAX);
			std::vector<float>    frac(n, 0.0f);
			for (const auto& e : cutEdges)
			{
				const uint32_t in = st[e.first] == IN ? e.first : e.second;
				const uint32_t out = in == e.first ? e.second : e.first;
				const float s = crossAt(in, out);   // from the IN end
				const float len = std::sqrt(rest2(in, out));
				uint32_t mover = UINT32_MAX, other = UINT32_MAX;
				float f = 0.0f;
				if (s < kSnap)             { mover = in;  other = out; f = s; }
				else if (s > 1.0f - kSnap) { mover = out; other = in;  f = 1.0f - s; }
				if (mover == UINT32_MAX || m_solver.isPinned(mover) || f * len >= best[mover])
					continue;
				best[mover] = f * len;
				toward[mover] = other;
				frac[mover] = f;
			}
			for (uint32_t i = 0; i < n; ++i)
			{
				if (toward[i] == UINT32_MAX)
					continue;
				const uint32_t o = toward[i];
				const float f = frac[i];
				const ClothVec3 x  = m_solver.positions()[i] + (m_solver.positions()[o] - m_solver.positions()[i]) * f;
				const ClothVec3 rp = m_solver.restPositions()[i] + (m_solver.restPositions()[o] - m_solver.restPositions()[i]) * f;

				// The floor: no neighbour (in any triangle, not just the
				// affected ones) may end up closer than half a minEdge.
				bool tooClose = false;
				for (size_t k = 0; k + 2 < m_tris.size() && !tooClose; k += 3)
				{
					if (m_tris[k] != i && m_tris[k + 1] != i && m_tris[k + 2] != i)
						continue;
					for (int j = 0; j < 3; ++j)
					{
						const uint32_t nb = m_tris[k + j];
						if (nb != i && (m_solver.restPositions()[nb] - rp).lengthSq() < floorLen2)
							tooClose = true;
					}
				}
				if (tooClose)
					continue;

				m_solver.setPosition(i, x);
				m_solver.setRestPosition(i, rp);
				m_uv[i] = m_uv[i] + (m_uv[o] - m_uv[i]) * f;
				st[i] = ON;
				changed = true;
			}
		}

		std::unordered_map<uint64_t, uint32_t> point;   // edge -> its new point
		const uint32_t count = static_cast<uint32_t>(affected.size());
		auto crossing = [&](uint32_t u, uint32_t w) -> uint32_t
		{
			if (!((st[u] == IN && st[w] == OUT) || (st[u] == OUT && st[w] == IN)) || rest2(u, w) < cutLen2)
				return UINT32_MAX;
			const uint32_t lo = u < w ? u : w, hi = u < w ? w : u;
			const uint64_t key = (static_cast<uint64_t>(lo) << 32) | hi;
			auto it = point.find(key);
			if (it != point.end())
				return it->second;
			if (!room(1))
				return UINT32_MAX;
			float s = crossAt(lo, hi);
			s = s < kSnap ? kSnap : (s > 1.0f - kSnap ? 1.0f - kSnap : s);
			if (!clearOfOpposites(lo, hi, s))
			{
				point.emplace(key, UINT32_MAX);   // both triangles on it see "no cut"
				return UINT32_MAX;
			}
			const uint32_t p = addParticleLike(lo, hi, s);
			st.push_back(ON);
			point.emplace(key, p);
			return p;
		};

		for (uint32_t t = 0; t < count; ++t)
		{
			if (!affected[t])
				continue;
			const uint32_t v[3] = { m_tris[3 * t], m_tris[3 * t + 1], m_tris[3 * t + 2] };
			uint32_t pe[3];   // point on edge k (v[k] -> v[k+1]) or UINT32_MAX
			int crossed = 0;
			for (int k = 0; k < 3; ++k)
			{
				pe[k] = crossing(v[k], v[(k + 1) % 3]);
				if (pe[k] != UINT32_MAX)
					++crossed;
			}
			if (crossed == 2)
			{
				int r = 0;   // the corner between the two crossed edges
				for (; r < 3; ++r)
					if (pe[r] != UINT32_MAX && pe[(r + 2) % 3] != UINT32_MAX)
						break;
				const uint32_t a = v[r], b = v[(r + 1) % 3], c = v[(r + 2) % 3];
				const uint32_t pab = pe[r], pca = pe[(r + 2) % 3];
				setTri(t, a, pab, pca);
				addTri(pab, b, c);
				addTri(pab, c, pca);
				changed = true;
			}
			else if (crossed == 1)
			{
				int k = 0;
				while (pe[k] == UINT32_MAX)
					++k;
				const uint32_t a = v[k], b = v[(k + 1) % 3], c = v[(k + 2) % 3];
				setTri(t, a, pe[k], c);
				addTri(pe[k], b, c);
				changed = true;
			}
		}
	}

	// 4. Every triangle whose middle is in the hole goes.
	std::vector<char> remove(m_tris.size() / 3, 0);
	size_t removed = 0;
	for (uint32_t t = 0; t < affected.size(); ++t)
	{
		if (!affected[t] || m_doomed[t])
			continue;
		const irr::core::vector2df mid = (m_uv[m_tris[3 * t]] + m_uv[m_tris[3 * t + 1]] + m_uv[m_tris[3 * t + 2]]) / 3.0f;
		if (covUV(mid) < kOutline)
		{
			remove[t] = 1;
			++removed;
		}
	}
	if (removed == 0 && !changed)
		return;
	finishTopologyEdit(remove);
	m_tornTotal += static_cast<int>(removed);
}
