#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include <cereal/cereal.hpp>
#include <cereal/types/string.hpp>

// ---------------------------------------------------------------------------
// Everything an author sets about a cloth (cloth_solver_plan.md section 8).
// Shared by ClothComponent (placed cloth) and the console (cloth_spawn), and
// compared with operator== to decide when a live cloth must be rebuilt.
//
// SHAPE: a flat width x height sheet in the owner's local frame. The TOP EDGE
// is centred on the owner's origin and runs along local +X. A hanging sheet
// falls along local -Y; a 'flat' one is built lying along local +Z, so it
// swings down from its pins when simulated (a sheet built hanging is already
// at rest and never moves).
//
// Field names are the XML element names: never rename one. Every field is
// read in its own try/catch, so files written before a field existed load
// with the default.
// ---------------------------------------------------------------------------
struct ClothDef
{
	// --- shape ---------------------------------------------------------------
	float width     = 2.0f;
	float height    = 2.0f;
	int   segmentsU = 20;      // across; particles = (segmentsU + 1) x (segmentsV + 1)
	int   segmentsV = 20;      // down
	int   pin       = 1;       // ClothPinMode (ClothInstance.h): 0 none, 1 top edge, 2 top corners,
	                           // 3 left edge, 4 four corners, 5 bottom edge, 6 side edges, 7 all edges
	bool  flat      = false;

	// --- hand-placed pins and anchors (Phase 3) ------------------------------------
	// Extra pins as "u,v;u,v;..." with u across and v down the sheet, 0..1,
	// snapped to the nearest particle (parsePins / formatPins). Normalised, so
	// they stay put when the segment count changes.
	std::string customPins;

	// Other entities (by NAME, like ConstraintComponent's ends -- ids are not
	// saved) that pins hang from instead of this one. An entity with a dynamic
	// PhysX body is pulled by the cloth in return. Empty = none.
	std::string anchorA;
	std::string anchorB;

	// Which pins go to which anchor:
	//   ANCHOR_ALL_TO_A     every pin -> A                (banner on a cart)
	//   ANCHOR_SPLIT        left half -> A, right -> B    (hammock between two posts)
	//   ANCHOR_CUSTOM_TO_A  hand-placed pins -> A, the rest stay on this entity
	//                       (curtain on its rail, one corner tied to a crate)
	// A side whose anchor name is empty stays on this entity.
	enum { ANCHOR_ALL_TO_A = 0, ANCHOR_SPLIT = 1, ANCHOR_CUSTOM_TO_A = 2, ANCHOR_MODE_COUNT };
	int anchorMode = ANCHOR_ALL_TO_A;

	// --- material (physical) ---------------------------------------------------
	float massPerArea       = 0.25f;    // kg per square unit
	float stretchCompliance = 0.0f;     // m/N; 0 = does not stretch
	float bendCompliance    = 1.0e-3f;  // m/N; ~1e-4 canvas .. ~1e-2 silk; max 0.03 (stability)
	float damping           = 0.5f;     // per second
	bool  tethers           = true;

	// --- collision (Phase 2) -----------------------------------------------------
	bool  collide   = true;    // against the PhysX world (statics, props, ragdolls, player)
	float thickness = 0.03f;   // how far the cloth stays off surfaces (particle radius)
	float friction  = 0.5f;    // positional friction; > tan(slope) holds it on a slope
	// Against itself: folds stay selfThickness apart instead of passing
	// through each other and tangling (ClothSolver, SELF-COLLISION).
	bool  selfCollide   = true;
	float selfThickness = 0.015f;

	// --- tearing (Phases 4a/4b) ----------------------------------------------------
	// Damage (bullets, projectiles, blasts) punches holes; melee cuts cleanly;
	// an edge held over tearStretch x its rest length for a few ticks rips
	// (a vertex split, the rip running across the pull). Game mode only: the
	// editor preview never tears. Pieces that come loose fall as cloth of
	// their own and are removed after a while (cloth_piece_life).
	bool  tearable    = true;
	float tearStretch = 1.6f;    // > 1.35: a sheet wrapped over a box corner already reaches that
	float holeScale   = 1.0f;    // x the weapon's hole radius (canvas 0.7, silk 1.5)

	// --- look ------------------------------------------------------------------
	// Empty texture = a generated woven-fabric texture tinted by colour (the
	// lit shader takes albedo only from the texture, never vertex colour).
	std::string texture;
	float colorR = 0.55f, colorG = 0.12f, colorB = 0.10f;   // used only when texture is empty
	// Texture repeats across / down the sheet. With the generated fabric
	// (no texture) this MULTIPLIES a size-based repeat (ClothMesh: 3 per unit),
	// so 1 = normal weave density at any sheet size.
	float uvTilingU = 1.0f;
	float uvTilingV = 1.0f;

	bool operator==(const ClothDef& o) const
	{
		return width == o.width && height == o.height && segmentsU == o.segmentsU &&
		       segmentsV == o.segmentsV && pin == o.pin && flat == o.flat &&
		       customPins == o.customPins && anchorA == o.anchorA && anchorB == o.anchorB &&
		       anchorMode == o.anchorMode &&
		       massPerArea == o.massPerArea && stretchCompliance == o.stretchCompliance &&
		       bendCompliance == o.bendCompliance && damping == o.damping && tethers == o.tethers &&
		       collide == o.collide && thickness == o.thickness && friction == o.friction &&
		       selfCollide == o.selfCollide && selfThickness == o.selfThickness &&
		       tearable == o.tearable && tearStretch == o.tearStretch && holeScale == o.holeScale &&
		       texture == o.texture && colorR == o.colorR && colorG == o.colorG && colorB == o.colorB &&
		       uvTilingU == o.uvTilingU && uvTilingV == o.uvTilingV;
	}
	bool operator!=(const ClothDef& o) const { return !(*this == o); }

	// Fields that need the particles and constraints rebuilt. The rest
	// (stiffness, damping, tethers, collision, tearing, look) apply to a live cloth in place.
	bool sameTopology(const ClothDef& o) const
	{
		return width == o.width && height == o.height && segmentsU == o.segmentsU &&
		       segmentsV == o.segmentsV && pin == o.pin && flat == o.flat &&
		       customPins == o.customPins && anchorA == o.anchorA && anchorB == o.anchorB &&
		       anchorMode == o.anchorMode && massPerArea == o.massPerArea;
	}

	bool sameLook(const ClothDef& o) const
	{
		return texture == o.texture && colorR == o.colorR && colorG == o.colorG && colorB == o.colorB &&
		       uvTilingU == o.uvTilingU && uvTilingV == o.uvTilingV;
	}

	// Called from the owning component's serialize(), so the fields sit
	// directly under the component's node (no extra nesting in the XML).
	template <class Archive>
	void serializeFields(Archive& archive)
	{
		try { archive(CEREAL_NVP(width)); }             catch (...) {}
		try { archive(CEREAL_NVP(height)); }            catch (...) {}
		try { archive(CEREAL_NVP(segmentsU)); }         catch (...) {}
		try { archive(CEREAL_NVP(segmentsV)); }         catch (...) {}
		try { archive(CEREAL_NVP(pin)); }               catch (...) {}
		try { archive(CEREAL_NVP(flat)); }              catch (...) {}
		try { archive(CEREAL_NVP(customPins)); }        catch (...) {}
		try { archive(CEREAL_NVP(anchorA)); }           catch (...) {}
		try { archive(CEREAL_NVP(anchorB)); }           catch (...) {}
		try { archive(CEREAL_NVP(anchorMode)); }        catch (...) {}
		try { archive(CEREAL_NVP(massPerArea)); }       catch (...) {}
		try { archive(CEREAL_NVP(stretchCompliance)); } catch (...) {}
		try { archive(CEREAL_NVP(bendCompliance)); }    catch (...) {}
		try { archive(CEREAL_NVP(damping)); }           catch (...) {}
		try { archive(CEREAL_NVP(tethers)); }           catch (...) {}
		try { archive(CEREAL_NVP(collide)); }           catch (...) {}
		try { archive(CEREAL_NVP(thickness)); }         catch (...) {}
		try { archive(CEREAL_NVP(friction)); }          catch (...) {}
		try { archive(CEREAL_NVP(selfCollide)); }       catch (...) {}
		try { archive(CEREAL_NVP(selfThickness)); }     catch (...) {}
		try { archive(CEREAL_NVP(tearable)); }          catch (...) {}
		try { archive(CEREAL_NVP(tearStretch)); }       catch (...) {}
		try { archive(CEREAL_NVP(holeScale)); }         catch (...) {}
		try { archive(CEREAL_NVP(texture)); }           catch (...) {}
		try { archive(CEREAL_NVP(colorR)); }            catch (...) {}
		try { archive(CEREAL_NVP(colorG)); }            catch (...) {}
		try { archive(CEREAL_NVP(colorB)); }            catch (...) {}
		try { archive(CEREAL_NVP(uvTilingU)); }         catch (...) {}
		try { archive(CEREAL_NVP(uvTilingV)); }         catch (...) {}
		sanitize();
	}

	// "u,v;u,v" <-> pairs. Malformed entries are skipped, values clamped to 0..1.
	static std::vector<std::pair<float, float>> parsePins(const std::string& s)
	{
		std::vector<std::pair<float, float>> out;
		size_t start = 0;
		while (start < s.size())
		{
			size_t end = s.find(';', start);
			if (end == std::string::npos) end = s.size();
			const std::string item = s.substr(start, end - start);
			const size_t comma = item.find(',');
			if (comma != std::string::npos)
			{
				char* e1 = nullptr;
				char* e2 = nullptr;
				const std::string us = item.substr(0, comma), vs = item.substr(comma + 1);
				float u = std::strtof(us.c_str(), &e1);
				float v = std::strtof(vs.c_str(), &e2);
				if (e1 != us.c_str() && e2 != vs.c_str())
				{
					u = u < 0.0f ? 0.0f : (u > 1.0f ? 1.0f : u);
					v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
					out.emplace_back(u, v);
				}
			}
			start = end + 1;
		}
		return out;
	}

	static std::string formatPins(const std::vector<std::pair<float, float>>& pins)
	{
		std::string s;
		char buf[48];
		for (const auto& p : pins)
		{
			snprintf(buf, sizeof(buf), "%s%.4g,%.4g", s.empty() ? "" : ";", p.first, p.second);
			s += buf;
		}
		return s;
	}

	// Clamp to what the solver and the 16-bit index buffer can take: the mesh
	// draws both faces, so 2 x (segments+1)^2 vertices must stay under 65536.
	void sanitize()
	{
		if (!(width > 0.01f))  width = 0.01f;
		if (!(height > 0.01f)) height = 0.01f;
		if (segmentsU < 1) segmentsU = 1;
		if (segmentsV < 1) segmentsV = 1;
		if (segmentsU > 128) segmentsU = 128;
		if (segmentsV > 128) segmentsV = 128;
		if (pin < 0 || pin > 7) pin = 1;
		if (anchorMode < 0 || anchorMode >= ANCHOR_MODE_COUNT) anchorMode = ANCHOR_ALL_TO_A;
		if (!(massPerArea > 0.0f)) massPerArea = 0.25f;
		if (!(stretchCompliance >= 0.0f)) stretchCompliance = 0.0f;
		if (!(bendCompliance >= 0.0f))    bendCompliance = 0.0f;
		// Softer than this, a fine cloth gains energy from the solver itself
		// (measured: 0.05 at 64 segments built up, 0.1+ ran away; bends are
		// what damps the sheet). Silk is ~1e-2.
		if (bendCompliance > 0.03f)       bendCompliance = 0.03f;
		if (!(damping >= 0.0f))           damping = 0.0f;
		if (!(thickness >= 0.001f))       thickness = 0.001f;
		if (thickness > 1.0f)             thickness = 1.0f;
		if (!(friction >= 0.0f))          friction = 0.0f;
		if (!(selfThickness >= 0.002f))   selfThickness = 0.002f;
		if (selfThickness > 0.2f)         selfThickness = 0.2f;
		if (!(tearStretch >= 1.05f))      tearStretch = 1.05f;
		if (tearStretch > 10.0f)          tearStretch = 10.0f;
		if (!(holeScale >= 0.0f))         holeScale = 0.0f;
		if (holeScale > 10.0f)            holeScale = 10.0f;
		if (!(uvTilingU > 0.0f)) uvTilingU = 1.0f;
		if (!(uvTilingV > 0.0f)) uvTilingV = 1.0f;
	}
};
