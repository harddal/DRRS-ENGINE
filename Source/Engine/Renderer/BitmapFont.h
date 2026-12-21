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
	// One glyph's cell in the sheet, plus the metrics that place it.
	// src is in sheet pixels; offsetX/offsetY place the quad relative to the
	// pen at the LINE TOP; advance moves the pen. All in the sheet's own pixel
	// space, so a consumer scales by (whatever it wants) / size().
	struct Glyph
	{
		irr::core::rect<irr::s32> src;
		float offsetX = 0.0f, offsetY = 0.0f, advance = 0.0f;
	};

	bool load(const std::string& jsonPath);
	bool isLoaded() const { return m_texture != nullptr; }

	// px is the font size: the em the sheet was authored at ("size") maps to px
	// screen pixels.
	float measure(const std::string& text, float px) const;

	// Height of the digits ('0') at px; the baseline-to-top of a number.
	float digitHeight(float px) const;

	// Draws with the BASELINE at baselineY, starting at x.
	void draw(const std::string& text, float x, float baselineY, float px, irr::video::SColor color) const;

	// --- Raw table, for consumers that do their own layout ------------------
	// draw() above is the 2D screen path. The sign system lays the same sheets
	// out as 3D glyph quads in world space, which needs the table itself rather
	// than a drawing call: it measures a block in font pixels, then scales the
	// whole thing into metres. These accessors exist for that; nothing below is
	// specific to either consumer.

	// Null when the sheet has no such code point.
	const Glyph* glyph(uint32_t codePoint) const;

	float size() const       { return m_size; }        // em the sheet was baked at
	float lineHeight() const { return m_lineHeight; }  // baseline-to-baseline
	float baseline() const   { return m_baseline; }    // line top to baseline

	irr::video::ITexture* texture() const { return m_texture; }

	// The sheet's AUTHORED size, which is what Glyph::src is measured against.
	// Deliberately not getSize(): a texture-quality cap can hand back a smaller
	// uploaded texture, and every glyph rect would then be wrong. load() pins
	// the sheet with ScopedUncappedTextures for the same reason.
	irr::core::dimension2du sheetSize() const
	{
		return m_texture ? m_texture->getOriginalSize() : irr::core::dimension2du(0, 0);
	}

	// Decodes one UTF-8 code point from `s` starting at `i`, advancing `i` past
	// it. Malformed bytes come out as themselves, which simply miss the glyph
	// table and draw nothing. Public because any consumer walking a string
	// needs to walk it the same way this class keyed the table.
	static uint32_t decodeUtf8(const std::string& s, size_t& i);

private:
	irr::video::ITexture* m_texture = nullptr;
	float m_size = 1.0f;
	float m_lineHeight = 1.0f;
	float m_baseline = 1.0f;
	std::unordered_map<uint32_t, Glyph> m_glyphs;
};
