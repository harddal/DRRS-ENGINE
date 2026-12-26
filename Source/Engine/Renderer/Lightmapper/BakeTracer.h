#pragma once

// ---------------------------------------------------------------------------
// BakeTracer - the ray tracer behind the lightmap and reflection-probe bakes.
//
// Private to LightmapBaker.cpp (the only file that includes it): the scene is
// collected on the main thread, then everything here is read-only and safe to
// call from any number of worker threads. No Irrlicht scene state is touched
// while tracing.
//
// Light units follow phong_perpixel, NOT radiometry: a light of colour c facing
// a surface gives E = c, and the surface then shows albedo * E. There is no 1/pi
// anywhere, so a cosine-weighted average of incoming light IS that E.
// ---------------------------------------------------------------------------

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include <emmintrin.h>

#include "irrlicht.h"
#include "LightmapBaker.h"

namespace baketrace
{
    using irr::core::vector2df;
    using irr::core::vector3df;

    // -----------------------------------------------------------------------
    // Small helpers
    // -----------------------------------------------------------------------
    inline float luminance(const vector3df& c)
    {
        return 0.2126f * c.X + 0.7152f * c.Y + 0.0722f * c.Z;
    }

    inline vector3df mul(const vector3df& a, const vector3df& b)
    {
        return vector3df(a.X * b.X, a.Y * b.Y, a.Z * b.Z);
    }

    inline float saturate(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

    inline float smooth01(float t) { t = saturate(t); return t * t * (3.0f - 2.0f * t); }

    // sRGB byte -> linear with the same 2.2 power every shader uses.
    inline const float* srgbToLinearTable()
    {
        struct Table
        {
            float v[256];
            Table() { for (int i = 0; i < 256; ++i) v[i] = std::pow(i / 255.0f, 2.2f); }
        };
        static const Table t;
        return t.v;
    }

    // PCG-style generator. Seeded from the texel, never from a thread, so a
    // bake gives the same result whatever the scheduling was.
    struct Rng
    {
        uint32_t state;

        explicit Rng(uint32_t seed) : state(hash(seed)) {}

        static uint32_t hash(uint32_t x)
        {
            x = x * 747796405u + 2891336453u;
            const uint32_t w = ((x >> ((x >> 28u) + 4u)) ^ x) * 277803737u;
            return (w >> 22u) ^ w;
        }

        float next()
        {
            state = state * 747796405u + 2891336453u;
            const uint32_t w = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
            return static_cast<float>(((w >> 22u) ^ w) >> 8) * (1.0f / 16777216.0f);
        }
    };

    inline float radicalInverse2(uint32_t b)
    {
        b = (b << 16u) | (b >> 16u);
        b = ((b & 0x55555555u) << 1u) | ((b & 0xAAAAAAAAu) >> 1u);
        b = ((b & 0x33333333u) << 2u) | ((b & 0xCCCCCCCCu) >> 2u);
        b = ((b & 0x0F0F0F0Fu) << 4u) | ((b & 0xF0F0F0F0u) >> 4u);
        b = ((b & 0x00FF00FFu) << 8u) | ((b & 0xFF00FF00u) >> 8u);
        return static_cast<float>(b >> 8) * (1.0f / 16777216.0f);
    }

    inline float wrap01(float v) { return v - std::floor(v); }

    inline void basis(const vector3df& n, vector3df& t, vector3df& b)
    {
        const vector3df up = std::fabs(n.Y) < 0.99f ? vector3df(0, 1, 0) : vector3df(1, 0, 0);
        t = up.crossProduct(n);
        t.normalize();
        b = n.crossProduct(t);
    }

    inline vector3df cosineDirection(const vector3df& n, float u1, float u2)
    {
        vector3df t, b;
        basis(n, t, b);
        const float r   = std::sqrt(u1);
        const float phi = 2.0f * irr::core::PI * u2;
        vector3df d = t * (r * std::cos(phi)) + b * (r * std::sin(phi))
                    + n * std::sqrt(std::max(0.0f, 1.0f - u1));
        d.normalize();
        return d;
    }

    // Direction <-> equirectangular UV. The convention of phong_perpixel's env
    // map and of CSkyDomeSceneNode: u = azimuth from +Z towards +X, v = 0 up.
    inline vector2df directionToEquirect(const vector3df& d)
    {
        return vector2df(
            wrap01(std::atan2(d.X, d.Z) / (2.0f * irr::core::PI)),
            std::asin(irr::core::clamp(-d.Y, -1.0f, 1.0f)) / irr::core::PI + 0.5f);
    }

    inline vector3df equirectToDirection(float u, float v)
    {
        const float az = u * 2.0f * irr::core::PI;
        const float el = (0.5f - v) * irr::core::PI;
        return vector3df(std::cos(el) * std::sin(az), std::sin(el), std::cos(el) * std::cos(az));
    }

    // -----------------------------------------------------------------------
    // Materials
    // -----------------------------------------------------------------------

    // A texture shrunk to at most kMaxDim and copied to the CPU, sRGB bytes.
    struct ColorMap
    {
        static const uint32_t kMaxDim = 128;

        uint32_t             width  = 0;
        uint32_t             height = 0;
        std::vector<uint8_t> rgb;       // row 0 = top (Irrlicht UV v = 0)

        vector3df sample(float u, float v) const
        {
            const uint32_t x = std::min(static_cast<uint32_t>(wrap01(u) * width),  width  - 1);
            const uint32_t y = std::min(static_cast<uint32_t>(wrap01(v) * height), height - 1);
            const uint8_t* p = &rgb[(static_cast<size_t>(y) * width + x) * 3];
            const float*   t = srgbToLinearTable();
            return vector3df(t[p[0]], t[p[1]], t[p[2]]);
        }
    };

    // A cut-out texture's alpha, so leaf cards and grates cast shaped shadows.
    struct AlphaMask
    {
        uint32_t             width  = 0;
        uint32_t             height = 0;
        uint8_t              cutoff = 128;  // texels below this let light through
        std::vector<uint8_t> alpha;         // row 0 = top

        bool blocks(float u, float v) const
        {
            const uint32_t x = std::min(static_cast<uint32_t>(wrap01(u) * width),  width  - 1);
            const uint32_t y = std::min(static_cast<uint32_t>(wrap01(v) * height), height - 1);
            return alpha[static_cast<size_t>(y) * width + x] >= cutoff;
        }
    };

    struct Material
    {
        int mask     = -1;   // Scene::masks;  -1 = opaque
        int albedo   = -1;   // Scene::colors; -1 = no texture, mid grey
        int emission = -1;   // Scene::colors; -1 = none
    };

    // -----------------------------------------------------------------------
    // Geometry
    // -----------------------------------------------------------------------

    // What a hit needs. Kept apart from the intersection data, which is all a
    // miss ever touches.
    struct TriInfo
    {
        vector3df normal;         // geometric, oriented to the vertex normals' side
        vector2df uvA, uvB, uvC;
        int       material = 0;
    };

    struct TriIsect
    {
        vector3df a, e1, e2;
        int       info;           // index into Scene::info
        int       mask;           // copy of the material's mask, -1 = opaque
    };

    struct Node
    {
        float lo[4];              // 4th lane padding, so a node loads as __m128
        float hi[4];
        int   left     = -1;      // internal: left child, right = `right`
        int   right    = -1;
        int   triFirst = 0;
        int   triCount = 0;       // > 0 on leaves
        int   pad[4];
    };

    struct Hit
    {
        float t = 1e30f;
        float u = 0.0f, v = 0.0f;
        int   info = -1;
    };

    struct Scene
    {
        std::vector<TriInfo>   info;       // collection order
        std::vector<TriIsect>  tris;       // leaf order once build() has run
        std::vector<Node>      nodes;
        std::vector<Material>  materials;
        std::vector<ColorMap>  colors;
        std::vector<AlphaMask> masks;

        // Sky, as linear RGB per equirect cell. Empty = black.
        ColorMap  sky;
        float     skyIntensity = 1.0f;

        // The scene's flat ambient. Only reflection probes add it: lightmapped
        // surfaces get it live in the shader, scaled by the baked AO.
        vector3df ambient;

        std::vector<LightmapBaker::BakeLight> lights;

        vector3df skyRadiance(const vector3df& dir) const
        {
            if (sky.rgb.empty() || skyIntensity <= 0.0f)
                return vector3df();
            const vector2df uv = directionToEquirect(dir);
            return sky.sample(uv.X, uv.Y) * skyIntensity;
        }

        // ------------------------------------------------------------------
        // Build: binned surface-area heuristic. The median split it replaces
        // cost roughly twice the traversal steps per ray.
        // ------------------------------------------------------------------
        void build()
        {
            nodes.clear();
            if (tris.empty())
                return;

            std::vector<Prim> prims(tris.size());
            for (size_t i = 0; i < tris.size(); ++i)
            {
                const TriIsect& t = tris[i];
                const vector3df b = t.a + t.e1, c = t.a + t.e2;
                Prim& p = prims[i];
                p.index = static_cast<int>(i);
                for (int k = 0; k < 3; ++k)
                {
                    const float pa = axis(t.a, k), pb = axis(b, k), pc = axis(c, k);
                    p.lo[k] = std::min(pa, std::min(pb, pc));
                    p.hi[k] = std::max(pa, std::max(pb, pc));
                }
            }

            nodes.reserve(tris.size());
            buildNode(prims, 0, static_cast<int>(prims.size()), 0);

            std::vector<TriIsect> ordered(tris.size());
            for (size_t i = 0; i < prims.size(); ++i)
                ordered[i] = tris[prims[i].index];
            tris.swap(ordered);
        }

        // Any-hit: true when something opaque lies within maxDist.
        bool occluded(const vector3df& o, const vector3df& d, float maxDist) const
        {
            if (nodes.empty())
                return false;

            const Ray ray(o, d);
            int stack[96], top = 0;
            stack[top++] = 0;
            while (top > 0)
            {
                const Node& n = nodes[stack[--top]];
                if (n.triCount > 0)
                {
                    for (int i = n.triFirst; i < n.triFirst + n.triCount; ++i)
                    {
                        float t, u, v;
                        if (intersect(tris[i], o, d, maxDist, t, u, v) && opaqueAt(tris[i], u, v))
                            return true;
                    }
                    continue;
                }
                float tl, tr;
                const bool hl = ray.box(nodes[n.left],  maxDist, tl);
                const bool hr = ray.box(nodes[n.right], maxDist, tr);
                if (hl && hr)
                {
                    // Nearer child last, so it pops first.
                    if (tl < tr) { stack[top++] = n.right; stack[top++] = n.left;  }
                    else         { stack[top++] = n.left;  stack[top++] = n.right; }
                }
                else if (hl) stack[top++] = n.left;
                else if (hr) stack[top++] = n.right;
            }
            return false;
        }

        // Closest hit, or false when the ray escapes.
        bool closest(const vector3df& o, const vector3df& d, Hit& hit) const
        {
            hit = Hit();
            if (nodes.empty())
                return false;

            const Ray ray(o, d);
            struct Entry { int node; float t; };
            Entry stack[96];
            int top = 0;
            stack[top++] = { 0, 0.0f };
            while (top > 0)
            {
                const Entry e = stack[--top];
                if (e.t > hit.t)
                    continue;
                const Node& n = nodes[e.node];
                if (n.triCount > 0)
                {
                    for (int i = n.triFirst; i < n.triFirst + n.triCount; ++i)
                    {
                        float t, u, v;
                        if (intersect(tris[i], o, d, hit.t, t, u, v) && opaqueAt(tris[i], u, v))
                        {
                            hit.t = t; hit.u = u; hit.v = v;
                            hit.info = tris[i].info;
                        }
                    }
                    continue;
                }
                float tl, tr;
                const bool hl = ray.box(nodes[n.left],  hit.t, tl);
                const bool hr = ray.box(nodes[n.right], hit.t, tr);
                if (hl && hr)
                {
                    if (tl < tr) { stack[top++] = { n.right, tr }; stack[top++] = { n.left,  tl }; }
                    else         { stack[top++] = { n.left,  tl }; stack[top++] = { n.right, tr }; }
                }
                else if (hl) stack[top++] = { n.left,  tl };
                else if (hr) stack[top++] = { n.right, tr };
            }
            return hit.info >= 0;
        }

        static vector2df hitUV(const TriInfo& ti, const Hit& h)
        {
            const float w = 1.0f - h.u - h.v;
            return vector2df(ti.uvA.X * w + ti.uvB.X * h.u + ti.uvC.X * h.v,
                             ti.uvA.Y * w + ti.uvB.Y * h.u + ti.uvC.Y * h.v);
        }

        vector3df albedoAt(const TriInfo& ti, const Hit& h) const
        {
            const int map = materials[ti.material].albedo;
            if (map < 0)
                return vector3df(0.5f, 0.5f, 0.5f);
            const vector2df uv = hitUV(ti, h);
            return colors[map].sample(uv.X, uv.Y);
        }

        vector3df emissionAt(const TriInfo& ti, const Hit& h) const
        {
            const int map = materials[ti.material].emission;
            if (map < 0)
                return vector3df();
            const vector2df uv = hitUV(ti, h);
            return colors[map].sample(uv.X, uv.Y);
        }

    private:
        struct Prim
        {
            float lo[3], hi[3];
            int   index;
            float centre(int k) const { return 0.5f * (lo[k] + hi[k]); }
        };

        struct Ray
        {
            __m128 o, inv;

            Ray(const vector3df& orig, const vector3df& dir)
            {
                auto safe = [](float v) { return std::fabs(v) > 1e-12f ? 1.0f / v : (v < 0.0f ? -1e12f : 1e12f); };
                o   = _mm_set_ps(0.0f, orig.Z, orig.Y, orig.X);
                inv = _mm_set_ps(1.0f, safe(dir.Z), safe(dir.Y), safe(dir.X));
            }

            bool box(const Node& n, float maxDist, float& tEnter) const
            {
                const __m128 t0 = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(n.lo), o), inv);
                const __m128 t1 = _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(n.hi), o), inv);
                alignas(16) float mn[4], mx[4];
                _mm_store_ps(mn, _mm_min_ps(t0, t1));
                _mm_store_ps(mx, _mm_max_ps(t0, t1));
                const float enter = std::max(std::max(mn[0], mn[1]), std::max(mn[2], 0.0f));
                const float leave = std::min(std::min(mx[0], mx[1]), std::min(mx[2], maxDist));
                tEnter = enter;
                return enter <= leave;
            }
        };

        static float axis(const vector3df& v, int k) { return k == 0 ? v.X : (k == 1 ? v.Y : v.Z); }

        static bool intersect(const TriIsect& tri, const vector3df& o, const vector3df& d,
                              float maxDist, float& t, float& u, float& v)
        {
            const vector3df h = d.crossProduct(tri.e2);
            const float     a = tri.e1.dotProduct(h);
            if (std::fabs(a) < 1e-12f)
                return false;
            const float     f = 1.0f / a;
            const vector3df s = o - tri.a;
            u = f * s.dotProduct(h);
            if (u < 0.0f || u > 1.0f)
                return false;
            const vector3df q = s.crossProduct(tri.e1);
            v = f * d.dotProduct(q);
            if (v < 0.0f || u + v > 1.0f)
                return false;
            t = f * tri.e2.dotProduct(q);
            return t > 1e-4f && t < maxDist;
        }

        bool opaqueAt(const TriIsect& tri, float u, float v) const
        {
            if (tri.mask < 0)
                return true;
            Hit h;
            h.u = u; h.v = v;
            const vector2df uv = hitUV(info[tri.info], h);
            return masks[tri.mask].blocks(uv.X, uv.Y);
        }

        static float halfArea(const float* lo, const float* hi)
        {
            const float x = hi[0] - lo[0], y = hi[1] - lo[1], z = hi[2] - lo[2];
            return x * y + y * z + z * x;
        }

        int buildNode(std::vector<Prim>& prims, int start, int end, int depth)
        {
            const int index = static_cast<int>(nodes.size());
            nodes.push_back(Node());

            float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
            float cl[3] = { 1e30f, 1e30f, 1e30f }, ch[3] = { -1e30f, -1e30f, -1e30f };
            for (int i = start; i < end; ++i)
                for (int k = 0; k < 3; ++k)
                {
                    lo[k] = std::min(lo[k], prims[i].lo[k]);
                    hi[k] = std::max(hi[k], prims[i].hi[k]);
                    cl[k] = std::min(cl[k], prims[i].centre(k));
                    ch[k] = std::max(ch[k], prims[i].centre(k));
                }
            for (int k = 0; k < 3; ++k)
            {
                nodes[index].lo[k] = lo[k] - 1e-5f;
                nodes[index].hi[k] = hi[k] + 1e-5f;
            }
            nodes[index].lo[3] = nodes[index].hi[3] = 0.0f;

            const int count = end - start;
            auto makeLeaf = [&]()
            {
                nodes[index].triFirst = start;
                nodes[index].triCount = count;
                return index;
            };
            if (count <= 2)
                return makeLeaf();

            // The traversal stacks hold 96 entries and gain at most one per
            // level, so past this depth fall back to halving, which adds at
            // most ~24 more levels for any mesh that fits in memory.
            int  mid      = (start + end) / 2;
            bool haveSplit = false;
            if (depth < 60)
            {
                const int kBins = 16;
                float bestCost  = 1e30f;
                int   bestAxis  = -1, bestBin = 0;
                for (int k = 0; k < 3; ++k)
                {
                    const float extent = ch[k] - cl[k];
                    if (extent < 1e-6f)
                        continue;
                    struct Bin { float lo[3], hi[3]; int n; } bins[16];
                    for (Bin& b : bins)
                    {
                        for (int j = 0; j < 3; ++j) { b.lo[j] = 1e30f; b.hi[j] = -1e30f; }
                        b.n = 0;
                    }
                    const float scale = kBins * 0.9999f / extent;
                    for (int i = start; i < end; ++i)
                    {
                        Bin& b = bins[static_cast<int>((prims[i].centre(k) - cl[k]) * scale)];
                        ++b.n;
                        for (int j = 0; j < 3; ++j)
                        {
                            b.lo[j] = std::min(b.lo[j], prims[i].lo[j]);
                            b.hi[j] = std::max(b.hi[j], prims[i].hi[j]);
                        }
                    }
                    float rightArea[16];
                    int   rightCount[16];
                    float rl[3] = { 1e30f, 1e30f, 1e30f }, rh[3] = { -1e30f, -1e30f, -1e30f };
                    int   rn = 0;
                    for (int b = kBins - 1; b > 0; --b)
                    {
                        for (int j = 0; j < 3; ++j) { rl[j] = std::min(rl[j], bins[b].lo[j]); rh[j] = std::max(rh[j], bins[b].hi[j]); }
                        rn += bins[b].n;
                        rightArea[b]  = rn ? halfArea(rl, rh) : 0.0f;
                        rightCount[b] = rn;
                    }
                    float ll[3] = { 1e30f, 1e30f, 1e30f }, lh[3] = { -1e30f, -1e30f, -1e30f };
                    int   ln = 0;
                    for (int b = 0; b < kBins - 1; ++b)
                    {
                        for (int j = 0; j < 3; ++j) { ll[j] = std::min(ll[j], bins[b].lo[j]); lh[j] = std::max(lh[j], bins[b].hi[j]); }
                        ln += bins[b].n;
                        if (!ln || !rightCount[b + 1])
                            continue;
                        const float cost = halfArea(ll, lh) * ln + rightArea[b + 1] * rightCount[b + 1];
                        if (cost < bestCost) { bestCost = cost; bestAxis = k; bestBin = b; }
                    }
                }

                if (bestAxis >= 0)
                {
                    const float parent = std::max(halfArea(lo, hi), 1e-12f);
                    if (count <= 8 && bestCost / parent + 1.0f >= static_cast<float>(count))
                        return makeLeaf();
                    const float scale = kBins * 0.9999f / (ch[bestAxis] - cl[bestAxis]);
                    const float base  = cl[bestAxis];
                    auto it = std::partition(prims.begin() + start, prims.begin() + end,
                        [&](const Prim& p)
                        { return static_cast<int>((p.centre(bestAxis) - base) * scale) <= bestBin; });
                    mid       = static_cast<int>(it - prims.begin());
                    haveSplit = mid > start && mid < end;
                }
                else if (count <= 8)
                    return makeLeaf();
            }
            if (!haveSplit)
                mid = (start + end) / 2;

            const int left  = buildNode(prims, start, mid, depth + 1);
            const int right = buildNode(prims, mid,   end, depth + 1);
            nodes[index].left  = left;
            nodes[index].right = right;
            return index;
        }
    };

    // -----------------------------------------------------------------------
    // Direct light
    // -----------------------------------------------------------------------

    // Unshadowed light arriving at p, with L the direction to its centre.
    // False when the light cannot reach: out of range, behind, outside the cone.
    inline bool lightArrives(const LightmapBaker::BakeLight& light, const vector3df& p,
                             const vector3df& n, vector3df& L, float& dist, vector3df& E)
    {
        float atten = 1.0f;
        if (light.type == 2)            // LT_AREA: parallel rays, a sun
        {
            L    = -light.direction;
            dist = 1e6f;
        }
        else
        {
            const vector3df to     = light.position - p;
            const float     distSq = to.getLengthSQ();
            const float     radSq  = light.radius * light.radius;
            if (distSq >= radSq || distSq < 1e-10f)
                return false;
            dist  = std::sqrt(distSq);
            L     = to / dist;
            atten = 1.0f - distSq / radSq;      // matches the dynamic shader
            if (light.type == 1)        // LT_SPOT: same smoothstep as the shader
            {
                const float c     = (-L).dotProduct(light.direction);
                const float width = light.cosInner - light.cosOuter;
                atten *= width > 1e-4f ? smooth01((c - light.cosOuter) / width)
                                       : (c >= light.cosOuter ? 1.0f : 0.0f);
                if (atten <= 0.0f)
                    return false;
            }
        }
        const float NdotL = n.dotProduct(L);
        if (NdotL <= 0.0f)
            return false;
        E = vector3df(light.color.r, light.color.g, light.color.b) * (NdotL * atten);
        return true;
    }

    // Fraction of the light's disc visible from `origin`. Four rays first; only
    // a texel whose four disagree is in a penumbra and gets the full count.
    inline float lightVisibility(const Scene& scene, const LightmapBaker::BakeLight& light,
                                 const vector3df& origin, const vector3df& n, const vector3df& L,
                                 float dist, int samples, Rng& rng)
    {
        // Disc radius per unit of distance.
        const float size = light.type == 2 ? std::tan(light.sourceAngle * irr::core::DEGTORAD)
                                           : light.sourceRadius / std::max(dist, 1e-3f);
        if (size <= 1e-5f || samples <= 1)
            return scene.occluded(origin, L, dist) ? 0.0f : 1.0f;

        vector3df t, b;
        basis(L, t, b);
        const float r1 = rng.next(), r2 = rng.next();

        int cast = 0, clear = 0;
        auto shoot = [&](int i)
        {
            // R2 sequence, shifted per texel: any prefix covers the disc evenly.
            const float r   = std::sqrt(wrap01(i * 0.75487767f + r1)) * size;
            const float phi = 2.0f * irr::core::PI * wrap01(i * 0.56984029f + r2);
            vector3df   d   = L + t * (r * std::cos(phi)) + b * (r * std::sin(phi));
            d.normalize();
            if (d.dotProduct(n) <= 0.0f)
                return;             // below the horizon: says nothing about shadow
            ++cast;
            if (!scene.occluded(origin, d, dist))
                ++clear;
        };

        const int probe = std::min(4, samples);
        for (int i = 0; i < probe; ++i)
            shoot(i);
        if (cast > 0 && clear > 0 && clear < cast)
            for (int i = probe; i < samples; ++i)
                shoot(i);
        return cast > 0 ? static_cast<float>(clear) / static_cast<float>(cast) : 0.0f;
    }

    // All static lights at a point. `outDir`, when given, accumulates L weighted
    // by the luminance each light contributes.
    inline vector3df directLight(const Scene& scene, const vector3df& p, const vector3df& n,
                                 float bias, int samples, Rng& rng, vector3df* outDir = nullptr)
    {
        const vector3df origin = p + n * bias;
        vector3df sum;
        for (const LightmapBaker::BakeLight& light : scene.lights)
        {
            vector3df L, E;
            float     dist;
            if (!lightArrives(light, origin, n, L, dist, E))
                continue;
            const float vis = lightVisibility(scene, light, origin, n, L, dist, samples, rng);
            if (vis <= 0.0f)
                continue;
            E *= vis;
            sum += E;
            if (outDir)
                *outDir += L * luminance(E);
        }
        return sum;
    }

    // -----------------------------------------------------------------------
    // Indirect light
    // -----------------------------------------------------------------------
    struct GatherSettings
    {
        int   rays      = 64;
        int   bounces   = 2;
        float intensity = 1.0f;   // multiplies bounced light only, not sky
        float aoRadius  = 2.5f;
        float bias      = 0.05f;
    };

    struct GatherResult
    {
        vector3df light;          // E from bounces and sky
        vector3df dir;            // sum of direction * luminance
        float     ao       = 1.0f;
        float     backface = 0.0f; // share of rays that started inside geometry
    };

    inline bool isBackface(const Scene& scene, const TriInfo& ti, const vector3df& d)
    {
        // Cut-out cards are two-sided by nature: neither side is "inside".
        return scene.materials[ti.material].mask < 0 && ti.normal.dotProduct(d) > 0.0f;
    }

    // Light leaving a surface point towards the viewer, continuing for up to
    // `bounces` further diffuse bounces: albedo * E, in shader units.
    inline vector3df bouncedLight(const Scene& scene, vector3df origin, vector3df dir, Hit hit,
                                  int bounces, float bias, Rng& rng)
    {
        vector3df throughput(1.0f, 1.0f, 1.0f), result;
        for (int b = 0; ; ++b)
        {
            const TriInfo&  ti = scene.info[hit.info];
            const vector3df p  = origin + dir * hit.t;
            const vector3df n  = ti.normal.dotProduct(dir) > 0.0f ? -ti.normal : ti.normal;

            throughput = mul(throughput, scene.albedoAt(ti, hit));
            result    += mul(throughput, directLight(scene, p, n, bias, 1, rng));
            if (b + 1 >= bounces || luminance(throughput) < 0.005f)
                return result;

            origin = p + n * bias;
            dir    = cosineDirection(n, rng.next(), rng.next());
            if (!scene.closest(origin, dir, hit))
                return result + mul(throughput, scene.skyRadiance(dir));
            if (isBackface(scene, scene.info[hit.info], dir))
                return result;
        }
    }

    inline GatherResult gather(const Scene& scene, const vector3df& p, const vector3df& n,
                               const GatherSettings& gs, Rng& rng)
    {
        GatherResult out;
        const vector3df origin = p + n * gs.bias;
        const float r1 = rng.next(), r2 = rng.next();
        float ao = 0.0f;
        int   back = 0;
        for (int i = 0; i < gs.rays; ++i)
        {
            const vector3df d = cosineDirection(n,
                wrap01((i + 0.5f) / gs.rays + r1), wrap01(radicalInverse2(i) + r2));
            Hit hit;
            vector3df c;
            if (!scene.closest(origin, d, hit))
            {
                c   = scene.skyRadiance(d);
                ao += 1.0f;
            }
            else if (isBackface(scene, scene.info[hit.info], d))
            {
                ++back;
                continue;
            }
            else
            {
                ao += gs.aoRadius > 0.0f ? smooth01(hit.t / gs.aoRadius) : 1.0f;
                if (gs.bounces > 0 && gs.intensity > 0.0f)
                    c = bouncedLight(scene, origin, d, hit, gs.bounces, gs.bias, rng) * gs.intensity;
            }
            out.light += c;
            out.dir   += d * luminance(c);
        }
        const float inv = 1.0f / static_cast<float>(std::max(1, gs.rays));
        out.light   *= inv;
        out.dir     *= inv;
        out.ao       = ao * inv;
        out.backface = back * inv;
        return out;
    }
}
