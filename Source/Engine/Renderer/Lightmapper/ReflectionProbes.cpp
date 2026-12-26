#include "ReflectionProbes.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <windows.h>
#include <GL/gl.h>

#include <spdlog/spdlog.h>

#include "Engine/Renderer/GLExt.h"

#ifndef GL_RGBA16F
#define GL_RGBA16F 0x881A
#endif
#ifndef GL_RGBA32F
#define GL_RGBA32F 0x8814
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

namespace
{
    const uint32_t kMagic   = 0x42505252; // 'RRPB'
    const uint32_t kVersion = 1;

    // Shared-exponent RGB: 4 bytes a texel with HDR range, which is what keeps
    // a probe at a quarter of a megabyte in the pak.
    void encodeRGBE(const float* rgb, uint8_t* out)
    {
        const float peak = (std::max)(rgb[0], (std::max)(rgb[1], rgb[2]));
        if (!(peak > 1e-9f))
        {
            std::memset(out, 0, 4);
            return;
        }
        int exponent = 0;
        const float scale = std::frexp(peak, &exponent) * 256.0f / peak;
        for (int i = 0; i < 3; ++i)
            out[i] = static_cast<uint8_t>((std::min)(255.0f, (std::max)(0.0f, rgb[i] * scale)));
        out[3] = static_cast<uint8_t>((std::max)(1, (std::min)(255, exponent + 128)));
    }

    void decodeRGBE(const uint8_t* in, float* rgb)
    {
        if (in[3] == 0)
        {
            rgb[0] = rgb[1] = rgb[2] = 0.0f;
            return;
        }
        const float scale = std::ldexp(1.0f, static_cast<int>(in[3]) - 136);
        for (int i = 0; i < 3; ++i)
            rgb[i] = (in[i] + 0.5f) * scale;
    }

    float volume(const ReflectionProbe& p)
    {
        const irr::core::vector3df e = p.boxMax - p.boxMin;
        return e.X * e.Y * e.Z;
    }
}

ReflectionProbes& ReflectionProbes::get()
{
    static ReflectionProbes instance;
    return instance;
}

void ReflectionProbes::set(std::vector<ReflectionProbe> probes)
{
    std::sort(probes.begin(), probes.end(),
              [](const ReflectionProbe& a, const ReflectionProbe& b) { return volume(a) < volume(b); });
    if (probes.size() > static_cast<size_t>(MAX_PROBES))
    {
        spdlog::warn("ReflectionProbes: {} probes, only {} fit - the largest rooms were dropped",
                     probes.size(), static_cast<int>(MAX_PROBES));
        probes.resize(MAX_PROBES);
    }
    m_probes = std::move(probes);
    m_dirty  = true;
}

void ReflectionProbes::clear()
{
    // Textures stay allocated: a count of 0 is what switches the shader off.
    m_probes.clear();
    m_dirty = false;
}

void ReflectionProbes::bind()
{
    if (!GLExt::ActiveTexture)
        return;
    if (m_dirty)
    {
        upload();
        m_dirty = false;
    }
    GLExt::ActiveTexture(GL_TEXTURE0 + UNIT_MAP);
    glBindTexture(GL_TEXTURE_2D, m_texMap);
    GLExt::ActiveTexture(GL_TEXTURE0 + UNIT_DATA);
    glBindTexture(GL_TEXTURE_2D, m_texData);
    GLExt::ActiveTexture(GL_TEXTURE0);
}

void ReflectionProbes::upload()
{
    if (m_probes.empty())
        return;

    const int rows   = (count() + TILES_X - 1) / TILES_X;
    const int atlasW = TILES_X * TILE_W;
    const int atlasH = TILES_Y * TILE_H;

    std::vector<float> data(static_cast<size_t>(MAX_PROBES) * 3 * 4, 0.0f);
    for (int i = 0; i < count(); ++i)
    {
        const irr::core::vector3df v[3] = { m_probes[i].position, m_probes[i].boxMin, m_probes[i].boxMax };
        for (int k = 0; k < 3; ++k)
        {
            float* t = &data[(i * 3 + k) * 4];
            t[0] = v[k].X; t[1] = v[k].Y; t[2] = v[k].Z;
        }
    }

    // All creation happens on our own units: Irrlicht caches the bindings of
    // units 0-7 and must never have one changed behind its back.
    auto parameters = [](GLint filter)
    {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    };

    // Irrlicht changes the unpack state for its own uploads; pin what we need.
    GLint oldAlign = 4, oldRow = 0;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &oldAlign);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &oldRow);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

    GLExt::ActiveTexture(GL_TEXTURE0 + UNIT_MAP);
    if (!m_texMap)
    {
        glGenTextures(1, &m_texMap);
        glBindTexture(GL_TEXTURE_2D, m_texMap);
        parameters(GL_LINEAR);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, atlasW, atlasH, 0, GL_RGBA, GL_FLOAT, nullptr);
    }
    else
        glBindTexture(GL_TEXTURE_2D, m_texMap);

    for (int i = 0; i < count(); ++i)
        glTexSubImage2D(GL_TEXTURE_2D, 0, (i % TILES_X) * TILE_W, (i / TILES_X) * TILE_H,
                        TILE_W, TILE_H, GL_RGB, GL_FLOAT, m_probes[i].tile.data());

    GLExt::ActiveTexture(GL_TEXTURE0 + UNIT_DATA);
    if (!m_texData)
        glGenTextures(1, &m_texData);
    glBindTexture(GL_TEXTURE_2D, m_texData);
    parameters(GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, MAX_PROBES * 3, 1, 0, GL_RGBA, GL_FLOAT, data.data());

    GLExt::ActiveTexture(GL_TEXTURE0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, oldAlign);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, oldRow);

    spdlog::info("ReflectionProbes: uploaded {} probe(s), {} atlas row(s) in use", count(), rows);
}

std::vector<uint8_t> ReflectionProbes::serialize() const
{
    std::vector<uint8_t> out;
    if (m_probes.empty())
        return out;

    auto put = [&out](const void* p, size_t n)
    {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        out.insert(out.end(), b, b + n);
    };
    const uint32_t header[5] = { kMagic, kVersion, static_cast<uint32_t>(m_probes.size()),
                                 static_cast<uint32_t>(TILE_W), static_cast<uint32_t>(TILE_H) };
    put(header, sizeof(header));
    for (const ReflectionProbe& p : m_probes)
    {
        const float v[9] = { p.position.X, p.position.Y, p.position.Z,
                             p.boxMin.X, p.boxMin.Y, p.boxMin.Z,
                             p.boxMax.X, p.boxMax.Y, p.boxMax.Z };
        put(v, sizeof(v));
        std::vector<uint8_t> texels(static_cast<size_t>(TILE_W) * TILE_H * 4);
        for (size_t i = 0; i < texels.size() / 4; ++i)
            encodeRGBE(&p.tile[i * 3], &texels[i * 4]);
        put(texels.data(), texels.size());
    }
    return out;
}

bool ReflectionProbes::deserialize(const std::vector<uint8_t>& bytes)
{
    clear();

    uint32_t header[5] = {};
    if (bytes.size() < sizeof(header))
        return false;
    std::memcpy(header, bytes.data(), sizeof(header));

    const size_t texels  = static_cast<size_t>(TILE_W) * TILE_H;
    const size_t perItem = 9 * sizeof(float) + texels * 4;
    if (header[0] != kMagic || header[1] != kVersion || header[2] > static_cast<uint32_t>(MAX_PROBES) ||
        header[3] != static_cast<uint32_t>(TILE_W) || header[4] != static_cast<uint32_t>(TILE_H) ||
        bytes.size() != sizeof(header) + header[2] * perItem)
    {
        spdlog::warn("ReflectionProbes: probes.bin is not a version {} file, ignoring it", kVersion);
        return false;
    }

    std::vector<ReflectionProbe> probes(header[2]);
    const uint8_t* at = bytes.data() + sizeof(header);
    for (ReflectionProbe& p : probes)
    {
        float v[9];
        std::memcpy(v, at, sizeof(v));
        at += sizeof(v);
        p.position.set(v[0], v[1], v[2]);
        p.boxMin.set(v[3], v[4], v[5]);
        p.boxMax.set(v[6], v[7], v[8]);
        p.tile.resize(texels * 3);
        for (size_t i = 0; i < texels; ++i, at += 4)
            decodeRGBE(at, &p.tile[i * 3]);
    }
    set(std::move(probes));
    return true;
}
