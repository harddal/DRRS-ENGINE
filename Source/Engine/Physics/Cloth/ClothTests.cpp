#include "ClothTests.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>

#include <spdlog/spdlog.h>

#include "ClothInstance.h"

// No std::snprintf: Irrlicht #defines snprintf (to sprintf_s on MSVC), which
// turns the qualified name into "std::sprintf_s" -- not a member of std.

namespace
{
	int s_pass = 0;
	int s_fail = 0;

	void check(bool ok, const char* name, const std::string& detail)
	{
		if (ok)
		{
			++s_pass;
			spdlog::info("[cloth_test] PASS {} ({})", name, detail);
		}
		else
		{
			++s_fail;
			spdlog::error("[cloth_test] FAIL {} ({})", name, detail);
		}
	}

	std::string fmt(const char* f, double a, double b = 0.0, double c = 0.0)
	{
		char buf[256];
		snprintf(buf, sizeof(buf), f, a, b, c);
		return buf;
	}

	const float kTick = 1.0f / 60.0f;
	const float kG    = -39.24f;   // the scene's game-feel gravity

	ClothGridDesc grid(int res, ClothPinMode pin, float size = 2.0f,
	                   const irr::core::vector3df& origin = irr::core::vector3df(0.0f, 10.0f, 0.0f))
	{
		ClothGridDesc d;
		d.origin = origin;
		d.axisU  = irr::core::vector3df(1.0f, 0.0f, 0.0f);
		d.axisV  = irr::core::vector3df(0.0f, -1.0f, 0.0f);
		d.width = d.height = size;
		d.resU = d.resV = res;
		d.pin = pin;
		return d;
	}

	void setup(ClothInstance& c, const ClothGridDesc& d)
	{
		c.buildGrid(d);
		c.solver().params().gravity = ClothVec3(0.0f, kG, 0.0f);
		// These tests are of the SOLVER: a cloth that fell asleep would pass a
		// stability test without being tested. testSleep turns it back on.
		c.setSleepEnabled(false);
	}

	void run(ClothInstance& c, float seconds)
	{
		const int ticks = static_cast<int>(seconds / kTick + 0.5f);
		for (int i = 0; i < ticks; ++i)
			c.step(kTick);
	}

	// WORLD-space centroid (solver positions are local to the instance origin,
	// which moves when the cloth re-centres).
	irr::core::vector3df centroid(const ClothInstance& c)
	{
		irr::core::vector3df sum(0.0f, 0.0f, 0.0f);
		const uint32_t n = static_cast<uint32_t>(c.solver().particleCount());
		for (uint32_t i = 0; i < n; ++i)
			sum += c.worldPosition(i);
		return sum / static_cast<float>(n);
	}

	float lowestY(const ClothInstance& c)
	{
		float y = 1e30f;
		const uint32_t n = static_cast<uint32_t>(c.solver().particleCount());
		for (uint32_t i = 0; i < n; ++i)
			if (c.worldPosition(i).Y < y)
				y = c.worldPosition(i).Y;
		return y;
	}

	// -----------------------------------------------------------------------

	void testTopology()
	{
		// 4 x 4 segments: 25 particles. Edges: 20 horizontal + 20 vertical +
		// 16 diagonals = 56. Boundary edges = 16, so interior (bend) = 40.
		ClothInstance c(1);
		setup(c, grid(4, CPM_TOP_EDGE));
		const ClothSolver& s = c.solver();

		check(s.particleCount() == 25, "topology/particles", fmt("%.0f", (double)s.particleCount()));
		check(s.countKind(ClothSolver::CK_STRETCH) == 56, "topology/stretch",
		      fmt("%.0f (want 56)", (double)s.countKind(ClothSolver::CK_STRETCH)));
		check(s.countKind(ClothSolver::CK_BEND) == 40, "topology/bend",
		      fmt("%.0f (want 40)", (double)s.countKind(ClothSolver::CK_BEND)));
		check(s.tethers().size() == 20, "topology/tethers",
		      fmt("%.0f (want 20: every non-pinned particle)", (double)s.tethers().size()));

		float total = 0.0f;
		for (uint32_t i = 0; i < s.particleCount(); ++i)
			total += s.mass(i);
		const float want = 2.0f * 2.0f * 0.25f;   // area * massPerArea
		check(std::fabs(total - want) < 1.0e-4f, "topology/mass", fmt("%.5f kg (want %.5f)", total, want));

		// Geodesic tether to the bottom-left corner: straight down the left
		// edge, 2.0 units, since its nearest pin is directly above it.
		float geo = -1.0f;
		for (const auto& t : s.tethers())
			if (t.particle == 20)
				geo = t.geodesic;
		check(std::fabs(geo - 2.0f) < 1.0e-4f, "topology/tether_geodesic", fmt("%.5f (want 2.0)", geo));

		// Solve order: all stretch before any bend (see ClothSolver.h).
		bool sawBend = false, ordered = true;
		for (const auto& d : s.distances())
		{
			if (d.kind == ClothSolver::CK_BEND) sawBend = true;
			else if (sawBend) ordered = false;
		}
		check(ordered, "topology/solve_order", "stretch constraints precede bend");
	}

	void testFreeFall()
	{
		// No pins, no damping: the centroid must follow 0.5 g t^2. Symplectic
		// Euler over N substeps over-shoots by a factor (1 + 1/N); at 480 Hz
		// for 1 s that is 0.2%, inside the 1% tolerance. Also catches a dt
		// unit slip (ms vs s), which is off by orders of magnitude.
		ClothInstance c(1);
		setup(c, grid(8, CPM_NONE));
		c.solver().params().damping = 0.0f;

		const float y0 = centroid(c).Y;
		run(c, 1.0f);
		const float drop = y0 - centroid(c).Y;
		const float want = -0.5f * kG * 1.0f;
		check(std::fabs(drop - want) / want < 0.01f, "freefall/distance", fmt("%.3f (want %.3f)", drop, want));
		check(c.solver().maxStretchRatio() < 1.001f, "freefall/no_deformation",
		      fmt("max stretch %.5f", c.solver().maxStretchRatio()));
	}

	void testRebase()
	{
		// 3 s of free fall is ~177 units: the instance re-centres its origin
		// several times on the way (kRebaseDistance). The world-space result
		// must not notice.
		ClothInstance c(1);
		setup(c, grid(8, CPM_NONE));
		c.solver().params().damping = 0.0f;

		const irr::core::vector3df o0 = c.origin();
		const float y0 = centroid(c).Y;
		run(c, 3.0f);
		const float drop = y0 - centroid(c).Y;
		const float want = -0.5f * kG * 9.0f;
		check(c.origin().getDistanceFrom(o0) > ClothInstance::kRebaseDistance, "rebase/origin_moved",
		      fmt("origin moved %.1f", c.origin().getDistanceFrom(o0)));
		check(std::fabs(drop - want) / want < 0.01f, "rebase/world_motion_continuous",
		      fmt("%.2f (want %.2f)", drop, want));
		check(c.solver().maxStretchRatio() < 1.001f, "rebase/no_deformation",
		      fmt("max stretch %.5f", c.solver().maxStretchRatio()));
	}

	void testHangingSettles()
	{
		// Built HORIZONTAL (axisV along +Z) and pinned along one edge, so it
		// swings down like a pendulum. A sheet built hanging straight down is
		// already at rest and would "settle" trivially. Damping 1.5/s: swing
		// energy decays ~e^(-1.5 t), so 6 s leaves ~1e-4 of the peak.
		ClothGridDesc d = grid(16, CPM_TOP_EDGE);
		d.axisV = irr::core::vector3df(0.0f, 0.0f, 1.0f);
		ClothInstance c(1);
		setup(c, d);
		c.solver().params().damping = 1.5f;
		const irr::core::vector3df pin0 = c.worldPosition(c.pins()[0]);

		float peakKE = 0.0f;
		for (int i = 0; i < 60; ++i)
		{
			c.step(kTick);
			const float ke = c.solver().kineticEnergy();
			if (ke > peakKE) peakKE = ke;
		}
		run(c, 6.0f);
		const float ke = c.solver().kineticEnergy();

		check(c.solver().finite(), "hanging/finite", "");
		check(ke < peakKE * 0.01f, "hanging/settles", fmt("KE %.6f J vs peak %.6f J", ke, peakKE));
		check(c.solver().maxStretchRatio() < 1.05f, "hanging/stretch",
		      fmt("max stretch %.4f (tethers + inextensible edges)", c.solver().maxStretchRatio()));

		const float moved = c.worldPosition(c.pins()[0]).getDistanceFrom(pin0);
		check(moved < 1.0e-5f, "hanging/pin_fixed", fmt("pin moved %.7f", moved));
	}

	void testFlatSheetAtRest()
	{
		// REGRESSION: the constraint-order resonance (ClothSolver.h). A flat
		// sheet built hanging at rest, bend effectively off. With edges solved
		// in triangle order this gained ~40 J from nothing in 1 s at 32
		// substeps (and ~1.5 J at 8 with bend off).
		//
		// Threshold 1e-3 J, not ~0: the build seeds a tiny out-of-plane
		// velocity (ClothInstance::buildGrid), and with NO bending stiffness the
		// sheet relaxes into ~2 cm wrinkles, peaking ~1e-3 J and decaying from
		// there (measured: still decaying with damping 0, so not an instability).
		// The resonance this guards against is 40 J.
		const int subs[] = { 8, 16, 32 };
		for (int sub : subs)
		{
			ClothInstance c(1);
			setup(c, grid(12, CPM_TOP_EDGE));
			c.solver().params().substeps = sub;
			c.solver().params().bendCompliance = 1.0f;
			run(c, 3.0f);
			const float ke = c.solver().kineticEnergy();
			char name[64];
			snprintf(name, sizeof(name), "stability/flat_sheet_at_rest_%d_substeps", sub);
			check(c.solver().finite() && ke < 1.0e-3f, name,
			      fmt("KE %.3g J, max stretch %.4f", ke, c.solver().maxStretchRatio()));
		}
	}

	void testFarFromOrigin()
	{
		// REGRESSION: float precision. At 32 substeps gravity moves a particle
		// ~1e-5 units per substep, below one float ulp at 1000 units. In raw
		// world coordinates this sheet did not fall AT ALL; local coordinates
		// make it identical to one at the origin.
		ClothInstance c(1);
		setup(c, grid(8, CPM_NONE, 2.0f, irr::core::vector3df(1000.0f, 1000.0f, 1000.0f)));
		c.solver().params().damping = 0.0f;
		c.solver().params().substeps = 32;

		const float y0 = centroid(c).Y;
		run(c, 1.0f);
		const float drop = y0 - centroid(c).Y;
		const float want = -0.5f * kG * 1.0f;
		check(std::fabs(drop - want) / want < 0.01f, "precision/freefall_at_1000_units",
		      fmt("%.3f (want %.3f)", drop, want));
	}

	void testTethersBoundStretch()
	{
		// A very stretchy sheet (soft stretch AND bend: distance-based bend
		// constraints are in-plane too and carry load). With tethers on, every
		// particle stays within slack x its geodesic distance of its pin; with
		// them off, the same sheet sags well past that.
		auto bottomDrop = [](bool tethers, float& worstTether) {
			ClothInstance c(1);
			setup(c, grid(16, CPM_TOP_EDGE));
			// 1e-1 m/N: ~0.6 N per edge here stretches each edge ~6 cm. (1e-2
			// only sags the sheet ~4 cm in total -- too stiff to show tethers.)
			c.solver().params().stretchCompliance = 1.0e-1f;
			c.solver().params().bendCompliance    = 1.0e-1f;
			c.solver().params().tethers = tethers;
			run(c, 4.0f);

			const ClothSolver& s = c.solver();
			worstTether = 0.0f;
			for (const auto& t : s.tethers())
			{
				const float r = (s.positions()[t.particle] - s.positions()[t.anchor]).length() / t.geodesic;
				if (r > worstTether) worstTether = r;
			}
			return 10.0f - lowestY(c);   // grid origin.y - lowest point
		};

		float worstOn = 0.0f, worstOff = 0.0f;
		const float dropOn  = bottomDrop(true, worstOn);
		const float dropOff = bottomDrop(false, worstOff);

		check(worstOn <= 1.01f + 1.0e-3f, "tethers/bound", fmt("worst ratio %.4f (slack 1.01)", worstOn));
		check(dropOff > dropOn + 0.05f, "tethers/effective",
		      fmt("drop with %.3f vs without %.3f", dropOn, dropOff));
	}

	void testMovingPins()
	{
		// Pins dragged 1 unit OUT of the sheet's plane (+Z) in one tick: the
		// sheet swings like a pendulum and, damped, comes to rest hanging
		// under its pins again, so its centroid moves the same 1 unit.
		// (An IN-plane drag is a bad test: a sheet pinned along a line has no
		// gravity restoring force in that plane, and a violent yank can leave
		// it in a different, equally valid, rest shape.)
		ClothInstance c(1);
		setup(c, grid(12, CPM_TOP_EDGE));
		c.solver().params().damping = 2.0f;
		run(c, 1.0f);
		const irr::core::vector3df before = centroid(c);

		c.setPinOffset(irr::core::vector3df(0.0f, 0.0f, 1.0f));
		run(c, 5.0f);

		float pinErr = 0.0f;
		for (uint32_t p : c.pins())
		{
			const float e = std::fabs(c.worldPosition(p).Z - 1.0f);
			if (e > pinErr) pinErr = e;
		}
		const irr::core::vector3df after = centroid(c);
		check(pinErr < 1.0e-4f, "pins/reach_target", fmt("worst pin error %.6f", pinErr));
		check(std::fabs((after.Z - before.Z) - 1.0f) < 0.02f, "pins/cloth_follows",
		      fmt("centroid moved %.4f (want 1.0)", after.Z - before.Z));
		check(c.solver().finite(), "pins/finite", "");
	}

	void testStability()
	{
		// Worst cases the manager can feed it: one substep, and the 50 ms
		// clamp. Must stay finite and bounded; looking good is not required.
		{
			ClothInstance c(1);
			setup(c, grid(24, CPM_TOP_CORNERS));
			c.solver().params().substeps = 1;
			run(c, 3.0f);
			check(c.solver().finite() && c.solver().maxStretchRatio() < 3.0f, "stability/one_substep",
			      fmt("finite %.0f, max stretch %.3f", c.solver().finite() ? 1.0 : 0.0,
			          c.solver().maxStretchRatio()));
		}
		{
			ClothInstance c(1);
			setup(c, grid(24, CPM_TOP_CORNERS));
			for (int i = 0; i < 60; ++i)
				c.step(0.05f);
			check(c.solver().finite() && c.solver().maxStretchRatio() < 3.0f, "stability/long_step",
			      fmt("finite %.0f, max stretch %.3f", c.solver().finite() ? 1.0 : 0.0,
			          c.solver().maxStretchRatio()));
		}
	}

	void testGridFromDef()
	{
		// Hanging: top edge centred on the frame origin along +X, sheet down -Y.
		ClothDef def;
		def.width = 2.0f; def.height = 1.0f; def.segmentsU = 4; def.segmentsV = 2; def.pin = CPM_TOP_EDGE;

		irr::core::matrix4 frame;
		frame.setTranslation(irr::core::vector3df(5.0f, 10.0f, -3.0f));

		ClothInstance c(1);
		c.buildGrid(ClothInstance::gridFromDef(def, frame));
		const uint32_t last = static_cast<uint32_t>(c.solver().particleCount() - 1);

		const irr::core::vector3df tl = c.worldPosition(0);
		const irr::core::vector3df br = c.worldPosition(last);
		check(tl.equals(irr::core::vector3df(4.0f, 10.0f, -3.0f), 1e-4f) &&
		      br.equals(irr::core::vector3df(6.0f, 9.0f, -3.0f), 1e-4f),
		      "def/hanging_layout", fmt("top-left (%.2f, %.2f, ...), bottom-right y %.2f", tl.X, tl.Y, br.Y));

		const auto& uv = c.uvs();
		check(uv.size() == c.solver().particleCount() && uv[0].equals(irr::core::vector2df(0.0f, 0.0f)) &&
		      uv[last].equals(irr::core::vector2df(1.0f, 1.0f)),
		      "def/uv_corners", fmt("last uv (%.2f, %.2f)", uv.empty() ? -1.0 : uv[last].X,
		                             uv.empty() ? -1.0 : uv[last].Y));

		// Flat: same top edge, sheet along +Z.
		def.flat = true;
		ClothInstance f(2);
		f.buildGrid(ClothInstance::gridFromDef(def, frame));
		const irr::core::vector3df fbr = f.worldPosition(last);
		check(fbr.equals(irr::core::vector3df(6.0f, 10.0f, -2.0f), 1e-4f), "def/flat_layout",
		      fmt("bottom-right (%.2f, %.2f, %.2f)", fbr.X, fbr.Y, fbr.Z));

		// Rotated 90 degrees about Y: the top edge follows the frame's X axis.
		def.flat = false;
		irr::core::matrix4 yaw;
		yaw.setRotationDegrees(irr::core::vector3df(0.0f, 90.0f, 0.0f));
		yaw.setTranslation(irr::core::vector3df(5.0f, 10.0f, -3.0f));
		irr::core::vector3df axis(1.0f, 0.0f, 0.0f);
		yaw.rotateVect(axis);

		ClothInstance r(3);
		r.buildGrid(ClothInstance::gridFromDef(def, yaw));
		const irr::core::vector3df edge = r.worldPosition(4) - r.worldPosition(0);   // along the top row
		check(edge.equals(axis * 2.0f, 1e-4f), "def/rotated_frame",
		      fmt("top edge (%.2f, %.2f, %.2f)", edge.X, edge.Y, edge.Z));
	}

	void testPinTransform()
	{
		// The entity moves 3 units and turns 90 degrees: every pin must land on
		// (new frame) * inverse(old frame) * (its rest position), and the sheet,
		// damped, must come to hang under them again.
		ClothDef def;
		def.width = 2.0f; def.height = 2.0f; def.segmentsU = 12; def.segmentsV = 12;
		def.pin = CPM_TOP_EDGE; def.damping = 2.0f;

		irr::core::matrix4 built;
		built.setTranslation(irr::core::vector3df(0.0f, 10.0f, 0.0f));

		ClothInstance c(1);
		c.buildGrid(ClothInstance::gridFromDef(def, built));
		c.solver().params().gravity = ClothVec3(0.0f, kG, 0.0f);
		c.solver().params().damping = def.damping;

		std::vector<irr::core::vector3df> rest;
		for (uint32_t p : c.pins())
			rest.push_back(c.worldPosition(p));

		irr::core::matrix4 now;
		now.setRotationDegrees(irr::core::vector3df(0.0f, 90.0f, 0.0f));
		now.setTranslation(irr::core::vector3df(3.0f, 10.0f, 0.0f));
		irr::core::matrix4 inv;
		built.getInverse(inv);
		const irr::core::matrix4 delta = now * inv;
		c.setPinTransform(delta);
		run(c, 6.0f);

		float worst = 0.0f;
		for (size_t k = 0; k < c.pins().size(); ++k)
		{
			irr::core::vector3df want = rest[k];
			delta.transformVect(want);
			const float e = c.worldPosition(c.pins()[k]).getDistanceFrom(want);
			if (e > worst) worst = e;
		}
		check(worst < 1.0e-3f, "pins/transform_target", fmt("worst pin error %.6f", worst));

		// Hanging under its moved top edge: the centroid sits on the new
		// vertical plane through (3, *, 0), i.e. x = 3 and z = 0.
		const irr::core::vector3df cen = centroid(c);
		check(std::fabs(cen.X - 3.0f) < 0.02f && std::fabs(cen.Z) < 0.02f, "pins/transform_cloth_follows",
		      fmt("centroid (%.3f, %.3f, %.3f)", cen.X, cen.Y, cen.Z));
		check(c.solver().finite(), "pins/transform_finite", "");
	}

	void testFlagDroops()
	{
		// A flag pinned along its vertical left edge must fold down the pole.
		// Its load lies in its own plane, so without the out-of-plane velocity
		// seed (ClothInstance::buildGrid) it hangs out sideways as a rigid board
		// forever. Measured with the seed: the free top corner falls ~2 units
		// (the flag's width) within 0.5 s.
		ClothDef def;
		def.width = 2.0f; def.height = 1.3f; def.segmentsU = 24; def.segmentsV = 16; def.pin = CPM_LEFT_EDGE;
		irr::core::matrix4 frame;
		frame.setTranslation(irr::core::vector3df(0.0f, 10.0f, 0.0f));

		ClothInstance c(1);
		c.buildGrid(ClothInstance::gridFromDef(def, frame));
		c.solver().params().gravity = ClothVec3(0.0f, kG, 0.0f);
		run(c, 2.0f);

		const float cornerY = c.worldPosition(24).Y;   // row 0, last column
		check(cornerY < 9.0f && c.solver().finite(), "flag/droops_down_pole",
		      fmt("free top corner at y %.2f (built at 10.0)", cornerY));
	}

	// --- collision (Phase 2) ---------------------------------------------------

	// A level sheet lying flat (axisV along +Z), centred over (0, y, 0).
	ClothGridDesc flatGrid(float size, int res, float y, ClothPinMode pin = CPM_NONE)
	{
		ClothGridDesc d;
		d.origin = irr::core::vector3df(-size * 0.5f, y, -size * 0.5f);
		d.axisU  = irr::core::vector3df(1.0f, 0.0f, 0.0f);
		d.axisV  = irr::core::vector3df(0.0f, 0.0f, 1.0f);
		d.width = d.height = size;
		d.resU = d.resV = res;
		d.pin = pin;
		return d;
	}

	ClothVec3 local(const ClothInstance& c, float x, float y, float z)
	{
		const irr::core::vector3df& o = c.origin();
		return ClothVec3(x - o.X, y - o.Y, z - o.Z);
	}

	// Smallest distance from any particle to the set's volumes (negative = inside).
	float minVolumeClearance(const ClothInstance& c)
	{
		float best = 3.0e38f;
		for (const ClothVec3& p : c.solver().positions())
		{
			const float d = clothVolumeDistance(c.colliders(), p);
			if (d < best) best = d;
		}
		return best;
	}

	void testCollideBox()
	{
		// A 2 x 2 sheet dropped centred onto a 1 x 1 x 1 box whose top is at y 1.5:
		// it must end up draped over it -- nothing inside, edges hanging down.
		ClothInstance c(1);
		setup(c, flatGrid(2.0f, 20, 2.5f));
		c.colliders().addBox(local(c, 0.0f, 1.0f, 0.0f), ClothVec3(1, 0, 0), ClothVec3(0, 1, 0), ClothVec3(0, 0, 1),
		                     ClothVec3(0.5f, 0.5f, 0.5f));
		run(c, 3.0f);

		const float thick = c.solver().params().thickness;
		const float clear = minVolumeClearance(c);
		check(clear >= thick - 2.0e-3f, "collide/box_no_penetration",
		      fmt("min clearance %.4f (thickness %.3f)", clear, thick));

		int hanging = 0;
		float highest = -1e30f;
		for (uint32_t i = 0; i < c.solver().particleCount(); ++i)
		{
			const irr::core::vector3df w = c.worldPosition(i);
			if (w.Y < 1.3f) ++hanging;
			if (w.Y > highest) highest = w.Y;
		}
		check(hanging > 40 && highest < 1.6f && c.solver().lastContacts() > 0, "collide/box_drapes",
		      fmt("%.0f particles hang below the top, highest y %.3f, %.0f touching", hanging, highest,
		          (double)c.solver().lastContacts()));
	}

	void testFloorNoTunnel()
	{
		// Dropped from 30 units: ~48 units/s at impact, ~0.1 units per substep
		// against a 0.03 thickness -- far more than one radius per substep. The
		// triangle floor's crossing test must still catch every particle.
		ClothInstance c(1);
		setup(c, flatGrid(2.0f, 12, 30.0f));
		const ClothVec3 a = local(c, -20, 0, -20), b = local(c, 20, 0, -20);
		const ClothVec3 d = local(c, 20, 0, 20),   e = local(c, -20, 0, 20);
		c.colliders().addTri(a, e, d);
		c.colliders().addTri(a, d, b);
		run(c, 3.0f);

		float lowest = 1e30f, highest = -1e30f;
		for (uint32_t i = 0; i < c.solver().particleCount(); ++i)
		{
			const float y = c.worldPosition(i).Y;
			if (y < lowest) lowest = y;
			if (y > highest) highest = y;
		}
		const float thick = c.solver().params().thickness;
		check(lowest >= thick - 2.0e-3f, "collide/floor_no_tunnel_at_48ms",
		      fmt("lowest particle y %.4f (thickness %.3f)", lowest, thick));
		check(highest < 0.3f, "collide/floor_lands", fmt("highest particle y %.3f", highest));
	}

	void testCollideVolumes()
	{
		struct Case { const char* name; int kind; };
		const Case cases[] = {
			{ "collide/sphere_no_penetration",  0 },
			{ "collide/capsule_no_penetration", 1 },
			{ "collide/convex_no_penetration",  2 },
			{ "collide/plane_no_penetration",   3 },
		};
		for (const Case& k : cases)
		{
			ClothInstance c(1);
			setup(c, flatGrid(2.0f, 20, 2.2f));
			ClothColliderSet& s = c.colliders();
			switch (k.kind)
			{
			case 0: s.addSphere(local(c, 0.0f, 1.0f, 0.0f), 0.6f); break;
			case 1: s.addCapsule(local(c, -0.8f, 1.0f, 0.0f), local(c, 0.8f, 1.0f, 0.0f), 0.3f); break;
			case 2:
			{
				// A 0.8 cube about (0, 1, 0) as six planes: n.x + d = 0, outward n.
				const ClothVec3 ctr = local(c, 0.0f, 1.0f, 0.0f);
				const ClothVec3 ns[6] = { {1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0}, {0,0,1}, {0,0,-1} };
				std::vector<ClothColliderSet::Plane> pl;
				for (const ClothVec3& nn : ns)
					pl.push_back(ClothColliderSet::Plane{ nn, -(nn.dot(ctr) + 0.4f) });
				s.addConvex(pl, ctr - ClothVec3(0.4f, 0.4f, 0.4f), ctr + ClothVec3(0.4f, 0.4f, 0.4f));
				break;
			}
			case 3:
			{
				const ClothVec3 o = local(c, 0.0f, 0.5f, 0.0f);   // ground at y 0.5
				s.addPlane(ClothVec3(0, 1, 0), -o.y);
				break;
			}
			}
			run(c, 3.0f);
			const float thick = c.solver().params().thickness;
			const float clear = minVolumeClearance(c);
			check(clear >= thick - 2.0e-3f && c.solver().finite(), k.name,
			      fmt("min clearance %.4f (thickness %.3f)", clear, thick));
		}
	}

	void testFriction()
	{
		// A small sheet dropped onto a 30-degree slope. tan(30) = 0.58, so
		// friction 1.0 holds it and friction 0 lets it slide away.
		auto slide = [](float friction) {
			ClothInstance c(1);
			setup(c, flatGrid(0.6f, 6, 1.0f));
			c.solver().params().friction = friction;
			const float t = std::tan(30.0f * 3.14159265f / 180.0f);
			const ClothVec3 a = local(c, -3, -3 * t, -3), b = local(c, 3, -3 * t, -3);
			const ClothVec3 d = local(c, 3,  3 * t,  3),  e = local(c, -3, 3 * t, 3);
			c.colliders().addTri(a, e, d);
			c.colliders().addTri(a, d, b);
			run(c, 0.5f);                       // land
			const float z0 = centroid(c).Z;
			run(c, 1.5f);
			return std::fabs(centroid(c).Z - z0);
		};
		const float grip = slide(1.0f);
		const float slick = slide(0.0f);
		check(grip < 0.15f && slick > 1.0f, "collide/friction_holds_on_slope",
		      fmt("slid %.3f with friction 1.0, %.3f with friction 0", grip, slick));
	}

	// --- pins, anchors and coupling (Phase 3) ----------------------------------------

	float totalMass(const ClothInstance& c)
	{
		float m = 0.0f;
		for (uint32_t i = 0; i < c.solver().particleCount(); ++i)
			m += c.solver().mass(i);
		return m;
	}

	void testPinModes()
	{
		struct Case { ClothPinMode mode; size_t want; const char* name; };
		// 4 x 4 segments = 5 x 5 particles.
		const Case cases[] = {
			{ CPM_FOUR_CORNERS, 4,  "pins/four_corners" },
			{ CPM_BOTTOM_EDGE,  5,  "pins/bottom_edge" },
			{ CPM_SIDE_EDGES,   10, "pins/side_edges" },
			{ CPM_ALL_EDGES,    16, "pins/all_edges" },
		};
		for (const Case& k : cases)
		{
			ClothInstance c(1);
			setup(c, grid(4, k.mode));
			check(c.pins().size() == k.want, k.name,
			      fmt("%.0f pins (want %.0f)", (double)c.pins().size(), (double)k.want));
		}

		// Hand-placed on top of the top edge: the centre is new, (0, 0) is
		// already a top-edge pin and must not be added twice.
		ClothGridDesc d = grid(4, CPM_TOP_EDGE);
		d.customPins.push_back(irr::core::vector2df(0.5f, 0.5f));
		d.customPins.push_back(irr::core::vector2df(0.0f, 0.0f));
		ClothInstance c(1);
		setup(c, d);
		const bool lastIsCentre = !c.pins().empty() && c.pins().back() == 12 && c.pinIsCustom(c.pins().size() - 1);
		check(c.pins().size() == 6 && lastIsCentre, "pins/custom_merged",
		      fmt("%.0f pins (want 6), centre custom %.0f", (double)c.pins().size(), lastIsCentre ? 1.0 : 0.0));
	}

	void testPinReactionIsWeight()
	{
		// At rest, the pins carry the whole cloth: the reaction summed over one
		// tick must be its weight x dt, straight down.
		ClothInstance c(1);
		setup(c, grid(12, CPM_TOP_EDGE));
		c.solver().params().damping = 2.0f;
		run(c, 4.0f);
		c.step(kTick);

		ClothVec3 sum;
		for (uint32_t p : c.pins())
			sum += c.solver().pinImpulse()[p];
		// Measured ~4% under: one iteration per substep leaves a small residual
		// sag each substep, and damping drains a little momentum that never
		// reaches the pins. Fine for game-feel force feedback; 8% catches a real
		// sign or unit error (those are off by 100%+).
		const float want = totalMass(c) * kG * kTick;
		check(std::fabs(sum.y - want) < std::fabs(want) * 0.08f && std::fabs(sum.x) < std::fabs(want) * 0.02f &&
		      std::fabs(sum.z) < std::fabs(want) * 0.02f, "coupling/pin_reaction_is_weight",
		      fmt("pins pulled with %.5f, weight x dt %.5f (x %.5f)", sum.y, want, sum.x));
	}

	void testContactImpulseIsWeight()
	{
		// A small sheet resting entirely on a 'dynamic' box (motion 1): the box
		// receives the sheet's weight x dt per tick, downward.
		ClothInstance c(1);
		setup(c, flatGrid(0.8f, 8, 1.6f));
		const uint32_t m = c.colliders().addMotion(ClothVec3(), ClothVec3(), local(c, 0.0f, 1.0f, 0.0f));
		c.colliders().addBox(local(c, 0.0f, 1.0f, 0.0f), ClothVec3(1, 0, 0), ClothVec3(0, 1, 0), ClothVec3(0, 0, 1),
		                     ClothVec3(0.5f, 0.5f, 0.5f), m);
		c.solver().params().damping = 2.0f;
		run(c, 3.0f);
		c.step(kTick);

		const auto& lin = c.solver().contactImpulse();
		const ClothVec3 j = lin.size() > m ? lin[m] : ClothVec3(1e9f, 1e9f, 1e9f);
		const float want = totalMass(c) * kG * kTick;
		check(std::fabs(j.y - want) < std::fabs(want) * 0.10f, "coupling/contact_impulse_is_weight",
		      fmt("box pushed with %.5f, weight x dt %.5f", j.y, want));
	}

	void testSlotsAndRelease()
	{
		// A sling between two anchors: left column on slot A, right on slot B.
		ClothInstance c(1);
		setup(c, grid(8, CPM_SIDE_EDGES));
		c.solver().params().damping = 2.0f;
		for (size_t k = 0; k < c.pins().size(); ++k)
			c.setPinSlot(k, c.uvs()[c.pins()[k]].X < 0.5f ? ClothInstance::kSlotA : ClothInstance::kSlotB);

		irr::core::matrix4 moveA;
		moveA.setTranslation(irr::core::vector3df(0.0f, 0.0f, 1.0f));
		c.setSlotTransform(ClothInstance::kSlotA, moveA);
		run(c, 1.0f);

		float errA = 0.0f, errB = 0.0f;
		for (size_t k = 0; k < c.pins().size(); ++k)
		{
			const irr::core::vector3df w = c.worldPosition(c.pins()[k]);
			irr::core::vector3df want = c.pinRestWorld(k);
			if (c.pinSlot(k) == ClothInstance::kSlotA) { want.Z += 1.0f; errA = std::fmax(errA, w.getDistanceFrom(want)); }
			else                                       { errB = std::fmax(errB, w.getDistanceFrom(want)); }
		}
		check(errA < 1e-4f && errB < 1e-4f, "anchors/slots_move_independently",
		      fmt("worst pin error A %.6f, B %.6f", errA, errB));

		// Anchor B is gone: its pins let go, that side falls, tethers re-root.
		const size_t pinsBefore = c.pins().size();
		const float rightBefore = c.worldPosition(8).Y;   // row 0, last column
		const int released = c.releaseSlot(ClothInstance::kSlotB);
		run(c, 1.0f);
		check(released == static_cast<int>(pinsBefore / 2) && c.pins().size() == pinsBefore / 2 &&
		      c.worldPosition(8).Y < rightBefore - 0.5f && c.solver().finite(), "anchors/release_drops_side",
		      fmt("released %.0f, right corner fell %.3f", (double)released, rightBefore - c.worldPosition(8).Y));
	}

	// --- Phase 4a: tearing ---------------------------------------------------------

	// Every constraint and pin index in range, every triangle's particles live.
	bool topologyConsistent(const ClothInstance& c)
	{
		const size_t n = c.solver().particleCount();
		for (const ClothSolver::Distance& d : c.solver().distances())
			if (d.i >= n || d.j >= n) return false;
		for (const ClothSolver::Tether& t : c.solver().tethers())
			if (t.particle >= n || t.anchor >= n) return false;
		for (uint32_t i : c.triangles())
			if (i >= n) return false;
		for (uint32_t p : c.pins())
			if (p >= n || !c.solver().isPinned(p)) return false;
		if (c.uvs().size() != n) return false;
		// No particle without a triangle.
		std::vector<char> used(n, 0);
		for (uint32_t i : c.triangles())
			used[i] = 1;
		for (char u : used)
			if (!u) return false;
		return true;
	}

	void testTearHole()
	{
		// 8 x 8 hanging sheet, 2 x 2 units: cells 0.25. A bullet-sized hole
		// on an interior vertex takes its six... or so triangles and the
		// vertex itself, and nothing else changes.
		ClothInstance c(1);
		setup(c, grid(8, CPM_TOP_EDGE));
		const size_t p0 = c.solver().particleCount();
		const size_t t0 = c.triangles().size() / 3;
		const float  m0 = totalMass(c);
		const uint32_t v0 = c.topologyVersion();

		// Particle (row 4, col 4) sits at local (1, -1, 0): world (1, 9, 0).
		const int doomed = c.doomSphere(irr::core::vector3df(1.0f, 9.0f, 0.0f), 0.01f);
		check(doomed >= 4 && c.triangles().size() / 3 == t0, "tear/doom_is_deferred",
		      fmt("%.0f doomed, still %.0f triangles until the step", doomed, (double)(c.triangles().size() / 3)));

		c.step(kTick);
		const size_t t1 = c.triangles().size() / 3;
		check(t1 == t0 - static_cast<size_t>(doomed) && c.solver().particleCount() == p0 - 1 &&
		      c.topologyVersion() != v0 && c.tornTotal() == doomed,
		      "tear/hole_removes_triangles_and_orphan",
		      fmt("triangles %.0f -> %.0f, particles -> %.0f", (double)t0, (double)t1, (double)c.solver().particleCount()));
		check(topologyConsistent(c), "tear/topology_consistent", "");

		// Mass follows area: every triangle is 0.25^2 / 2 at 0.25 kg/unit^2.
		const float want = m0 * static_cast<float>(t1) / static_cast<float>(t0);
		check(std::fabs(totalMass(c) - want) < 1.0e-4f, "tear/mass_follows_area",
		      fmt("%.5f kg (want %.5f, was %.5f)", totalMass(c), want, m0));

		run(c, 2.0f);
		check(c.solver().finite() && c.solver().maxStretchRatio() < 1.05f && c.pieces().empty(),
		      "tear/holed_sheet_still_hangs", fmt("max stretch %.4f", c.solver().maxStretchRatio()));
	}

	void testTearRaycast()
	{
		ClothInstance c(1);
		setup(c, grid(8, CPM_TOP_EDGE));
		const irr::core::vector3df from(1.1f, 9.1f, -3.0f), to(1.1f, 9.1f, 3.0f);
		ClothInstance::RayHit h;
		const bool hit = c.raycast(from, to, h);
		check(hit && std::fabs(h.point.Z) < 1.0e-4f && std::fabs(h.t - 0.5f) < 1.0e-4f && h.normal.Z < -0.99f,
		      "tear/raycast_hits_sheet",
		      hit ? fmt("t %.4f, point z %.5f, normal z %.3f", h.t, h.point.Z, h.normal.Z) : "miss");

		ClothInstance::RayHit miss;
		check(!c.raycast(irr::core::vector3df(5.0f, 9.0f, -3.0f), irr::core::vector3df(5.0f, 9.0f, 3.0f), miss),
		      "tear/raycast_misses_beside", "");

		// Rays exactly through a shared vertex and along a shared edge: hit,
		// and once (rounding used to let them slip between the triangles).
		{
			std::vector<ClothInstance::RayHit> v, e;
			c.raycastAll(irr::core::vector3df(1.0f, 9.0f, -3.0f), irr::core::vector3df(1.0f, 9.0f, 3.0f), v, 8);
			c.raycastAll(irr::core::vector3df(1.125f, 9.0f, -3.0f), irr::core::vector3df(1.125f, 9.0f, 3.0f), e, 8);
			// The engine test's banner (1.2 x 2.4, 0.1 cells, top-left corner at
			// 79.4, 6, 80): coordinates that do not round cleanly. Sweep rays
			// along every row line of vertices.
			ClothGridDesc bd;
			bd.origin = irr::core::vector3df(79.4f, 6.0f, 80.0f);
			bd.width = 1.2f; bd.height = 2.4f; bd.resU = 12; bd.resV = 24;
			ClothInstance banner(9);
			setup(banner, bd);
			int edgeBad = 0, rays = 0;
			for (int row = 1; row < 24; ++row)
			{
				const float y = 6.0f - 0.1f * static_cast<float>(row);
				for (int k = 0; k < 60; ++k, ++rays)
				{
					const float x = 79.41f + 1.18f * static_cast<float>(k) / 59.0f;
					std::vector<ClothInstance::RayHit> r;
					if (banner.raycastAll(irr::core::vector3df(x, y, 78.0f), irr::core::vector3df(x, y, 82.0f), r, 8) != 1)
						++edgeBad;
				}
			}
			check(v.size() == 1 && e.size() == 1 && edgeBad == 0, "tear/raycast_on_shared_edges_hits_once",
			      fmt("vertex %.0f hit(s), edge %.0f, ", (double)v.size(), (double)e.size()) +
			      fmt("row-line sweep %.0f bad of %.0f", edgeBad, rays));
		}

		// Shoot it: the hit triangle is doomed, and the same ray passes through
		// at once (before the step cuts it) and after.
		c.doomSphere(h.point, 0.02f);
		const bool through = !c.raycast(from, to, miss);
		c.step(kTick);
		const bool after = !c.raycast(from, to, miss);
		check(through && after, "tear/shot_passes_through_its_hole",
		      fmt("doomed-pass %.0f, cut-pass %.0f", through ? 1.0 : 0.0, after ? 1.0 : 0.0));

		// Two sheets on one line: raycastAll reports both crossings, nearest
		// first (a fold is the same case within one cloth).
		ClothInstance f(2);
		setup(f, grid(8, CPM_TOP_EDGE));
		ClothInstance g(3);
		setup(g, grid(8, CPM_TOP_EDGE, 2.0f, irr::core::vector3df(0.0f, 10.0f, 1.0f)));
		std::vector<ClothInstance::RayHit> all, more;
		f.raycastAll(from, to, all, 8);
		g.raycastAll(from, to, more, 8);
		check(all.size() == 1 && more.size() == 1 && all[0].t < more[0].t, "tear/raycast_all_ordered",
		      fmt("%.0f + %.0f hits", (double)all.size(), (double)more.size()));
	}

	void testTearCapsule()
	{
		// The engine test's banner: 1.2 x 2.4, 0.1 cells, top edge at y 6.
		ClothGridDesc bd;
		bd.origin = irr::core::vector3df(79.4f, 6.0f, 80.0f);
		bd.width = 1.2f; bd.height = 2.4f; bd.resU = 12; bd.resV = 24;
		const float r = 0.06f;

		// A burst across the width at 0.04 spacing, closer than the hole's
		// diameter: most rounds fly through the previous one's hole, and only
		// clip its rim. The cut must still be complete.
		{
			ClothInstance c(1);
			setup(c, bd);
			int doomed = 0;
			for (float x = 79.3f; x <= 80.71f; x += 0.04f)
				doomed += c.doomCapsule(irr::core::vector3df(x, 5.0f, 78.0f), irr::core::vector3df(x, 5.0f, 82.0f), r);
			c.step(kTick);
			check(doomed == 48 && c.pieces().size() == 1 && topologyConsistent(c), "tear/capsule_burst_cuts_clean_line",
			      fmt("%.0f doomed (want 48: both rows on the line), %.0f piece(s)", doomed, (double)c.pieces().size()));
		}

		ClothInstance c(2);
		setup(c, bd);
		const irr::core::vector3df z0(0.0f, 0.0f, 78.0f), z1(0.0f, 0.0f, 82.0f);
		auto ray = [&](float x, float y, float rad) {
			return c.doomCapsule(irr::core::vector3df(x, y, 0.0f) + z0, irr::core::vector3df(x, y, 0.0f) + z1, rad);
		};
		const int first = ray(80.03f, 4.83f, r);
		c.step(kTick);
		const int again = ray(80.03f, 4.83f, r * 0.5f);   // dead centre of its own hole, thinner round
		const int clip  = ray(80.09f, 4.83f, r);          // clips the rim
		check(first > 0 && again == 0 && clip > 0, "tear/capsule_hole_centre_vs_rim",
		      fmt("first %.0f, through the centre %.0f, clipping the rim %.0f", first, again, clip));

		// Grazing past the border, 0.03 outside the left edge: nicks it.
		const int graze = ray(79.37f, 4.0f, r);
		const int clear = ray(79.30f, 4.0f, r);
		check(graze > 0 && clear == 0, "tear/capsule_grazes_border",
		      fmt("0.03 outside %.0f, 0.10 outside %.0f", graze, clear));
	}

	void testTearSplitsPiece()
	{
		// Cut a full row out of a hanging banner: the bottom becomes a free
		// piece, the top keeps hanging.
		ClothInstance c(1);
		setup(c, grid(8, CPM_TOP_EDGE));
		const size_t t0 = c.triangles().size() / 3;

		// Row 4's triangles (between local y -1.0 and -1.25).
		int cut = 0;
		for (uint32_t t = 0; t < t0; ++t)
		{
			float y = 0.0f;
			for (int k = 0; k < 3; ++k)
				y += c.solver().positions()[c.triangles()[3 * t + k]].y;
			y /= 3.0f;
			if (y < -1.0f && y > -1.25f)
				cut += c.doomTriangle(t);
		}
		c.step(kTick);

		const size_t pieces = c.pieces().size();
		check(cut == 16 && pieces == 1, "tear/row_cut_splits_one_piece",
		      fmt("cut %.0f triangles, %.0f piece(s)", cut, (double)pieces));
		if (pieces != 1)
			return;

		// Top: rows 0-4 (45 particles). Bottom: rows 5-8 (36).
		const ClothPiece piece = c.pieces().front();
		c.pieces().clear();
		check(c.solver().particleCount() == 45 && piece.x.size() == 36 && piece.tris.size() == 3 * 48 &&
		      topologyConsistent(c), "tear/split_counts",
		      fmt("kept %.0f, piece %.0f particles / %.0f triangles", (double)c.solver().particleCount(),
		          (double)piece.x.size(), (double)(piece.tris.size() / 3)));

		ClothInstance p(2);
		const bool built = p.buildFromPiece(piece, 0.25f);
		p.solver().params().gravity = ClothVec3(0.0f, kG, 0.0f);
		check(built && p.pins().empty() && p.solver().tethers().empty() && topologyConsistent(p) &&
		      std::fabs(totalMass(p) - 0.25f * 2.0f * 0.75f) < 1.0e-4f, "tear/piece_builds",
		      fmt("piece mass %.4f kg (want %.4f)", totalMass(p), 0.25f * 2.0f * 0.75f));

		// Its rest shape is its parent's: built where it was, it is at rest
		// (no stretch) and simply falls.
		const float y0 = lowestY(p);
		for (int i = 0; i < 30; ++i) { c.step(kTick); p.step(kTick); }
		check(p.solver().finite() && lowestY(p) < y0 - 2.0f && p.solver().maxStretchRatio() < 1.02f,
		      "tear/piece_falls_free", fmt("fell %.3f, max stretch %.4f", y0 - lowestY(p), p.solver().maxStretchRatio()));
		check(c.solver().finite() && c.solver().maxStretchRatio() < 1.05f, "tear/top_still_hangs",
		      fmt("max stretch %.4f", c.solver().maxStretchRatio()));
	}

	void testTearDebrisAndBudget()
	{
		// A corner cut off a free sheet: under kMinPieceParticles it is debris
		// (dropped), and with no pins the bigger part stays.
		ClothInstance c(1);
		setup(c, flatGrid(2.0f, 8, 5.0f));
		const size_t p0 = c.solver().particleCount();
		// The corner quad is triangles 0 and 1 on particles 0, 1, 9, 10. Doom
		// every OTHER triangle touching 1, 9 or 10: that quad is cut loose as a
		// 4-particle island, and nothing else is orphaned.
		int cut = 0;
		for (uint32_t t = 2; t < c.triangles().size() / 3; ++t)
			for (int k = 0; k < 3; ++k)
			{
				const uint32_t p = c.triangles()[3 * t + k];
				if (p == 1 || p == 9 || p == 10) { cut += c.doomTriangle(t); break; }
			}
		c.step(kTick);
		check(c.pieces().empty() && c.solver().particleCount() == p0 - 4 && topologyConsistent(c),
		      "tear/tiny_island_is_debris",
		      fmt("cut %.0f, particles %.0f -> %.0f (want -4)", cut, (double)p0, (double)c.solver().particleCount()));

		// Budget: a hole in the middle of a big sheet (so no partial cut can
		// split it -- a piece's pending damage is dropped), 10 per step.
		ClothInstance b(2);
		setup(b, grid(16, CPM_TOP_EDGE));
		b.setTearBudget(10);
		const int holed = b.doomSphere(irr::core::vector3df(1.0f, 9.0f, 0.0f), 0.3f);
		b.step(kTick);
		const int afterOne = b.tornTotal();
		const size_t waiting = b.doomedCount();
		for (int i = 0; i < holed / 10 + 1; ++i)
			b.step(kTick);
		check(holed > 20 && afterOne == 10 && waiting == static_cast<size_t>(holed - 10) && b.tornTotal() == holed &&
		      b.doomedCount() == 0 && b.pieces().empty() && topologyConsistent(b), "tear/budget_spreads_over_steps",
		      fmt("hole %.0f triangles: first step %.0f, waiting %.0f", holed, afterOne, (double)waiting) +
		      fmt(", total %.0f", b.tornTotal()));

		// Not tearable: nothing is doomed.
		ClothInstance n(3);
		setup(n, grid(8, CPM_TOP_EDGE));
		n.setTearable(false);
		check(n.doomSphere(irr::core::vector3df(1.0f, 9.0f, 0.0f), 0.5f) == 0 && n.doomTriangle(5) == 0,
		      "tear/untearable_ignores_damage", "");
	}

	void testTearBlast()
	{
		ClothInstance a(1), b(2);
		setup(a, grid(16, CPM_TOP_EDGE));
		setup(b, grid(16, CPM_TOP_EDGE));
		const irr::core::vector3df centre(1.0f, 9.0f, 0.3f);
		const int na = a.doomBlast(centre, 0.8f, 0.4f, 0.6f, 1234u);
		const int nb = b.doomBlast(centre, 0.8f, 0.4f, 0.6f, 1234u);

		// The core (0.32 from the centre) meets the sheet, 0.3 away, in a disc
		// of radius sqrt(0.32^2 - 0.3^2): all of it must already be doomed, so
		// a sphere inside that disc finds nothing new.
		const float coreOnSheet = std::sqrt(0.32f * 0.32f - 0.3f * 0.3f);
		const int extra = a.doomSphere(irr::core::vector3df(1.0f, 9.0f, 0.0f), coreOnSheet * 0.9f);
		check(na == nb && na > 0 && extra == 0, "tear/blast_deterministic_and_cores",
		      fmt("%.0f doomed (repeat %.0f), core leftovers %.0f", na, nb, extra));

		// The push billows the sheet AWAY from the blast (the blast is at
		// z = +0.3, so the sheet's middle goes towards -z), not just sideways.
		ClothInstance p(3);
		setup(p, grid(16, CPM_TOP_EDGE));
		p.setTearable(false);
		// Mean over everything the blast reached: off-centre particles are
		// where a radial push is in-plane and does nothing.
		p.pushRadial(centre, 1.5f, 10.0f);
		run(p, 0.15f);
		float dz = 0.0f;
		int reached = 0;
		for (uint32_t i = 0; i < p.solver().particleCount(); ++i)
		{
			const irr::core::vector3df rest(p.solver().restPositions()[i].x, p.solver().restPositions()[i].y, 0.0f);
			if ((rest + p.origin() - centre).getLength() < 1.5f)
			{
				dz += p.worldPosition(i).Z;
				++reached;
			}
		}
		dz /= static_cast<float>(reached > 0 ? reached : 1);
		// Measured: radial-only push -0.19, along the normals -0.41.
		check(dz < -0.3f && p.solver().finite(), "tear/blast_billows_away",
		      fmt("mean z of the %.0f particles in reach: %.3f", reached, dz));

		a.pushRadial(centre, 1.5f, 10.0f);
		run(a, 0.5f);
		check(a.solver().finite() && topologyConsistent(a), "tear/blast_stays_finite",
		      fmt("torn %.0f, %.0f pieces", a.tornTotal(), (double)a.pieces().size()));
	}

	// --- Phase 4b: cuts ------------------------------------------------------

	// Islands over the triangles (particles joined by a triangle).
	int islandCount(const ClothInstance& c)
	{
		const size_t n = c.solver().particleCount();
		std::vector<uint32_t> parent(n);
		for (uint32_t i = 0; i < n; ++i) parent[i] = i;
		auto find = [&](uint32_t i) { while (parent[i] != i) i = parent[i] = parent[parent[i]]; return i; };
		const auto& t = c.triangles();
		for (size_t k = 0; k + 2 < t.size(); k += 3)
		{
			parent[find(t[k + 1])] = find(t[k]);
			parent[find(t[k + 2])] = find(t[k]);
		}
		int roots = 0;
		for (uint32_t i = 0; i < n; ++i)
			if (find(i) == i) ++roots;
		return roots;
	}

	// Separate loops of border edges (edges on one triangle): 1 for an intact
	// sheet, +1 per slit or hole inside it.
	int borderLoops(const ClothInstance& c)
	{
		std::map<std::pair<uint32_t, uint32_t>, int> uses;
		const auto& t = c.triangles();
		for (size_t k = 0; k + 2 < t.size(); k += 3)
			for (int e = 0; e < 3; ++e)
			{
				uint32_t a = t[k + e], b = t[k + (e + 1) % 3];
				if (a > b) { const uint32_t s = a; a = b; b = s; }
				++uses[std::make_pair(a, b)];
			}
		const size_t n = c.solver().particleCount();
		std::vector<uint32_t> parent(n);
		std::vector<char> onBorder(n, 0);
		for (uint32_t i = 0; i < n; ++i) parent[i] = i;
		auto find = [&](uint32_t i) { while (parent[i] != i) i = parent[i] = parent[parent[i]]; return i; };
		for (const auto& u : uses)
			if (u.second == 1)
			{
				onBorder[u.first.first] = onBorder[u.first.second] = 1;
				parent[find(u.first.second)] = find(u.first.first);
			}
		int loops = 0;
		for (uint32_t i = 0; i < n; ++i)
			if (onBorder[i] && find(i) == i) ++loops;
		return loops;
	}

	float pieceMass(const ClothPiece& p)
	{
		ClothInstance tmp(99);
		tmp.buildFromPiece(p, 0.25f);
		return totalMass(tmp);
	}

	// A flat blade: the plane through 'p' with normal 'n', as a big square.
	void bladeQuad(const irr::core::vector3df& p, const irr::core::vector3df& u, const irr::core::vector3df& v,
	               irr::core::vector3df out[4])
	{
		out[0] = p - u - v;
		out[1] = p + u - v;
		out[2] = p - u + v;
		out[3] = p + u + v;
	}

	void testCutClean()
	{
		using irr::core::vector3df;

		// A banner (12 x 12, 2 x 2 units) slashed straight across at y 9.08:
		// nothing is removed, the bottom falls as one piece, and the edge left
		// behind is a straight line exactly at the cut -- not a staircase of
		// whole triangles.
		ClothInstance c(1);
		setup(c, grid(12, CPM_TOP_EDGE));
		c.setTearable(true);
		const float m0 = totalMass(c);
		const size_t t0 = c.triangles().size() / 3;

		const float y = 9.08f;
		const int n = c.cut(vector3df(-1, y, -1), vector3df(-1, y, 1), vector3df(3, y, -1), vector3df(3, y, 1));
		// One row of cells: its 13 vertical edges and 12 diagonals.
		check(n == 25, "cut/crosses_every_column", fmt("%.0f edges cut (want 25)", n));

		check(c.pieces().size() == 1, "cut/bottom_falls_as_one_piece", fmt("%.0f pieces", (double)c.pieces().size()));
		float mPiece = 0.0f;
		for (const ClothPiece& p : c.pieces())
			mPiece += pieceMass(p);
		check(std::fabs(totalMass(c) + mPiece - m0) < 1.0e-4f, "cut/no_cloth_lost",
		      fmt("kept %.5f + piece %.5f kg (was %.5f)", totalMass(c), mPiece, m0));

		float worst = 0.0f, lowest = 1e30f;
		for (uint32_t i = 0; i < c.solver().particleCount(); ++i)
		{
			const float py = c.worldPosition(i).Y;
			if (py < lowest) lowest = py;
			if (py < y + 0.04f && std::fabs(py - y) > worst) worst = std::fabs(py - y);   // rows are 1/6 apart
		}
		check(worst < 1.0e-3f && lowest > y - 1.0e-3f, "cut/edge_is_straight",
		      fmt("kept edge within %.5f of the cut, lowest %.4f", worst, lowest));
		check(topologyConsistent(c) && c.tornTotal() == 0 && c.triangles().size() / 3 > t0 / 2,
		      "cut/topology_consistent", fmt("%.0f triangles kept of %.0f", c.triangles().size() / 3.0, (double)t0));

		// UVs carry on: the new bottom row reads v at the cut, not a snapped row.
		bool uvOk = true;
		for (uint32_t i = 0; i < c.solver().particleCount(); ++i)
			if (std::fabs(c.worldPosition(i).Y - y) < 1.0e-3f &&
			    std::fabs(c.uvs()[i].Y - (10.0f - y) / 2.0f) > 1.0e-3f)
				uvOk = false;
		check(uvOk, "cut/uv_interpolated", "");

		c.pieces().clear();
		run(c, 2.0f);
		check(c.solver().finite() && c.solver().maxStretchRatio() < 1.1f && c.solver().kineticEnergy() < 0.05f,
		      "cut/settles_after", fmt("max stretch %.3f, KE %.5f", c.solver().maxStretchRatio(), c.solver().kineticEnergy()));

		// Off = nothing.
		ClothInstance off(2);
		setup(off, grid(12, CPM_TOP_EDGE));
		off.setTearable(false);
		check(off.cut(vector3df(-1, y, -1), vector3df(-1, y, 1), vector3df(3, y, -1), vector3df(3, y, 1)) == 0 &&
		      off.triangles().size() / 3 == t0, "cut/untearable_ignores", "");
	}

	void testCutSlitAndDiagonal()
	{
		using irr::core::vector3df;

		// A slit that stops short of every border: the cloth stays one piece
		// and gains one inner border loop -- the slit closes at both tips
		// rather than cracking on.
		ClothInstance c(1);
		setup(c, grid(12, CPM_TOP_EDGE));
		c.setTearable(true);
		const float x = 1.03f;
		const int n = c.cut(vector3df(x, 9.7f, -1), vector3df(x, 9.7f, 1), vector3df(x, 8.6f, -1), vector3df(x, 8.6f, 1));
		check(n > 0 && c.pieces().empty() && islandCount(c) == 1 && borderLoops(c) == 2 && topologyConsistent(c),
		      "cut/slit_closes_at_both_tips",
		      fmt("%.0f edges cut, %.0f islands, %.0f border loops", n, islandCount(c), borderLoops(c)));

		// Weighted at the bottom it opens: the two sides part.
		run(c, 1.0f);
		check(c.solver().finite() && topologyConsistent(c), "cut/slit_stable", "");

		// A diagonal cutting off the bottom-left corner (x + y < 8.6, from the
		// left border to the bottom one): everything kept is on one side of
		// the blade, everything in the piece on the other.
		ClothInstance d(2);
		setup(d, grid(12, CPM_TOP_EDGE));
		d.setTearable(true);
		const vector3df p(0.3f, 8.3f, 0.0f);
		vector3df nrm(-1.0f, -1.0f, 0.0f);   // towards the corner
		nrm.normalize();
		const vector3df along(1.0f, -1.0f, 0.0f);
		vector3df q[4];
		bladeQuad(p, along * 1.0f, vector3df(0, 0, 1), q);
		const int nd = d.cut(q[0], q[1], q[2], q[3]);
		bool sideOk = true;
		for (uint32_t i = 0; i < d.solver().particleCount(); ++i)
			if ((d.worldPosition(i) - p).dotProduct(nrm) > 1.0e-3f)
				sideOk = false;
		for (const ClothPiece& pc : d.pieces())
			for (const ClothVec3& lx : pc.x)
				if ((pc.origin + irr::core::vector3df(lx.x, lx.y, lx.z) - p).dotProduct(nrm) < -1.0e-3f)
					sideOk = false;
		check(nd > 0 && d.pieces().size() == 1 && sideOk && topologyConsistent(d), "cut/diagonal_clean_line",
		      fmt("%.0f edges cut, %.0f pieces", nd, (double)d.pieces().size()));
	}

	void testCutFanAndAbuse()
	{
		using irr::core::vector3df;

		// A horizontal swing from in front of the banner: a fan of wedges
		// from one pivot, as one blade. It reaches across the whole width, so
		// the bottom comes away.
		ClothInstance c(1);
		setup(c, grid(12, CPM_TOP_EDGE));
		c.setTearable(true);
		const vector3df pivot(1.0f, 9.42f, -1.0f);
		const float half = 50.0f * 3.14159265f / 180.0f;
		std::vector<vector3df> fan;
		const int steps = 8;
		vector3df prev(std::sin(-half), 0.0f, std::cos(-half));
		for (int i = 1; i <= steps; ++i)
		{
			const float a = -half + 2.0f * half * i / steps;
			const vector3df dir(std::sin(a), 0.0f, std::cos(a));
			fan.push_back(pivot);
			fan.push_back(pivot + prev * 3.0f);
			fan.push_back(pivot + dir * 3.0f);
			prev = dir;
		}
		const int n = c.cutSurface(fan.data(), fan.size());
		check(n > 0 && c.pieces().size() == 1 && topologyConsistent(c), "cut/fan_swing_cuts_full_width",
		      fmt("%.0f edges cut, %.0f pieces", n, (double)c.pieces().size()));

		// Abuse: 40 random blades on a free-hanging sheet, simulating between
		// them. Must stay finite and consistent; pieces are taken each time.
		ClothInstance r(2);
		setup(r, grid(16, CPM_TOP_EDGE));
		r.setTearable(true);
		uint32_t seed = 12345u;
		auto rnd = [&]() { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 8) / 16777216.0f; };
		bool sane = true;
		int totalCut = 0;
		for (int k = 0; k < 40 && sane; ++k)
		{
			const vector3df p(rnd() * 2.0f, 8.0f + rnd() * 2.0f, 0.0f);
			const float a = rnd() * 6.2831853f;
			const vector3df along(std::cos(a) * rnd() * 0.8f, std::sin(a) * rnd() * 0.8f, 0.0f);
			const vector3df depth(rnd() * 0.4f - 0.2f, rnd() * 0.4f - 0.2f, 1.0f);
			vector3df q[4];
			bladeQuad(p, along, depth, q);
			totalCut += r.cut(q[0], q[1], q[2], q[3]);
			r.pieces().clear();
			run(r, 0.1f);
			r.pieces().clear();
			sane = r.solver().finite() && topologyConsistent(r);
		}
		check(sane && totalCut > 0, "cut/random_slashes_stay_sane",
		      fmt("%.0f edges cut, %.0f particles left, max stretch %.3f", totalCut,
		          (double)r.solver().particleCount(), r.solver().maxStretchRatio()));
	}

	// --- round holes (the damage mask) ---------------------------------------

	float restArea(const ClothInstance& c)
	{
		const auto& r = c.solver().restPositions();
		const auto& t = c.triangles();
		float a = 0.0f;
		for (size_t k = 0; k + 2 < t.size(); k += 3)
			a += 0.5f * (r[t[k + 1]] - r[t[k]]).cross(r[t[k + 2]] - r[t[k]]).length();
		return a;
	}

	// Area of the painted hole (texels under the drawn outline), world units^2.
	float maskHoleArea(const ClothDamageMask& m)
	{
		size_t n = 0;
		for (uint8_t v : m.coverageTexels())
			if (v < 128) ++n;
		return static_cast<float>(n) * (m.worldWidth() / m.width()) * (m.worldHeight() / m.height());
	}

	void testMaskPaint()
	{
		// A 1 x 2 sheet: its UV square is stretched, the hole must not be.
		ClothDamageMask m(1.0f, 2.0f);
		m.paintHole(0.5f, 0.5f, 0.1f, 0.0f, 0.5f, 1u);
		const float in1 = m.coverage(0.5f + 0.09f / 1.0f, 0.5f), in2 = m.coverage(0.5f, 0.5f + 0.09f / 2.0f);
		const float out1 = m.coverage(0.5f + 0.11f / 1.0f, 0.5f), out2 = m.coverage(0.5f, 0.5f + 0.11f / 2.0f);
		check(m.coverage(0.5f, 0.5f) < 0.01f && in1 < 0.5f && in2 < 0.5f && out1 > 0.5f && out2 > 0.5f,
		      "hole/mask_round_in_world_units",
		      fmt("across: 0.09 -> %.2f, 0.11 -> %.2f; down 0.11 -> %.2f", in1, out1, out2));
		check(m.scorch(0.5f + 0.12f, 0.5f) > 0.0f && m.scorch(0.5f + 0.2f, 0.5f) == 0.0f, "hole/mask_scorched_rim",
		      fmt("scorch 0.12 out %.2f", m.scorch(0.5f + 0.12f, 0.5f)));
		const float a = maskHoleArea(m), want = 3.14159265f * 0.01f;
		check(std::fabs(a - want) < 0.1f * want, "hole/mask_area", fmt("%.5f (circle %.5f)", a, want));
		int x0, y0, x1, y1;
		check(m.damaged() && m.takeDirty(x0, y0, x1, y1) && !m.takeDirty(x0, y0, x1, y1), "hole/mask_dirty_once", "");
	}

	void testRoundHoles()
	{
		using irr::core::vector3df;

		// --- a round smaller than a cell (12 x 12 on 2 x 2: cells 0.167) -----
		ClothInstance c(1);
		setup(c, grid(12, CPM_TOP_EDGE));
		c.setTearable(true);
		const float a0 = restArea(c);
		const vector3df hit(1.03f, 9.07f, 0.0f);
		const int holes = c.shootHole(hit - vector3df(0, 0, 1), hit + vector3df(0, 0, 1), 0.06f);
		check(holes == 1 && c.pendingHoles() == 1 && c.mask(), "hole/round_paints_one", fmt("%.0f holes", holes));
		c.step(kTick);
		const float lost = a0 - restArea(c);
		const float drawn = maskHoleArea(*c.mask());
		check(c.tornTotal() > 0 && topologyConsistent(c) && islandCount(c) == 1 && c.pieces().empty(),
		      "hole/small_round_carved", fmt("%.0f triangles removed", c.tornTotal()));
		check(lost > 0.3f * drawn && lost < 1.5f * drawn, "hole/small_geometry_near_drawn",
		      fmt("geometry lost %.5f, drawn hole %.5f", lost, drawn));
		ClothInstance::RayHit rh;
		check(!c.raycast(hit - vector3df(0, 0, 1), hit + vector3df(0, 0, 1), rh) &&
		      c.raycast(hit + vector3df(0.15f, 0, -1), hit + vector3df(0.15f, 0, 1), rh),
		      "hole/rays_pass_through_hole", "");

		// --- a big one (radius 0.4 on 24 x 24): the geometry follows the outline
		ClothInstance b(2);
		setup(b, grid(24, CPM_TOP_EDGE));
		b.setTearable(true);
		const float b0 = restArea(b);
		const vector3df mid(1.01f, 8.97f, 0.0f);
		b.shootHole(mid - vector3df(0, 0, 1), mid + vector3df(0, 0, 1), 0.4f);
		b.carve();
		const float bl = b0 - restArea(b), bd = maskHoleArea(*b.mask());
		check(std::fabs(bl - bd) < 0.12f * bd && topologyConsistent(b), "hole/large_geometry_matches_drawn",
		      fmt("geometry lost %.4f, drawn hole %.4f (%.1f%%)", bl, bd, 100.0 * (bl - bd) / bd));
		// Nothing left inside the rim's innermost reach.
		float nearest = 1e30f;
		for (size_t k = 0; k + 2 < b.triangles().size(); k += 3)
		{
			const vector3df cen = (b.worldPosition(b.triangles()[k]) + b.worldPosition(b.triangles()[k + 1]) +
			                       b.worldPosition(b.triangles()[k + 2])) / 3.0f;
			const float d = (cen - mid).getLength();
			if (d < nearest) nearest = d;
		}
		check(nearest > 0.4f * (1.0f - 0.2f) * 0.95f, "hole/large_nothing_inside",
		      fmt("nearest triangle centre %.3f from the middle (rim at 0.32..0.48)", nearest));
		b.pieces().clear();
		run(b, 1.5f);
		check(b.solver().finite() && b.solver().maxStretchRatio() < 1.15f, "hole/large_hangs_stable",
		      fmt("max stretch %.3f", b.solver().maxStretchRatio()));

		// --- a burst across the width parts the banner, like 4a's fat rays ---
		ClothInstance s(3);
		setup(s, grid(12, CPM_TOP_EDGE));
		s.setTearable(true);
		for (float x = -0.1f; x <= 2.11f; x += 0.04f)
			s.shootHole(vector3df(x, 9.08f, -1), vector3df(x, 9.08f, 1), 0.06f);
		s.step(kTick);
		check(s.pieces().size() == 1 && topologyConsistent(s), "hole/burst_parts_banner",
		      fmt("%.0f pieces, %.0f holes painted", (double)s.pieces().size(), s.holeCount()));
		check(!s.pieces().empty() && s.pieces()[0].mask == s.sharedMask(), "hole/piece_shares_mask", "");

		// --- untearable: no paint at all --------------------------------------
		ClothInstance u(4);
		setup(u, grid(12, CPM_TOP_EDGE));
		u.setTearable(false);
		check(u.shootHole(hit - vector3df(0, 0, 1), hit + vector3df(0, 0, 1), 0.06f) == 0 && !u.mask(),
		      "hole/untearable_unmarked", "");
	}

	void testBlastAndAbuse()
	{
		using irr::core::vector3df;

		ClothInstance c(1);
		setup(c, grid(16, CPM_TOP_EDGE));
		c.setTearable(true);
		const float a0 = restArea(c);
		const int holes = c.blastHole(vector3df(1.0f, 9.0f, -0.3f), 1.0f, 0.5f, 0.6f, 77u);
		c.carve();
		const float lost = a0 - restArea(c), drawn = maskHoleArea(*c.mask());
		check(holes > 5 && c.tornTotal() > 10 && topologyConsistent(c) && std::fabs(lost - drawn) < 0.25f * drawn,
		      "hole/blast_shreds", fmt("%.0f holes, geometry lost %.3f vs drawn %.3f", holes, lost, drawn));
		bool scorched = false;
		for (uint8_t sv : c.mask()->scorchTexels())
			if (sv > 100) scorched = true;
		check(scorched, "hole/blast_scorches", "");

		// Abuse: a minigun's worth of rounds and a few blasts at a curtain,
		// simulating between. Finite, consistent, bounded.
		ClothInstance r(2);
		setup(r, grid(20, CPM_TOP_EDGE));
		r.setTearable(true);
		uint32_t seed = 4242u;
		auto rnd = [&]() { seed = seed * 1664525u + 1013904223u; return static_cast<float>(seed >> 8) / 16777216.0f; };
		bool sane = true;
		for (int k = 0; k < 300 && sane; ++k)
		{
			if (r.triangles().empty())
				break;
			const irr::core::aabbox3df bb = r.bounds();
			const vector3df p(bb.MinEdge.X + rnd() * (bb.MaxEdge.X - bb.MinEdge.X),
			                  bb.MinEdge.Y + rnd() * (bb.MaxEdge.Y - bb.MinEdge.Y), bb.getCenter().Z);
			const vector3df dir(rnd() * 0.6f - 0.3f, rnd() * 0.6f - 0.3f, 1.0f);
			r.shootHole(p - dir * 2.0f, p + dir * 2.0f, 0.03f + rnd() * 0.08f);
			if (k % 100 == 99)
				r.blastHole(p - vector3df(0, 0, 0.3f), 0.8f, 0.5f, 0.6f, seed);
			r.step(kTick);
			r.pieces().clear();
			sane = r.solver().finite() && topologyConsistent(r) && r.solver().particleCount() <= ClothInstance::kMaxParticles;
		}
		check(sane, "hole/random_fire_stays_sane",
		      fmt("%.0f holes, %.0f particles, max stretch %.3f", r.holeCount(), (double)r.solver().particleCount(),
		          r.solver().maxStretchRatio()));
	}

	void testStrainTear()
	{
		// A sling between two anchors, pulled apart to twice its width: the
		// edges in between cannot hold and it rips, then relaxes.
		ClothInstance c(1);
		setup(c, grid(12, CPM_SIDE_EDGES));
		c.solver().params().damping     = 2.0f;
		c.solver().params().tearStretch = 1.6f;
		c.solver().params().tearTicks   = 3;
		for (size_t k = 0; k < c.pins().size(); ++k)
			c.setPinSlot(k, c.uvs()[c.pins()[k]].X < 0.5f ? ClothInstance::kSlotA : ClothInstance::kSlotB);

		run(c, 0.5f);
		check(c.tornTotal() == 0 && c.splitTotal() == 0, "tear/strain_quiet_at_rest", fmt("max stretch %.4f", c.solver().maxStretchRatio()));

		const int ticks = 90;
		for (int i = 1; i <= ticks; ++i)
		{
			irr::core::matrix4 m;
			m.setTranslation(irr::core::vector3df(2.0f * i / ticks, 0.0f, 0.0f));
			c.setSlotTransform(ClothInstance::kSlotB, m);
			c.step(kTick);
		}
		run(c, 1.0f);
		// Phase 4b: a strain tear SPLITS vertices (nothing is removed) and the
		// rip runs across the load, so the sling parts into its two pinned
		// halves.
		check(c.splitTotal() > 0 && c.tornTotal() == 0 && c.solver().finite() &&
		      c.solver().maxStretchRatio() < 1.6f && topologyConsistent(c),
		      "tear/strain_rips_and_relaxes",
		      fmt("split %.0f vertices, max stretch now %.3f, %.0f islands", c.splitTotal(),
		          c.solver().maxStretchRatio(), islandCount(c)));
		check(islandCount(c) == 2 && c.pieces().empty(), "tear/strain_parts_in_two",
		      fmt("%.0f islands, %.0f pieces", islandCount(c), (double)c.pieces().size()));

		// The same pull with tearing off just stretches.
		ClothInstance s(2);
		setup(s, grid(12, CPM_SIDE_EDGES));
		s.solver().params().damping = 2.0f;
		for (size_t k = 0; k < s.pins().size(); ++k)
			s.setPinSlot(k, s.uvs()[s.pins()[k]].X < 0.5f ? ClothInstance::kSlotA : ClothInstance::kSlotB);
		irr::core::matrix4 m;
		m.setTranslation(irr::core::vector3df(2.0f, 0.0f, 0.0f));
		for (int i = 1; i <= ticks; ++i)
		{
			m.setTranslation(irr::core::vector3df(2.0f * i / ticks, 0.0f, 0.0f));
			s.setSlotTransform(ClothInstance::kSlotB, m);
			s.step(kTick);
		}
		check(s.tornTotal() == 0 && s.splitTotal() == 0 && s.solver().maxStretchRatio() > 1.6f, "tear/strain_off_only_stretches",
		      fmt("max stretch %.3f", s.solver().maxStretchRatio()));
	}

	// --- resolution (substeps scale with segments; ClothSolver.h RESOLUTION) --

	void testHighResolution()
	{
		using irr::core::vector3df;
		// What ClothManager gives a 64-segment cloth: 8 x 64 / 32.
		const int sub = 16;
		auto settle = [](ClothInstance& c, float seconds, float& ke, float& stretch)
		{
			run(c, seconds);
			ke = 0.0f; stretch = 0.0f;
			for (int i = 0; i < 60; ++i)
			{
				c.step(kTick);
				ke += c.solver().kineticEnergy() / 60.0f;
				if (c.solver().maxStretchRatio() > stretch) stretch = c.solver().maxStretchRatio();
			}
		};

		// A flag held along one edge in a hard sideways pull. At 8 substeps it
		// never settled (KE 1.6 J, edges 1.8x: measured), i.e. it "spazzed".
		{
			ClothInstance c(1);
			ClothGridDesc d = grid(64, CPM_LEFT_EDGE);
			setup(c, d);
			c.solver().params().gravity = ClothVec3(30.0f, kG, 8.0f);
			c.solver().params().substeps = sub;
			c.solver().params().tearStretch = 1.6f;   // as in game: solver error must not rip it
			c.setTearable(true);
			float ke, st;
			settle(c, 2.0f, ke, st);
			check(c.solver().finite() && ke < 0.6f && c.splitTotal() == 0 && c.resolution() == 64,
			      "resolution/flag_64_settles",
			      fmt("KE %.3f J, peak stretch %.3f, %.0f self-rips (16 substeps)", ke, st, c.splitTotal()));
		}

		// A free sheet draped over a box: at 8 substeps its edges sat at 2.4x
		// over the corners -- past the 1.6 tear limit, so it ripped itself.
		auto drape = [&](float bend, float& ke, float& st) -> bool
		{
			ClothInstance c(2);
			setup(c, flatGrid(2.0f, 64, 1.6f));
			c.solver().params().substeps = sub;
			c.solver().params().bendCompliance = bend;
			c.colliders().addBox(local(c, 0.0f, 0.5f, 0.0f), ClothVec3(1, 0, 0), ClothVec3(0, 1, 0), ClothVec3(0, 0, 1),
			                     ClothVec3(0.5f, 0.5f, 0.5f));
			c.colliders().addTri(local(c, -9, 0, -9), local(c, -9, 0, 9), local(c, 9, 0, 9));
			c.colliders().addTri(local(c, -9, 0, -9), local(c, 9, 0, 9), local(c, 9, 0, -9));
			settle(c, 2.0f, ke, st);
			return c.solver().finite();
		};
		float ke, st;
		const bool ok = drape(1.0e-3f, ke, st);
		check(ok && st < 1.45f, "resolution/drape_64_under_tear_limit", fmt("max stretch %.3f (tears at 1.6)", st));
		// The softest bend a def allows (ClothDef caps it at 0.03; 1.0 went NaN,
		// 0.1 ran away at 64 segments even with the extra substeps).
		const bool soft = drape(0.03f, ke, st);
		check(soft && st < 1.6f, "resolution/softest_drape_64_stable", fmt("max stretch %.3f", st));

		// Pieces keep the parent's resolution (so the same substeps).
		ClothInstance p(3);
		setup(p, grid(40, CPM_TOP_EDGE));
		p.setTearable(true);
		p.cut(vector3df(-1, 9.03f, -1), vector3df(-1, 9.03f, 1), vector3df(3, 9.03f, -1), vector3df(3, 9.03f, 1));
		bool inherits = !p.pieces().empty();
		for (const ClothPiece& pc : p.pieces())
			inherits = inherits && pc.resolution == 40;
		check(inherits, "resolution/pieces_inherit", "");
	}

	// --- sleeping (ClothInstance.h, SLEEPING) -------------------------------

	void testSleep()
	{
		using irr::core::vector3df;

		ClothInstance c(1);
		setup(c, grid(12, CPM_TOP_EDGE));
		c.setSleepEnabled(true);
		c.setTearable(true);
		int asleepAt = -1;
		for (int i = 0; i < 300 && asleepAt < 0; ++i)
		{
			c.step(kTick);
			if (c.asleep())
				asleepAt = i;
		}
		check(asleepAt > 0, "sleep/hanging_banner_sleeps", fmt("asleep after %.2f s", asleepAt * kTick));

		// Asleep: frozen exactly, nothing done, no new motion version.
		const std::vector<ClothVec3> before = c.solver().positions();
		const uint32_t mv = c.motionVersion();
		run(c, 0.5f);
		bool frozen = c.asleep() && c.motionVersion() == mv && c.lastStepMs() == 0.0f;
		for (size_t i = 0; i < before.size() && frozen; ++i)
			frozen = (before[i] - c.solver().positions()[i]).lengthSq() == 0.0f;
		check(frozen, "sleep/frozen_while_asleep", "");

		// A push wakes it and it moves; then it settles back to sleep.
		c.pushSphere(vector3df(1.0f, 9.0f, 0.0f), 0.5f, vector3df(0.0f, 0.0f, 3.0f));
		check(!c.asleep(), "sleep/push_wakes", "");
		run(c, 0.1f);
		check(c.solver().kineticEnergy() > 0.0f && c.motionVersion() != mv, "sleep/push_moves",
		      fmt("KE %.4f J", c.solver().kineticEnergy()));
		run(c, 12.0f);   // a 3 units/s push decays as e^-0.5t: ~9 s to rest
		check(c.asleep(), "sleep/settles_again", "");

		// A shot wakes it and is carved.
		const int torn = c.tornTotal();
		c.shootHole(vector3df(1.03f, 9.07f, -1.0f), vector3df(1.03f, 9.07f, 1.0f), 0.06f);
		c.step(kTick);
		check(c.tornTotal() > torn, "sleep/shot_wakes_and_carves", fmt("%.0f triangles removed", c.tornTotal() - torn));

		// Its anchor moving wakes it, and the pins follow.
		run(c, 12.0f);   // a 3 units/s push decays as e^-0.5t: ~9 s to rest
		irr::core::matrix4 m;
		m.setTranslation(vector3df(0.0f, 0.0f, 0.5f));
		c.setPinTransform(m);
		c.step(kTick);
		const float pinZ = c.worldPosition(c.pins().front()).Z;
		check(!c.asleep() && std::fabs(pinZ - 0.5f) < 1.0e-3f, "sleep/anchor_move_wakes", fmt("pin at z %.4f", pinZ));

		// Gravity changing wakes it (a fresh banner: the jump above set the
		// first one swinging for well over 10 s, which is just physics).
		ClothInstance gch(4);
		setup(gch, grid(12, CPM_TOP_EDGE));
		gch.setSleepEnabled(true);
		run(gch, 2.0f);
		const bool slept = gch.asleep();
		gch.solver().params().gravity = ClothVec3(5.0f, kG, 0.0f);
		gch.step(kTick);
		check(slept && !gch.asleep(), "sleep/gravity_change_wakes", "");

		// A sheet swinging down from level never sleeps mid-swing.
		ClothInstance s(2);
		setup(s, flatGrid(2.0f, 12, 5.0f, CPM_TOP_EDGE));
		s.setSleepEnabled(true);
		bool sleptMidSwing = false;
		for (int i = 0; i < 60; ++i)
		{
			s.step(kTick);
			sleptMidSwing = sleptMidSwing || s.asleep();
		}
		check(!sleptMidSwing, "sleep/not_mid_swing", fmt("KE now %.3f J", s.solver().kineticEnergy()));

		// Off = never.
		ClothInstance o(3);
		setup(o, grid(12, CPM_TOP_EDGE));
		o.setSleepEnabled(false);
		run(o, 3.0f);
		check(!o.asleep(), "sleep/disabled_never_sleeps", "");
	}

	void testCollisionPerformance()
	{
		// The perf cloth draped over a box on a triangle floor.
		ClothInstance c(1);
		setup(c, flatGrid(2.0f, 31, 1.6f));
		c.setSleepEnabled(false);   // the cost of a cloth that is MOVING
		c.colliders().addBox(local(c, 0.0f, 0.5f, 0.0f), ClothVec3(1, 0, 0), ClothVec3(0, 1, 0), ClothVec3(0, 0, 1),
		                     ClothVec3(0.5f, 0.5f, 0.5f));
		c.colliders().addTri(local(c, -5, 0, -5), local(c, -5, 0, 5), local(c, 5, 0, 5));
		c.colliders().addTri(local(c, -5, 0, -5), local(c, 5, 0, 5), local(c, 5, 0, -5));
		run(c, 1.0f);

		const int ticks = 120;
		const auto t0 = std::chrono::steady_clock::now();
		for (int i = 0; i < ticks; ++i)
			c.step(kTick);
		const auto t1 = std::chrono::steady_clock::now();
		const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / ticks;
		check(ms < 4.0, "perf/1024_particles_colliding",
		      fmt("%.3f ms per tick, %.0f particles touching", ms, (double)c.solver().lastContacts()));
	}

	// Edges passing through triangles they don't share a particle with: the
	// sheet through itself. Brute force (tests only).
	int selfCrossings(const ClothSolver& s)
	{
		const std::vector<ClothVec3>& x = s.positions();
		const std::vector<uint32_t>& tris = s.triangles();
		int count = 0;
		for (const ClothSolver::Distance& d : s.distances())
		{
			if (d.kind != ClothSolver::CK_STRETCH)
				continue;
			const ClothVec3 p = x[d.i], q = x[d.j];
			for (size_t t = 0; t + 2 < tris.size(); t += 3)
			{
				const uint32_t a = tris[t], b = tris[t + 1], c = tris[t + 2];
				if (a == d.i || a == d.j || b == d.i || b == d.j || c == d.i || c == d.j)
					continue;
				const ClothVec3 A = x[a], B = x[b], C = x[c];
				const ClothVec3 n = (B - A).cross(C - A);
				const float dp = (p - A).dot(n), dq = (q - A).dot(n);
				if ((dp > 0.0f) == (dq > 0.0f) || dp == dq)
					continue;
				const ClothVec3 X = p + (q - p) * (dp / (dp - dq));
				if ((B - A).cross(X - A).dot(n) < 0.0f || (C - B).cross(X - B).dot(n) < 0.0f ||
				    (A - C).cross(X - C).dot(n) < 0.0f)
					continue;
				++count;
			}
		}
		return count;
	}

	// An unpinned sheet dropped edge-first onto a floor: it folds over onto
	// itself several times -- the case that tangled.
	void dropInHeap(ClothInstance& c, int res, bool self)
	{
		ClothGridDesc d;
		d.origin = irr::core::vector3df(-1.0f, 2.2f, 0.0f);
		d.axisU  = irr::core::vector3df(1.0f, 0.0f, 0.0f);
		d.axisV  = irr::core::vector3df(0.0f, -0.97f, 0.243f);
		d.width = d.height = 2.0f;
		d.resU = d.resV = res;
		d.pin = CPM_NONE;
		setup(c, d);
		ClothSolver::Params& p = c.solver().params();
		p.selfCollision = self;
		p.selfThickness = 0.015f;
		p.substeps = res > 32 ? 8 * res / 32 : 8;   // as ClothManager::substepsFor
		c.colliders().addTri(local(c, -9, 0, -9), local(c, -9, 0, 9), local(c, 9, 0, 9));
		c.colliders().addTri(local(c, -9, 0, -9), local(c, 9, 0, 9), local(c, 9, 0, -9));
	}

	void testSelfCollision()
	{
		// 1. The heap: without self-collision the sheet ends up through itself
		// (proves the test can fail); with it, not.
		{
			ClothInstance off(1), on(2);
			dropInHeap(off, 24, false);
			dropInHeap(on, 24, true);
			run(off, 4.0f);
			const auto t0 = std::chrono::steady_clock::now();
			run(on, 4.0f);
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / (4.0 * 60.0);
			const int xOff = selfCrossings(off.solver()), xOn = selfCrossings(on.solver());
			check(xOff > 20, "self/heap_tangles_without", fmt("%.0f edges through the sheet", xOff));
			check(xOn == 0, "self/heap_clean_with", fmt("%.0f edges through the sheet (%.3f ms/tick)", xOn, ms));
			check(on.solver().finite() && on.solver().kineticEnergy() < 1.0e-3f && on.solver().maxStretchRatio() < 1.3f,
			      "self/heap_settles", fmt("KE %.5f J, stretch %.3f", on.solver().kineticEnergy(), on.solver().maxStretchRatio()));

			// A heap at rest keeps its pair list instead of gathering every
			// tick (the few particles still jittering on the floor re-trigger
			// it now and then; the heap would be asleep in game anyway).
			const size_t g0 = on.solver().selfGatherCount();
			run(on, 1.0f);
			const double gathers = static_cast<double>(on.solver().selfGatherCount() - g0);
			check(gathers < 30.0, "self/resting_list_reused", fmt("%.0f gathers in 60 ticks, %.0f pairs", gathers,
			      (double)on.solver().selfPairCount()));

			// Switching it off drops the pairs.
			on.solver().params().selfCollision = false;
			on.step(kTick);
			check(on.solver().selfPairCount() == 0 && on.solver().lastSelfContacts() == 0, "self/switch_off_clears", "");
		}

		// 2. Fine and violent: a 48-segment heap whips hard on impact (20+
		// units/s), where a triangle can flip over within a substep. That blew
		// up before the flip guard (stretch 5-9, KE in the hundreds). A heap
		// this fine settles with SOME edges held long by friction, with or
		// without self-collision (worst of six drops: 1.55 without, 1.44-1.61
		// with, depending on how it lands), so the bound is for the blow-up.
		{
			ClothInstance c(1);
			dropInHeap(c, 48, true);
			run(c, 3.0f);
			const int x = selfCrossings(c.solver());
			check(c.solver().finite() && c.solver().maxStretchRatio() < 2.0f && x <= 2, "self/fine_heap_stable",
			      fmt("stretch %.3f, %.0f edges through", c.solver().maxStretchRatio(), x));
		}

		// 3. Only RELATIVE motion gathers: a flat sheet falling freely has no
		// pairs at all.
		{
			ClothInstance c(1);
			setup(c, flatGrid(2.0f, 24, 20.0f));
			c.solver().params().selfCollision = true;
			run(c, 0.5f);
			check(c.solver().selfPairCount() == 0, "self/free_fall_gathers_nothing",
			      fmt("%.0f pairs", (double)c.solver().selfPairCount()));
		}

		// 4. A banner hanging flat: nothing to push, and it still sleeps.
		{
			ClothInstance c(1);
			setup(c, grid(24, CPM_TOP_EDGE));
			c.solver().params().selfCollision = true;
			c.setSleepEnabled(true);
			int asleepAt = -1, pushes = 0;
			for (int i = 0; i < 300 && asleepAt < 0; ++i)
			{
				c.step(kTick);
				pushes += c.solver().lastSelfContacts();
				if (c.asleep())
					asleepAt = i;
			}
			check(asleepAt > 0 && pushes == 0, "self/flat_banner_untouched",
			      fmt("asleep after %.2f s, %.0f pushes", asleepAt * kTick, pushes));
		}
	}

	void testPerformance()
	{
		// Plan budget: a 1k-particle cloth well under 1 ms per tick at 8
		// substeps on one core. The check is generous (debug builds and a busy
		// machine), the logged number is the one to read.
		ClothInstance c(1);
		setup(c, grid(31, CPM_TOP_EDGE));   // 32 x 32 = 1024 particles
		c.setSleepEnabled(false);   // the cost of a cloth that is MOVING
		run(c, 0.5f);                       // warm caches

		const int ticks = 120;
		const auto t0 = std::chrono::steady_clock::now();
		for (int i = 0; i < ticks; ++i)
			c.step(kTick);
		const auto t1 = std::chrono::steady_clock::now();
		const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count() / ticks;

		check(ms < 4.0, "perf/1024_particles_8_substeps",
		      fmt("%.3f ms per tick (%.0f particles, %.0f constraints)", ms,
		          (double)c.solver().particleCount(), (double)c.solver().distances().size()));
	}
}

namespace ClothTests
{
	int run()
	{
		s_pass = 0;
		s_fail = 0;

		spdlog::info("[cloth_test] starting");
		testTopology();
		testFreeFall();
		testRebase();
		testHangingSettles();
		testFlatSheetAtRest();
		testFarFromOrigin();
		testTethersBoundStretch();
		testMovingPins();
		testGridFromDef();
		testPinTransform();
		testFlagDroops();
		testStability();
		testCollideBox();
		testFloorNoTunnel();
		testCollideVolumes();
		testFriction();
		testPinModes();
		testPinReactionIsWeight();
		testContactImpulseIsWeight();
		testSlotsAndRelease();
		testTearHole();
		testTearRaycast();
		testTearCapsule();
		testTearSplitsPiece();
		testTearDebrisAndBudget();
		testTearBlast();
		testStrainTear();
		testCutClean();
		testCutSlitAndDiagonal();
		testCutFanAndAbuse();
		testMaskPaint();
		testRoundHoles();
		testBlastAndAbuse();
		testHighResolution();
		testSleep();
		testSelfCollision();
		testPerformance();
		testCollisionPerformance();
		spdlog::info("[cloth_test] SUMMARY {} passed, {} failed", s_pass, s_fail);
		return s_fail;
	}
}
