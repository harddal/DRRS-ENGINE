#include "LightmapBaker.h"
#include "xatlas.h"

#include <algorithm>
#include <cmath>
#include <cstdio>   // std::remove
#include <fstream>  // std::ifstream (PNG temp read-back)
#include <atomic>
#include <chrono>
#include <mutex>
#include <functional>
#include <condition_variable>
#include <numeric>
#include <thread>
#include <unordered_map>
#include <spdlog/spdlog.h>

// bakeSceneAsync() needs world access
#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Engine/World/Components/LightComponent.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/FoliagePrep.h"
#include "Engine/Prop/PropManager.h"
#include "Engine/Brush/BrushManager.h"

#include "irrlicht.h"

using namespace irr;
using namespace core;
using namespace scene;
using namespace video;

// ---------------------------------------------------------------------------
// Per-texel bake progress — declared here so bake() can increment them.
// Initialised in bakeSceneAsync() before the background thread starts.
// ---------------------------------------------------------------------------
static std::atomic<int> g_texelsDone{0};
static std::atomic<int> g_texelsTotal{0};

// ---------------------------------------------------------------------------
// BakeThreadPool - one set of worker threads for a whole bake.
//
// Replaces two patterns that both cost more than the work they parallelised:
// phase 1 (unwrap + rasterize) ran one target at a time on the bake thread,
// and bake() spawned hardware_concurrency threads PER TARGET - 61 targets x 16
// threads was ~1000 std::thread creations in one bake, which is most of the
// per-target cost once texel counts are sane.
//
// parallelFor() runs on the pool AND on the calling thread, and does not
// return until every index is done. It must never be called from inside
// itself: the callers are the bake thread's phase loops, which are serial.
// ---------------------------------------------------------------------------
namespace {

class BakeThreadPool
{
public:
    explicit BakeThreadPool(uint32_t threadCount)
        : m_size(std::max(1u, threadCount))
    {
        m_workers.reserve(m_size - 1);
        for (uint32_t i = 1; i < m_size; ++i)
            m_workers.emplace_back([this] { workerLoop(); });
    }

    ~BakeThreadPool()
    {
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_shutdown = true;
        }
        m_wake.notify_all();
        for (auto& t : m_workers)
            if (t.joinable()) t.join();
    }

    BakeThreadPool(const BakeThreadPool&)            = delete;
    BakeThreadPool& operator=(const BakeThreadPool&) = delete;

    uint32_t size() const { return m_size; }

    void parallelFor(size_t count, const std::function<void(size_t)>& fn)
    {
        if (count == 0)
            return;
        if (m_workers.empty() || count == 1)
        {
            for (size_t i = 0; i < count; ++i)
                fn(i);
            return;
        }

        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_fn     = &fn;
            m_count  = count;
            m_next.store(0, std::memory_order_relaxed);
            m_active = m_workers.size();
            ++m_generation;
        }
        m_wake.notify_all();

        runJob();   // the calling thread is a worker too

        std::unique_lock<std::mutex> lk(m_mutex);
        m_done.wait(lk, [this] { return m_active == 0; });
        m_fn = nullptr;
    }

private:
    void runJob()
    {
        for (;;)
        {
            const size_t i = m_next.fetch_add(1, std::memory_order_relaxed);
            if (i >= m_count)
                return;
            (*m_fn)(i);
        }
    }

    void workerLoop()
    {
        uint64_t seen = 0;
        for (;;)
        {
            {
                std::unique_lock<std::mutex> lk(m_mutex);
                m_wake.wait(lk, [this, seen] { return m_shutdown || m_generation != seen; });
                if (m_shutdown)
                    return;
                seen = m_generation;
            }
            runJob();
            {
                std::lock_guard<std::mutex> lk(m_mutex);
                --m_active;
            }
            m_done.notify_one();
        }
    }

    std::vector<std::thread>  m_workers;
    std::mutex                m_mutex;
    std::condition_variable   m_wake;
    std::condition_variable   m_done;

    const std::function<void(size_t)>* m_fn = nullptr;  // valid while a job runs
    size_t                    m_count      = 0;
    std::atomic<size_t>       m_next{0};
    size_t                    m_active     = 0;
    uint64_t                  m_generation = 0;
    bool                      m_shutdown   = false;
    uint32_t                  m_size       = 1;
};

} // namespace

// The pool for the bake currently running, owned by the bake thread in
// bakeSceneAsync(). Only ever read by bake(), which is called from that same
// thread (one bake at a time - g_baking guards it). Null outside a bake, where
// bake() falls back to spawning its own threads.
static BakeThreadPool* g_bakePool = nullptr;

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

// Extract flat position/normal/uv/index arrays from one Irrlicht mesh buffer.
// Indices are always promoted to uint32 for xatlas.
static bool extractBufferData(
    IMeshBuffer*            buf,
    std::vector<float>&     outPos,     // 3 floats per vertex
    std::vector<float>&     outNormal,  // 3 floats per vertex
    std::vector<float>&     outUV,      // 2 floats per vertex
    std::vector<uint32_t>&  outIndices)
{
    const u32 vertCount  = buf->getVertexCount();
    const u32 indexCount = buf->getIndexCount();

    if (vertCount == 0 || indexCount == 0)
        return false;

    outPos.resize(vertCount * 3);
    outNormal.resize(vertCount * 3);
    outUV.resize(vertCount * 2);
    outIndices.resize(indexCount);

    // --- Vertices ---
    E_VERTEX_TYPE vtype = buf->getVertexType();
    for (u32 i = 0; i < vertCount; i++)
    {
        vector3df pos, normal;
        vector2df uv;

        switch (vtype)
        {
        case EVT_STANDARD:
        {
            const S3DVertex& v = static_cast<const S3DVertex*>(buf->getVertices())[i];
            pos    = v.Pos;
            normal = v.Normal;
            uv     = v.TCoords;
            break;
        }
        case EVT_2TCOORDS:
        {
            const S3DVertex2TCoords& v = static_cast<const S3DVertex2TCoords*>(buf->getVertices())[i];
            pos    = v.Pos;
            normal = v.Normal;
            uv     = v.TCoords;
            break;
        }
        case EVT_TANGENTS:
        {
            const S3DVertexTangents& v = static_cast<const S3DVertexTangents*>(buf->getVertices())[i];
            pos    = v.Pos;
            normal = v.Normal;
            uv     = v.TCoords;
            break;
        }
        default:
            spdlog::warn("LightmapBaker: unsupported vertex type {}, skipping buffer", (int)vtype);
            return false;
        }

        outPos[i*3+0] = pos.X;
        outPos[i*3+1] = pos.Y;
        outPos[i*3+2] = pos.Z;

        outNormal[i*3+0] = normal.X;
        outNormal[i*3+1] = normal.Y;
        outNormal[i*3+2] = normal.Z;

        outUV[i*2+0] = uv.X;
        outUV[i*2+1] = uv.Y;
    }

    // --- Indices (promote u16 -> u32) ---
    if (buf->getIndexType() == EIT_16BIT)
    {
        const u16* src = static_cast<const u16*>(buf->getIndices());
        for (u32 i = 0; i < indexCount; i++)
            outIndices[i] = static_cast<uint32_t>(src[i]);
    }
    else
    {
        const u32* src = reinterpret_cast<const u32*>(buf->getIndices());
        for (u32 i = 0; i < indexCount; i++)
            outIndices[i] = src[i];
    }

    return true;
}

// ---------------------------------------------------------------------------
// meshIsAnimated
// ---------------------------------------------------------------------------
// Static lighting assumes a mesh's vertex buffers hold the geometry where it
// actually is. For an animated mesh that is false, and in two different ways:
//
//   * Skinned buffers are placed by weights and joint matrices; the stored
//     positions are a bind pose.
//   * Rigidly animated glTF nodes keep their node transform OFF the vertices,
//     live on SSkinMeshBuffer::Transformation, which CAnimatedMeshSceneNode::
//     render() multiplies onto the world matrix per buffer. GltfImport's
//     shouldBakeNodeTransform() folds that transform into the vertices for
//     static nodes precisely so unwrap/rasterize read true world geometry, but
//     it cannot do that for a node an animation drives.
//
// Every path in this file reads the buffers straight, so an animated mesh
// would be unwrapped, lit and - worse - rebuilt by applyLightmapUVsToNode()
// at raw buffer coordinates. That both destroys the skeleton (the rebuilt
// SAnimatedMesh has no joints, so the prop stops moving) and stamps the
// animated buffers wherever their un-applied transform left them: the first
// animated prop to hit this, a 0.01-scaled Sketchfab steam engine, drew its
// moving parts 100x oversized. An animated mesh also cannot be a meaningful
// occluder for a view-independent bake, since its geometry is only in one
// place for one frame.
//
// So such meshes are skipped by both the bake targets and the occluder set.
// Animated props are the exception, not the rule - they take dynamic and
// clustered light instead. Baking them properly needs a skinned-mesh clone
// with UV2 written into the existing SSkinMeshBuffers, keeping joints and
// Transformation intact; that is a separate job.
// ---------------------------------------------------------------------------
bool LightmapBaker::meshIsAnimated(const scene::IAnimatedMesh* mesh)
{
    if (!mesh)
        return false;

    // GltfImport returns an ISkinnedMesh for every glTF, animated or not, so
    // the mesh type alone proves nothing: the joints have to be inspected.
    if (mesh->getMeshType() != scene::EAMT_SKINNED)
        return mesh->getFrameCount() > 1;

    const auto* skinned = static_cast<const scene::ISkinnedMesh*>(mesh);
    const core::array<scene::ISkinnedMesh::SJoint*>& joints = skinned->getAllJoints();
    for (u32 j = 0; j < joints.size(); ++j)
    {
        const scene::ISkinnedMesh::SJoint* joint = joints[j];
        if (!joint)
            continue;
        // AttachedMeshes = rigid animation (joint writes Transformation),
        // Weights = software/GPU skinning. Either one moves the buffer.
        if (!joint->AttachedMeshes.empty() || !joint->Weights.empty())
            return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Phase 1: unwrapMesh
// ---------------------------------------------------------------------------
bool LightmapBaker::unwrapMesh(
    IAnimatedMesh*      animMesh,
    const matrix4&      worldTransform,
    const BakeSettings& settings,
    MeshLightmap&       outLightmap)
{
    // Frame 0 — static geometry. Serialised because phase 1 unwraps targets in
    // parallel and two of them can share one mesh pointer (two props of the
    // same .glb do): CSkinnedMesh::getMesh() still writes joint state even
    // though every mesh the baker accepts has buffers that do not move
    // (meshIsAnimated() rejects the rest). The call itself is a no-op for a
    // mesh with no animation, so the lock costs nothing.
    static std::mutex s_getMeshMutex;
    IMesh* mesh = nullptr;
    {
        std::lock_guard<std::mutex> lk(s_getMeshMutex);
        mesh = animMesh->getMesh(0);
    }
    if (!mesh)
    {
        spdlog::error("LightmapBaker::unwrapMesh: animMesh->getMesh(0) returned null");
        return false;
    }

    const u32 bufferCount = mesh->getMeshBufferCount();
    if (bufferCount == 0)
    {
        spdlog::error("LightmapBaker::unwrapMesh: mesh has no buffers");
        return false;
    }

    // -----------------------------------------------------------------------
    // Build per-buffer source arrays and feed to xatlas
    // -----------------------------------------------------------------------
    xatlas::Atlas* atlas = xatlas::Create();

    // Keep source arrays alive until xatlas::Generate() finishes (it copies
    // data internally but we hold them through AddMesh at minimum).
    std::vector<std::vector<float>>    allPos(bufferCount);
    std::vector<std::vector<float>>    allNormal(bufferCount);
    std::vector<std::vector<float>>    allUV(bufferCount);
    std::vector<std::vector<uint32_t>> allIndices(bufferCount);

    uint32_t successfulBuffers = 0;
    for (u32 b = 0; b < bufferCount; b++)
    {
        IMeshBuffer* buf = mesh->getMeshBuffer(b);

        if (!extractBufferData(buf, allPos[b], allNormal[b], allUV[b], allIndices[b]))
        {
            spdlog::warn("LightmapBaker::unwrapMesh: skipping buffer {} (empty or unsupported)", b);
            // Still call AddMesh with dummy data so mesh indices stay aligned
            // with buffer indices. Use a degenerate single-triangle placeholder.
            static const float     dummyPos[9]  = {};
            static const float     dummyNorm[9] = {};
            static const uint32_t  dummyIdx[3]  = {0,1,2};
            xatlas::MeshDecl decl;
            decl.vertexPositionData   = dummyPos;
            decl.vertexPositionStride = sizeof(float) * 3;
            decl.vertexCount          = 3;
            decl.indexData            = dummyIdx;
            decl.indexCount           = 3;
            decl.indexFormat          = xatlas::IndexFormat::UInt32;
            xatlas::AddMesh(atlas, decl, bufferCount);
            continue;
        }

        xatlas::MeshDecl decl;
        decl.vertexPositionData   = allPos[b].data();
        decl.vertexPositionStride = sizeof(float) * 3;
        decl.vertexNormalData     = allNormal[b].data();
        decl.vertexNormalStride   = sizeof(float) * 3;
        decl.vertexUvData         = allUV[b].data();
        decl.vertexUvStride       = sizeof(float) * 2;
        decl.vertexCount          = static_cast<uint32_t>(allPos[b].size() / 3);
        decl.indexData            = allIndices[b].data();
        decl.indexCount           = static_cast<uint32_t>(allIndices[b].size());
        decl.indexFormat          = xatlas::IndexFormat::UInt32;

        xatlas::AddMeshError err = xatlas::AddMesh(atlas, decl, bufferCount);
        if (err != xatlas::AddMeshError::Success)
        {
            spdlog::error("LightmapBaker::unwrapMesh: xatlas AddMesh failed for buffer {}: {}",
                          b, xatlas::StringForEnum(err));
            xatlas::Destroy(atlas);
            return false;
        }
        ++successfulBuffers;
    }

    if (successfulBuffers == 0)
    {
        spdlog::error("LightmapBaker::unwrapMesh: all buffers failed extraction");
        xatlas::Destroy(atlas);
        return false;
    }

    // -----------------------------------------------------------------------
    // Generate lightmap UVs
    //
    // texelDensity (texels per world unit) is what actually sets bake cost and
    // baked-shadow sharpness. Leaving PackOptions::texelsPerUnit at 0 - as this
    // did - tells xatlas to *solve for the density that fills* `resolution`, so
    // `resolution` was not a budget but a target the packer was obliged to hit:
    // a 1 m crate and a whole building both came out with ~3.2 M covered
    // texels, i.e. hundreds of texels per centimetre, far finer than the albedo
    // texture that covers them and invisible in game. Density instead gives
    // uniform sharpness across the map and makes cost proportional to area.
    //
    // The cap is enforced by RE-PACKING at a lower density, not by handing
    // xatlas both numbers: with resolution and texelsPerUnit both set, xatlas
    // pins the atlas to exactly that resolution and spills the overflow into
    // further sub-atlases - and every line below (plus the UV read, the texel
    // array and applyLightmapUVsToNode) assumes a single atlas. With
    // resolution = 0 and a density, xatlas always produces exactly one atlas,
    // sized to the charts. PackCharts rebuilds its packer from the chart
    // parameterisation on each call, so re-packing is safe and repeatable.
    // -----------------------------------------------------------------------
    xatlas::PackOptions packOptions;
    packOptions.padding  = settings.padding;
    packOptions.bilinear = true;

    if (settings.texelDensity <= 0.0f)
    {
        // Legacy "fill the atlas" behaviour - PropManager's splat-map UV
        // generation wants exactly this.
        packOptions.resolution = settings.resolution;
        xatlas::Generate(atlas, xatlas::ChartOptions(), packOptions);
    }
    else
    {
        const uint32_t capRes = settings.resolution > 0 ? settings.resolution : 2048u;

        xatlas::ComputeCharts(atlas, xatlas::ChartOptions());

        float density = settings.texelDensity;
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            packOptions.resolution    = 0;        // one atlas, sized by density
            packOptions.texelsPerUnit = density;
            xatlas::PackCharts(atlas, packOptions);

            const uint32_t longest = std::max(atlas->width, atlas->height);
            if (longest <= capRes || atlas->width == 0 || atlas->height == 0)
                break;

            // Lower the density by just enough to fit, with a little slack for
            // packing luck, and pack again.
            const float shrink = std::max(0.05f,
                static_cast<float>(capRes) / static_cast<float>(longest) * 0.95f);
            spdlog::info("LightmapBaker: atlas {}x{} over the {} cap at {:.2f} texels/unit; "
                         "re-packing at {:.2f}", atlas->width, atlas->height, capRes,
                         density, density * shrink);
            density *= shrink;
        }
    }

    if (atlas->width == 0 || atlas->height == 0)
    {
        spdlog::error("LightmapBaker::unwrapMesh: xatlas produced an empty atlas");
        xatlas::Destroy(atlas);
        return false;
    }

    // Everything downstream reads atlas->width/height and the per-vertex UVs
    // without ever looking at xatlas::Vertex::atlasIndex, so more than one
    // sub-atlas means charts silently overlapping in the same lightmap. The
    // density path above can't produce that; the legacy path can, if a chart
    // is too big for `resolution`.
    if (atlas->atlasCount > 1)
    {
        spdlog::warn("LightmapBaker::unwrapMesh: xatlas packed {} sub-atlases at {}x{} - charts "
                     "from all but the first will overlap. Raise Res or lower Density.",
                     atlas->atlasCount, atlas->width, atlas->height);
    }

    spdlog::info("LightmapBaker: atlas {}x{}, {} charts across {} meshes, {:.2f} texels/unit",
                 atlas->width, atlas->height, atlas->chartCount, atlas->meshCount,
                 atlas->texelsPerUnit);

    // -----------------------------------------------------------------------
    // Build MeshLightmap from xatlas output
    // -----------------------------------------------------------------------
    outLightmap.width  = atlas->width;
    outLightmap.height = atlas->height;
    outLightmap.buffers.resize(bufferCount);

    // Normal matrix: transpose of inverse of world transform.
    // For transforms without non-uniform shear this is just the rotation part,
    // but we compute it properly to handle scaled objects correctly.
    matrix4 normalMatrix = worldTransform;
    normalMatrix.makeInverse();
    normalMatrix = normalMatrix.getTransposed();

    const float invW = 1.0f / static_cast<float>(atlas->width);
    const float invH = 1.0f / static_cast<float>(atlas->height);

    for (u32 b = 0; b < bufferCount; b++)
    {
        const xatlas::Mesh& xmesh   = atlas->meshes[b];
        MeshLightmap::BufferData& bufData = outLightmap.buffers[b];

        bufData.vertices.resize(xmesh.vertexCount);
        bufData.indices.resize(xmesh.indexCount);

        const float* srcPos    = allPos[b].empty()    ? nullptr : allPos[b].data();
        const float* srcNormal = allNormal[b].empty() ? nullptr : allNormal[b].data();
        const float* srcUV     = allUV[b].empty()     ? nullptr : allUV[b].data();

        for (u32 vi = 0; vi < xmesh.vertexCount; vi++)
        {
            const xatlas::Vertex& xv = xmesh.vertexArray[vi];
            const uint32_t orig = xv.xref; // maps back to the original vertex index

            MeshLightmap::Vertex& v = bufData.vertices[vi];

            if (srcPos)
            {
                vector3df op(srcPos[orig*3], srcPos[orig*3+1], srcPos[orig*3+2]);
                v.objPos = op;                                      // object-space (GPU mesh)
                worldTransform.transformVect(v.worldPos, op);       // world-space  (baking)
            }

            if (srcNormal)
            {
                vector3df on(srcNormal[orig*3], srcNormal[orig*3+1], srcNormal[orig*3+2]);
                v.objNormal = on;                                   // object-space (GPU mesh)
                normalMatrix.rotateVect(v.worldNormal, on);
                v.worldNormal.normalize();
            }

            if (srcUV)
                v.uv1 = vector2df(srcUV[orig*2], srcUV[orig*2+1]);

            // xatlas UVs are in pixel space [0..width, 0..height] — normalise to [0,1]
            v.uv2 = vector2df(xv.uv[0] * invW, xv.uv[1] * invH);
        }

        for (u32 ii = 0; ii < xmesh.indexCount; ii++)
            bufData.indices[ii] = xmesh.indexArray[ii];
    }

    // Pre-allocate pixel and texel storage (zeroed)
    const uint32_t texelCount = outLightmap.width * outLightmap.height;
    outLightmap.pixels.assign(texelCount * 3, 0.0f);
    outLightmap.texels.resize(texelCount);

    xatlas::Destroy(atlas);
    return true;
}

// ---------------------------------------------------------------------------
// Phase 3: Texel rasterization helpers
// ---------------------------------------------------------------------------

// Compute barycentric coordinates of point p with respect to triangle (a,b,c).
// Returns false if the triangle is degenerate.
// u,v,w are all >= -epsilon when p is inside (or on the edge of) the triangle.
bool LightmapBaker::barycentricCoords(
    const vector2df& p,
    const vector2df& a,
    const vector2df& b,
    const vector2df& c,
    float& u, float& v, float& w)
{
    const vector2df v0 = b - a;
    const vector2df v1 = c - a;
    const vector2df v2 = p - a;

    // Cramer's rule via dot products
    const float d00 = v0.dotProduct(v0);
    const float d01 = v0.dotProduct(v1);
    const float d11 = v1.dotProduct(v1);
    const float d20 = v2.dotProduct(v0);
    const float d21 = v2.dotProduct(v1);

    const float denom = d00 * d11 - d01 * d01;
    if (std::fabs(denom) < 1e-7f)
        return false;

    const float invDenom = 1.0f / denom;
    v = (d11 * d20 - d01 * d21) * invDenom;
    w = (d00 * d21 - d01 * d20) * invDenom;
    u = 1.0f - v - w;

    return true;
}

// ---------------------------------------------------------------------------
// Phase 3: rasterizeTexels
// ---------------------------------------------------------------------------
void LightmapBaker::rasterizeTexels(MeshLightmap& lightmap)
{
    const uint32_t W = lightmap.width;
    const uint32_t H = lightmap.height;

    // Texels are already default-constructed (covered=false).
    for (auto& t : lightmap.texels)
        t = MeshLightmap::Texel{};

    for (int b = 0; b < static_cast<int>(lightmap.buffers.size()); b++)
    {
        const MeshLightmap::BufferData& buf = lightmap.buffers[b];
        const uint32_t triCount = static_cast<uint32_t>(buf.indices.size()) / 3;

        for (uint32_t t = 0; t < triCount; t++)
        {
            const uint32_t i0 = buf.indices[t*3+0];
            const uint32_t i1 = buf.indices[t*3+1];
            const uint32_t i2 = buf.indices[t*3+2];

            const MeshLightmap::Vertex& v0 = buf.vertices[i0];
            const MeshLightmap::Vertex& v1 = buf.vertices[i1];
            const MeshLightmap::Vertex& v2 = buf.vertices[i2];

            // UV2 in pixel space
            const vector2df p0(v0.uv2.X * W, v0.uv2.Y * H);
            const vector2df p1(v1.uv2.X * W, v1.uv2.Y * H);
            const vector2df p2(v2.uv2.X * W, v2.uv2.Y * H);

            // Axis-aligned bounding box of triangle in pixel space, clamped to atlas
            const int minX = std::max(0, static_cast<int>(std::floor(std::min({p0.X, p1.X, p2.X}))));
            const int minY = std::max(0, static_cast<int>(std::floor(std::min({p0.Y, p1.Y, p2.Y}))));
            const int maxX = std::min(static_cast<int>(W) - 1, static_cast<int>(std::ceil(std::max({p0.X, p1.X, p2.X}))));
            const int maxY = std::min(static_cast<int>(H) - 1, static_cast<int>(std::ceil(std::max({p0.Y, p1.Y, p2.Y}))));

            for (int py = minY; py <= maxY; py++)
            {
                for (int px = minX; px <= maxX; px++)
                {
                    // Sample at texel centre
                    const vector2df sample(px + 0.5f, py + 0.5f);

                    float u, v, w;
                    if (!barycentricCoords(sample, p0, p1, p2, u, v, w))
                        continue;

                    // Small epsilon to allow texels just on the triangle edge
                    const float eps = 0.001f;
                    if (u < -eps || v < -eps || w < -eps)
                        continue;

                    // Interpolate world-space attributes
                    const vector3df worldPos =
                        v0.worldPos    * u + v1.worldPos    * v + v2.worldPos    * w;
                    const vector3df worldNormal =
                        v0.worldNormal * u + v1.worldNormal * v + v2.worldNormal * w;

                    MeshLightmap::Texel& texel = lightmap.texels[py * W + px];

                    // Don't overwrite a texel already covered by a closer (or any) triangle.
                    // First-write wins; for correct baking any covered texel is fine.
                    if (!texel.covered)
                    {
                        texel.worldPos    = worldPos;
                        vector3df n = worldNormal;
                        n.normalize();
                        texel.worldNormal = n;
                        texel.covered     = true;
                        texel.bufferIndex = b;
                    }
                }
            }
        }
    }

    // Count for diagnostics
    uint32_t coveredCount = 0;
    for (const auto& tx : lightmap.texels)
        if (tx.covered) ++coveredCount;

    spdlog::info("LightmapBaker: rasterized {} / {} texels covered ({:.1f}%)",
                 coveredCount, lightmap.texels.size(),
                 100.0f * coveredCount / std::max<uint32_t>(1, static_cast<uint32_t>(lightmap.texels.size())));
}

// ---------------------------------------------------------------------------
// Phase 4b: blurLightmap — separable Gaussian blur over covered texels.
// Smooths hard shadow edges in texel space without touching seam/uncovered
// texels, so dilation still fills chart borders cleanly afterwards.
// ---------------------------------------------------------------------------
void LightmapBaker::blurLightmap(MeshLightmap& lightmap, uint32_t radius)
{
    if (radius == 0) return;

    const uint32_t W = lightmap.width;
    const uint32_t H = lightmap.height;

    // Build a 1-D Gaussian kernel of size (2*radius+1).
    const int kSize = (int)(radius * 2) + 1;
    std::vector<float> kernel(kSize);
    const float sigma = (float)radius * 0.5f;
    float kSum = 0.0f;
    for (int k = 0; k < kSize; k++)
    {
        const float d = (float)(k - (int)radius);
        kernel[k] = std::exp(-d * d / (2.0f * sigma * sigma));
        kSum += kernel[k];
    }
    for (float& w : kernel) w /= kSum;

    std::vector<float> temp(W * H * 3, 0.0f);

    // Horizontal pass: pixels → temp
    for (uint32_t y = 0; y < H; y++)
    {
        for (uint32_t x = 0; x < W; x++)
        {
            if (!lightmap.texels[y * W + x].covered) continue;
            float r = 0.0f, g = 0.0f, b = 0.0f, wTotal = 0.0f;
            for (int k = 0; k < kSize; k++)
            {
                const int sx = (int)x + k - (int)radius;
                if (sx < 0 || sx >= (int)W) continue;
                if (!lightmap.texels[y * W + sx].covered) continue;
                const float w = kernel[k];
                r += lightmap.pixels[(y * W + sx) * 3 + 0] * w;
                g += lightmap.pixels[(y * W + sx) * 3 + 1] * w;
                b += lightmap.pixels[(y * W + sx) * 3 + 2] * w;
                wTotal += w;
            }
            if (wTotal > 0.0f)
            {
                temp[(y * W + x) * 3 + 0] = r / wTotal;
                temp[(y * W + x) * 3 + 1] = g / wTotal;
                temp[(y * W + x) * 3 + 2] = b / wTotal;
            }
        }
    }

    // Vertical pass: temp → pixels
    for (uint32_t y = 0; y < H; y++)
    {
        for (uint32_t x = 0; x < W; x++)
        {
            if (!lightmap.texels[y * W + x].covered) continue;
            float r = 0.0f, g = 0.0f, b = 0.0f, wTotal = 0.0f;
            for (int k = 0; k < kSize; k++)
            {
                const int sy = (int)y + k - (int)radius;
                if (sy < 0 || sy >= (int)H) continue;
                if (!lightmap.texels[sy * W + x].covered) continue;
                const float w = kernel[k];
                r += temp[(sy * W + x) * 3 + 0] * w;
                g += temp[(sy * W + x) * 3 + 1] * w;
                b += temp[(sy * W + x) * 3 + 2] * w;
                wTotal += w;
            }
            if (wTotal > 0.0f)
            {
                lightmap.pixels[(y * W + x) * 3 + 0] = r / wTotal;
                lightmap.pixels[(y * W + x) * 3 + 1] = g / wTotal;
                lightmap.pixels[(y * W + x) * 3 + 2] = b / wTotal;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Phase 5: Dilation
// Expands covered texels into uncovered neighbours to eliminate seam gaps.
// ---------------------------------------------------------------------------
void LightmapBaker::dilate(MeshLightmap& lightmap, uint32_t passes)
{
    const uint32_t W = lightmap.width;
    const uint32_t H = lightmap.height;

    static const int dx[] = { 1, -1,  0,  0 };
    static const int dy[] = { 0,  0,  1, -1 };

    for (uint32_t pass = 0; pass < passes; pass++)
    {
        std::vector<MeshLightmap::Texel> next = lightmap.texels;
        std::vector<float> nextPix = lightmap.pixels;

        for (uint32_t y = 0; y < H; y++)
        {
            for (uint32_t x = 0; x < W; x++)
            {
                if (lightmap.texels[y * W + x].covered)
                    continue;

                // Look for a covered neighbour
                for (int d = 0; d < 4; d++)
                {
                    const int nx = static_cast<int>(x) + dx[d];
                    const int ny = static_cast<int>(y) + dy[d];
                    if (nx < 0 || ny < 0 || nx >= static_cast<int>(W) || ny >= static_cast<int>(H))
                        continue;

                    const uint32_t nIdx = static_cast<uint32_t>(ny) * W + static_cast<uint32_t>(nx);
                    if (!lightmap.texels[nIdx].covered)
                        continue;

                    const uint32_t dstIdx = y * W + x;
                    next[dstIdx]          = lightmap.texels[nIdx];
                    next[dstIdx].covered  = false; // mark as dilated, not baked

                    nextPix[dstIdx * 3 + 0] = lightmap.pixels[nIdx * 3 + 0];
                    nextPix[dstIdx * 3 + 1] = lightmap.pixels[nIdx * 3 + 1];
                    nextPix[dstIdx * 3 + 2] = lightmap.pixels[nIdx * 3 + 2];
                    break;
                }
            }
        }

        lightmap.texels = std::move(next);
        lightmap.pixels = std::move(nextPix);
    }
}

// ---------------------------------------------------------------------------
// Phase 5: Upload to GPU
// ---------------------------------------------------------------------------
irr::video::ITexture* LightmapBaker::uploadLightmap(
    IVideoDriver*       driver,
    MeshLightmap&       lightmap,
    const std::string&  name)
{
    const uint32_t W = lightmap.width;
    const uint32_t H = lightmap.height;

    if (W == 0 || H == 0 || lightmap.pixels.empty())
    {
        spdlog::error("LightmapBaker::uploadLightmap: lightmap has no pixel data");
        return nullptr;
    }

    // Create a software image (RGBA8) and copy float pixels into it
    IImage* img = driver->createImage(
        ECF_A8R8G8B8,
        dimension2du(W, H));

    if (!img)
    {
        spdlog::error("LightmapBaker::uploadLightmap: failed to create IImage");
        return nullptr;
    }

    // --- Encoding (see the matching decode in phong_perpixel.frag) ---------
    //
    // Two problems with writing min(linear, 1.0) * 255 straight out, as this
    // did:
    //
    //  1. The values were LINEAR, but the shader applied pow(texel, 2.2) as if
    //     they were sRGB, so baked light was effectively raised to the 2.2 — a
    //     half-lit texel read 0.21 instead of 0.5. (terrain_blend.frag read the
    //     same PNG as linear and was the correct one of the two.) The fix is to
    //     sRGB-ENCODE here, which also buys precision in the darks for the same
    //     8 bits.
    //  2. The clamp to 1.0 left no headroom: several overlapping lights, or any
    //     light brighter than white, flattened into a solid ceiling, so there
    //     was no bright range to drive a convincing highlight.
    //
    // So: divide by a scale that brings the brightest texel to 1.0, and store
    // 1/scale in ALPHA. Alpha is used because it needs no format or container
    // change -- the three persistence paths (entity, brush chunk, prop) all
    // round-trip RGBA8 already, ETCF_ALWAYS_32_BIT is set and
    // ETCF_NO_ALPHA_CHANNEL never is, and CImageWriterPNG writes
    // PNG_COLOR_TYPE_RGB_ALPHA for A8R8G8B8.
    //
    // The scale is CONSTANT across the texture, unlike a per-texel RGBM
    // multiplier, so bilinear taps and mip levels interpolate it exactly. A
    // lightmap is magnified most of the time, which is RGBM's worst case.
    //
    // scale == 1 encodes as alpha 255, which is what every map baked before
    // this change already stores -- so those keep decoding exactly as they did
    // (still linear-written, hence still dark; they need a re-bake).
    float peak = 0.0f;
    for (float v : lightmap.pixels)
        peak = std::max(peak, v);

    // Quantise 1/scale to the byte we can actually store, then encode against
    // the value that byte decodes to, so encode and decode agree exactly.
    // TRUNCATE rather than round: that can only make scale LARGER than peak, so
    // the brightest texel never clips against the std::min below. Rounding to
    // nearest would land just under peak half the time (peak 2.0 -> byte 128 ->
    // scale 1.992) and flat-top the highlight it exists to preserve.
    // A bake peaking above 255 still clips, which the min() keeps safe.
    const u32   invScaleByte = (peak > 1.0f)
        ? static_cast<u32>(irr::core::clamp(
              static_cast<int>(255.0f / peak), 1, 255))
        : 255u;
    const float scale = 255.0f / static_cast<float>(invScaleByte);

    for (uint32_t y = 0; y < H; y++)
    {
        for (uint32_t x = 0; x < W; x++)
        {
            const uint32_t idx = y * W + x;
            const float r = std::min(lightmap.pixels[idx * 3 + 0] / scale, 1.0f);
            const float g = std::min(lightmap.pixels[idx * 3 + 1] / scale, 1.0f);
            const float b = std::min(lightmap.pixels[idx * 3 + 2] / scale, 1.0f);

            // Linear -> sRGB. The shader's pow(x, 2.2) is the inverse.
            const float er = std::pow(r, 1.0f / 2.2f);
            const float eg = std::pow(g, 1.0f / 2.2f);
            const float eb = std::pow(b, 1.0f / 2.2f);

            // Round, don't truncate (the old code truncated): same cost, about
            // half the quantisation error, and it matters more now that the
            // encoded value is sRGB and one byte covers a wider linear range.
            img->setPixel(x, y,
                SColor(
                    invScaleByte,
                    static_cast<u32>(er * 255.0f + 0.5f),
                    static_cast<u32>(eg * 255.0f + 0.5f),
                    static_cast<u32>(eb * 255.0f + 0.5f)));
        }
    }

    if (scale > 1.0f)
        spdlog::info("LightmapBaker::uploadLightmap: '{}' peak {:.2f}, stored at 1/{:.2f}",
                     name, peak, scale);

    ITexture* tex = driver->addTexture(name.c_str(), img);
    img->drop();

    if (!tex)
        spdlog::error("LightmapBaker::uploadLightmap: driver->addTexture failed for '{}'", name);
    else
    {
        // The texture quality setting caps Driver->MaxTextureSize, and a
        // lightmap goes up through the ordinary addTexture path, so a high Res
        // can come back smaller than it was baked at. Harmless - UV2 is
        // normalised, so it just renders softer - but say so, or someone will
        // raise Res and wonder why nothing sharpened.
        const core::dimension2du got = tex->getSize();
        if (got.Width != W || got.Height != H)
            spdlog::warn("LightmapBaker::uploadLightmap: '{}' baked at {}x{} but uploaded as {}x{} "
                         "- the texture quality setting is capping it (r_texquality full to lift)",
                         name, W, H, got.Width, got.Height);
        else
            spdlog::info("LightmapBaker::uploadLightmap: uploaded '{}' ({}x{})", name, W, H);
    }

    lightmap.texture = tex;
    return tex;
}

// ---------------------------------------------------------------------------
// Shadow ray helpers — thread-safe, no Irrlicht state involved
// ---------------------------------------------------------------------------

// Return the world-space position of vertex vi from any supported buffer type.
static vector3df getVertexWorldPos(IMeshBuffer* buf, u32 vi, const matrix4& worldT)
{
    vector3df p;
    switch (buf->getVertexType())
    {
    case EVT_STANDARD:
        p = static_cast<const S3DVertex*>(buf->getVertices())[vi].Pos; break;
    case EVT_2TCOORDS:
        p = static_cast<const S3DVertex2TCoords*>(buf->getVertices())[vi].Pos; break;
    case EVT_TANGENTS:
        p = static_cast<const S3DVertexTangents*>(buf->getVertices())[vi].Pos; break;
    default: break;
    }
    worldT.transformVect(p);
    return p;
}

// Möller–Trumbore ray-triangle intersection.
// Returns true if the ray from `orig` along unit `dir` hits `tri` at distance (0, maxDist).
// On a hit, outU / outV are the barycentric weights of pointB / pointC.
static bool rayHitsTriangle(
    const vector3df&  orig,
    const vector3df&  dir,
    float             maxDist,
    const triangle3df& tri,
    float&            outU,
    float&            outV)
{
    const vector3df edge1 = tri.pointB - tri.pointA;
    const vector3df edge2 = tri.pointC - tri.pointA;
    const vector3df h     = dir.crossProduct(edge2);
    const float     a     = edge1.dotProduct(h);

    if (std::fabs(a) < 1e-7f) return false; // ray parallel to triangle

    const float     f = 1.0f / a;
    const vector3df s = orig - tri.pointA;
    const float     u = f * s.dotProduct(h);
    if (u < 0.0f || u > 1.0f) return false;

    const vector3df q = s.crossProduct(edge1);
    const float     v = f * dir.dotProduct(q);
    if (v < 0.0f || u + v > 1.0f) return false;

    const float t = f * edge2.dotProduct(q);
    outU = u;
    outV = v;
    return t > 1e-4f && t < maxDist;
}

// ---------------------------------------------------------------------------
// BVH for O(log N) shadow ray testing
// ---------------------------------------------------------------------------

struct BvhNode
{
    vector3df aabbMin;
    vector3df aabbMax;
    int       leftChild  = -1; // >= 0 on internal nodes
    int       rightChild = -1;
    int       triFirst   =  0; // leaf: first index into BvhAccel::triIdx
    int       triCount   =  0; // > 0 on leaves, 0 on internal nodes
};

struct BvhAccel
{
    std::vector<BvhNode> nodes;
    std::vector<int>     triIdx; // reordered indices into Occluders::tris
};

static int buildBvhNode(
    BvhAccel&                       accel,
    const std::vector<triangle3df>& tris,
    int start, int end)
{
    const int nodeIdx = static_cast<int>(accel.nodes.size());
    accel.nodes.push_back(BvhNode{});

    // Compute AABB of all triangles in [start, end)
    vector3df aabbMin( 1e30f,  1e30f,  1e30f);
    vector3df aabbMax(-1e30f, -1e30f, -1e30f);
    for (int i = start; i < end; i++)
    {
        const triangle3df& t = tris[accel.triIdx[i]];
        aabbMin.X = std::min({aabbMin.X, t.pointA.X, t.pointB.X, t.pointC.X});
        aabbMin.Y = std::min({aabbMin.Y, t.pointA.Y, t.pointB.Y, t.pointC.Y});
        aabbMin.Z = std::min({aabbMin.Z, t.pointA.Z, t.pointB.Z, t.pointC.Z});
        aabbMax.X = std::max({aabbMax.X, t.pointA.X, t.pointB.X, t.pointC.X});
        aabbMax.Y = std::max({aabbMax.Y, t.pointA.Y, t.pointB.Y, t.pointC.Y});
        aabbMax.Z = std::max({aabbMax.Z, t.pointA.Z, t.pointB.Z, t.pointC.Z});
    }
    accel.nodes[nodeIdx].aabbMin = aabbMin;
    accel.nodes[nodeIdx].aabbMax = aabbMax;

    const int count = end - start;
    if (count <= 8) // leaf
    {
        accel.nodes[nodeIdx].triFirst = start;
        accel.nodes[nodeIdx].triCount = count;
        return nodeIdx;
    }

    // Split along the longest AABB axis at the centroid median
    const vector3df extent = aabbMax - aabbMin;
    int axis = 0;
    if (extent.Y > extent.X) axis = 1;
    if (extent.Z > (axis == 0 ? extent.X : extent.Y)) axis = 2;

    const int mid = (start + end) / 2;
    std::nth_element(
        accel.triIdx.begin() + start,
        accel.triIdx.begin() + mid,
        accel.triIdx.begin() + end,
        [&](int a, int b)
        {
            const triangle3df& ta = tris[a];
            const triangle3df& tb = tris[b];
            const float ca = axis == 0 ? (ta.pointA.X + ta.pointB.X + ta.pointC.X)
                           : axis == 1 ? (ta.pointA.Y + ta.pointB.Y + ta.pointC.Y)
                                       : (ta.pointA.Z + ta.pointB.Z + ta.pointC.Z);
            const float cb = axis == 0 ? (tb.pointA.X + tb.pointB.X + tb.pointC.X)
                           : axis == 1 ? (tb.pointA.Y + tb.pointB.Y + tb.pointC.Y)
                                       : (tb.pointA.Z + tb.pointB.Z + tb.pointC.Z);
            return ca < cb;
        });

    const int left  = buildBvhNode(accel, tris, start, mid);
    const int right = buildBvhNode(accel, tris, mid,   end);
    accel.nodes[nodeIdx].leftChild  = left;
    accel.nodes[nodeIdx].rightChild = right;
    // triCount stays 0 (internal node marker)
    return nodeIdx;
}

static BvhAccel buildBvh(const std::vector<triangle3df>& tris)
{
    BvhAccel accel;
    if (tris.empty()) return accel;

    const int N = static_cast<int>(tris.size());
    accel.nodes.reserve(N * 2); // 2N-1 nodes worst case
    accel.triIdx.resize(N);
    std::iota(accel.triIdx.begin(), accel.triIdx.end(), 0);

    buildBvhNode(accel, tris, 0, N);
    return accel;
}

// Ray-AABB slab test using precomputed inverse direction.
static bool rayHitsAABB(
    const vector3df& orig, const vector3df& invDir, float maxDist,
    const vector3df& aabbMin, const vector3df& aabbMax)
{
    float tmin = 0.0f, tmax = maxDist;

    auto testSlab = [&](float o, float id, float lo, float hi)
    {
        float t0 = (lo - o) * id, t1 = (hi - o) * id;
        if (t0 > t1) std::swap(t0, t1);
        tmin = std::max(tmin, t0);
        tmax = std::min(tmax, t1);
    };
    testSlab(orig.X, invDir.X, aabbMin.X, aabbMax.X);
    testSlab(orig.Y, invDir.Y, aabbMin.Y, aabbMax.Y);
    testSlab(orig.Z, invDir.Z, aabbMin.Z, aabbMax.Z);
    return tmin <= tmax;
}

// ---------------------------------------------------------------------------
// Occluders — everything that blocks light, with alpha cut-outs
// ---------------------------------------------------------------------------

// A cut-out texture's alpha, copied to the CPU on the main thread so worker
// threads can test shadow-ray hits against it (leaf cards, grass).
struct AlphaMask
{
    uint32_t             width  = 0;
    uint32_t             height = 0;
    uint8_t              cutoff = 128;  // texels below this let light through
    std::vector<uint8_t> alpha;         // row 0 = top (Irrlicht UV v = 0)
};

// Per-triangle alpha lookup, parallel to Occluders::tris.
struct TriAlpha
{
    int       mask = -1;                // index into Occluders::masks; -1 = opaque
    vector2df uvA, uvB, uvC;            // diffuse UVs, only set when mask >= 0
};

struct LightmapBaker::Occluders
{
    std::vector<triangle3df> tris;
    std::vector<TriAlpha>    triAlpha;  // same size as tris
    std::vector<AlphaMask>   masks;
    BvhAccel                 bvh;       // build with buildBvh(tris) once collection is done

    // Collection-time cache (main thread): mask index per texture, -1 = opaque.
    std::unordered_map<const ITexture*, int> maskByTexture;
};

// True when the hit point (barycentrics u, v) lands on an opaque texel.
static bool alphaBlocks(const AlphaMask& m, const TriAlpha& ta, float u, float v)
{
    const float w = 1.0f - u - v;
    float x = ta.uvA.X * w + ta.uvB.X * u + ta.uvC.X * v;
    float y = ta.uvA.Y * w + ta.uvB.Y * u + ta.uvC.Y * v;
    x -= std::floor(x);   // repeat wrap, like the material samplers
    y -= std::floor(y);
    const uint32_t px = std::min(static_cast<uint32_t>(x * static_cast<float>(m.width)),  m.width  - 1);
    const uint32_t py = std::min(static_cast<uint32_t>(y * static_cast<float>(m.height)), m.height - 1);
    return m.alpha[static_cast<size_t>(py) * m.width + px] >= m.cutoff;
}

// Mask index for a material, or -1 when it is opaque. Only materials that
// render as cut-outs (ShaderMaterialManager::cutoutRef > 0) get one, and only
// when their texture really has texels below the cut-off: bark on the foliage
// shader is RGB and costs nothing. Main thread only (reads texture memory).
static int alphaMaskFor(LightmapBaker::Occluders& occ, const SMaterial& material)
{
    const float ref = ShaderMaterialManager::cutoutRef(material);
    ITexture*   tex = material.getTexture(0);
    if (ref <= 0.0f || !tex)
        return -1;

    auto cached = occ.maskByTexture.find(tex);
    if (cached != occ.maskByTexture.end())
        return cached->second;

    int index = -1;
    AlphaMask m;
    // 1024 is plenty for a shadow: a lightmap texel covers far more than one
    // texel of a leaf texture.
    if (FoliagePrep::readAlpha(tex, 1024, m.alpha, m.width, m.height) && !m.alpha.empty())
    {
        m.cutoff = static_cast<uint8_t>(core::clamp(ref * 255.0f + 0.5f, 1.0f, 255.0f));
        const uint8_t cutoff = m.cutoff;
        if (std::any_of(m.alpha.begin(), m.alpha.end(), [cutoff](uint8_t a) { return a < cutoff; }))
        {
            index = static_cast<int>(occ.masks.size());
            occ.masks.push_back(std::move(m));
        }
    }
    occ.maskByTexture[tex] = index;
    return index;
}

// Appends every triangle of `mesh` (transformed by worldT) as an occluder.
// `materialNode` supplies per-buffer materials — node materials are what is
// rendered (props can override textures); null falls back to the buffer's own.
static void appendOccluderMesh(
    LightmapBaker::Occluders& occ,
    IMesh*                    mesh,
    const matrix4&            worldT,
    ISceneNode*               materialNode)
{
    if (!mesh)
        return;

    for (u32 b = 0; b < mesh->getMeshBufferCount(); b++)
    {
        IMeshBuffer* buf = mesh->getMeshBuffer(b);
        const u32 indexCount = buf->getIndexCount();
        const SMaterial& mat = (materialNode && b < materialNode->getMaterialCount())
            ? materialNode->getMaterial(b) : buf->getMaterial();
        const int mask = alphaMaskFor(occ, mat);

        auto addTri = [&](u32 i0, u32 i1, u32 i2)
        {
            occ.tris.push_back({
                getVertexWorldPos(buf, i0, worldT),
                getVertexWorldPos(buf, i1, worldT),
                getVertexWorldPos(buf, i2, worldT) });
            TriAlpha ta;
            if (mask >= 0)
            {
                ta.mask = mask;
                ta.uvA  = buf->getTCoords(i0);
                ta.uvB  = buf->getTCoords(i1);
                ta.uvC  = buf->getTCoords(i2);
            }
            occ.triAlpha.push_back(ta);
        };

        if (buf->getIndexType() == EIT_16BIT)
        {
            const u16* idx = static_cast<const u16*>(buf->getIndices());
            for (u32 i = 0; i + 2 < indexCount; i += 3) addTri(idx[i], idx[i+1], idx[i+2]);
        }
        else
        {
            const u32* idx = reinterpret_cast<const u32*>(buf->getIndices());
            for (u32 i = 0; i + 2 < indexCount; i += 3) addTri(idx[i], idx[i+1], idx[i+2]);
        }
    }
}

// BVH traversal — returns true if any triangle occludes the path orig→light.
// A hit on a cut-out triangle only counts where its texture is opaque.
static bool rayHitsScene(
    const vector3df&                  orig,
    const vector3df&                  dir,
    float                             maxDist,
    const LightmapBaker::Occluders&   occ)
{
    const BvhAccel& accel = occ.bvh;
    if (accel.nodes.empty()) return false;

    const vector3df invDir(
        dir.X != 0.0f ? 1.0f / dir.X : 1e30f,
        dir.Y != 0.0f ? 1.0f / dir.Y : 1e30f,
        dir.Z != 0.0f ? 1.0f / dir.Z : 1e30f);

    int stack[64], top = 0;
    stack[top++] = 0; // root

    while (top > 0)
    {
        const BvhNode& node = accel.nodes[stack[--top]];

        if (!rayHitsAABB(orig, invDir, maxDist, node.aabbMin, node.aabbMax))
            continue;

        if (node.triCount > 0) // leaf
        {
            for (int i = 0; i < node.triCount; i++)
            {
                const int ti = accel.triIdx[node.triFirst + i];
                float u, v;
                if (!rayHitsTriangle(orig, dir, maxDist, occ.tris[ti], u, v))
                    continue;
                const TriAlpha& ta = occ.triAlpha[ti];
                if (ta.mask >= 0 && !alphaBlocks(occ.masks[ta.mask], ta, u, v))
                    continue;   // passed through a transparent texel
                return true;
            }
        }
        else // internal
        {
            stack[top++] = node.leftChild;
            stack[top++] = node.rightChild;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Phase 4: bake — direct lighting per texel
// ---------------------------------------------------------------------------
void LightmapBaker::bake(
    MeshLightmap&                              lightmap,
    const std::vector<BakeLight>&              lights,
    const Occluders&                           occluders,
    const BakeSettings&                        settings)
{
    const uint32_t texelCount = static_cast<uint32_t>(lightmap.texels.size());

    // Split texels evenly across hardware threads.
    // Each thread writes to a disjoint slice of lightmap.pixels (indices [begin*3, end*3))
    // and only reads occluders/lights — no locks needed. The BVH is built once
    // per bake by the caller, not once per lightmap.
    const uint32_t threadCount = g_bakePool
        ? g_bakePool->size()
        : std::max(1u, std::thread::hardware_concurrency());
    const uint32_t chunk       = (texelCount + threadCount - 1) / threadCount;

    auto bakeRange = [&](uint32_t begin, uint32_t end)
    {
        for (uint32_t i = begin; i < end; i++)
        {
            const MeshLightmap::Texel& texel = lightmap.texels[i];
            if (!texel.covered)
                continue;

            // Offset start point along normal to avoid self-intersection
            const vector3df rayOrigin = texel.worldPos + texel.worldNormal * settings.shadowBias;

            float accumR = 0.0f, accumG = 0.0f, accumB = 0.0f;

            for (const BakeLight& light : lights)
            {
                // Directional area light: uniform parallel rays, no distance falloff
                if (light.type == 2) // LT_AREA
                {
                    const vector3df L = -light.direction; // rays travel opposite to facing dir
                    const float NdotL = texel.worldNormal.dotProduct(L);
                    if (NdotL <= 0.0f)
                        continue;
                    if (rayHitsScene(rayOrigin, L, 1e6f, occluders))
                        continue;
                    accumR += light.color.r * NdotL;
                    accumG += light.color.g * NdotL;
                    accumB += light.color.b * NdotL;
                    continue;
                }

                const vector3df toLight = light.position - rayOrigin;
                const float     distSq  = toLight.getLengthSQ();
                const float     dist    = std::sqrt(distSq);

                // Outside light radius — skip
                const float radSq = light.radius * light.radius;
                if (distSq >= radSq)
                    continue;

                const vector3df L = toLight / dist; // normalised direction to light

                // N·L — back-face check
                const float NdotL = texel.worldNormal.dotProduct(L);
                if (NdotL <= 0.0f)
                    continue;

                // Spot-light cone check (type 1 = LT_SPOT)
                if (light.type == 1)
                {
                    const float cosOuter = std::cos(irr::core::DEGTORAD * light.outerCone);
                    const vector3df fromLight = -L;
                    if (fromLight.dotProduct(light.direction) < cosOuter)
                        continue;
                }

                if (rayHitsScene(rayOrigin, L, dist, occluders))
                    continue; // texel is in shadow for this light

                // Quadratic attenuation matching the dynamic shader
                const float atten = irr::core::clamp(1.0f - distSq / radSq, 0.0f, 1.0f);

                accumR += light.color.r * NdotL * atten;
                accumG += light.color.g * NdotL * atten;
                accumB += light.color.b * NdotL * atten;
            }

            lightmap.pixels[i * 3 + 0] = accumR;
            lightmap.pixels[i * 3 + 1] = accumG;
            lightmap.pixels[i * 3 + 2] = accumB;
            g_texelsDone.fetch_add(1, std::memory_order_relaxed);
        }
    };

    const uint32_t rangeCount = chunk > 0
        ? std::min(threadCount, (texelCount + chunk - 1) / chunk)
        : 0u;

    if (g_bakePool)
    {
        // Pool threads already exist for the whole bake: no std::thread is
        // created here, which used to cost ~16 creations per target.
        const std::function<void(size_t)> job = [&](size_t t)
        {
            const uint32_t begin = static_cast<uint32_t>(t) * chunk;
            bakeRange(begin, std::min(begin + chunk, texelCount));
        };
        g_bakePool->parallelFor(rangeCount, job);
    }
    else
    {
        std::vector<std::thread> threads;
        threads.reserve(rangeCount);
        for (uint32_t t = 0; t < rangeCount; t++)
        {
            const uint32_t begin = t * chunk;
            threads.emplace_back(bakeRange, begin, std::min(begin + chunk, texelCount));
        }
        for (auto& th : threads)
            th.join();
    }

    spdlog::debug("LightmapBaker::bake: {} texels, {} ranges, BVH {} nodes / {} tris",
                  texelCount, rangeCount, occluders.bvh.nodes.size(), occluders.tris.size());
}

// ---------------------------------------------------------------------------
// Phase 5c: applyLightmapUVsToNode
// Rebuilds the scene node's mesh as EVT_2TCOORDS so that the GPU receives
// the xatlas-generated UV2 in gl_MultiTexCoord1.  The original diffuse
// texture in slot 0 is preserved; the lightmap texture is set in slot 1.
// ---------------------------------------------------------------------------
void LightmapBaker::applyLightmapUVsToNode(
    const MeshLightmap&         lightmap,
    IAnimatedMeshSceneNode*     node)
{
    // Save existing materials so the diffuse texture survives setMesh().
    const u32 origMatCount = node->getMaterialCount();
    std::vector<video::SMaterial> savedMats(origMatCount);
    for (u32 m = 0; m < origMatCount; m++)
        savedMats[m] = node->getMaterial(m);

    // Build a new SMesh — one CMeshBuffer<S3DVertex2TCoords> per buffer.
    scene::SMesh* newMesh = new scene::SMesh();

    for (u32 bi = 0; bi < static_cast<u32>(lightmap.buffers.size()); ++bi)
    {
        const MeshLightmap::BufferData& bufData = lightmap.buffers[bi];
        auto* newBuf = new scene::CMeshBuffer<video::S3DVertex2TCoords>();
        newBuf->Vertices.reallocate(static_cast<u32>(bufData.vertices.size()));
        newBuf->Indices.reallocate(static_cast<u32>(bufData.indices.size()));

        // Preserve the original buffer material (diffuse texture, material type, etc.)
        // so that code reading buf->getMaterial().getTexture(0) still works after the bake.
        if (bi < origMatCount)
            newBuf->getMaterial() = savedMats[bi];

        for (const MeshLightmap::Vertex& v : bufData.vertices)
        {
            video::S3DVertex2TCoords vert;
            vert.Pos      = v.objPos;
            vert.Normal   = v.objNormal;
            vert.Color    = video::SColor(255, 255, 255, 255);
            vert.TCoords  = v.uv1;   // diffuse UV  → gl_MultiTexCoord0
            vert.TCoords2 = v.uv2;   // lightmap UV → gl_MultiTexCoord1
            newBuf->Vertices.push_back(vert);
        }

        for (uint32_t idx : bufData.indices)
        {
            // Warn and clamp if the mesh exceeds u16 range (>65535 verts).
            if (idx > 0xFFFF)
            {
                spdlog::warn("LightmapBaker::applyLightmapUVsToNode: index {} overflows u16, clamping", idx);
                idx = 0xFFFF;
            }
            newBuf->Indices.push_back(static_cast<u16>(idx));
        }

        newBuf->recalculateBoundingBox();
        newMesh->addMeshBuffer(newBuf);
        newBuf->drop();
    }

    newMesh->recalculateBoundingBox();

    auto* animMesh = new scene::SAnimatedMesh(newMesh);
    newMesh->drop();

    // Rebuilt mesh replaces the original (which had EHM_STATIC from RenderSystem);
    // re-apply the hint so lightmapped geometry also renders from GPU buffers.
    animMesh->setHardwareMappingHint(scene::EHM_STATIC);

    node->setMesh(animMesh);
    animMesh->drop();

    // Restore materials (setMesh may resize the material array).
    const u32 newMatCount = node->getMaterialCount();
    for (u32 m = 0; m < newMatCount && m < origMatCount; m++)
        node->getMaterial(m) = savedMats[m];

    // Apply lightmap to slot 1 on all materials.
    if (lightmap.texture)
    {
        for (u32 m = 0; m < node->getMaterialCount(); m++)
            node->getMaterial(m).setTexture(1, lightmap.texture);
    }
}

// ---------------------------------------------------------------------------
// BinWriter — simple byte-buffer builder used by collectLightmapFiles.
// Defined at file scope because MSVC (C2892) prohibits member templates on
// local classes (classes defined inside a function body).
// ---------------------------------------------------------------------------
struct BinWriter
{
    std::vector<uint8_t> data;

    void writeBytes(const void* src, size_t n)
    {
        const uint8_t* p = static_cast<const uint8_t*>(src);
        data.insert(data.end(), p, p + n);
    }

    template<class T>
    void write(T v) { writeBytes(&v, sizeof(v)); }
};

// ---------------------------------------------------------------------------
// collectLightmapFiles — gather all baked lightmap data into memory buffers
// ---------------------------------------------------------------------------
// LMSV binary format (uvmesh):
//   uint32 magic   = 0x4C4D5356
//   uint32 version = 1
//   uint32 bufferCount
//   per buffer:
//     uint32 vertexCount
//     uint32 indexCount
//     per vertex: float[3] objPos, float[3] objNormal, float[2] uv1, float[2] uv2
//     per index:  uint16
// ---------------------------------------------------------------------------
std::vector<LightmapBaker::LightmapFiles> LightmapBaker::collectLightmapFiles(
    IVideoDriver*       driver,
    const std::string&  tempDir)
{
    auto* world    = WorldManager::Get()->world();
    auto  entities = world->getEntities();

    std::vector<LightmapFiles> result;

    for (auto& ent : entities)
    {
        if (!ent.hasComponent<MeshComponent>() || !ent.hasComponent<DescriptorComponent>())
            continue;

        auto& mc = ent.getComponent<MeshComponent>();
        auto& dc = ent.getComponent<DescriptorComponent>();

        if (!mc.lightmap || !mc.lightmap->texture || !mc.node)
            continue;

        LightmapFiles lf;
        lf.id = dc.id;

        // --- PNG: write to a temp file via Irrlicht, read back as bytes ---
        {
            ITexture* tex = mc.lightmap->texture;
            // createImage(ITexture*, pos, size) extracts a CPU-side software image.
            IImage* img = driver->createImage(
                tex,
                core::position2di(0, 0),
                tex->getSize());

            if (img)
            {
                const std::string tmpPath =
                    tempDir + "/lightmap_" + std::to_string(dc.id) + "_tmp.png";

                driver->writeImageToFile(img, tmpPath.c_str());
                img->drop();

                std::ifstream ifs(tmpPath, std::ios::binary);
                if (ifs)
                {
                    lf.pngBytes.assign(
                        std::istreambuf_iterator<char>(ifs),
                        std::istreambuf_iterator<char>());
                }
                std::remove(tmpPath.c_str());
            }
        }

        // --- UVMesh: extract from the scene node's EVT_2TCOORDS mesh ---
        {
            IMesh* mesh = mc.node->getMesh()->getMesh(0);
            if (!mesh)
            {
                spdlog::warn("LightmapBaker::collectLightmapFiles: no mesh on node for '{}'", dc.name);
                continue;
            }

            const u32 bufCount = mesh->getMeshBufferCount();

            BinWriter bw;

            bw.write(static_cast<uint32_t>(0x4C4D5356)); // magic 'LMSV'
            bw.write(static_cast<uint32_t>(1));           // version
            bw.write(static_cast<uint32_t>(bufCount));

            for (u32 b = 0; b < bufCount; b++)
            {
                IMeshBuffer* mbuf = mesh->getMeshBuffer(b);
                const u32 vertCount  = mbuf->getVertexCount();
                const u32 indexCount = mbuf->getIndexCount();

                bw.write(static_cast<uint32_t>(vertCount));
                bw.write(static_cast<uint32_t>(indexCount));

                const S3DVertex2TCoords* verts =
                    static_cast<const S3DVertex2TCoords*>(mbuf->getVertices());

                for (u32 i = 0; i < vertCount; i++)
                {
                    bw.write(verts[i].Pos.X);      bw.write(verts[i].Pos.Y);      bw.write(verts[i].Pos.Z);
                    bw.write(verts[i].Normal.X);   bw.write(verts[i].Normal.Y);   bw.write(verts[i].Normal.Z);
                    bw.write(verts[i].TCoords.X);  bw.write(verts[i].TCoords.Y);
                    bw.write(verts[i].TCoords2.X); bw.write(verts[i].TCoords2.Y);
                }

                // applyLightmapUVsToNode always writes u16 indices
                const u16* indices = static_cast<const u16*>(mbuf->getIndices());
                for (u32 i = 0; i < indexCount; i++)
                    bw.write(static_cast<uint16_t>(indices[i]));
            }

            lf.uvmeshBytes = std::move(bw.data);
        }

        if (!lf.pngBytes.empty() && !lf.uvmeshBytes.empty())
        {
            spdlog::info("LightmapBaker::collectLightmapFiles: collected '{}' ({} PNG bytes, {} uvmesh bytes)",
                dc.name, lf.pngBytes.size(), lf.uvmeshBytes.size());
            result.push_back(std::move(lf));
        }
        else
        {
            spdlog::warn("LightmapBaker::collectLightmapFiles: skipping '{}' — PNG or uvmesh data empty", dc.name);
        }
    }

    return result;
}

// ---------------------------------------------------------------------------
// loadLightmaps — restore baked lightmaps from a mounted zip
// ---------------------------------------------------------------------------
void LightmapBaker::loadLightmaps(io::IFileSystem* fs, IVideoDriver* driver)
{
    auto* world    = WorldManager::Get()->world();
    auto  entities = world->getEntities();

    for (auto& ent : entities)
    {
        if (!ent.hasComponent<MeshComponent>() || !ent.hasComponent<DescriptorComponent>())
            continue;

        auto& dc = ent.getComponent<DescriptorComponent>();
        if (dc.type != ET_STATIC)
            continue;

        auto& mc = ent.getComponent<MeshComponent>();
        if (!mc.node)
            continue;

        const std::string uvmeshName = "lightmap_" + std::to_string(dc.id) + ".uvmesh";
        irr::io::IReadFile* uvFile = fs->createAndOpenFile(uvmeshName.c_str());
        if (!uvFile)
            continue; // no lightmap baked for this entity — skip silently

        // Read binary blob
        std::vector<uint8_t> uvData(static_cast<size_t>(uvFile->getSize()));
        uvFile->read(uvData.data(), static_cast<u32>(uvData.size()));
        uvFile->drop();

        // ---- Parse LMSV binary ----
        const uint8_t* ptr = uvData.data();
        const uint8_t* end = ptr + uvData.size();

        auto readU32 = [&]() -> uint32_t { uint32_t v; memcpy(&v, ptr, 4); ptr += 4; return v; };
        auto readU16 = [&]() -> uint16_t { uint16_t v; memcpy(&v, ptr, 2); ptr += 2; return v; };
        auto readF32 = [&]() -> float    { float    v; memcpy(&v, ptr, 4); ptr += 4; return v; };

        const uint32_t magic = readU32();
        if (magic != 0x4C4D5356)
        {
            spdlog::warn("LightmapBaker::loadLightmaps: bad magic in '{}', skipping", uvmeshName);
            continue;
        }
        /*version =*/ readU32();
        const uint32_t bufCount = readU32();

        MeshLightmap* lm = new MeshLightmap();
        lm->buffers.resize(bufCount);

        for (uint32_t b = 0; b < bufCount && ptr < end; b++)
        {
            const uint32_t vertCount  = readU32();
            const uint32_t indexCount = readU32();

            lm->buffers[b].vertices.resize(vertCount);
            lm->buffers[b].indices.resize(indexCount);

            for (uint32_t vi = 0; vi < vertCount && ptr < end; vi++)
            {
                MeshLightmap::Vertex& v = lm->buffers[b].vertices[vi];
                v.objPos.X    = readF32(); v.objPos.Y    = readF32(); v.objPos.Z    = readF32();
                v.objNormal.X = readF32(); v.objNormal.Y = readF32(); v.objNormal.Z = readF32();
                v.uv1.X = readF32(); v.uv1.Y = readF32();
                v.uv2.X = readF32(); v.uv2.Y = readF32();
            }
            for (uint32_t ii = 0; ii < indexCount && ptr < end; ii++)
                lm->buffers[b].indices[ii] = readU16();
        }

        // Load the PNG texture — driver->getTexture goes through the mounted zip
        const std::string pngName = "lightmap_" + std::to_string(dc.id) + ".png";
        lm->texture = driver->getTexture(pngName.c_str());
        if (!lm->texture)
        {
            spdlog::warn("LightmapBaker::loadLightmaps: texture '{}' not found in archive", pngName);
            delete lm;
            continue;
        }
        lm->width  = lm->texture->getSize().Width;
        lm->height = lm->texture->getSize().Height;

        // Remove any existing lightmap on this entity (re-load scenario)
        if (mc.lightmap)
        {
            if (mc.lightmap->texture)
            {
                for (u32 m = 0; m < mc.node->getMaterialCount(); m++)
                    if (mc.node->getMaterial(m).TextureLayer[1].Texture == mc.lightmap->texture)
                        mc.node->getMaterial(m).setTexture(1, nullptr);
                driver->removeTexture(mc.lightmap->texture);
            }
            delete mc.lightmap;
        }
        mc.lightmap = lm;

        // Rebuild the scene node with EVT_2TCOORDS and apply the lightmap texture
        applyLightmapUVsToNode(*mc.lightmap, mc.node);

        // Free the CPU-side vertex data — it has been uploaded to the GPU mesh
        { std::vector<MeshLightmap::BufferData>().swap(mc.lightmap->buffers); }

        spdlog::info("LightmapBaker::loadLightmaps: applied lightmap to '{}'", dc.name);
    }
}

// ---------------------------------------------------------------------------
// Async bake state
// ---------------------------------------------------------------------------
namespace {

struct PendingUpload
{
    MeshComponent* mc = nullptr;       // entity target (null for brush chunks / props)
    MeshLightmap*  lightmap = nullptr; // owned; transferred to the target on the main thread.
                                       // Null for a brush chunk that baked black: clear its lightmap.
    std::string    texName;

    // Brush-chunk target: resolved by key at upload time; discarded when the
    // chunk was recompiled (revision mismatch) or destroyed mid-bake.
    bool     isBrushChunk = false;
    irr::s64 chunkKey = 0;
    irr::u32 chunkRevision = 0;

    // Prop target: resolved by id at upload time. propMesh is the mesh that was
    // baked — grabbed on the main thread before the bake and dropped there by
    // flushPendingUploads(). The result is discarded when the prop was removed
    // or no longer uses that mesh. lightmap is null when the unwrap failed; the
    // entry then exists only so the mesh gets dropped on the main thread.
    bool           isProp   = false;
    uint32_t       propId   = 0;
    IAnimatedMesh* propMesh = nullptr;
};

std::atomic<bool>          g_baking{false};
std::mutex                 g_uploadMutex;
std::vector<PendingUpload> g_pendingUploads;

// CSG brush chunks block light like any other static geometry. Chunk verts
// are world-space, so no transform is applied.
void appendBrushChunkOccluders(LightmapBaker::Occluders& occ)
{
    if (!BrushManager::Get())
        return;

    const matrix4 identity;
    for (auto* node : BrushManager::Get()->getOccluderNodes())
    {
        IAnimatedMesh* animMesh = node->getMesh();
        if (!animMesh)
            continue;
        appendOccluderMesh(occ, animMesh->getMesh(0), identity, node);
    }
}

// Unbinds a lightmap from the node's slot 1, removes its texture from the
// driver (addTexture never replaces, so an orphan would leak) and frees it.
void releaseLightmap(MeshLightmap*& lightmap, IAnimatedMeshSceneNode* node, IVideoDriver* driver)
{
    if (!lightmap)
        return;
    if (lightmap->texture)
    {
        if (node)
            for (u32 m = 0; m < node->getMaterialCount(); m++)
                if (node->getMaterial(m).TextureLayer[1].Texture == lightmap->texture)
                    node->getMaterial(m).setTexture(1, nullptr);
        driver->removeTexture(lightmap->texture);
    }
    delete lightmap;
    lightmap = nullptr;
}

// The CPU-side intermediates are dead once the lightmap is on the GPU and the
// node rebuilt (~3 MB per target).
void freeBakeIntermediates(MeshLightmap& lightmap)
{
    { std::vector<MeshLightmap::BufferData>().swap(lightmap.buffers); }
    { std::vector<MeshLightmap::Texel>().swap(lightmap.texels); }
    { std::vector<float>().swap(lightmap.pixels); }
}

} // namespace

float LightmapBaker::getBakeProgress()
{
    const int total = g_texelsTotal.load(std::memory_order_relaxed);
    return total > 0 ? static_cast<float>(g_texelsDone.load(std::memory_order_relaxed)) / static_cast<float>(total) : 0.0f;
}

void LightmapBaker::clearAllLightmaps(IVideoDriver* driver)
{
    if (isBaking() || hasPendingUploads())
    {
        spdlog::warn("LightmapBaker::clearAllLightmaps: a bake is in progress, ignoring");
        return;
    }

    size_t entities = 0, props = 0, chunks = 0;

    for (auto& ent : WorldManager::Get()->world()->getEntities())
    {
        if (!ent.hasComponent<MeshComponent>())
            continue;
        auto& mc = ent.getComponent<MeshComponent>();
        if (!mc.lightmap)
            continue;
        releaseLightmap(mc.lightmap, mc.node, driver);
        ++entities;
    }

    if (PropManager::Get())
    {
        for (const auto& p : PropManager::Get()->getAllProps())
        {
            StaticProp* prop = PropManager::Get()->getProp(p.id);
            if (!prop || !prop->lightmap)
                continue;
            releaseLightmap(prop->lightmap, prop->node, driver);
            ++props;
        }
    }

    if (BrushManager::Get())
        chunks = BrushManager::Get()->clearAllChunkLightmaps();

    spdlog::info("LightmapBaker::clearAllLightmaps: cleared {} entity, {} prop and {} brush chunk lightmap(s)",
                 entities, props, chunks);
}

bool LightmapBaker::isBaking()          { return g_baking.load(); }
bool LightmapBaker::hasPendingUploads() { std::lock_guard<std::mutex> lk(g_uploadMutex); return !g_pendingUploads.empty(); }

void LightmapBaker::flushPendingUploads(IVideoDriver* driver)
{
    std::vector<PendingUpload> batch;
    {
        std::lock_guard<std::mutex> lk(g_uploadMutex);
        batch = std::move(g_pendingUploads);
    }

    for (auto& upload : batch)
    {
        // ---- prop target ----
        if (upload.isProp)
        {
            StaticProp* prop = PropManager::Get() ? PropManager::Get()->getProp(upload.propId) : nullptr;
            const bool valid = upload.lightmap && prop && prop->node && prop->trimesh == upload.propMesh;
            if (upload.propMesh)
                upload.propMesh->drop();
            if (!valid)
            {
                delete upload.lightmap;
                continue;
            }

            releaseLightmap(prop->lightmap, prop->node, driver);
            prop->lightmap = upload.lightmap;

            uploadLightmap(driver, *prop->lightmap, upload.texName);
            applyLightmapUVsToNode(*prop->lightmap, prop->node);
            freeBakeIntermediates(*prop->lightmap);
            continue;
        }

        // ---- brush chunk target ----
        if (upload.isBrushChunk)
        {
            BrushChunk* chunk = BrushManager::Get()
                ? BrushManager::Get()->getChunkByKey(upload.chunkKey) : nullptr;

            // Discard stale results: chunk destroyed or recompiled mid-bake
            if (!chunk || !chunk->node || chunk->revision != upload.chunkRevision)
            {
                delete upload.lightmap;
                continue;
            }

            BrushManager::Get()->clearChunkLightmap(*chunk);

            // Null = baked black: the chunk keeps no lightmap at all
            if (!upload.lightmap)
                continue;

            chunk->lightmap = upload.lightmap;

            uploadLightmap(driver, *chunk->lightmap, upload.texName);
            applyLightmapUVsToNode(*chunk->lightmap, chunk->node);
            freeBakeIntermediates(*chunk->lightmap);
            continue;
        }

        // ---- entity target ----
        MeshComponent* mc = upload.mc;
        releaseLightmap(mc->lightmap, mc->node, driver);
        mc->lightmap = upload.lightmap;

        // GPU upload + scene node rebuild (must be main thread)
        uploadLightmap(driver, *mc->lightmap, upload.texName);
        applyLightmapUVsToNode(*mc->lightmap, mc->node);
        freeBakeIntermediates(*mc->lightmap);
    }
}

void LightmapBaker::bakeSceneAsync(const BakeSettings& settings)
{
    if (g_baking.load())
    {
        spdlog::warn("LightmapBaker::bakeSceneAsync: bake already in progress, ignoring");
        return;
    }

    auto* world    = WorldManager::Get()->world();
    auto  entities = world->getEntities();

    // A prop baked before animated meshes were excluded still holds that
    // lightmap, and collectPropLightmapFiles() would keep writing it into every
    // save. Nothing below will ever replace it (the prop is no longer a bake
    // target), so drop it here, while the GL context and the main thread are
    // both ours. loadPropLightmaps() ignores such a file anyway; this only
    // stops it being saved again.
    if (PropManager::Get() && RenderManager::Get())
    {
        if (IVideoDriver* propDriver = RenderManager::Get()->driver())
            for (auto& prop : PropManager::Get()->props())
                if (prop.lightmap && meshIsAnimated(prop.trimesh))
                {
                    spdlog::info("LightmapBaker::bakeSceneAsync: dropping stale lightmap on animated "
                                 "prop {} ('{}')", prop.id, prop.mesh);
                    releaseLightmap(prop.lightmap, prop.node, propDriver);
                }
    }

    // ------------------------------------------------------------------
    // Collect everything we need from the main thread before launching.
    // This avoids any concurrent access to Irrlicht scene objects — and the
    // alpha masks read texture memory, which needs the GL context.
    // ------------------------------------------------------------------

    // Occluders: ET_STATIC entities, castShadows props, brush chunks.
    // Animated meshes are skipped throughout - see meshIsAnimated().
    Occluders occluders;
    size_t animatedSkipped = 0;
    for (auto& ent : entities)
    {
        if (!ent.hasComponent<MeshComponent>() || !ent.hasComponent<TransformComponent>() || !ent.hasComponent<DescriptorComponent>())
            continue;
        if (ent.getComponent<DescriptorComponent>().type != ET_STATIC) continue;
        auto& mc = ent.getComponent<MeshComponent>();
        if (!mc.trimesh || !mc.node) continue;
        if (meshIsAnimated(mc.trimesh)) { ++animatedSkipped; continue; }
        appendOccluderMesh(occluders, mc.trimesh->getMesh(0), mc.node->getAbsoluteTransformation(), mc.node);
    }

    // Props block light even when they are not baked themselves. Hidden props
    // (vegetation culled by distance) still count — the bake is view-independent.
    size_t propCasters = 0;
    if (PropManager::Get())
    {
        for (const auto& prop : PropManager::Get()->getAllProps())
        {
            if (!prop.castShadows || !prop.trimesh || !prop.node) continue;
            if (meshIsAnimated(prop.trimesh)) { ++animatedSkipped; continue; }
            appendOccluderMesh(occluders, prop.trimesh->getMesh(0),
                               prop.node->getAbsoluteTransformation(), prop.node);
            ++propCasters;
        }
    }

    appendBrushChunkOccluders(occluders);
    occluders.maskByTexture.clear();   // texture pointers mean nothing on the worker

    // Static lights
    std::vector<BakeLight> lights;
    for (auto& ent : entities)
    {
        if (!ent.hasComponent<LightComponent>() || !ent.hasComponent<TransformComponent>()) continue;
        auto& lc = ent.getComponent<LightComponent>();
        if (lc.mode != LM_STATIC || !lc.visible) continue;
        auto& tc = ent.getComponent<TransformComponent>();
        if (!tc.node) continue;
        BakeLight bl;
        bl.position  = tc.node->getAbsolutePosition() + lc.offset;
        bl.color     = lc.color_diffuse;
        bl.radius    = lc.radius;
        bl.type      = static_cast<int>(lc.type);
        bl.outerCone = lc.outerCone;
        if (lc.type == LT_SPOT || lc.type == LT_AREA) {
            // Local +Z is forward, exactly as every real-time consumer derives it
            // (CLightSceneNode::render, ClusteredLightManager, the shadow pass) and
            // as the yellow _primitive_pointer debug stick is drawn. This used to
            // take local -Z, so a baked spot or area light shone the opposite way
            // from its own editor arrow and from the same light in LM_DYNAMIC.
            // Static spot/area lights authored against the old sign need turning
            // 180 degrees and re-baking.
            vector3df dir(0.0f, 0.0f, 1.0f);
            tc.node->getAbsoluteTransformation().rotateVect(dir);
            bl.direction = dir.normalize();
        }
        lights.push_back(bl);
    }

    // Entities to bake — capture pointers and world transforms
    struct EntityToBake { MeshComponent* mc; matrix4 worldTransform; std::string texName; };
    std::vector<EntityToBake> toBake;
    for (auto& ent : entities)
    {
        if (!ent.hasComponent<MeshComponent>() || !ent.hasComponent<TransformComponent>()) continue;
        auto& dc = ent.getComponent<DescriptorComponent>();
        if (dc.type != ET_STATIC) continue;
        auto& mc = ent.getComponent<MeshComponent>();
        if (!mc.trimesh || !mc.node) continue;
        if (meshIsAnimated(mc.trimesh)) continue;   // counted with the occluders above
        auto& tc = ent.getComponent<TransformComponent>();
        if (!tc.node) continue;
        toBake.push_back({ &mc, tc.node->getAbsoluteTransformation(),
                           "lightmap_" + std::to_string(dc.id) });
    }

    // Brush chunks to bake — chunk verts are world-space (identity transform).
    // The mesh is grab()bed so a mid-bake recompile can't free it under the
    // worker thread; stale results are discarded by the revision check.
    struct ChunkToBake
    {
        irr::s64 key;
        irr::u32 revision;
        IAnimatedMesh* mesh;    // grabbed; dropped by the worker after unwrap
        std::string texName;
    };
    // A chunk no static light can reach would bake solid black, which the
    // shader treats exactly like no lightmap (it ADDS the lightmap to ambient)
    // while still costing a full atlas to save, load and hold on the GPU. So
    // such chunks are skipped, and any lightmap left from an earlier bake is
    // dropped, since that bake's lights no longer reach them either. Area
    // lights are directional with no range, so they reach everything. The
    // spot cone is ignored here: this test only has to be conservative, and
    // the post-bake black check below catches what it lets through.
    auto chunkReachedByLight = [&lights](const aabbox3df& box)
    {
        for (const BakeLight& l : lights)
        {
            if (l.type == 2) // LT_AREA
                return true;
            const vector3df p = l.position;
            const vector3df c(
                irr::core::clamp(p.X, box.MinEdge.X, box.MaxEdge.X),
                irr::core::clamp(p.Y, box.MinEdge.Y, box.MaxEdge.Y),
                irr::core::clamp(p.Z, box.MinEdge.Z, box.MaxEdge.Z));
            if (p.getDistanceFromSQ(c) < l.radius * l.radius)
                return true;
        }
        return false;
    };

    std::vector<ChunkToBake> chunksToBake;
    size_t chunksUnlit = 0;
    if (BrushManager::Get())
    {
        for (const auto& target : BrushManager::Get()->getBakeTargets())
        {
            if (!chunkReachedByLight(target.node->getTransformedBoundingBox()))
            {
                if (BrushChunk* chunk = BrushManager::Get()->getChunkByKey(target.chunkKey))
                    BrushManager::Get()->clearChunkLightmap(*chunk);
                ++chunksUnlit;
                continue;
            }

            IAnimatedMesh* animMesh = target.node->getMesh();
            if (!animMesh)
                continue;
            animMesh->grab();
            chunksToBake.push_back({ target.chunkKey, target.revision, animMesh,
                "brush_lightmap_" + std::to_string(static_cast<long long>(target.chunkKey)) });
        }
    }

    // Props to bake (receivesLightmap). Addressed by id, never by pointer: the
    // prop vector may reallocate while the worker runs. The mesh is grabbed so
    // it outlives the bake; flushPendingUploads() drops it on the main thread.
    struct PropToBake
    {
        uint32_t       id;
        IAnimatedMesh* mesh;    // grabbed
        matrix4        worldTransform;
        std::string    texName;
    };
    std::vector<PropToBake> propsToBake;
    if (PropManager::Get())
    {
        for (auto& target : PropManager::Get()->getBakeTargets())
        {
            StaticProp* prop = target.prop;
            if (!prop || !prop->trimesh || !prop->node) continue;
            prop->trimesh->grab();
            propsToBake.push_back({ prop->id, prop->trimesh, target.worldTransform,
                                    "prop_lightmap_" + std::to_string(prop->id) });
        }
    }

    // Reset progress — texel totals are filled after Phase 1 in the background thread
    g_texelsDone  = 0;
    g_texelsTotal = 0;
    g_baking      = true;
    { std::lock_guard<std::mutex> lk(g_uploadMutex); g_pendingUploads.clear(); }

    spdlog::info("LightmapBaker::bakeSceneAsync: {} entities + {} props + {} brush chunks to bake; "
                 "{} occluder tris (incl. {} shadow-casting props), {} alpha mask(s), {} lights",
                 toBake.size(), propsToBake.size(), chunksToBake.size(),
                 occluders.tris.size(), propCasters, occluders.masks.size(), lights.size());

    if (animatedSkipped > 0)
        spdlog::info("LightmapBaker::bakeSceneAsync: skipped {} animated mesh(es) - neither baked "
                     "nor used as occluders; they take dynamic light instead", animatedSkipped);

    if (chunksUnlit > 0)
        spdlog::info("LightmapBaker::bakeSceneAsync: skipped {} brush chunk(s) no static light reaches",
                     chunksUnlit);
    if (lights.empty())
        spdlog::warn("LightmapBaker::bakeSceneAsync: no STATIC lights in the scene; only lights "
                     "set to Static are baked, so every lightmap would be black");

    // ------------------------------------------------------------------
    // Background thread: all CPU work only
    // ------------------------------------------------------------------
    std::thread([settings,
                 occluders      = std::move(occluders),
                 lights         = std::move(lights),
                 toBake         = std::move(toBake),
                 chunksToBake   = std::move(chunksToBake),
                 propsToBake    = std::move(propsToBake)]() mutable
    {
        using Clock = std::chrono::steady_clock;
        const auto tStart = Clock::now();
        auto msSince = [](Clock::time_point t)
        {
            return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
        };

        // One pool of workers for this whole bake: phase 1 runs its targets on
        // it, and bake() splits each target's texels across it.
        BakeThreadPool pool(std::max(1u, std::thread::hardware_concurrency()));
        g_bakePool = &pool;

        // Phase 0: one BVH over every occluder, shared by all targets.
        occluders.bvh = buildBvh(occluders.tris);
        const double msPhase0 = msSince(tStart);

        // Phase 1: unwrap + rasterize every target to discover total covered
        // texels. The targets share nothing but the read-only source meshes
        // (grabbed on the main thread), so they run on the pool. A failed
        // unwrap leaves a null slot, compacted out below.
        const auto tPhase1 = Clock::now();
        std::atomic<long long> totalCovered{0};
        std::atomic<long long> totalAtlasTexels{0};

        auto unwrapOne = [&](IAnimatedMesh* mesh, const matrix4& world,
                             const std::string& texName) -> MeshLightmap*
        {
            auto* lm = new MeshLightmap();
            if (!unwrapMesh(mesh, world, settings, *lm))
            {
                spdlog::warn("LightmapBaker: unwrapMesh failed for '{}', skipping", texName);
                delete lm;
                return nullptr;
            }
            rasterizeTexels(*lm);
            long long covered = 0;
            for (const auto& t : lm->texels)
                if (t.covered) ++covered;
            totalCovered.fetch_add(covered, std::memory_order_relaxed);
            totalAtlasTexels.fetch_add(static_cast<long long>(lm->texels.size()),
                                       std::memory_order_relaxed);
            return lm;
        };

        struct ReadyEntity { MeshComponent* mc; MeshLightmap* lm; std::string texName; };
        std::vector<ReadyEntity> ready(toBake.size());
        {
            const std::function<void(size_t)> job = [&](size_t i)
            {
                const auto& ed = toBake[i];
                ready[i] = { ed.mc, unwrapOne(ed.mc->trimesh, ed.worldTransform, ed.texName),
                             ed.texName };
            };
            pool.parallelFor(ready.size(), job);
        }
        ready.erase(std::remove_if(ready.begin(), ready.end(),
                                   [](const ReadyEntity& r) { return r.lm == nullptr; }),
                    ready.end());

        // Phase 1b: unwrap + rasterize brush chunks (identity transform —
        // chunk verts are world-space).
        struct ReadyChunk { irr::s64 key; irr::u32 revision; MeshLightmap* lm; std::string texName; };
        std::vector<ReadyChunk> readyChunks(chunksToBake.size());

        {
            const matrix4 identity;
            const std::function<void(size_t)> job = [&](size_t i)
            {
                const auto& cd = chunksToBake[i];
                MeshLightmap* lm = unwrapOne(cd.mesh, identity, cd.texName);
                cd.mesh->drop();
                readyChunks[i] = { cd.key, cd.revision, lm, cd.texName };
            };
            pool.parallelFor(readyChunks.size(), job);
        }
        readyChunks.erase(std::remove_if(readyChunks.begin(), readyChunks.end(),
                                         [](const ReadyChunk& r) { return r.lm == nullptr; }),
                          readyChunks.end());

        // Phase 1c: unwrap + rasterize props. A failed unwrap still queues an
        // (empty) upload so the grabbed mesh is dropped on the main thread.
        struct ReadyProp { uint32_t id; IAnimatedMesh* mesh; MeshLightmap* lm; std::string texName; };
        std::vector<ReadyProp> readyProps(propsToBake.size());

        {
            const std::function<void(size_t)> job = [&](size_t i)
            {
                const auto& pd = propsToBake[i];
                MeshLightmap* lm = unwrapOne(pd.mesh, pd.worldTransform, pd.texName);
                if (!lm)
                {
                    PendingUpload up;
                    up.isProp   = true;
                    up.propId   = pd.id;
                    up.propMesh = pd.mesh;
                    std::lock_guard<std::mutex> lk(g_uploadMutex);
                    g_pendingUploads.push_back(std::move(up));
                }
                readyProps[i] = { pd.id, pd.mesh, lm, pd.texName };
            };
            pool.parallelFor(readyProps.size(), job);
        }
        readyProps.erase(std::remove_if(readyProps.begin(), readyProps.end(),
                                        [](const ReadyProp& r) { return r.lm == nullptr; }),
                         readyProps.end());

        const double msPhase1 = msSince(tPhase1);
        spdlog::info("LightmapBaker: phase 0 (BVH) {:.0f} ms, phase 1 (unwrap + rasterize) "
                     "{:.0f} ms on {} threads: {} targets, {} atlas texels, {} covered",
                     msPhase0, msPhase1, pool.size(),
                     ready.size() + readyChunks.size() + readyProps.size(),
                     totalAtlasTexels.load(), totalCovered.load());

        // Now we know total work; reset per-texel counters before baking.
        const auto tPhase2 = Clock::now();
        g_texelsDone.store(0, std::memory_order_relaxed);
        g_texelsTotal.store(static_cast<int>(totalCovered.load()), std::memory_order_relaxed);

        // Phase 2: bake (increments g_texelsDone per covered texel) + dilate + queue.
        for (auto& r : ready)
        {
            spdlog::info("LightmapBaker: baking '{}'...", r.texName);
            bake(*r.lm, lights, occluders, settings);
            blurLightmap(*r.lm, settings.blurRadius);
            dilate(*r.lm, settings.dilationPasses);
            // texels are dead here - bake, blur and dilate are the only
            // readers, and uploadLightmap takes pixels alone. They are 32 B a
            // texel against pixels' 12, and every baked target sits in the
            // upload queue until the main thread drains it a few frames later,
            // so holding them is what made a large Res run the machine out of
            // memory.
            { std::vector<MeshLightmap::Texel>().swap(r.lm->texels); }

            {
                std::lock_guard<std::mutex> lk(g_uploadMutex);
                PendingUpload up;
                up.mc = r.mc;
                up.lightmap = r.lm;
                up.texName = r.texName;
                g_pendingUploads.push_back(std::move(up));
            }
        }

        for (auto& r : readyChunks)
        {
            spdlog::info("LightmapBaker: baking '{}'...", r.texName);
            bake(*r.lm, lights, occluders, settings);
            blurLightmap(*r.lm, settings.blurRadius);
            dilate(*r.lm, settings.dilationPasses);
            // texels are dead here - bake, blur and dilate are the only
            // readers, and uploadLightmap takes pixels alone. They are 32 B a
            // texel against pixels' 12, and every baked target sits in the
            // upload queue until the main thread drains it a few frames later,
            // so holding them is what made a large Res run the machine out of
            // memory.
            { std::vector<MeshLightmap::Texel>().swap(r.lm->texels); }

            // In range of a light but fully shadowed: a peak below 1/255 in
            // LINEAR terms is invisible against any albedo, so the result is the
            // same as no lightmap. Send a null upload, which clears the chunk's
            // old lightmap on the main thread. (The threshold stays linear on
            // purpose -- uploadLightmap now sRGB-encodes, which would lift such
            // a texel to a nonzero byte, but it still decodes to nothing.)
            float peak = 0.0f;
            for (float v : r.lm->pixels)
                peak = std::max(peak, v);
            if (peak * 255.0f < 1.0f)
            {
                spdlog::info("LightmapBaker: '{}' baked black (no static light reaches it), not kept",
                             r.texName);
                delete r.lm;
                r.lm = nullptr;
            }

            {
                std::lock_guard<std::mutex> lk(g_uploadMutex);
                PendingUpload up;
                up.lightmap = r.lm;
                up.texName = r.texName;
                up.isBrushChunk = true;
                up.chunkKey = r.key;
                up.chunkRevision = r.revision;
                g_pendingUploads.push_back(std::move(up));
            }
        }

        for (auto& r : readyProps)
        {
            spdlog::info("LightmapBaker: baking '{}'...", r.texName);
            bake(*r.lm, lights, occluders, settings);
            blurLightmap(*r.lm, settings.blurRadius);
            dilate(*r.lm, settings.dilationPasses);
            // texels are dead here - bake, blur and dilate are the only
            // readers, and uploadLightmap takes pixels alone. They are 32 B a
            // texel against pixels' 12, and every baked target sits in the
            // upload queue until the main thread drains it a few frames later,
            // so holding them is what made a large Res run the machine out of
            // memory.
            { std::vector<MeshLightmap::Texel>().swap(r.lm->texels); }

            {
                std::lock_guard<std::mutex> lk(g_uploadMutex);
                PendingUpload up;
                up.lightmap = r.lm;
                up.texName  = r.texName;
                up.isProp   = true;
                up.propId   = r.id;
                up.propMesh = r.mesh;
                g_pendingUploads.push_back(std::move(up));
            }
        }

        const double msPhase2 = msSince(tPhase2);

        // Cleared before `pool` goes out of scope (which joins its workers),
        // so bake() can never see a dangling pointer.
        g_bakePool = nullptr;

        g_baking = false;
        spdlog::info("LightmapBaker::bakeSceneAsync: CPU bake complete in {:.2f} s "
                     "(phase 0 {:.0f} ms, phase 1 {:.0f} ms, phase 2 {:.0f} ms); "
                     "{} covered texels, {} shadow rays",
                     msSince(tStart) / 1000.0, msPhase0, msPhase1, msPhase2,
                     totalCovered.load(), totalCovered.load() * (long long)lights.size());
    }).detach();
}
