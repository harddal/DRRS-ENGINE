#include "Engine/Renderer/SignTextMesh.h"

#include <fstream>
#include <map>

#include <spdlog/spdlog.h>

#include "Engine/Renderer/BitmapFont.h"

using namespace irr;

namespace
{
	// Sheets are shared by every sign using the face, so they load once. A
	// failed load is cached as an unloaded font: the error is worth seeing
	// once, not sixty times a second.
	std::map<std::string, BitmapFont>& cache()
	{
		static std::map<std::string, BitmapFont> s_cache;
		return s_cache;
	}

	// A glyph run's width in font pixels, including tracking between glyphs
	// but not after the last one.
	float lineWidth(const BitmapFont& font, const std::string& text, float trackPx)
	{
		float w = 0.0f;
		int   n = 0;
		size_t i = 0;
		while (i < text.size())
		{
			const BitmapFont::Glyph* g = font.glyph(BitmapFont::decodeUtf8(text, i));
			if (!g)
				continue;
			w += g->advance;
			++n;
		}
		return w + (n > 1 ? trackPx * (n - 1) : 0.0f);
	}

	// Distance from the baseline to the top of a capital, in font pixels. This
	// is what `capHeight` metres is measured against, so that two different
	// faces at the same setting produce letters of the same visual size -- the
	// em ("size") would not, because it includes ascender and descender room
	// that differs between families.
	// Indexing (&v.X)[axis] walks past a named member, which is undefined even
	// though the three floats happen to sit together. Be explicit.
	core::vector3df unitAxis(int axis)
	{
		switch (axis)
		{
			case 0:  return core::vector3df(1.0f, 0.0f, 0.0f);
			case 1:  return core::vector3df(0.0f, 1.0f, 0.0f);
			default: return core::vector3df(0.0f, 0.0f, 1.0f);
		}
	}

	float capPixels(const BitmapFont& font)
	{
		if (const BitmapFont::Glyph* g = font.glyph('H'))
			return font.baseline() - g->offsetY;
		if (const BitmapFont::Glyph* g = font.glyph('0'))
			return font.baseline() - g->offsetY;
		return font.size() * 0.7f;
	}

	// Is this sheet on disk? Probed rather than loaded, because asking for a
	// face a family does not have is a normal outcome here and loading would
	// log it as an error. Cached: resolveFace runs on every rebuild, and a
	// missing file is the case that would otherwise hit the disk every time.
	//
	// std::ifstream, matching BitmapFont::load -- font sheets are loose files,
	// not .pak entries, so there is no VFS to go through.
	bool sheetExists(const std::string& stem)
	{
		static std::map<std::string, bool> s_probed;
		std::map<std::string, bool>::iterator it = s_probed.find(stem);
		if (it != s_probed.end())
			return it->second;

		std::ifstream in(("content/texture/font/" + stem + ".json").c_str(), std::ios::binary);
		const bool found = in.good();
		s_probed.insert(std::make_pair(stem, found));
		return found;
	}

	// Greedy word wrap, measured in the same font pixels the advances are in.
	//
	// Re-measuring the whole candidate line per word is O(n^2) in line length,
	// which for a sign is a few dozen characters and buys exact agreement with
	// lineWidth() -- including the tracking between glyphs, which an
	// incremental width would have to re-derive and could disagree about.
	void wrapLines(const BitmapFont& font,
	               const std::vector<std::string>& in,
	               float trackPx,
	               float maxPx,
	               std::vector<std::string>& out)
	{
		// A line per glyph is the worst case (a width narrower than one
		// letter); past this the sign is misconfigured, not long.
		const size_t kMaxLines = 64;

		for (size_t l = 0; l < in.size() && out.size() < kMaxLines; ++l)
		{
			const std::string& text = in[l];

			// An empty input line is a deliberate blank, so it survives.
			if (text.empty())
			{
				out.push_back(text);
				continue;
			}

			std::string cur;
			size_t pos = 0;
			while (pos <= text.size() && out.size() < kMaxLines)
			{
				const size_t sp = text.find(' ', pos);
				std::string word = text.substr(pos, sp == std::string::npos ? std::string::npos : sp - pos);
				pos = (sp == std::string::npos) ? text.size() + 1 : sp + 1;

				if (word.empty())
					continue;

				// A word longer than the whole width can never fit beside
				// anything, so break it by code point. Taking at least one
				// glyph per piece is what keeps this terminating.
				if (lineWidth(font, word, trackPx) > maxPx)
				{
					if (!cur.empty())
					{
						out.push_back(cur);
						cur.clear();
					}

					std::string piece;
					size_t i = 0;
					while (i < word.size() && out.size() < kMaxLines)
					{
						const size_t start = i;
						BitmapFont::decodeUtf8(word, i);           // advances i
						const std::string next = piece + word.substr(start, i - start);
						if (!piece.empty() && lineWidth(font, next, trackPx) > maxPx)
						{
							out.push_back(piece);
							piece = word.substr(start, i - start);
						}
						else
						{
							piece = next;
						}
					}
					cur = piece;
					continue;
				}

				const std::string candidate = cur.empty() ? word : cur + " " + word;
				if (cur.empty() || lineWidth(font, candidate, trackPx) <= maxPx)
				{
					cur = candidate;
				}
				else
				{
					out.push_back(cur);
					cur = word;
				}
			}

			if (!cur.empty() && out.size() < kMaxLines)
				out.push_back(cur);
		}
	}
}

std::string SignTextMesh::resolveFace(const std::string& family,
                                      bool bold,
                                      bool italic,
                                      bool* syntheticItalic)
{
	if (syntheticItalic)
		*syntheticItalic = false;

	if (family.empty() || (!bold && !italic))
		return family;

	// Longest match first: a real bolditalic sheet beats bold-plus-shear, and
	// bold-plus-shear beats dropping the weight. Weight is never synthesised --
	// smearing a bitmap glyph to fake bold looks like a rendering fault, while
	// a sheared one reads as italic, which is why only italic has a fallback.
	if (bold && italic)
	{
		if (sheetExists(family + "_bolditalic"))
			return family + "_bolditalic";
		if (sheetExists(family + "_bold"))
		{
			if (syntheticItalic) *syntheticItalic = true;
			return family + "_bold";
		}
		if (syntheticItalic) *syntheticItalic = true;
		return family;
	}

	if (bold)
		return sheetExists(family + "_bold") ? family + "_bold" : family;

	if (sheetExists(family + "_italic"))
		return family + "_italic";
	if (syntheticItalic) *syntheticItalic = true;
	return family;
}

const BitmapFont* SignTextMesh::font(const std::string& stem)
{
	if (stem.empty())
		return nullptr;

	std::map<std::string, BitmapFont>::iterator it = cache().find(stem);
	if (it == cache().end())
	{
		BitmapFont f;
		f.load("content/texture/font/" + stem + ".json");   // logs its own error
		it = cache().insert(std::make_pair(stem, f)).first;
	}
	return it->second.isLoaded() ? &it->second : nullptr;
}

float SignTextMesh::metresPerPixel(const BitmapFont& font, float capHeight)
{
	const float caps = capPixels(font);
	return caps > 0.0f ? capHeight / caps : 0.0f;
}

irr::scene::SMesh* SignTextMesh::build(const BitmapFont& font,
                                       const std::vector<std::string>& lines,
                                       const Params& params)
{
	if (lines.empty())
		return nullptr;

	// Tracking is authored against the cap height so it reads the same on any
	// face; convert it into the font-pixel space everything else works in.
	const float trackPx = params.tracking * capPixels(font);
	const float stepPx  = font.lineHeight() * params.lineSpacing;

	// Wrapping happens before measuring, because it changes what the lines
	// are. Held in a local the reference below points at, so the no-wrap path
	// copies nothing.
	std::vector<std::string> wrapped;
	if (params.wrapPx > 0.0f)
		wrapLines(font, lines, trackPx, params.wrapPx, wrapped);
	const std::vector<std::string>& rows = (params.wrapPx > 0.0f) ? wrapped : lines;

	if (rows.empty())
		return nullptr;

	// Measure first: alignment and centring both need the widest line, and the
	// block has to be placed relative to the origin before a single vertex is
	// emitted.
	std::vector<float> widths(rows.size(), 0.0f);
	float blockW = 0.0f;
	for (size_t l = 0; l < rows.size(); ++l)
	{
		widths[l] = lineWidth(font, rows[l], trackPx);
		if (widths[l] > blockW)
			blockW = widths[l];
	}
	const float blockH = stepPx * (rows.size() - 1) + font.lineHeight();

	// Where the block sits across the face, relative to the node's origin.
	// Align does two jobs at once, and this is the second: Left pins the
	// block's LEFT EDGE to the origin, Right its right edge, Centre its middle.
	// Without this a left-aligned sign drifts sideways as it is typed into,
	// because a centred block grows in both directions.
	const float blockU = (params.align == 0) ?  blockW * 0.5f
	                   : (params.align == 2) ? -blockW * 0.5f
	                                         :  0.0f;

	const core::dimension2du sheet = font.sheetSize();
	if (sheet.Width == 0 || sheet.Height == 0)
		return nullptr;
	const float invW = 1.0f / static_cast<float>(sheet.Width);
	const float invH = 1.0f / static_cast<float>(sheet.Height);

	// Local axis frame. eu is the reading direction, ev is up the face; the
	// normal follows from them so the winding below is right whatever axes the
	// board's bounding box picked.
	core::vector3df eu     = unitAxis(params.axisU);
	core::vector3df ev     = unitAxis(params.axisV);
	core::vector3df normal = unitAxis(params.axisN) * params.faceDir;

	// Which way "left to right" runs is settled by the side the text is read
	// from, not by the axis order the bounding box happened to produce.
	// Irrlicht is left-handed: to a viewer standing on the +normal side, the
	// pair that reads correctly is the one whose eu x ev points AWAY from
	// them. Taking eu x ev = +normal mirrors every glyph -- which is exactly
	// what the first run did (2026-12-20). Flipping eu rather than the normal
	// keeps the lettering on the face the caller asked for, and makes
	// flipFace reverse the reading direction for free.
	if (eu.crossProduct(ev).dotProduct(normal) > 0.0f)
		eu = -eu;

	scene::SMeshBuffer* buffer = new scene::SMeshBuffer();
	const video::SColor white(255, 255, 255, 255);

	// 16-bit indices: four vertices a glyph caps a sign at 16383 glyphs, but a
	// sign that long is a mistake rather than a feature, so stop much earlier
	// and say so. Counted per side, so a two-sided sign is not half a sign.
	const size_t kMaxGlyphs = 512;
	bool anyTruncated = false;

	// Synthetic italic leans the quad corners sideways in proportion to their
	// height above the BASELINE, which is where a real italic pivots: shearing
	// about the block's middle instead would push descenders left of the stem.
	const float shear = params.shear;

	// One pass per visible side. The back copy is the same block read from
	// behind, so its reading direction flips -- and flipping eu flips the sign
	// of eu x ev with it, which is what keeps the winding outward on both
	// sides and lets BackfaceCulling stay on.
	const int sides = params.twoSided ? 2 : 1;
	for (int side = 0; side < sides; ++side)
	{
		const core::vector3df su = (side == 0) ? eu : -eu;
		const core::vector3df sn = (side == 0) ? normal : -normal;

		// The near copy sits where the node is; the far copy is across the
		// board, which the caller measured for us.
		const core::vector3df base0 = (side == 0) ? core::vector3df(0, 0, 0)
		                                          : normal * -params.backPx;

		const bool reverse = su.crossProduct(ev).dotProduct(sn) < 0.0f;

		size_t drawn = 0;
		bool   truncated = false;

		for (size_t l = 0; l < rows.size() && !truncated; ++l)
		{
			// Pen starts at the line's left edge, in a block placed by blockU.
			float penU = blockU - blockW * 0.5f;
			if (params.align == 1)
				penU += (blockW - widths[l]) * 0.5f;
			else if (params.align == 2)
				penU += (blockW - widths[l]);

			// Font pixels run down the page; the face's V axis runs up it.
			const float lineTopV   = blockH * 0.5f - stepPx * l;
			const float baselineV  = lineTopV - font.baseline();

			const std::string& text = rows[l];
			size_t i = 0;
			while (i < text.size())
			{
				const BitmapFont::Glyph* g = font.glyph(BitmapFont::decodeUtf8(text, i));
				if (!g)
					continue;

				const float w = static_cast<float>(g->src.getWidth());
				const float h = static_cast<float>(g->src.getHeight());

				// Space and the like carry an advance but no cell.
				if (w > 0.0f && h > 0.0f)
				{
					if (drawn >= kMaxGlyphs)
					{
						truncated = true;
						break;
					}

					const float u0 = penU + g->offsetX;
					const float u1 = u0 + w;
					const float v1 = lineTopV - g->offsetY;   // top of the cell
					const float v0 = v1 - h;                  // bottom

					// Lean: the two heights shift by different amounts, which
					// is the shear. Zero when the face is a real italic.
					const float lean0 = shear * (v0 - baselineV);
					const float lean1 = shear * (v1 - baselineV);

					const float s0 = g->src.UpperLeftCorner.X  * invW;
					const float s1 = g->src.LowerRightCorner.X * invW;
					const float t0 = g->src.UpperLeftCorner.Y  * invH;
					const float t1 = g->src.LowerRightCorner.Y * invH;

					const u16 vbase = static_cast<u16>(buffer->Vertices.size());

					// bottom-left, bottom-right, top-right, top-left
					buffer->Vertices.push_back(video::S3DVertex(base0 + su * (u0 + lean0) + ev * v0, sn, white, core::vector2df(s0, t1)));
					buffer->Vertices.push_back(video::S3DVertex(base0 + su * (u1 + lean0) + ev * v0, sn, white, core::vector2df(s1, t1)));
					buffer->Vertices.push_back(video::S3DVertex(base0 + su * (u1 + lean1) + ev * v1, sn, white, core::vector2df(s1, t0)));
					buffer->Vertices.push_back(video::S3DVertex(base0 + su * (u0 + lean1) + ev * v1, sn, white, core::vector2df(s0, t0)));

					static const u16 fwd[6] = { 0, 1, 2, 0, 2, 3 };
					static const u16 rev[6] = { 0, 2, 1, 0, 3, 2 };
					const u16* order = reverse ? rev : fwd;
					for (int k = 0; k < 6; ++k)
						buffer->Indices.push_back(static_cast<u16>(vbase + order[k]));

					++drawn;
				}

				penU += g->advance + trackPx;
			}
		}

		anyTruncated = anyTruncated || truncated;
	}

	if (anyTruncated)
		spdlog::warn("SignTextMesh: sign text clipped at {} glyphs a side", kMaxGlyphs);

	if (buffer->Vertices.empty())
	{
		buffer->drop();
		return nullptr;
	}

	buffer->recalculateBoundingBox();

	scene::SMesh* mesh = new scene::SMesh();
	mesh->addMeshBuffer(buffer);
	buffer->drop();   // the mesh holds it now
	mesh->recalculateBoundingBox();
	return mesh;
}
