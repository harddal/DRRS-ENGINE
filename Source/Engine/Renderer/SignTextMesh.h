#pragma once

#include <string>
#include <vector>

#include <irrlicht.h>

class BitmapFont;

// Builds a line of sign text as 3D glyph quads from a baked BitmapFont sheet.
//
// The quads are emitted in the OWNING ENTITY'S LOCAL SPACE, already laid onto
// the chosen face, and measured in FONT PIXELS. That is deliberate: the text
// node then needs no rotation of its own, so its scale can cancel the parent's
// component by component (see SignSystem) and a non-uniform entity scale still
// leaves the lettering undistorted. Give the node a rotation and that
// cancellation stops being exact.
//
// The block is placed relative to the node's origin by `align`: centred for
// Centre, left edge on the origin for Left, right edge for Right -- so a
// left-aligned sign grows rightwards instead of drifting sideways as it is
// typed into. Placing the text on the board is then entirely a matter of where
// SignSystem puts the node.
namespace SignTextMesh
{
	struct Params
	{
		// Local axis indices: n is the face normal, u runs along the reading
		// direction, v is up the face. SignSystem derives these from the
		// board's bounding box.
		int   axisU = 0;
		int   axisV = 1;
		int   axisN = 2;
		float faceDir = 1.0f;   // +1 or -1 along axisN

		float capHeight   = 0.06f;   // metres
		float lineSpacing = 1.15f;
		float tracking    = 0.0f;    // fraction of capHeight
		int   align       = 1;       // 0 left, 1 centre, 2 right

		// Synthetic italic: the slope of the lean, as sideways movement per
		// unit of height above the BASELINE (so tan of the angle, ~0.21 for
		// 12 degrees). Only set when the family has no real italic sheet -- a
		// real face is always better, because shearing resamples the bitmap.
		float shear = 0.0f;

		// Word-wrap width in FONT PIXELS; 0 never wraps. Font pixels rather
		// than metres because that is the space the glyph advances live in, and
		// SignSystem is the only thing that knows the board's size anyway.
		float wrapPx = 0.0f;

		// Emit a second, mirrored copy on the far face, `backPx` away along
		// -normal (again in font pixels, so the caller converts once).
		bool  twoSided = false;
		float backPx   = 0.0f;
	};

	// The sheet stem for a family plus the requested faces: "roboto" + bold ->
	// "roboto_bold". Falls back along a chain the baker's naming makes obvious
	// (bolditalic -> bold -> family), and reports through `syntheticItalic`
	// when italic was asked for and no sheet could supply it, so the caller can
	// shear instead. Results are cached; a missing sheet is a file probe, and
	// this is called on every rebuild.
	std::string resolveFace(const std::string& family,
	                        bool bold,
	                        bool italic,
	                        bool* syntheticItalic);

	// Loads (and caches) a baked sheet by stem, e.g. "roboto" ->
	// content/texture/font/roboto.json. Null when the sheet is missing; the
	// failure is logged once per stem rather than once per frame.
	const BitmapFont* font(const std::string& stem);

	// Metres per font pixel for this sheet at this cap height. SignSystem needs
	// it to size the node, and build() bakes nothing into the vertices.
	float metresPerPixel(const BitmapFont& font, float capHeight);

	// Returns a mesh with a single buffer, or null when there is nothing to
	// draw (no glyphs, or every line empty). The caller owns the returned
	// mesh and must drop() it.
	irr::scene::SMesh* build(const BitmapFont& font,
	                         const std::vector<std::string>& lines,
	                         const Params& params);
}
