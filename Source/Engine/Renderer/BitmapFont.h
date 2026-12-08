#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

#include <irrlicht.h>

// A sprite-sheet font drawn through RenderManager::renderImage2DRegion, so it
// scales to any pixel size, tints, and fades like any other HUD image (the
// Irrlicht IGUIFont path draws at the bitmap's native size only).
//
// Loaded from a .json beside the sheet. Two layouts:
//
//   Baked (Tools/make_bitmap_font.py writes this from a TTF):
//   { "image": "x.png", "size": 64, "lineHeight": 76, "baseline": 60,
//     "glyphs": { "0": [x, y, w, h, offsetX, offsetY, advance], ... } }
//     offsetX/offsetY place the glyph quad relative to the pen at the line top.
//
//   Grid (a hand-drawn sheet of equal cells, row-major):
//   { "image": "x.png",
//     "grid": { "cellW": 40, "cellH": 64, "chars": "0123456789/",
//               "columns": 10, "advance": 40, "spacing": 0, "margin": 0 } }
//     columns defaults to what fits the image width, advance to cellW,
//     spacing is the gap between cells, margin the border around the sheet.
//     size, lineHeight and baseline default to cellH.
//
// Glyphs are keyed by code point, so the JSON keys and the drawn text are UTF-8.
class BitmapFont
{
public:
	bool load(const std::string& jsonPath);
	bool isLoaded() const { return m_texture != nullptr; }

	// px is the font size: the em the sheet was authored at ("size") maps to px
	// screen pixels.
	float measure(const std::string& text, float px) const;

	// Height of the digits ('0') at px; the baseline-to-top of a number.
	float digitHeight(float px) const;

	// Draws with the BASELINE at baselineY, starting at x.
	void draw(const std::string& text, float x, float baselineY, float px, irr::video::SColor color) const;

private:
	struct Glyph
	{
		irr::core::rect<irr::s32> src;
		float offsetX = 0.0f, offsetY = 0.0f, advance = 0.0f;
	};

	const Glyph* find(uint32_t cp) const;

	irr::video::ITexture* m_texture = nullptr;
	float m_size = 1.0f;
	float m_lineHeight = 1.0f;
	float m_baseline = 1.0f;
	std::unordered_map<uint32_t, Glyph> m_glyphs;
};
