#include "ClothDamageMask.h"

#include <cmath>

// No std::max/std::min: windows.h macros (no NOMINMAX in this project).

namespace
{
	int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
	float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

	uint32_t hashMix(uint32_t x)
	{
		x ^= x >> 16; x *= 0x7feb352du;
		x ^= x >> 15; x *= 0x846ca68bu;
		x ^= x >> 16;
		return x;
	}
	float hashPhase(uint32_t seed, uint32_t k)
	{
		return static_cast<float>(hashMix(seed * 2654435761u + k * 0x9E3779B9u) & 0xFFFF) / 65535.0f * 6.2831853f;
	}
}

ClothDamageMask::ClothDamageMask(float worldWidth, float worldHeight, float texelsPerUnit, int maxSide)
{
	m_worldW = worldWidth  > 1.0e-3f ? worldWidth  : 1.0e-3f;
	m_worldH = worldHeight > 1.0e-3f ? worldHeight : 1.0e-3f;
	if (maxSide < 16)
		maxSide = 16;
	m_w = clampi(static_cast<int>(m_worldW * texelsPerUnit + 0.5f), 16, maxSide);
	m_h = clampi(static_cast<int>(m_worldH * texelsPerUnit + 0.5f), 16, maxSide);
	m_cover.assign(static_cast<size_t>(m_w) * m_h, 255);
	m_scorch.assign(static_cast<size_t>(m_w) * m_h, 0);
}

float ClothDamageMask::sample(const std::vector<uint8_t>& map, float u, float v) const
{
	// Texel centres at (i + 0.5) / w.
	const float fx = clampf(u, 0.0f, 1.0f) * m_w - 0.5f;
	const float fy = clampf(v, 0.0f, 1.0f) * m_h - 0.5f;
	const int x0 = clampi(static_cast<int>(std::floor(fx)), 0, m_w - 1);
	const int y0 = clampi(static_cast<int>(std::floor(fy)), 0, m_h - 1);
	const int x1 = clampi(x0 + 1, 0, m_w - 1);
	const int y1 = clampi(y0 + 1, 0, m_h - 1);
	const float tx = clampf(fx - std::floor(fx), 0.0f, 1.0f);
	const float ty = clampf(fy - std::floor(fy), 0.0f, 1.0f);
	const float a = map[static_cast<size_t>(y0) * m_w + x0], b = map[static_cast<size_t>(y0) * m_w + x1];
	const float c = map[static_cast<size_t>(y1) * m_w + x0], d = map[static_cast<size_t>(y1) * m_w + x1];
	return ((a + (b - a) * tx) * (1.0f - ty) + (c + (d - c) * tx) * ty) / 255.0f;
}

void ClothDamageMask::sample(float u, float v, float& coverage, float& scorch) const
{
	const float fx = clampf(u, 0.0f, 1.0f) * m_w - 0.5f;
	const float fy = clampf(v, 0.0f, 1.0f) * m_h - 0.5f;
	const float flx = std::floor(fx), fly = std::floor(fy);
	const int x0 = clampi(static_cast<int>(flx), 0, m_w - 1);
	const int y0 = clampi(static_cast<int>(fly), 0, m_h - 1);
	const int x1 = clampi(x0 + 1, 0, m_w - 1);
	const int y1 = clampi(y0 + 1, 0, m_h - 1);
	const float tx = clampf(fx - flx, 0.0f, 1.0f), ty = clampf(fy - fly, 0.0f, 1.0f);
	const size_t a = static_cast<size_t>(y0) * m_w + x0, b = static_cast<size_t>(y0) * m_w + x1;
	const size_t c = static_cast<size_t>(y1) * m_w + x0, d = static_cast<size_t>(y1) * m_w + x1;
	const float w00 = (1.0f - tx) * (1.0f - ty), w10 = tx * (1.0f - ty), w01 = (1.0f - tx) * ty, w11 = tx * ty;
	coverage = (m_cover[a] * w00 + m_cover[b] * w10 + m_cover[c] * w01 + m_cover[d] * w11) / 255.0f;
	scorch   = (m_scorch[a] * w00 + m_scorch[b] * w10 + m_scorch[c] * w01 + m_scorch[d] * w11) / 255.0f;
}

void ClothDamageMask::paintHole(float u, float v, float radius, float fray, float scorchWidth, uint32_t seed)
{
	if (!(radius > 0.0f))
		return;
	fray        = clampf(fray, 0.0f, 0.9f);
	scorchWidth = clampf(scorchWidth, 0.0f, 4.0f);

	// Everything in world units on the sheet; a texel is this big.
	const float texel  = m_worldW / m_w;
	const float feather = 1.5f * texel;   // a soft edge: the alpha test's outline is smooth, not stepped
	const float outer  = radius * (1.0f + fray) * (1.0f + scorchWidth) + feather;

	const float cx = u * m_worldW, cy = v * m_worldH;
	const int x0 = clampi(static_cast<int>(std::floor((cx - outer) / m_worldW * m_w)), 0, m_w);
	const int x1 = clampi(static_cast<int>(std::ceil ((cx + outer) / m_worldW * m_w)), 0, m_w);
	const int y0 = clampi(static_cast<int>(std::floor((cy - outer) / m_worldH * m_h)), 0, m_h);
	const int y1 = clampi(static_cast<int>(std::ceil ((cy + outer) / m_worldH * m_h)), 0, m_h);
	if (x1 <= x0 || y1 <= y0)
		return;

	// Ragged rim: the radius wobbles around the circle, three octaves of
	// sines with seeded phases (sum of weights 1, so |wobble| <= fray).
	const float p1 = hashPhase(seed, 1), p2 = hashPhase(seed, 2), p3 = hashPhase(seed, 3);

	for (int y = y0; y < y1; ++y)
	{
		const float wy = (y + 0.5f) / m_h * m_worldH - cy;
		for (int x = x0; x < x1; ++x)
		{
			const float wx = (x + 0.5f) / m_w * m_worldW - cx;
			const float d  = std::sqrt(wx * wx + wy * wy);
			if (d > outer)
				continue;
			const float th = std::atan2(wy, wx);
			const float wobble = 0.5f * std::sin(3.0f * th + p1) + 0.3f * std::sin(7.0f * th + p2) +
			                     0.2f * std::sin(13.0f * th + p3);
			const float r = radius * (1.0f + fray * wobble);

			const size_t k = static_cast<size_t>(y) * m_w + x;
			const float cover = clampf((d - r) / feather * 0.5f + 0.5f, 0.0f, 1.0f);
			const uint8_t c8 = static_cast<uint8_t>(cover * 255.0f + 0.5f);
			if (c8 < m_cover[k])
				m_cover[k] = c8;

			if (scorchWidth > 0.0f)
			{
				const float s = d <= r ? 1.0f : clampf(1.0f - (d - r) / (r * scorchWidth), 0.0f, 1.0f);
				const uint8_t s8 = static_cast<uint8_t>(s * s * 255.0f + 0.5f);
				if (s8 > m_scorch[k])
					m_scorch[k] = s8;
			}
		}
	}

	++m_version;
	if (m_dx1 <= m_dx0)
	{
		m_dx0 = x0; m_dy0 = y0; m_dx1 = x1; m_dy1 = y1;
	}
	else
	{
		if (x0 < m_dx0) m_dx0 = x0;
		if (y0 < m_dy0) m_dy0 = y0;
		if (x1 > m_dx1) m_dx1 = x1;
		if (y1 > m_dy1) m_dy1 = y1;
	}
}

bool ClothDamageMask::takeDirty(int& x0, int& y0, int& x1, int& y1)
{
	if (m_dx1 <= m_dx0 || m_dy1 <= m_dy0)
		return false;
	x0 = m_dx0; y0 = m_dy0; x1 = m_dx1; y1 = m_dy1;
	m_dx0 = m_dy0 = m_dx1 = m_dy1 = 0;
	return true;
}
