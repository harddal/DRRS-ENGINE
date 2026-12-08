#pragma once

#include <cmath>
#include <cstdint>
#include <vector>

#include "ClothColliders.h"
#include "ClothMath.h"

// ---------------------------------------------------------------------------
// XPBD cloth solver core (To Do Lists/cloth_solver_plan.md, Phase 0).
//
// Pure maths: no Irrlicht, no PhysX. ClothInstance builds one of these from a
// mesh and ClothManager ticks it, but the solver itself only knows particles
// and constraints, so ClothTests can drive it headless and a later phase can
// hand whole instances to worker threads.
//
// METHOD: Extended Position-Based Dynamics with SMALL STEPS (Macklin et al.
// 2019): many substeps per tick, ONE constraint iteration per substep, the
// Lagrange multiplier starting at zero every substep. Compliance (alpha) is in
// real units (m/N), so stiffness does not drift when the substep count or the
// tick rate changes -- which plain PBD stiffness does.
//
// CONSTRAINTS (all distance constraints, which keeps the inner loop to one
// kind of maths):
//   STRETCH  every mesh edge.
//   BEND     the two vertices opposite an interior edge. On a triangulated
//            grid the one across a quad's diagonal IS the quad's other
//            diagonal, so this covers shear as well; no separate shear set.
//   TETHER   free particle -> nearest pinned particle, a max-distance-only
//            (inequality) constraint at the GEODESIC rest distance. Stops a
//            hanging cloth from stretching like rubber under its own weight
//            without paying for extra iterations. Geodesic >= straight-line,
//            so a tether never fights the rest shape.
//
// PINS are kinematic particles (inverse mass 0). setPinTarget() moves one;
// step() interpolates it across the substeps, so a pin dragged a long way in
// one tick pulls the cloth smoothly instead of teleporting.
//
// CONSTRAINT ORDER IS LOAD-BEARING. One Gauss-Seidel sweep per substep makes
// the sweep order part of the integrator. Solving in the order the triangles
// list the edges excites a self-amplifying in-plane swirl: a flat sheet
// hanging at rest gains energy from nothing once the bend constraints are
// too soft to damp it, which is where they always end up at high substep
// counts (alpha / h^2 grows). Measured: 32 substeps, KE 0 -> 40 J in 1 s.
// Ordering by distance from the pins (stretch first, then bend) is stable at
// every setting tried, and converges better: hanging stretch error 2.8% ->
// 0.07%. Even a random order is stable; the triangle order is a resonance.
// rebuildPinData() sorts; anything that edits m_dist must call it after.
// Re-measured 2026-12-02 at 24..64 segments: a random order and an
// interleaved (stretch and bend mixed, still outward) order both settle a
// flapping sheet better at 8 substeps -- the interleaved one by far -- but go
// UNSTABLE once substeps rise (12+ substeps at 48+ segments: a hanging banner
// at 2.3x stretch). Stretch-then-bend outward stays stable at every count, so
// it stays; convergence at high resolution comes from substeps instead.
//
// RESOLUTION: one sweep per substep moves a correction only so far across the
// sheet, so the substeps a cloth needs grow with its segment count (64
// segments at 8 substeps: a flag that never settles, a drape stretched 2.4x
// over a box -- past the tear threshold, so it ripped itself). ClothManager
// scales substeps with ClothInstance::resolution() for that reason.
//
// PRECISION: positions are LOCAL to whatever origin the owner chose (see
// ClothInstance). At 8+ substeps gravity moves a particle g*h^2 ~ 1e-4 units
// per substep, which is ~2 float ulps at 1000 units from the origin -- a sheet
// simulated in raw world coordinates there freezes or jitters. translate()
// lets the owner re-centre.
//
// SELF-COLLISION: vertex vs triangle, the sheet against itself. Without it a
// sheet folds straight through itself and stays tangled (a 32-segment sheet
// dropped in a heap: ~490 edges through triangles; with it, 0).
//   GATHER (gatherSelfPairs): particles go in a spatial hash; each triangle
//   queries its swept box. A pair is kept when the particle is not one of
//   the triangle's corners, was not already within 2 x selfThickness of it
//   in the REST shape (neighbours across a sharp fold: bending owns those),
//   and can get within the band this step judged by THEIR RELATIVE motion
//   (in the frame of the cloth's mean velocity: a falling sheet otherwise
//   gathered 300k pairs before touching anything), plus a skin of
//   kSelfSkin x th. The list is KEPT across steps (selfListValid) until a
//   particle has drifted half the skin relative to the sheet since the
//   gather -- a resting heap re-gathers rarely, a flapping flag every tick.
//   RESOLVE (resolveSelf), every substep after the tethers, before the world:
//   a pair is looked at only within kSelfTrackBand x th of the triangle's
//   plane and while the particle projects onto it (most pairs stop after one
//   cross product). Its SIDE is read when it comes in, from the substep's
//   START state (the last resolved one), and held while it stays -- a
//   particle driven through the sheet within a substep goes back the way it
//   came. A triangle that flips over within a substep (collapsing while it
//   whips) re-reads the side instead: pushing to the old side threw particles
//   the whole way through and blew a 48-segment heap up. The push keeps the
//   particle selfThickness off the plane, shared with the corners by inverse
//   mass and barycentric weight; climbing out of a deep first contact is
//   capped at kSelfRecoverSpeed so it never pops. Positional friction like
//   the colliders'.
//   Run before the distance constraints instead (so inextensibility has the
//   last word): more crossings, and heaps never settled. Edge-edge crossings
//   are not handled; vertices catch them at the resolutions used.
//
// UNITS: seconds in, world units out. ClothManager converts the engine's
// MILLISECOND dt before it gets here.
// ---------------------------------------------------------------------------

class ClothSolver
{
public:
	enum ConstraintKind : uint8_t
	{
		CK_STRETCH = 0,
		CK_BEND    = 1,
	};

	struct Params
	{
		// Substeps per step() call. 8 at 60 Hz = 480 Hz solver rate.
		int   substeps          = 8;

		// XPBD compliance, m/N. 0 = inextensible. Bend is the cloth's
		// "stiffness": ~1e-4 reads as canvas, ~1e-2 as silk.
		float stretchCompliance = 0.0f;
		float bendCompliance    = 1.0e-3f;

		// Linear velocity damping, per SECOND (v *= 1 - damping*h per
		// substep). Stand-in for air drag until the aerodynamic model lands.
		float damping           = 0.5f;


		// Tethers on/off and their allowance over the geodesic rest distance.
		bool  tethers           = true;
		float tetherSlack       = 1.01f;

		// Collision (Phase 2): particle radius -- the cloth's thickness, how
		// far it stays off any surface -- and positional friction coefficient.
		float thickness = 0.03f;
		float friction  = 0.5f;

		// Self-collision (see SELF-COLLISION below): a particle stays
		// selfThickness off every triangle of its own sheet it is not part
		// of. Off by default HERE (headless tests opt in); ClothDef turns it
		// on for game cloth.
		bool  selfCollision = false;
		float selfThickness = 0.015f;
		float selfFriction  = 0.3f;

		// World acceleration. ClothManager overwrites it with the PhysX scene's
		// gravity every tick, so cloth falls at the same game-feel rate as
		// props (PHYSX_DEFAULT_GRAVITY is 4 x 9.81 on purpose).
		ClothVec3 gravity       = ClothVec3(0.0f, -39.24f, 0.0f);

		// Strain tearing (Phase 4a): a STRETCH edge longer than tearStretch x
		// its rest length at the end of tearTicks consecutive step()s is
		// reported by overstrained(). 0 = off. Measured once per step, after
		// collisions (the only thing that can hold an edge open against an
		// inextensible solve), so a brief spike inside one tick never counts.
		float tearStretch       = 0.0f;
		int   tearTicks         = 3;
	};

	struct Distance
	{
		uint32_t i, j;
		float    rest;
		uint8_t  kind;
		uint8_t  strainTicks;   // consecutive steps over tearStretch (STRETCH only)
	};

	struct Tether
	{
		uint32_t particle;
		uint32_t anchor;     // always a pinned particle
		float    geodesic;   // rest distance along the mesh; slack applied at solve time
	};

	// --- building ----------------------------------------------------------

	void clear();

	// mass in kg; must be > 0 (pinning is separate, see setPinned).
	uint32_t addParticle(const ClothVec3& position, float mass);

	// Stretch constraints for every unique edge, bend constraints across every
	// interior edge. Rest lengths come from the CURRENT positions, which are
	// also kept as the REST SHAPE (restPositions()). Call once, after all
	// particles are added and pinned. 'tris' holds 3 indices per triangle.
	// Ends with rebuildPinData().
	void buildFromTriangles(const std::vector<uint32_t>& tris);

	// Same, but rest lengths come from the stored rest shape, not the current
	// positions: the topology edit after a tear, where the cloth is deformed.
	// Strain counters restart. Ends with rebuildPinData().
	void rebuildTopology(const std::vector<uint32_t>& tris);

	// Replaces the rest shape (a cloth built from a torn piece: its rest shape
	// is its parent's, not where it is now). Sizes must match.
	void setRestPositions(const std::vector<ClothVec3>& rest) { if (rest.size() == m_x.size()) m_rest = rest; }
	const std::vector<ClothVec3>& restPositions() const { return m_rest; }
	// One particle's (a point a cut created, Phase 4b). Call rebuildTopology after.
	void setRestPosition(uint32_t i, const ClothVec3& p) { if (i < m_rest.size()) m_rest[i] = p; }

	// Keeps the particles with keep[i] != 0, in order; remap[old] = new index
	// or UINT32_MAX. Constraints and tethers are DROPPED (the caller follows up
	// with rebuildTopology on remapped triangles).
	void compact(const std::vector<char>& keep, std::vector<uint32_t>& remap);

	// Mass in kg (> 0). A pinned particle stays pinned.
	void setMass(uint32_t i, float mass);

	void setPinned(uint32_t i, bool pinned);
	bool isPinned(uint32_t i) const { return m_invMass[i] == 0.0f; }

	// Multi-source Dijkstra over the stretch edges from every pinned particle,
	// then: tethers (free particle -> nearest pin, geodesic rest distance) and
	// the constraint SOLVE ORDER (see the header comment). Islands with no pin
	// get no tethers and are ordered outward from their lowest-index particle.
	// Call after any pin change or topology edit.
	void rebuildPinData();

	// Shifts every position (and pin start/target) by -delta: the owner moved
	// its local origin by +delta. Velocities are unaffected.
	void translate(const ClothVec3& delta);

	// Where a pinned particle should be at the END of the next step().
	void setPinTarget(uint32_t i, const ClothVec3& p) { m_pinTarget[i] = p; }

	// What to collide with each substep (not owned; null = nothing). Local
	// coordinates, like the positions. See ClothColliders.h.
	void setColliders(const ClothColliderSet* set) { m_colliders = set; }

	// Free particles only (a pinned particle's velocity is always zero).
	void setVelocity(uint32_t i, const ClothVec3& v) { if (m_invMass[i] != 0.0f) m_v[i] = v; }
	// Moves a FREE particle (a hole's outline snapping onto it); velocity kept.
	void setPosition(uint32_t i, const ClothVec3& p) { if (m_invMass[i] != 0.0f) { m_x[i] = p; m_prev[i] = p; } }
	void addVelocity(uint32_t i, const ClothVec3& dv) { if (m_invMass[i] != 0.0f) m_v[i] += dv; }

	// --- simulation --------------------------------------------------------

	void step(float dtSeconds);

	Params&       params()       { return m_params; }
	const Params& params() const { return m_params; }

	// --- inspection --------------------------------------------------------

	size_t particleCount() const { return m_x.size(); }

	const std::vector<ClothVec3>& positions()  const { return m_x; }
	const std::vector<ClothVec3>& velocities() const { return m_v; }
	const std::vector<Distance>&  distances()  const { return m_dist; }
	const std::vector<Tether>&    tethers()    const { return m_tethers; }
	float mass(uint32_t i) const { return m_mass[i]; }

	// Largest len/rest over the STRETCH constraints after the last step().
	// The number tearing will key off; also the tether self-test's metric.
	float maxStretchRatio() const { return m_maxStretch; }

	// STRETCH edges (i, j pairs, flattened) that passed the tear test in the
	// last step(). Params::tearStretch 0 = always empty.
	const std::vector<uint32_t>& overstrained() const { return m_overstrained; }

	// 0.5 * m * v^2 summed over free particles.
	float kineticEnergy() const;

	// False once any position has gone NaN/inf. Checked once per step (a
	// running sum, not a per-particle branch in the hot loop).
	bool finite() const { return m_finite; }

	size_t countKind(ConstraintKind k) const;

	// Particles touching a collider at the end of the last step().
	int lastContacts() const { return m_lastContacts; }

	// Self-collision: candidate pairs gathered for the last step(), and the
	// ones pushing in its last substep.
	size_t selfPairCount()    const { return m_selfPairs.size(); }
	size_t selfGatherCount()  const { return m_selfGathers; }   // lifetime total (the list is reused while it can be)
	int    lastSelfContacts() const { return m_lastSelfContacts; }
	// The triangles the solver knows (3 indices each), from rebuildTopology.
	const std::vector<uint32_t>& triangles() const { return m_tris; }

	// --- two-way coupling (Phase 3) -------------------------------------------
	// Summed over the last step() (all substeps): impulses (mass x units/s)
	// the cloth exerted, for the owner to hand to PhysX.
	//
	// pinImpulse()[i]: on pinned particle i, from every constraint and tether
	//   pulling on it -- the reaction a hanging cloth's weight puts on its rail.
	// contactImpulse()/contactAngular()[m]: on the body behind collider motion
	//   m (index 0 = static, unused), linear and about that body's centre of
	//   mass -- a tarp's weight on the crate under it, a dragged curtain's
	//   friction.
	const std::vector<ClothVec3>& pinImpulse()     const { return m_pinImpulse; }
	const std::vector<ClothVec3>& contactImpulse() const { return m_contactLin; }
	const std::vector<ClothVec3>& contactAngular() const { return m_contactAng; }

private:
	Params m_params;

	// Structure of arrays: the substep loop walks each array linearly.
	std::vector<ClothVec3> m_x;
	std::vector<ClothVec3> m_prev;
	std::vector<ClothVec3> m_v;
	std::vector<float>     m_mass;
	std::vector<float>     m_invMass;
	std::vector<ClothVec3> m_pinFrom;    // pin position at the start of the step
	std::vector<ClothVec3> m_pinTarget;  // ... and where it ends up
	std::vector<ClothVec3> m_rest;       // rest shape; NOT re-centred (only differences are used)

	std::vector<Distance> m_dist;
	std::vector<uint32_t> m_overstrained;
	std::vector<Tether>   m_tethers;

	const ClothColliderSet* m_colliders = nullptr;

	// Self-collision (see the header comment).
	struct SelfPair
	{
		uint32_t p;      // particle
		uint32_t t;      // triangle (index into m_tris / 3)
		float    gap;    // sided distance off the plane after the last resolve
		int8_t   side;   // +1 / -1 while over the triangle, 0 = not over it
	};
	static constexpr float kSelfRecoverSpeed = 1.0f;   // units/s out of a deep first contact
	static constexpr float kSelfTrackBand    = 2.0f;   // x selfThickness: pairs within it keep their side
	static constexpr float kSelfSkin         = 1.0f;   // x selfThickness: extra gather reach, so a list lasts several ticks (2: 6 vs 16 re-gathers a second on a resting heap, but 9.2 vs 5.6 ms/tick on a moving 48-segment one)
	void predictSelfMotion(float dtSeconds);
	bool selfListValid() const;
	void gatherSelfPairs(float dtSeconds);
	int  resolveSelf(float h);
	std::vector<uint32_t> m_tris;
	std::vector<SelfPair> m_selfPairs;
	std::vector<uint32_t> m_hashStart, m_hashItems, m_seen;   // gather scratch
	std::vector<ClothVec3> m_disp;     // predicted motion this step, relative to the sheet
	std::vector<ClothVec3> m_selfX;    // positions at the last gather; empty = gather next step
	float  m_selfTh      = 0.0f;       // the thickness it was gathered for
	size_t m_selfGathers = 0;
	int m_lastSelfContacts = 0;

	std::vector<ClothVec3> m_pinImpulse;   // per particle (pinned ones only non-zero)
	std::vector<ClothVec3> m_contactLin;   // per collider motion
	std::vector<ClothVec3> m_contactAng;

	float m_maxStretch   = 1.0f;
	bool  m_finite       = true;
	int   m_lastContacts = 0;
};
