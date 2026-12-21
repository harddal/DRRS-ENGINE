#include "Engine/Renderer/BitmapFont.h"

#include <cmath>
#include <fstream>
#include <sstream>

#include <cereal/external/rapidjson/document.h>
#include <spdlog/spdlog.h>

#include "Engine/Renderer/RenderManager.h"

// Minimal UTF-8 decoder. Malformed bytes come out as themselves, which
// simply miss the glyph table and draw nothing.
uint32_t BitmapFont::decodeUtf8(const std::string& s, size_t& i)
{
	const unsigned char c = static_cast<unsigned char>(s[i++]);
	int extra = 0;
	uint32_t cp = c;
	if      ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
	else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
	else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
	while (extra-- > 0 && i < s.size())
		cp = (cp << 6) | (static_cast<unsigned char>(s[i++]) & 0x3F);
	return cp;
}

namespace
{
	uint32_t firstCodePoint(const std::string& s)
	{
		size_t i = 0;
		return s.empty() ? 0 : BitmapFont::decodeUtf8(s, i);
	}
}

bool BitmapFont::load(const std::string& jsonPath)
{
	m_texture = nullptr;
	m_glyphs.clear();

	std::ifstream in(jsonPath, std::ios::binary);
	if (!in)
	{
		spdlog::error("BitmapFont: cannot open '{}'", jsonPath);
		return false;
	}
	std::stringstream ss;
	ss << in.rdbuf();
	const std::string text = ss.str();

	CEREAL_RAPIDJSON_NAMESPACE::Document doc;
	doc.Parse(text.c_str());
	if (doc.HasParseError() || !doc.IsObject())
	{
		spdlog::error("BitmapFont: '{}' is not a JSON object (parse error at offset {})", jsonPath, doc.GetErrorOffset());
		return false;
	}

	auto num = [](const CEREAL_RAPIDJSON_NAMESPACE::Value& obj, const char* key, float fallback) {
		auto it = obj.FindMember(key);
		return (it != obj.MemberEnd() && it->value.IsNumber()) ? static_cast<float>(it->value.GetDouble()) : fallback;
	};

	auto image = doc.FindMember("image");
	if (image == doc.MemberEnd() || !image->value.IsString())
	{
		spdlog::error("BitmapFont: '{}' has no \"image\"", jsonPath);
		return false;
	}

	// The sheet path is relative to the .json.
	const size_t slash = jsonPath.find_last_of("/\\");
	const std::string dir = slash == std::string::npos ? std::string() : jsonPath.substr(0, slash + 1);
	const std::string imagePath = dir + image->value.GetString();

	// Glyph rects below are absolute pixel cells, so this sheet must arrive at
	// its authored size whatever the texture quality setting says.
	RenderManager::ScopedUncappedTextures uncapped;

	irr::video::ITexture* texture = RenderManager::Get()->driver()->getTexture(imagePath.c_str());
	if (!texture)
	{
		spdlog::error("BitmapFont: cannot load sheet '{}'", imagePath);
		return false;
	}

	auto glyphs = doc.FindMember("glyphs");
	auto grid   = doc.FindMember("grid");

	if (glyphs != doc.MemberEnd() && glyphs->value.IsObject())
	{
		m_size       = num(doc, "size", 32.0f);
		m_lineHeight = num(doc, "lineHeight", m_size);
		m_baseline   = num(doc, "baseline", m_lineHeight);

		for (auto it = glyphs->value.MemberBegin(); it != glyphs->value.MemberEnd(); ++it)
		{
			const auto& v = it->value;
			if (!v.IsArray() || v.Size() < 7)
				continue;
			bool numeric = true;
			for (auto e = v.Begin(); e != v.End(); ++e)
				numeric = numeric && e->IsNumber();
			if (!numeric)
				continue;

			Glyph g;
			const int x = v[0].GetInt(), y = v[1].GetInt(), w = v[2].GetInt(), h = v[3].GetInt();
			g.src     = irr::core::rect<irr::s32>(x, y, x + w, y + h);
			g.offsetX = static_cast<float>(v[4].GetDouble());
			g.offsetY = static_cast<float>(v[5].GetDouble());
			g.advance = static_cast<float>(v[6].GetDouble());
			m_glyphs[firstCodePoint(it->name.GetString())] = g;
		}
	}
	else if (grid != doc.MemberEnd() && grid->value.IsObject())
	{
		const auto& gr = grid->value;
		const int cellW   = static_cast<int>(num(gr, "cellW", 0.0f));
		const int cellH   = static_cast<int>(num(gr, "cellH", 0.0f));
		const int spacing = static_cast<int>(num(gr, "spacing", 0.0f));
		const int margin  = static_cast<int>(num(gr, "margin", 0.0f));
		auto chars = gr.FindMember("chars");
		if (cellW <= 0 || cellH <= 0 || chars == gr.MemberEnd() || !chars->value.IsString())
		{
			spdlog::error("BitmapFont: '{}' grid needs cellW, cellH and chars", jsonPath);
			return false;
		}

		const int sheetW = static_cast<int>(texture->getOriginalSize().Width);
		int columns = static_cast<int>(num(gr, "columns", 0.0f));
		if (columns <= 0)
			columns = irr::core::max_(1, (sheetW - 2 * margin + spacing) / (cellW + spacing));
		const float advance = num(gr, "advance", static_cast<float>(cellW));

		m_size       = num(doc, "size", static_cast<float>(cellH));
		m_lineHeight = num(doc, "lineHeight", static_cast<float>(cellH));
		m_baseline   = num(doc, "baseline", static_cast<float>(cellH));

		const std::string list = chars->value.GetString();
		size_t i = 0;
		for (int n = 0; i < list.size(); ++n)
		{
			const uint32_t cp = decodeUtf8(list, i);
			const int x = margin + (n % columns) * (cellW + spacing);
			const int y = margin + (n / columns) * (cellH + spacing);
			Glyph g;
			g.src     = irr::core::rect<irr::s32>(x, y, x + cellW, y + cellH);
			g.advance = advance;
			m_glyphs[cp] = g;
		}
	}
	else
	{
		spdlog::error("BitmapFont: '{}' needs a \"glyphs\" or a \"grid\" block", jsonPath);
		return false;
	}

	if (m_size <= 0.0f)
		m_size = 1.0f;

	m_texture = texture;
	spdlog::info("BitmapFont: '{}' loaded, {} glyphs", jsonPath, m_glyphs.size());
	return true;
}

const BitmapFont::Glyph* BitmapFont::glyph(uint32_t codePoint) const
{
	auto it = m_glyphs.find(codePoint);
	return it == m_glyphs.end() ? nullptr : &it->second;
}

float BitmapFont::measure(const std::string& text, float px) const
{
	const float scale = px / m_size;
	float w = 0.0f;
	size_t i = 0;
	while (i < text.size())
		if (const Glyph* g = glyph(decodeUtf8(text, i)))
			w += g->advance * scale;
	return w;
}

float BitmapFont::digitHeight(float px) const
{
	const float scale = px / m_size;
	if (const Glyph* g = glyph('0'))
		return (m_baseline - g->offsetY) * scale;
	return m_baseline * 0.7f * scale;
}

void BitmapFont::draw(const std::string& text, float x, float baselineY, float px, irr::video::SColor color) const
{
	if (!m_texture)
		return;

	const float scale = px / m_size;
	const float top   = baselineY - m_baseline * scale;
	float pen = x;

	size_t i = 0;
	while (i < text.size())
	{
		const Glyph* g = glyph(decodeUtf8(text, i));
		if (!g)
			continue;

		if (g->src.getWidth() > 0 && g->src.getHeight() > 0)
		{
			// Each edge rounded on its own, so neighbouring glyphs neither
			// overlap nor open a seam as the scale changes.
			const float gx = pen + g->offsetX * scale;
			const float gy = top + g->offsetY * scale;
			const irr::core::rect<irr::s32> dest(
				static_cast<irr::s32>(std::lround(gx)),
				static_cast<irr::s32>(std::lround(gy)),
				static_cast<irr::s32>(std::lround(gx + g->src.getWidth()  * scale)),
				static_cast<irr::s32>(std::lround(gy + g->src.getHeight() * scale)));
			RenderManager::Get()->renderImage2DRegion(m_texture, dest, g->src, color);
		}
		pen += g->advance * scale;
	}
}
