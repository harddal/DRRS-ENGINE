#pragma once

#include <irrlicht.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "ClothDamageMask.h"
#include "ClothDef.h"
#include "ClothSolver.h"

// How a generated grid is held up. Values are ClothDef::pin and are saved in
// .ent files: APPEND ONLY. Hand-placed pins (ClothGridDesc::customPins) are
// added on top of whichever mode is chosen.
enum ClothPinMode
{
	CPM_NONE = 0,       // free; falls
	CPM_TOP_EDGE,       // the whole top row (banner, curtain)
	CPM_TOP_CORNERS,    // the two top corners (sagging tarp)
	CPM_LEFT_EDGE,      // the whole left column (flag on a pole)
	CPM_FOUR_CORNERS,   // all four corners (net, tarp tied down)
	CPM_BOTTOM_EDGE,    // the whole bottom row
	CPM_SIDE_EDGES,     // left and right columns (hammock, sling)
	CPM_ALL_EDGES,      // the whole border (trampoline, drum skin)
	CPM_COUNT
};

// A flat rectangular sheet. axisU runs across the cloth, axisV DOWN it; the
// origin is the corner where both start (top-left as seen along axisU x axisV).
struct ClothGridDesc
{
	irr::core::vector3df origin = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	irr::core::vector3df axisU  = irr::core::vector3df(1.0f, 0.0f, 0.0f);
	irr::core::vector3df axisV  = irr::core::vector3df(0.0f, -1.0f, 0.0f);

	float width  = 2.0f;
	float height = 2.0f;

	// Segment counts; particles are (resU + 1) x (resV + 1).
	int resU = 24;
	int resV = 24;

	// kg per square world unit. Spread over vertices by triangle area, so a
	// mesh source (Phase 1) gets the same treatment as a grid.
	float massPerArea = 0.25f;

	ClothPinMode pin = CPM_TOP_EDGE;

	// Extra pins, hand-placed: (u, v) in 0..1 across and down the sheet,
	// snapped to the nearest grid particle. Duplicates of mode pins are merged.
	std::vector<irr::core::vector2df> customPins;
};

// A pinless island torn off a cloth (Phase 4a). Everything needed to carry
// on simulating it as a cloth of its own: positions and velocities LOCAL to
// 'origin', the rest shape (its parent's, so it keeps its true size), UVs (so
// the texture stays continuous across the tear) and triangles.
struct ClothPiece
{
	irr::core::vector3df              origin;
	std::vector<ClothVec3>            x;
	std::vector<ClothVec3>            v;
	std::vector<ClothVec3>            rest;
	std::vector<irr::core::vector2df> uv;
	std::vector<uint32_t>             tris;

	// The parent sheet's damage mask (shared: same UVs, same holes), its
	// size and cell size -- so holes shot into the piece match the parent's.
	std::shared_ptr<ClothDamageMask>  mask;
	float                             sheetW   = 1.0f;
	float                             sheetH   = 1.0f;
	float                             cellSize = 0.1f;
	int                               resolution = 20;
};

// One simulated cloth: a solver plus the topology and pin bookkeeping the
// solver does not care about. Owned by ClothManager.
//
// LOCAL ORIGIN: the solver runs in coordinates relative to origin(), not in
// world space (float precision; see ClothSolver.h). The origin starts at the
// build position and is moved to the cloth's centroid whenever the cloth
// wanders more than kRebaseDistance from it. Read positions through
// worldPosition()/origin() -- solver().positions() are LOCAL.
class ClothInstance
{
public:
	explicit ClothInstance(uint32_t id) : m_id(id) { m_solver.setColliders(&m_colliders); }

	// The solver holds a pointer to m_colliders: never copy or move one.
	ClothInstance(const ClothInstance&) = delete;
	ClothInstance& operator=(const ClothInstance&) = delete;

	bool buildGrid(const ClothGridDesc& desc);

	// The grid a ClothDef describes in a given frame: top edge centred on the
	// frame's origin along its +X, hanging down its -Y (or lying along its +Z
	// when def.flat). 'frame' should carry rotation and translation only.
	static ClothGridDesc gridFromDef(const ClothDef& def, const irr::core::matrix4& frame);

	// A torn-off piece as a cloth of its own: no pins, masses from 'massPerArea'
	// over its rest shape. False if it has no triangles.
	bool buildFromPiece(const ClothPiece& piece, float massPerArea);

	// Steps the solver. Each pin goes to
	//     pinTransform * (its world position at build) + pinOffset.
	// Then applies any tearing: triangles doomed since the last step plus the
	// solver's overstrained edges (see TEARING below). Asleep, it only checks
	// whether to wake (see SLEEPING).
	void step(float dtSeconds);

	// Moves the pins to this tick's targets; asleep, a pin that moved wakes
	// the cloth. step() calls it; ClothManager calls it first so it knows,
	// before gathering colliders, whether the cloth will run this tick.
	void updatePins();

	// --- sleeping ---------------------------------------------------------------
	//
	// Most cloth in a level hangs still most of the time and cost full price
	// every tick (measured: 4 of 5 cloths in a scene at 0.0000 J). After
	// kSleepTicks steps with the free particles' RMS speed under kSleepSpeed it
	// is zeroed and stops simulating: step() returns at once and ClothManager
	// skips its collider gather and its mesh upload. It wakes on: damage (hits,
	// blasts, cuts, doom*), pushes, a released anchor, a pin target moving (its
	// entity or anchor body moved), gravity changing, or -- ClothManager's test
	// -- a moving body within reach (wake()).
	void setSleepEnabled(bool on) { m_sleepEnabled = on; if (!on) { m_asleep = false; m_quietTicks = 0; } }
	bool asleep() const { return m_asleep; }
	// Also marks the cloth DISTURBED for kFullRateTicks (LOD, below): every
	// wake() is something outside the cloth acting on it.
	void wake() { m_asleep = false; m_quietTicks = 0; m_fullRateTicks = kFullRateTicks; }

	static constexpr float kSleepSpeed = 0.03f;    // units/s, RMS over free particles
	static constexpr int   kSleepTicks = 30;       // steps that quiet in a row (0.5 s at 60 Hz)
	static constexpr float kPinWake    = 1.0e-4f;  // units a pin target may move without waking

	// --- LOD (ClothManager decides; see ClothManager.h, LOD) ----------------------
	// A cloth nobody looks at closely is stepped every Nth tick at the normal
	// dt: slow motion, same physics. Only while nothing outside drives it: a
	// pin moving (updatePins wakes) or any other wake() holds it at full rate
	// for this many ticks. ClothManager counts them down (ageDisturbance).
	static constexpr int kFullRateTicks = 30;
	bool disturbed() const      { return m_fullRateTicks > 0; }
	void ageDisturbance()       { if (m_fullRateTicks > 0) --m_fullRateTicks; }

	// Bumps whenever positions may have changed (every awake step, every
	// rebuild): a mesh drawing a sleeping cloth has nothing to upload.
	uint32_t motionVersion() const { return m_motionVersion; }

	// --- tearing (Phase 4a: holes) ----------------------------------------------
	//
	// Damage never edits the topology on the spot: it DOOMS triangles, and the
	// next step() removes them all in one pass -- a shotgun volley's pellets
	// cost one rebuild, not one each. The pass, in order:
	//   1. remove up to tearBudget() doomed triangles (the rest wait a tick:
	//      a long cut keeps opening instead of hitching one frame);
	//   2. find islands (particles joined by triangles);
	//   3. a PINLESS island splits off into pieces() -- or, if it is tiny
	//      (< kMinPieceParticles), is dropped as debris. If the cloth has no
	//      pins at all, its largest island stays;
	//   4. particles left with no triangle are culled, the rest compacted;
	//      pins on culled particles are dropped;
	//   5. masses are recomputed from what is left (a half-shredded banner
	//      weighs half), constraints rebuilt from the rest shape.
	// topologyVersion() bumps whenever this happened.
	//
	// A strain tear (an edge held over Params::tearStretch) SPLITS a vertex
	// instead (Phase 4b, see splitAt): the rip runs across the load and
	// nothing is removed.

	// Off = every doom* call is ignored (the manager turns it off in the
	// editor and per ClothDef::tearable). Strain tearing is Params::tearStretch.
	void setTearable(bool on) { m_tearable = on; }
	bool tearable() const     { return m_tearable; }

	// Max triangles removed per step (cloth_max_tears).
	void setTearBudget(int maxTriangles) { m_tearBudget = maxTriangles < 1 ? 1 : maxTriangles; }
	int  tearBudget() const              { return m_tearBudget; }

	static constexpr int kMinPieceParticles = 8;

	struct RayHit
	{
		float                t   = 0.0f;   // 0..1 along the segment
		uint32_t             tri = 0;      // index into triangles() / 3
		irr::core::vector3df point;        // world
		irr::core::vector3df normal;       // world, unit, facing the segment's start
	};

	// World-space segment against every live (not doomed) triangle; both faces.
	bool raycast(const irr::core::vector3df& from, const irr::core::vector3df& to, RayHit& out) const;
	// Every crossing, nearest first, at most 'maxHits' (a fold is two).
	size_t raycastAll(const irr::core::vector3df& from, const irr::core::vector3df& to,
	                  std::vector<RayHit>& out, size_t maxHits) const;

	// Dooms live triangles. Each returns how many it newly doomed.
	int doomTriangle(uint32_t tri);
	// Every triangle within 'radius' of a world point.
	int doomSphere(const irr::core::vector3df& centre, float radius);
	// Every triangle within 'radius' of the segment from->to: a round of that
	// radius. Unlike a hole at the crossing point, this also cuts what a shot
	// CLIPS -- the rim of an earlier hole it passes through (so sustained fire
	// widens a hole and a tight burst cuts a clean line instead of a dotted
	// one), and the border of a cloth it grazes.
	int doomCapsule(const irr::core::vector3df& from, const irr::core::vector3df& to, float radius);
	// A blast: everything within radius * coreFraction, then each other
	// triangle within 'radius' with probability chance * (1 - d / radius)^2 --
	// a ragged hole, not a disc. Deterministic in 'seed'.
	int doomBlast(const irr::core::vector3df& centre, float radius, float coreFraction, float chance, uint32_t seed);

	// Velocity kicks to free particles within 'radius' of a world point,
	// fading linearly to nothing at the edge. pushRadial is a blast: along
	// each particle's surface normal, away from the centre (plus a little
	// radial), since in-plane pushes do nothing to inextensible cloth.
	void pushSphere(const irr::core::vector3df& centre, float radius, const irr::core::vector3df& dv);
	void pushRadial(const irr::core::vector3df& centre, float radius, float speed);

	// --- tearing (Phase 4b: clean cuts) ------------------------------------------
	//
	// A BLADE: the segment a0-b0 sweeping to a1-b1 (a0 == a1 for a fan swung
	// from one pivot). Unlike doom*, a cut removes nothing and edits the
	// topology on the spot:
	//   - every cloth edge the swept quad crosses gets a new point there
	//     (position, rest shape, UV interpolated -- the texture runs on);
	//   - a triangle the blade went right through is re-split into three
	//     along the cut line, and the points inside the cut are doubled, one
	//     per side, so the cloth parts along a straight line;
	//   - where the cut ENDS inside the cloth the point stays single, so the
	//     slit closes there instead of leaving a crack.
	// Then the same finish as a tear: islands, pieces, masses, constraints.
	// A banner slashed across falls in two. Returns edges crossed (0 = miss).
	int cut(const irr::core::vector3df& a0, const irr::core::vector3df& b0,
	        const irr::core::vector3df& a1, const irr::core::vector3df& b1);
	// The same against any blade surface: 'count' world points, 3 per
	// triangle (a whole swing's fan in one cut, one rebuild).
	int cutSurface(const irr::core::vector3df* blade, size_t count);

	// The strain tear: split the free end of broken edge (i, j) by the plane
	// through it perpendicular to the edge (Mueller et al. 2007). Returns 1 if
	// it split. Call finishTopologyEdit after (splitOverstrained does).
	int splitAt(uint32_t i, uint32_t j);

	// --- holes (round, via the damage mask) ----------------------------------------
	//
	// What weapons use (ClothManager::shoot / explode). A hit PAINTS a round,
	// frayed, scorch-rimmed hole into the sheet's damage mask -- the renderer
	// draws the sheet through it -- and the next step() CARVES the geometry
	// along the same outline:
	//   1. a hole smaller than a triangle gets a new point at its centre;
	//   2. edges the hole bites into without reaching either end are split
	//      at the deepest point;
	//   3. every edge between a point inside the hole and one outside is cut
	//      where the outline crosses it (4b's split, one point -- the inside
	//      goes anyway), and every triangle whose centre is in the hole goes.
	// So the physical hole follows the drawn one: a burst that cuts a visible
	// line through a banner also parts it. Where the outline passes close to a
	// vertex, the vertex SNAPS onto it instead of a sliver point going in. An
	// EDGE FLOOR (half of kMinCellFraction x the original cell) holds for
	// every edge any step makes -- overlapping holes otherwise refine one spot
	// forever. Past kMaxParticles the carve falls back to whole triangles.
	// Rays (raycast*) pass through painted holes.
	//
	// A round of 'radius' along from->to: a hole wherever it meets the cloth,
	// and on the rim of an older hole it clips (a fat ray, like doomCapsule).
	// Returns holes painted.
	int shootHole(const irr::core::vector3df& from, const irr::core::vector3df& to, float radius);
	// A blast: overlapping frayed holes over every triangle within
	// radius * coreFraction, scattered ones (probability chance * (1 - d /
	// radius)^2) out to 'radius'; all scorched. Deterministic in 'seed'.
	int blastHole(const irr::core::vector3df& centre, float radius, float coreFraction, float chance, uint32_t seed);

	// Null until the first hole. Shared with the pieces torn off this sheet.
	const ClothDamageMask* mask() const { return m_mask.get(); }
	std::shared_ptr<ClothDamageMask> sharedMask() const { return m_mask; }
	// The sheet the mask maps (world units), and its original cell size.
	float sheetWidth() const  { return m_sheetW; }
	float sheetHeight() const { return m_sheetH; }
	float cellSize() const    { return m_cellSize; }

	// Segments along the sheet's longer side (a piece keeps its parent's).
	// What a correction has to cross in one sweep: ClothManager scales the
	// substeps with it (see RESOLUTION in ClothSolver.h).
	int resolution() const { return m_resolution; }

	// Holes painted but not carved yet (the next step carves them).
	size_t pendingHoles() const { return m_pendingHoles.size(); }
	int    holeCount() const    { return m_holeCount; }   // painted since build

	// Never split an edge shorter than this x cellSize().
	static constexpr float kMinCellFraction = 0.2f;
	// Cuts and carves stop adding points past this (the mesh draws every
	// particle twice with 16-bit indices: 32767 is the hard ceiling).
	static constexpr size_t kMaxParticles = 16000;

	// Carves the pending holes now (step() does this itself). For tests.
	void carve();

	size_t doomedCount() const { return m_doomedList.size(); }
	int    cutTotal() const    { return m_cutTotal; }     // edges cut since build
	int    splitTotal() const  { return m_splitTotal; }   // vertices split by strain since build

	// Pieces the last step() split off. The owner takes them (std::move + clear).
	std::vector<ClothPiece>& pieces() { return m_pieces; }

	uint32_t topologyVersion() const { return m_topologyVersion; }
	int      tornTotal() const       { return m_tornTotal; }   // triangles removed since build

	// Runs the tear pass now (step() does this itself). Exposed for tests.
	void applyTears();

	// --- pins and what holds them --------------------------------------------
	//
	// Every pin belongs to a SLOT: what it is attached to. Each slot has a
	// transform from the frame its anchor was in when the cloth was built to
	// the frame it is in now (current * inverse(built)); identity = stay put.
	//   kSlotSelf  the cloth's own entity (ClothSystem sets it every frame)
	//   kSlotA/B   another entity or physics body (ClothManager, every tick)
	// A slot whose anchor is gone is RELEASED: its pins become free particles.
	enum { kSlotSelf = 0, kSlotA = 1, kSlotB = 2, kSlotCount = 3 };

	void setSlotTransform(int slot, const irr::core::matrix4& m) { m_slotTransform[slot] = m; }
	const irr::core::matrix4& slotTransform(int slot) const { return m_slotTransform[slot]; }

	// The own-entity slot (kept under its Phase 1 name).
	void setPinTransform(const irr::core::matrix4& m) { m_slotTransform[kSlotSelf] = m; }
	const irr::core::matrix4& pinTransform() const { return m_slotTransform[kSlotSelf]; }

	// k indexes pins(), not particles.
	void    setPinSlot(size_t k, uint8_t slot) { m_pinSlot[k] = slot; }
	uint8_t pinSlot(size_t k) const            { return m_pinSlot[k]; }
	bool    pinIsCustom(size_t k) const        { return m_pinCustom[k] != 0; }
	const irr::core::vector3df& pinRestWorld(size_t k) const { return m_pinRestWorld[k]; }

	// Unpins every pin in 'slot' (they fall with the rest of the cloth) and
	// rebuilds tethers / solve order. Returns how many were released.
	int releaseSlot(int slot);

	// Translates every pin on top of the pin transform. Phase 0's stand-in for
	// anchors (cloth_follow drags a cloth around with the camera).
	void setPinOffset(const irr::core::vector3df& offset) { m_pinOffset = offset; }
	const irr::core::vector3df& pinOffset() const { return m_pinOffset; }

	uint32_t id() const { return m_id; }

	ClothSolver&       solver()       { return m_solver; }
	const ClothSolver& solver() const { return m_solver; }

	// What this cloth collides with, in LOCAL coordinates (origin()). Filled
	// by ClothManager from PhysX before each step; tests fill it by hand. It
	// is re-gathered every tick, so the origin re-centring never makes it stale.
	ClothColliderSet&       colliders()       { return m_colliders; }
	const ClothColliderSet& colliders() const { return m_colliders; }

	// 3 indices per triangle. Stable until tearing (Phase 4) edits it.
	const std::vector<uint32_t>& triangles() const { return m_tris; }
	const std::vector<uint32_t>& pins()      const { return m_pinIndices; }

	// Texture coordinates per particle, 0..1 across (u) and down (v) the sheet.
	const std::vector<irr::core::vector2df>& uvs() const { return m_uv; }

	// World-space bounds of the particles.
	irr::core::aabbox3df bounds() const;

	const irr::core::vector3df& origin() const { return m_origin; }
	irr::core::vector3df worldPosition(uint32_t i) const
	{
		const ClothVec3& p = m_solver.positions()[i];
		return m_origin + irr::core::vector3df(p.x, p.y, p.z);
	}

	static constexpr float kRebaseDistance = 32.0f;

	// Wall time of the last step(), milliseconds.
	float lastStepMs() const { return m_lastStepMs; }

private:
	uint32_t m_id;

	ClothSolver      m_solver;
	ClothColliderSet m_colliders;

	std::vector<uint32_t>  m_tris;
	std::vector<uint32_t>  m_pinIndices;
	std::vector<irr::core::vector2df> m_uv;

	// WORLD, not local: they are anchor points, and staying in world space
	// keeps them independent of the origin re-centring.
	std::vector<irr::core::vector3df> m_pinRestWorld;
	std::vector<uint8_t>              m_pinSlot;     // per pin: kSlotSelf / A / B
	std::vector<uint8_t>              m_pinCustom;   // per pin: hand-placed?
	irr::core::matrix4                m_slotTransform[kSlotCount];   // identity by construction

	irr::core::vector3df m_origin    = irr::core::vector3df(0.0f, 0.0f, 0.0f);
	irr::core::vector3df m_pinOffset = irr::core::vector3df(0.0f, 0.0f, 0.0f);

	float m_lastStepMs = 0.0f;

	// --- tearing -----------------------------------------------------------------
	void recomputeMasses();
	void updateSleep();
	void splitOverstrained();
	// After any topology edit: islands -> pieces/debris -> compact -> masses ->
	// constraints. 'remove' flags triangles to delete (one per triangle).
	void finishTopologyEdit(const std::vector<char>& remove);
	// New free particle at fraction s along a->b (rest shape, UV, velocity too).
	uint32_t addParticleLike(uint32_t a, uint32_t b, float s);
	// A copy of particle a; a pinned one is pinned to the same anchor.
	uint32_t duplicateParticle(uint32_t a);
	// New free particle at barycentric (l0, l1, l2) of triangle (a, b, c).
	uint32_t addParticleBary(uint32_t a, uint32_t b, uint32_t c, float l0, float l1, float l2);
	ClothDamageMask& ensureMask();
	// Gives every flap hanging off v by that point alone its own copy of v.
	void splitFans(uint32_t v);

	float                 m_massPerArea = 0.25f;
	bool                  m_tearable    = true;
	int                   m_tearBudget  = 512;
	std::vector<char>     m_doomed;        // per triangle
	std::vector<uint32_t> m_doomedList;    // the same, in the order they were doomed
	std::vector<ClothPiece> m_pieces;
	uint32_t              m_topologyVersion = 0;
	int                   m_tornTotal       = 0;
	int                   m_cutTotal        = 0;
	int                   m_splitTotal      = 0;

	// --- holes ---------------------------------------------------------------------
	struct PendingHole
	{
		float u0, v0, u1, v1;   // UV box the hole (and its fray) can reach
		float u, v;             // centre
	};
	std::shared_ptr<ClothDamageMask> m_mask;
	std::vector<PendingHole>         m_pendingHoles;
	float m_sheetW   = 1.0f;
	float m_sheetH   = 1.0f;
	float m_cellSize = 0.1f;
	int   m_resolution = 20;
	int   m_holeCount = 0;

	// --- sleeping ---------------------------------------------------------------
	bool      m_sleepEnabled  = true;
	bool      m_asleep        = false;
	int       m_quietTicks    = 0;
	int       m_fullRateTicks = 0;
	ClothVec3 m_sleepGravity;
	uint32_t  m_motionVersion = 0;
};
