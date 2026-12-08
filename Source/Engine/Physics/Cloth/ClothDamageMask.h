#pragma once

#include <cstdint>
#include <vector>

// ---------------------------------------------------------------------------
// Where a cloth sheet has been shot through (cloth_solver_plan.md, "cleaner
// holes"). A coverage map over the sheet's UV square (u across, v down, both
// 0..1): 1 = cloth, 0 = hole. Plus a SCORCH map (0..1) for the burnt rim.
//
// It is the single truth for holes: the renderer draws the sheet with its
// alpha (an exactly round, frayed hole however coarse the triangles), and
// ClothInstance carves the geometry along the same outline, so what you see
// is what physically hangs.
//
// Painted in WORLD units: the sheet's size is known, so a 6 cm hole is round
// on a 1.2 x 2.4 banner even though its UV square is stretched.
//
// Pure maths (no Irrlicht): ClothTests drives it headless. Shared between a
// sheet and the pieces torn off it (they keep their UVs, so the same map).
// ---------------------------------------------------------------------------
class ClothDamageMask
{
public:
	// The sheet is worldWidth x worldHeight units; the map gets about
	// texelsPerUnit texels per unit along each side, clamped to [16, maxSide].
	ClothDamageMask(float worldWidth, float worldHeight, float texelsPerUnit = 256.0f, int maxSide = 1024);

	int   width()  const { return m_w; }
	int   height() const { return m_h; }
	float worldWidth()  const { return m_worldW; }
	float worldHeight() const { return m_worldH; }

	// Bilinear, 0..1. Outside the sheet = clamped to the border.
	float coverage(float u, float v) const { return sample(m_cover, u, v); }
	float scorch(float u, float v) const   { return sample(m_scorch, u, v); }
	// Both at once (one footprint): the renderer's per-pixel path.
	void sample(float u, float v, float& coverage, float& scorch) const;

	// A hole of 'radius' world units centred on (u, v). 'fray' 0..1 makes the
	// rim ragged (radius varies by up to that fraction around the circle,
	// deterministic in 'seed'); the rim is burnt out to radius * (1 +
	// scorchWidth). Painting only ever removes cloth.
	void paintHole(float u, float v, float radius, float fray, float scorchWidth, uint32_t seed);

	// The furthest the rim of a hole painted with (radius, fray) reaches.
	static float reach(float radius, float fray) { return radius * (1.0f + fray); }

	// 0..255 per texel, row-major, row 0 = v 0 (the top edge).
	const std::vector<uint8_t>& coverageTexels() const { return m_cover; }
	const std::vector<uint8_t>& scorchTexels()   const { return m_scorch; }

	// Bumps on every paint. damaged() = anything painted since construction.
	uint32_t version() const { return m_version; }
	bool     damaged() const { return m_version != 0; }

	// Texels changed since the last call, [x0, x1) x [y0, y1); false if none.
	// For the one renderer-side consumer of a map (ClothMesh's composite).
	bool takeDirty(int& x0, int& y0, int& x1, int& y1);

private:
	float sample(const std::vector<uint8_t>& map, float u, float v) const;

	int   m_w = 16, m_h = 16;
	float m_worldW = 1.0f, m_worldH = 1.0f;
	std::vector<uint8_t> m_cover;    // 255 = cloth
	std::vector<uint8_t> m_scorch;   // 255 = burnt black

	uint32_t m_version = 0;
	int m_dx0 = 0, m_dy0 = 0, m_dx1 = 0, m_dy1 = 0;   // empty when x1 <= x0
};
