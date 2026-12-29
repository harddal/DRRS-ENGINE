#include "Engine/Renderer/OcclusionCuller.h"

#include <cmath>
#include <map>
#include <tuple>

#include <emmintrin.h>

using irr::u16;
using irr::u32;
using irr::core::aabbox3df;
using irr::core::vector3df;

// No std::min/std::max: windows.h macros (no NOMINMAX in this project).
namespace
{
    inline float minf(float a, float b) { return a < b ? a : b; }
    inline float maxf(float a, float b) { return a > b ? a : b; }
    inline int   mini(int a, int b)     { return a < b ? a : b; }
    inline int   maxi(int a, int b)     { return a > b ? a : b; }
}

// ---------------------------------------------------------------------------
// Occluder meshes
// ---------------------------------------------------------------------------

void OcclusionCuller::addTriangles(Mesh& mesh, u32 bufferIndex,
                                   const vector3df* positions, u32 vertexCount,
                                   const u16* indices, u32 indexCount)
{
    // Brush faces have their own vertices, so the corners of a wall are repeated
    // for every face that meets there. Each one saved is a transform saved.
    typedef std::tuple<float, float, float> Key;
    std::map<Key, u32> seen;
    std::vector<u32> remap(vertexCount, 0xFFFFFFFFu);

    Mesh::Range range;
    range.first  = static_cast<u32>(mesh.indices.size());
    range.buffer = bufferIndex;

    for (u32 i = 0; i + 2 < indexCount; i += 3)
    {
        if (indices[i] >= vertexCount || indices[i + 1] >= vertexCount || indices[i + 2] >= vertexCount)
            continue;

        const vector3df& a = positions[indices[i]];
        const vector3df& b = positions[indices[i + 1]];
        const vector3df& c = positions[indices[i + 2]];
        if ((b - a).crossProduct(c - a).getLength() * 0.5f < MIN_TRIANGLE_AREA)
            continue;

        for (int k = 0; k < 3; ++k)
        {
            u32& out = remap[indices[i + k]];
            if (out == 0xFFFFFFFFu)
            {
                const vector3df& p = positions[indices[i + k]];
                const auto ins = seen.insert(std::make_pair(Key(p.X, p.Y, p.Z), static_cast<u32>(mesh.x.size())));
                if (ins.second)
                {
                    mesh.x.push_back(p.X);
                    mesh.y.push_back(p.Y);
                    mesh.z.push_back(p.Z);
                }
                out = ins.first->second;
            }
            mesh.indices.push_back(out);
        }
    }

    range.count = static_cast<u32>(mesh.indices.size()) - range.first;
    if (range.count > 0)
        mesh.ranges.push_back(range);
}

void OcclusionCuller::finishMesh(Mesh& mesh)
{
    for (size_t i = 0; i < mesh.x.size(); ++i)
    {
        const vector3df p(mesh.x[i], mesh.y[i], mesh.z[i]);
        if (i == 0) mesh.box.reset(p);
        else        mesh.box.addInternalPoint(p);
    }
    while (mesh.x.size() % 4)
    {
        mesh.x.push_back(mesh.x.back());
        mesh.y.push_back(mesh.y.back());
        mesh.z.push_back(mesh.z.back());
    }
}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------

void OcclusionCuller::begin(const irr::core::matrix4& view, float tanX, float tanY, float nearPlane)
{
    for (int i = 0; i < 16; ++i)
        m_view[i] = view[i];
    m_tanX   = tanX;
    m_tanY   = tanY;
    m_near   = nearPlane;
    m_scaleX =  0.5f * WIDTH  / tanX;
    m_scaleY = -0.5f * HEIGHT / tanY;       // pixel y runs down
    m_triangles = 0;

    m_depth.assign(WIDTH * HEIGHT, 0.0f);
    m_tileMin.assign(TILES_X * TILES_Y, 0.0f);
}

OcclusionCuller::Vert OcclusionCuller::project(const vector3df& v) const
{
    Vert o;
    o.iz = 1.0f / v.Z;
    o.x  = v.X * o.iz * m_scaleX + 0.5f * WIDTH;
    o.y  = v.Y * o.iz * m_scaleY + 0.5f * HEIGHT;
    return o;
}

bool OcclusionCuller::boxOutsideView(const aabbox3df& box) const
{
    vector3df corners[8];
    box.getEdges(corners);
    int out[5] = {};
    for (int i = 0; i < 8; ++i)
    {
        const vector3df& p = corners[i];
        const float x = p.X * m_view[0] + p.Y * m_view[4] + p.Z * m_view[8]  + m_view[12];
        const float y = p.X * m_view[1] + p.Y * m_view[5] + p.Z * m_view[9]  + m_view[13];
        const float z = p.X * m_view[2] + p.Y * m_view[6] + p.Z * m_view[10] + m_view[14];
        out[0] += z < m_near;
        out[1] += x >  m_tanX * z;
        out[2] += x < -m_tanX * z;
        out[3] += y >  m_tanY * z;
        out[4] += y < -m_tanY * z;
    }
    return out[0] == 8 || out[1] == 8 || out[2] == 8 || out[3] == 8 || out[4] == 8;
}

void OcclusionCuller::draw(const Mesh& mesh, const std::vector<char>& buffers)
{
    if (mesh.indices.empty() || boxOutsideView(mesh.box))
        return;

    const size_t n = mesh.x.size();         // multiple of 4
    if (m_vx.size() < n)
    {
        m_vx.resize(n);
        m_vy.resize(n);
        m_vz.resize(n);
        m_projected.resize(n);
    }

    __m128 m[16];
    for (int i = 0; i < 16; ++i)
        m[i] = _mm_set1_ps(m_view[i]);
    const __m128 one = _mm_set1_ps(1.0f);
    const __m128 sx  = _mm_set1_ps(m_scaleX), sy = _mm_set1_ps(m_scaleY);
    const __m128 cx  = _mm_set1_ps(0.5f * WIDTH), cy = _mm_set1_ps(0.5f * HEIGHT);

    for (size_t i = 0; i < n; i += 4)
    {
        const __m128 x = _mm_loadu_ps(&mesh.x[i]), y = _mm_loadu_ps(&mesh.y[i]), z = _mm_loadu_ps(&mesh.z[i]);
        const __m128 vx = _mm_add_ps(_mm_add_ps(_mm_mul_ps(x, m[0]), _mm_mul_ps(y, m[4])), _mm_add_ps(_mm_mul_ps(z, m[8]),  m[12]));
        const __m128 vy = _mm_add_ps(_mm_add_ps(_mm_mul_ps(x, m[1]), _mm_mul_ps(y, m[5])), _mm_add_ps(_mm_mul_ps(z, m[9]),  m[13]));
        const __m128 vz = _mm_add_ps(_mm_add_ps(_mm_mul_ps(x, m[2]), _mm_mul_ps(y, m[6])), _mm_add_ps(_mm_mul_ps(z, m[10]), m[14]));
        _mm_storeu_ps(&m_vx[i], vx);
        _mm_storeu_ps(&m_vy[i], vy);
        _mm_storeu_ps(&m_vz[i], vz);

        // Garbage where vz <= 0; triangles reaching the near plane never read it.
        const __m128 iz = _mm_div_ps(one, vz);
        float px[4], py[4], pz[4];
        _mm_storeu_ps(px, _mm_add_ps(_mm_mul_ps(_mm_mul_ps(vx, iz), sx), cx));
        _mm_storeu_ps(py, _mm_add_ps(_mm_mul_ps(_mm_mul_ps(vy, iz), sy), cy));
        _mm_storeu_ps(pz, iz);
        for (int k = 0; k < 4; ++k)
        {
            m_projected[i + k].x  = px[k];
            m_projected[i + k].y  = py[k];
            m_projected[i + k].iz = pz[k];
        }
    }

    for (const Mesh::Range& r : mesh.ranges)
    {
        if (r.buffer >= buffers.size() || !buffers[r.buffer])
            continue;

        for (u32 i = r.first; i < r.first + r.count; i += 3)
        {
            const u32 a = mesh.indices[i], b = mesh.indices[i + 1], c = mesh.indices[i + 2];
            const int behind = (m_vz[a] < m_near) + (m_vz[b] < m_near) + (m_vz[c] < m_near);
            if (behind == 0)
                triangle(m_projected[a], m_projected[b], m_projected[c]);
            else if (behind < 3)
            {
                const vector3df v[3] = { vector3df(m_vx[a], m_vy[a], m_vz[a]),
                                         vector3df(m_vx[b], m_vy[b], m_vz[b]),
                                         vector3df(m_vx[c], m_vy[c], m_vz[c]) };
                clippedTriangle(v);
            }
        }
    }
}

void OcclusionCuller::clippedTriangle(const vector3df v[3])
{
    vector3df poly[4];
    int n = 0;
    for (int i = 0; i < 3; ++i)
    {
        const vector3df& a = v[i];
        const vector3df& b = v[(i + 1) % 3];
        if (a.Z >= m_near)
            poly[n++] = a;
        if ((a.Z >= m_near) != (b.Z >= m_near))
        {
            vector3df p = a + (b - a) * ((m_near - a.Z) / (b.Z - a.Z));
            p.Z = m_near;                   // exact, so rounding cannot leave it behind
            poly[n++] = p;
        }
    }
    if (n < 3)
        return;
    const Vert first = project(poly[0]);
    for (int i = 1; i + 1 < n; ++i)
        triangle(first, project(poly[i]), project(poly[i + 1]));
}

void OcclusionCuller::triangle(const Vert& a, const Vert& b, const Vert& c)
{
    const float abx = b.x - a.x, aby = b.y - a.y;
    const float acx = c.x - a.x, acy = c.y - a.y;
    const float area = abx * acy - aby * acx;
    if (!(area > 0.25f))                    // back-facing, or too thin to hide a pixel
        return;

    const float top    = minf(a.y, minf(b.y, c.y));
    const float bottom = maxf(a.y, maxf(b.y, c.y));
    if (bottom <= 0.0f || top >= static_cast<float>(HEIGHT))
        return;
    const float left  = minf(a.x, minf(b.x, c.x));
    const float right = maxf(a.x, maxf(b.x, c.x));
    if (right <= 0.0f || left >= static_cast<float>(WIDTH))
        return;

    // Pixel centres are at +0.5.
    const int y0 = static_cast<int>(std::ceil(maxf(top - 0.5f, 0.0f)));
    const int y1 = static_cast<int>(std::floor(minf(bottom - 0.5f, HEIGHT - 1.0f)));
    if (y0 > y1)
        return;
    ++m_triangles;

    // 1/z is linear across the screen.
    const float inv  = 1.0f / area;
    const float dzdx = ((b.iz - a.iz) * acy - (c.iz - a.iz) * aby) * inv;
    const float dzdy = ((c.iz - a.iz) * abx - (b.iz - a.iz) * acx) * inv;
    // The farthest depth inside a pixel, not the one at its centre: a floor seen
    // at a grazing angle covers metres of depth in one pixel.
    const float bias = 0.5f * (std::fabs(dzdx) + std::fabs(dzdy));
    const float z00  = a.iz - dzdx * (a.x - 0.5f) - dzdy * (a.y - 0.5f) - bias;

    const Vert* v[4] = { &a, &b, &c, &a };
    const __m128 step = _mm_set1_ps(4.0f * dzdx);

    for (int y = y0; y <= y1; ++y)
    {
        const float py = y + 0.5f;

        // Where this row enters and leaves the triangle.
        float xl = left, xr = right;
        for (int e = 0; e < 3; ++e)
        {
            const float dx = v[e + 1]->x - v[e]->x;
            const float dy = v[e + 1]->y - v[e]->y;
            if (dy == 0.0f)
                continue;
            const float x = v[e]->x + dx * ((py - v[e]->y) / dy);
            // Positive area with y down: an edge going up the screen has the
            // inside on its right.
            if (dy < 0.0f) xl = maxf(xl, x);
            else           xr = minf(xr, x);
        }

        int       x0 = static_cast<int>(std::ceil(maxf(xl - 0.5f, 0.0f)));
        const int x1 = static_cast<int>(std::floor(minf(xr - 0.5f, WIDTH - 1.0f)));
        if (x0 > x1)
            continue;

        float* row = &m_depth[y * WIDTH];
        float  z   = z00 + dzdx * x0 + dzdy * y;

        if (x1 - x0 >= 3)
        {
            __m128 zz = _mm_add_ps(_mm_set1_ps(z), _mm_mul_ps(_mm_set1_ps(dzdx), _mm_setr_ps(0.0f, 1.0f, 2.0f, 3.0f)));
            for (; x0 + 3 <= x1; x0 += 4)
            {
                _mm_storeu_ps(row + x0, _mm_max_ps(_mm_loadu_ps(row + x0), zz));
                zz = _mm_add_ps(zz, step);
            }
            z = z00 + dzdx * x0 + dzdy * y;
        }
        for (; x0 <= x1; ++x0, z += dzdx)
            if (z > row[x0])
                row[x0] = z;
    }
}

void OcclusionCuller::end()
{
    for (int ty = 0; ty < TILES_Y; ++ty)
        for (int tx = 0; tx < TILES_X; ++tx)
        {
            const float* p = &m_depth[ty * TILE * WIDTH + tx * TILE];
            __m128 m = _mm_loadu_ps(p);
            for (int y = 0; y < TILE; ++y, p += WIDTH)
                m = _mm_min_ps(m, _mm_min_ps(_mm_loadu_ps(p), _mm_loadu_ps(p + 4)));
            m = _mm_min_ps(m, _mm_shuffle_ps(m, m, _MM_SHUFFLE(1, 0, 3, 2)));
            m = _mm_min_ps(m, _mm_shuffle_ps(m, m, _MM_SHUFFLE(2, 3, 0, 1)));
            m_tileMin[ty * TILES_X + tx] = _mm_cvtss_f32(m);
        }
}

// ---------------------------------------------------------------------------
// Queries
// ---------------------------------------------------------------------------

bool OcclusionCuller::isOccluded(const aabbox3df& box) const
{
    if (m_depth.empty())
        return false;

    vector3df corners[8];
    box.getEdges(corners);

    float x0 = 1.0e9f, y0 = 1.0e9f, x1 = -1.0e9f, y1 = -1.0e9f, zMin = 1.0e9f;
    for (int i = 0; i < 8; ++i)
    {
        const vector3df& p = corners[i];
        const vector3df v(p.X * m_view[0] + p.Y * m_view[4] + p.Z * m_view[8]  + m_view[12],
                          p.X * m_view[1] + p.Y * m_view[5] + p.Z * m_view[9]  + m_view[13],
                          p.X * m_view[2] + p.Y * m_view[6] + p.Z * m_view[10] + m_view[14]);
        if (!(v.Z >= m_near))               // reaches the camera; also catches NaN
            return false;
        const Vert s = project(v);
        x0 = minf(x0, s.x);  x1 = maxf(x1, s.x);
        y0 = minf(y0, s.y);  y1 = maxf(y1, s.y);
        zMin = minf(zMin, v.Z);
    }

    // Off screen is the frustum test's business, not an occlusion result.
    if (x1 < 0.0f || y1 < 0.0f || x0 >= WIDTH || y0 >= HEIGHT)
        return false;

    const int px0 = maxi(static_cast<int>(maxf(x0, 0.0f)) - 1, 0);
    const int py0 = maxi(static_cast<int>(maxf(y0, 0.0f)) - 1, 0);
    const int px1 = mini(static_cast<int>(minf(x1, WIDTH  - 1.0f)) + 1, WIDTH  - 1);
    const int py1 = mini(static_cast<int>(minf(y1, HEIGHT - 1.0f)) + 1, HEIGHT - 1);

    // The walls must be clearly in front, so a chunk cannot hide itself.
    const float threshold = 1.001f / zMin;

    for (int ty = py0 / TILE; ty <= py1 / TILE; ++ty)
        for (int tx = px0 / TILE; tx <= px1 / TILE; ++tx)
        {
            if (m_tileMin[ty * TILES_X + tx] > threshold)
                continue;
            const int ax = maxi(px0, tx * TILE), bx = mini(px1, tx * TILE + TILE - 1);
            const int ay = maxi(py0, ty * TILE), by = mini(py1, ty * TILE + TILE - 1);
            for (int y = ay; y <= by; ++y)
            {
                const float* row = &m_depth[y * WIDTH];
                for (int x = ax; x <= bx; ++x)
                    if (!(row[x] > threshold))
                        return false;
            }
        }
    return true;
}
