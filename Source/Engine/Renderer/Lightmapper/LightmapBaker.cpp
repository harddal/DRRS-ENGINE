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
#include "Engine/Engine.h"
#include "Engine/World/WorldManager.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Engine/World/Components/LightComponent.h"
#include "Engine/World/Components/TransformComponent.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/FoliagePrep.h"
#include "Engine/Prop/PropManager.h"
#include "Engine/Brush/BrushManager.h"
#include "Game/Components/MarkerComponent.h"

#include "irrlicht.h"

#undef min
#undef max
#include "BakeTracer.h"
#include "ReflectionProbes.h"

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
static std::atomic<long long> g_samplesTraced{0};

// Progress a texel is worth in bakeIndirect() against 1 in bake(). Only the
// progress bar cares; the indirect pass is the slower of the two.
static const int kIndirectProgressWeight = 3;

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
// thread (one bake at a time - g_baking guards it). Null outside a bake.
static BakeThreadPool* g_bakePool = nullptr;

// Runs fn(0..count-1) on the bake's pool, or right here when there is none.
// Never call it from inside itself (see BakeThreadPool).
static void runParallel(size_t count, const std::function<void(size_t)>& fn)
{
    if (g_bakePool)
        g_bakePool->parallelFor(count, fn);
    else
        for (size_t i = 0; i < count; ++i)
            fn(i);
}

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
    // The light direction is stored at half resolution on dense maps, so charts
    // have to stand twice as far apart there (see encode()).
    packOptions.padding  = std::max(settings.padding, settings.texelDensity >= 16.0f ? 4u : 2u);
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

    // Texel storage only: bake() allocates the pixels, one target at a time.
    const uint32_t texelCount = outLightmap.width * outLightmap.height;
    outLightmap.texels.resize(texelCount);

    outLightmap.worldToObject = worldTransform;
    outLightmap.worldToObject.makeInverse();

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
                        texel.filled      = true;
                    }
                }
            }
        }
    }

    // Count for diagnostics
    uint32_t coveredCount = 0;
    for (const auto& tx : lightmap.texels)
        if (tx.covered) ++coveredCount;

    // Real texels per metre. Not the density that was asked for: xatlas packs in
    // OBJECT units, so a scaled prop differs from it, and so does any mesh the
    // Res cap made coarser.
    double area = 0.0;
    for (const auto& buf : lightmap.buffers)
        for (size_t i = 0; i + 2 < buf.indices.size(); i += 3)
        {
            const vector3df& a = buf.vertices[buf.indices[i]].worldPos;
            area += 0.5 * (buf.vertices[buf.indices[i + 1]].worldPos - a)
                .crossProduct(buf.vertices[buf.indices[i + 2]].worldPos - a).getLength();
        }
    lightmap.worldDensity = area > 1e-9 ? static_cast<float>(std::sqrt(coveredCount / area)) : 1.0f;

    spdlog::info("LightmapBaker: rasterized {} / {} texels covered ({:.1f}%)",
                 coveredCount, lightmap.texels.size(),
                 100.0f * coveredCount / std::max<uint32_t>(1, static_cast<uint32_t>(lightmap.texels.size())));
}

// ---------------------------------------------------------------------------
// Phase 4b: blurLightmap — separable Gaussian blur over covered texels.
// Smooths shadow edges in texel space without touching seam/uncovered texels,
// so dilation still fills chart borders cleanly afterwards. Runs on the direct
// light only: every channel is a linear sum, so blurring them alike keeps the
// stored direction consistent with the stored light.
// ---------------------------------------------------------------------------
void LightmapBaker::blurLightmap(MeshLightmap& lightmap, uint32_t radius)
{
    if (radius == 0) return;

    const int W = static_cast<int>(lightmap.width);
    const int H = static_cast<int>(lightmap.height);
    const int C = MeshLightmap::kChannels;

    // 1-D Gaussian kernel of size (2*radius+1).
    const int r     = static_cast<int>(radius);
    const int kSize = r * 2 + 1;
    std::vector<float> kernel(kSize);
    const float sigma = static_cast<float>(radius) * 0.5f;
    for (int k = 0; k < kSize; k++)
    {
        const float d = static_cast<float>(k - r);
        kernel[k] = std::exp(-d * d / (2.0f * sigma * sigma));
    }

    std::vector<float> temp(lightmap.pixels.size(), 0.0f);

    auto pass = [&](const std::vector<float>& src, std::vector<float>& dst, bool horizontal)
    {
        const std::function<void(size_t)> row = [&](size_t yy)
        {
            const int y = static_cast<int>(yy);
            for (int x = 0; x < W; x++)
            {
                const size_t at = static_cast<size_t>(y) * W + x;
                if (!lightmap.texels[at].covered) continue;
                float sum[MeshLightmap::kChannels] = {};
                float wTotal = 0.0f;
                for (int k = 0; k < kSize; k++)
                {
                    const int sx = horizontal ? x + k - r : x;
                    const int sy = horizontal ? y : y + k - r;
                    if (sx < 0 || sy < 0 || sx >= W || sy >= H) continue;
                    const size_t from = static_cast<size_t>(sy) * W + sx;
                    if (!lightmap.texels[from].covered) continue;
                    for (int c = 0; c < C; c++)
                        sum[c] += src[from * C + c] * kernel[k];
                    wTotal += kernel[k];
                }
                for (int c = 0; c < C; c++)
                    dst[at * C + c] = sum[c] / wTotal;   // the texel itself always counts
            }
        };
        runParallel(static_cast<size_t>(H), row);
    };
    pass(lightmap.pixels, temp, true);
    pass(temp, lightmap.pixels, false);
}

// ---------------------------------------------------------------------------
// Phase 5: Dilation
// Grows the charts into the uncovered texels around them, so bilinear taps at a
// chart edge never read black. Also overwrites texels that turned out to lie
// inside other geometry (Texel::filled is false for those): they are black, and
// would otherwise draw a dark line along every wall a prop is pushed into.
// ---------------------------------------------------------------------------
void LightmapBaker::dilate(MeshLightmap& lightmap, uint32_t passes)
{
    const int W = static_cast<int>(lightmap.width);
    const int H = static_cast<int>(lightmap.height);
    const int C = MeshLightmap::kChannels;

    static const int dx[] = { 1, -1, 0, 0, 1, 1, -1, -1 };
    static const int dy[] = { 0, 0, 1, -1, 1, -1, 1, -1 };

    std::vector<size_t> grown;
    for (uint32_t pass = 0; pass < passes; pass++)
    {
        grown.clear();
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
            {
                const size_t at = static_cast<size_t>(y) * W + x;
                if (lightmap.texels[at].filled)
                    continue;

                float sum[MeshLightmap::kChannels] = {};
                int   n = 0;
                for (int d = 0; d < 8; d++)
                {
                    const int nx = x + dx[d], ny = y + dy[d];
                    if (nx < 0 || ny < 0 || nx >= W || ny >= H)
                        continue;
                    const size_t from = static_cast<size_t>(ny) * W + nx;
                    if (!lightmap.texels[from].filled)
                        continue;
                    for (int c = 0; c < C; c++)
                        sum[c] += lightmap.pixels[from * C + c];
                    ++n;
                }
                if (!n)
                    continue;
                for (int c = 0; c < C; c++)
                    lightmap.pixels[at * C + c] = sum[c] / n;
                grown.push_back(at);
            }
        // Marked only now, so one pass grows exactly one texel.
        for (size_t at : grown)
            lightmap.texels[at].filled = true;
    }

    for (auto& t : lightmap.texels)
        t.filled = t.filled || t.covered;
}

// ---------------------------------------------------------------------------
// Phase 5: Encode
//
// One RGBA8 texture holds everything, so nothing about how a lightmap is saved,
// loaded or bound had to change. Top to bottom:
//
//   LIGHT      RGB = E, sRGB-encoded and divided by a per-texture scale;
//              A = 1 / scale. Alpha so a bake may exceed 1.0; CONSTANT across
//              the texture, so bilinear taps and mips reconstruct it exactly,
//              unlike a per-texel RGBM multiplier.
//   DIRECTION  at 1/div of the resolution. RGB = direction of the light,
//              scaled by how directional it is (1 = one lamp, 0 = from all
//              round), packed * 0.5 + 0.5. A = ambient occlusion, which the
//              shader multiplies onto the scene's LIVE ambient colour.
//
// The direction is in OBJECT space, so gl_ModelViewMatrix takes it to view
// space and it stays right on an entity that has been turned since the bake.
//
// Shaders tell this layout from an older bake by the lightmap UV itself: V is
// raised by 2 + log2(div). The texture wraps, so a shader that knows nothing of
// the direction still reads the right light, and the marker is saved with the
// UVs. With f = fract(V):
//   light at (u, f), direction at (u / div, div / (div + 1) + f / div).
// See decodeLightmap() in phong_perpixel.frag.
// ---------------------------------------------------------------------------
void LightmapBaker::encode(MeshLightmap& lightmap, uint32_t div)
{
    const int W = static_cast<int>(lightmap.width);
    const int H = static_cast<int>(lightmap.height);
    const int C = MeshLightmap::kChannels;
    const int D = static_cast<int>(div);

    // Gutter rows, so a tap near one part's edge never reads the other part.
    const int gutter = 2 * D;
    const int outW   = ((W + D - 1) / D) * D;
    const int lightH = ((H + 2 * gutter + D - 1) / D) * D;
    const int dirH   = lightH / D;
    const int outH   = lightH + dirH;

    float peak = 0.0f;
    for (size_t i = 0; i < lightmap.texels.size(); ++i)
        for (int c = 0; c < 3; ++c)
            peak = std::max(peak, lightmap.pixels[i * C + c]);

    // Quantise 1/scale to the byte we can actually store, then encode against
    // the value that byte decodes to, so encode and decode agree exactly.
    // TRUNCATE rather than round: that can only make scale LARGER than peak, so
    // the brightest texel never clips.
    const uint32_t invScaleByte = (peak > 1.0f)
        ? static_cast<uint32_t>(irr::core::clamp(static_cast<int>(255.0f / peak), 1, 255))
        : 255u;
    const float scale = 255.0f / static_cast<float>(invScaleByte);
    lightmap.peak = peak;

    lightmap.encoded.assign(static_cast<size_t>(outW) * outH, 0u);
    lightmap.encodedWidth  = static_cast<uint32_t>(outW);
    lightmap.encodedHeight = static_cast<uint32_t>(outH);

    auto srgb = [scale](float v)
    {
        const float e = std::pow(irr::core::clamp(v / scale, 0.0f, 1.0f), 1.0f / 2.2f);
        return static_cast<uint32_t>(e * 255.0f + 0.5f);
    };

    const std::function<void(size_t)> lightRow = [&](size_t y)
    {
        const int sy = irr::core::clamp(static_cast<int>(y) - gutter, 0, H - 1);
        for (int x = 0; x < outW; ++x)
        {
            const float* p = &lightmap.pixels[(static_cast<size_t>(sy) * W + std::min(x, W - 1)) * C];
            lightmap.encoded[y * outW + x] =
                (invScaleByte << 24) | (srgb(p[0]) << 16) | (srgb(p[1]) << 8) | srgb(p[2]);
        }
    };
    runParallel(static_cast<size_t>(lightH), lightRow);

    auto pack = [](float v)
    { return static_cast<uint32_t>(irr::core::clamp(v * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f + 0.5f); };

    const std::function<void(size_t)> dirRow = [&](size_t yy)
    {
        for (int x = 0; x < outW; ++x)
        {
            // Average the texels this cell covers. The strip right of the map
            // is unused; it repeats the last column to keep mips clean.
            const int cx = std::min(x, outW / D - 1);
            float sum[MeshLightmap::kChannels] = {};
            int   n = 0;
            for (int j = 0; j < D; ++j)
                for (int i = 0; i < D; ++i)
                {
                    const int sx = std::min(cx * D + i, W - 1);
                    const int sy = irr::core::clamp(static_cast<int>(yy) * D + j - gutter, 0, H - 1);
                    const size_t at = static_cast<size_t>(sy) * W + sx;
                    if (!lightmap.texels[at].filled)
                        continue;
                    for (int c = 0; c < C; ++c)
                        sum[c] += lightmap.pixels[at * C + c];
                    ++n;
                }

            uint32_t out = 0xFF808080u;     // no direction, unoccluded
            if (n)
            {
                const float lum = baketrace::luminance(vector3df(sum[0], sum[1], sum[2]));
                vector3df   d(sum[3], sum[4], sum[5]);
                const float w = lum > 1e-7f ? std::min(d.getLength() / lum, 1.0f) : 0.0f;
                lightmap.worldToObject.rotateVect(d);
                d.normalize();
                d *= w;
                const uint32_t ao = static_cast<uint32_t>(
                    irr::core::clamp(sum[6] / n, 0.0f, 1.0f) * 255.0f + 0.5f);
                out = (ao << 24) | (pack(d.X) << 16) | (pack(d.Y) << 8) | pack(d.Z);
            }
            lightmap.encoded[(lightH + yy) * outW + x] = out;
        }
    };
    runParallel(static_cast<size_t>(dirH), dirRow);

    // Point the mesh at the new layout.
    const float marker = 2.0f + (D == 1 ? 0.0f : D == 2 ? 1.0f : 2.0f);
    for (auto& buffer : lightmap.buffers)
        for (auto& v : buffer.vertices)
        {
            v.uv2.X = v.uv2.X * W / outW;
            v.uv2.Y = marker + (gutter + v.uv2.Y * H) / outH;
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
    const uint32_t W = lightmap.encodedWidth;
    const uint32_t H = lightmap.encodedHeight;

    if (lightmap.encoded.empty())
    {
        spdlog::error("LightmapBaker::uploadLightmap: lightmap has no pixel data");
        return nullptr;
    }

    // The image borrows our memory; addTexture copies out of it.
    IImage* img = driver->createImageFromData(ECF_A8R8G8B8, dimension2du(W, H),
                                              lightmap.encoded.data(), true, false);
    if (!img)
    {
        spdlog::error("LightmapBaker::uploadLightmap: failed to create IImage");
        return nullptr;
    }

    ITexture* tex = driver->addTexture(name.c_str(), img);
    img->drop();

    if (!tex)
        spdlog::error("LightmapBaker::uploadLightmap: driver->addTexture failed for '{}'", name);
    else
    {
        // The texture quality setting caps Driver->MaxTextureSize, and a
        // lightmap goes up through the ordinary addTexture path, so a high Res
        // can come back smaller than it was baked at. Harmless - every UV is
        // normalised, so it just renders softer - but say so, or someone will
        // raise Res and wonder why nothing sharpened.
        const core::dimension2du got = tex->getSize();
        if (got.Width != W || got.Height != H)
            spdlog::warn("LightmapBaker::uploadLightmap: '{}' baked at {}x{} but uploaded as {}x{} "
                         "- the texture quality setting is capping it (r_texquality full to lift)",
                         name, W, H, got.Width, got.Height);
        else
            spdlog::info("LightmapBaker::uploadLightmap: uploaded '{}' ({}x{}, peak {:.3f})",
                         name, W, H, lightmap.peak);
    }

    lightmap.texture = tex;
    return tex;
}

// ---------------------------------------------------------------------------
// Collecting the scene for the tracer — main thread only
// ---------------------------------------------------------------------------
namespace {

// Texture -> tracer index, alive only while a scene is being collected.
struct CollectCache
{
    std::unordered_map<const ITexture*, int> mask, color;
};

// A texture shrunk to ColorMap::kMaxDim, averaging up to 4x4 samples per cell
// in linear light.
bool readColorMap(ITexture* texture, baketrace::ColorMap& out)
{
    if (!texture)
        return false;
    const uint32_t maxDim = baketrace::ColorMap::kMaxDim;
    const uint32_t width  = texture->getSize().Width;
    const uint32_t height = texture->getSize().Height;
    if (!width || !height || texture->getColorFormat() != ECF_A8R8G8B8)
        return false;

    const u8* bytes = static_cast<const u8*>(texture->lock(ETLM_READ_ONLY, 0));
    if (!bytes)
        return false;
    const uint32_t pitch  = texture->getPitch();
    const float*   linear = baketrace::srgbToLinearTable();

    out.width  = std::min(width,  maxDim);
    out.height = std::min(height, maxDim);
    out.rgb.resize(static_cast<size_t>(out.width) * out.height * 3);
    for (uint32_t y = 0; y < out.height; ++y)
        for (uint32_t x = 0; x < out.width; ++x)
        {
            float r = 0.0f, g = 0.0f, b = 0.0f;
            for (int j = 0; j < 4; ++j)
                for (int i = 0; i < 4; ++i)
                {
                    const uint32_t sx = static_cast<uint32_t>((x + (i + 0.5f) * 0.25f) * width  / out.width);
                    const uint32_t sy = static_cast<uint32_t>((y + (j + 0.5f) * 0.25f) * height / out.height);
                    const u32 c = reinterpret_cast<const u32*>(bytes + static_cast<size_t>(sy) * pitch)[sx];
                    r += linear[(c >> 16) & 255]; g += linear[(c >> 8) & 255]; b += linear[c & 255];
                }
            uint8_t* o = &out.rgb[(static_cast<size_t>(y) * out.width + x) * 3];
            const float v[3] = { r, g, b };
            for (int k = 0; k < 3; ++k)
                o[k] = static_cast<uint8_t>(std::pow(v[k] / 16.0f, 1.0f / 2.2f) * 255.0f + 0.5f);
        }
    texture->unlock();
    return true;
}

int colorMapFor(baketrace::Scene& scene, CollectCache& cache, ITexture* tex)
{
    if (!tex)
        return -1;
    const auto cached = cache.color.find(tex);
    if (cached != cache.color.end())
        return cached->second;

    int index = -1;
    baketrace::ColorMap map;
    if (readColorMap(tex, map))
    {
        index = static_cast<int>(scene.colors.size());
        scene.colors.push_back(std::move(map));
    }
    cache.color[tex] = index;
    return index;
}

// Mask index for a material, or -1 when it is opaque. Only materials that
// render as cut-outs (ShaderMaterialManager::cutoutRef > 0) get one, and only
// when their texture really has texels below the cut-off: bark on the foliage
// shader is RGB and costs nothing.
int alphaMaskFor(baketrace::Scene& scene, CollectCache& cache, const SMaterial& material)
{
    const float ref = ShaderMaterialManager::cutoutRef(material);
    ITexture*   tex = material.getTexture(0);
    if (ref <= 0.0f || !tex)
        return -1;

    const auto cached = cache.mask.find(tex);
    if (cached != cache.mask.end())
        return cached->second;

    int index = -1;
    baketrace::AlphaMask m;
    // 1024 is plenty for a shadow: a lightmap texel covers far more than one
    // texel of a leaf texture.
    if (FoliagePrep::readAlpha(tex, 1024, m.alpha, m.width, m.height) && !m.alpha.empty())
    {
        m.cutoff = static_cast<uint8_t>(core::clamp(ref * 255.0f + 0.5f, 1.0f, 255.0f));
        const uint8_t cutoff = m.cutoff;
        if (std::any_of(m.alpha.begin(), m.alpha.end(), [cutoff](uint8_t a) { return a < cutoff; }))
        {
            index = static_cast<int>(scene.masks.size());
            scene.masks.push_back(std::move(m));
        }
    }
    cache.mask[tex] = index;
    return index;
}

// Appends every triangle of `mesh` (transformed by worldT) as an occluder.
// `materialNode` supplies per-buffer materials — node materials are what is
// rendered (props can override textures); null falls back to the buffer's own.
void appendOccluderMesh(
    baketrace::Scene& scene,
    CollectCache&     cache,
    IMesh*            mesh,
    const matrix4&    worldT,
    ISceneNode*       materialNode)
{
    if (!mesh)
        return;

    for (u32 b = 0; b < mesh->getMeshBufferCount(); b++)
    {
        IMeshBuffer* buf = mesh->getMeshBuffer(b);
        const u32 indexCount = buf->getIndexCount();
        const SMaterial& mat = (materialNode && b < materialNode->getMaterialCount())
            ? materialNode->getMaterial(b) : buf->getMaterial();

        baketrace::Material m;
        m.mask     = alphaMaskFor(scene, cache, mat);
        m.albedo   = colorMapFor(scene, cache, mat.getTexture(SLOT_DIFFUSE));
        m.emission = colorMapFor(scene, cache, mat.getTexture(SLOT_EMISSION));
        const int material = static_cast<int>(scene.materials.size());
        scene.materials.push_back(m);

        auto addTri = [&](u32 i0, u32 i1, u32 i2)
        {
            vector3df p0 = buf->getPosition(i0), p1 = buf->getPosition(i1), p2 = buf->getPosition(i2);
            worldT.transformVect(p0);
            worldT.transformVect(p1);
            worldT.transformVect(p2);

            baketrace::TriIsect tri;
            tri.a    = p0;
            tri.e1   = p1 - p0;
            tri.e2   = p2 - p0;
            tri.info = static_cast<int>(scene.info.size());
            tri.mask = m.mask;

            baketrace::TriInfo info;
            info.normal = tri.e1.crossProduct(tri.e2);
            if (info.normal.getLengthSQ() <= 0.0f)
                return;                 // degenerate: blocks nothing, has no side
            info.normal.normalize();
            // Winding is not trusted (mirrored transforms flip it); the vertex
            // normals say which side is the outside.
            vector3df vn = buf->getNormal(i0) + buf->getNormal(i1) + buf->getNormal(i2);
            worldT.rotateVect(vn);
            if (vn.dotProduct(info.normal) < 0.0f)
                info.normal = -info.normal;
            info.uvA      = buf->getTCoords(i0);
            info.uvB      = buf->getTCoords(i1);
            info.uvC      = buf->getTCoords(i2);
            info.material = material;

            scene.tris.push_back(tri);
            scene.info.push_back(info);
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

// Mixes a target's name into the texel seeds, so neighbouring lightmaps do not
// repeat each other's noise.
uint32_t seedFor(const std::string& name)
{
    uint32_t h = 2166136261u;
    for (char c : name)
        h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
    return h;
}

baketrace::GatherSettings gatherSettings(const LightmapBaker::BakeSettings& s)
{
    baketrace::GatherSettings g;
    g.rays      = static_cast<int>(s.indirectRays);
    g.bounces   = static_cast<int>(s.bounces);
    g.intensity = s.bounceIntensity;
    g.aoRadius  = s.aoRadius;
    g.bias      = s.shadowBias;
    return g;
}

} // namespace

// ---------------------------------------------------------------------------
// Phase 4: bake — direct light, one value per texel
// ---------------------------------------------------------------------------
void LightmapBaker::bake(
    MeshLightmap&           lightmap,
    const baketrace::Scene& scene,
    const BakeSettings&     settings,
    uint32_t                seed)
{
    const int    C          = MeshLightmap::kChannels;
    const size_t texelCount = lightmap.texels.size();
    lightmap.pixels.assign(texelCount * C, 0.0f);

    // Small blocks handed out as threads free up: lit and shadowed regions
    // differ several times over in cost.
    const size_t block = 2048;
    const std::function<void(size_t)> job = [&](size_t b)
    {
        const size_t end = std::min(texelCount, (b + 1) * block);
        int done = 0;
        for (size_t i = b * block; i < end; ++i)
        {
            const MeshLightmap::Texel& texel = lightmap.texels[i];
            if (!texel.covered)
                continue;
            float* p = &lightmap.pixels[i * C];

            baketrace::Rng rng(seed ^ static_cast<uint32_t>(i));
            vector3df dir;
            const vector3df E = baketrace::directLight(scene, texel.worldPos, texel.worldNormal,
                settings.shadowBias, static_cast<int>(settings.shadowSamples), rng, &dir);
            p[0] = E.X;   p[1] = E.Y;   p[2] = E.Z;
            p[3] = dir.X; p[4] = dir.Y; p[5] = dir.Z;
            p[6] = 1.0f;    // unoccluded until bakeIndirect() says otherwise
            ++done;
        }
        g_texelsDone.fetch_add(done, std::memory_order_relaxed);
    };
    runParallel((texelCount + block - 1) / block, job);
}

// ---------------------------------------------------------------------------
// Phase 4c: bakeIndirect — bounced light, sky light and ambient occlusion
//
// All three come from one hemisphere of rays per SAMPLE, not per texel. They
// vary slowly, so a texel is far finer than they need: at 64 texels/m a sample
// per texel would be 64x the rays of the 8 samples/m used here, for the same
// picture. Samples are placed by the surface, not by the atlas: a grid cell
// holding pieces of several charts gets one sample per distinct surface.
//
// Each texel then blends the samples within two cells that lie on its own
// surface (similar normal, same plane). That spans a dozen samples or more, so
// it is also what filters out the sampling noise.
// ---------------------------------------------------------------------------
void LightmapBaker::bakeIndirect(
    MeshLightmap&           lightmap,
    const baketrace::Scene& scene,
    const BakeSettings&     settings,
    uint32_t                seed)
{
    if (settings.indirectRays == 0)
        return;

    const int   W = static_cast<int>(lightmap.width);
    const int   H = static_cast<int>(lightmap.height);
    const int   C = MeshLightmap::kChannels;
    const float texelsPerMetre = std::max(lightmap.worldDensity, 0.01f);
    const int   step      = irr::core::clamp(
        static_cast<int>(texelsPerMetre / std::max(settings.indirectDensity, 0.25f) + 0.5f), 1, 64);
    const float cellSize  = step / texelsPerMetre;
    const int   gridW     = (W + step - 1) / step;
    const int   gridH     = (H + step - 1) / step;

    struct Sample
    {
        vector3df              pos, normal;
        baketrace::GatherResult result;
        uint32_t               seed;
    };

    // Shared by placement and blending, so a texel always finds a sample: the
    // one that was accepted as covering it scores above zero here too.
    const float reach  = 2.0f * cellSize;
    const float planar = 0.35f * cellSize + 0.002f;
    auto weight = [reach, planar](const vector3df& p, const vector3df& n, const Sample& s)
    {
        const vector3df to = p - s.pos;
        const float d2 = to.getLengthSQ() / (reach * reach);
        const float nn = (n.dotProduct(s.normal) - 0.7f) / 0.3f;
        const float pl = 1.0f - std::fabs(to.dotProduct(s.normal)) / planar;
        if (d2 >= 1.0f || nn <= 0.0f || pl <= 0.0f)
            return 0.0f;
        return (1.0f - d2) * (1.0f - d2) * nn * pl;
    };

    // Cell texels nearest the centre first: those make the best samples.
    std::vector<std::pair<int, int>> order;
    for (int y = 0; y < step; ++y)
        for (int x = 0; x < step; ++x)
            order.push_back(std::make_pair(x, y));
    std::stable_sort(order.begin(), order.end(),
        [step](const std::pair<int, int>& a, const std::pair<int, int>& b)
        {
            auto d = [step](const std::pair<int, int>& p)
            { const int x = 2 * p.first + 1 - step, y = 2 * p.second + 1 - step; return x * x + y * y; };
            return d(a) < d(b);
        });

    // 1. Place.
    std::vector<std::vector<Sample>> cells(static_cast<size_t>(gridW) * gridH);
    {
        const std::function<void(size_t)> job = [&](size_t gy)
        {
            for (int gx = 0; gx < gridW; ++gx)
            {
                std::vector<Sample>& cell = cells[gy * gridW + gx];
                for (const auto& o : order)
                {
                    const int x = gx * step + o.first, y = static_cast<int>(gy) * step + o.second;
                    if (x >= W || y >= H)
                        continue;
                    const size_t at = static_cast<size_t>(y) * W + x;
                    const MeshLightmap::Texel& t = lightmap.texels[at];
                    if (!t.covered)
                        continue;
                    bool have = false;
                    for (const Sample& s : cell)
                        if (weight(t.worldPos, t.worldNormal, s) > 0.05f) { have = true; break; }
                    if (have)
                        continue;
                    Sample s;
                    s.pos    = t.worldPos;
                    s.normal = t.worldNormal;
                    s.seed   = seed ^ static_cast<uint32_t>(at) ^ 0x9E3779B9u;
                    cell.push_back(s);
                }
            }
        };
        runParallel(static_cast<size_t>(gridH), job);
    }

    // 2. Trace.
    std::vector<Sample*> samples;
    for (auto& cell : cells)
        for (Sample& s : cell)
            samples.push_back(&s);
    {
        const baketrace::GatherSettings gs = gatherSettings(settings);
        const size_t block = 32;
        const std::function<void(size_t)> job = [&](size_t b)
        {
            const size_t end = std::min(samples.size(), (b + 1) * block);
            for (size_t i = b * block; i < end; ++i)
            {
                baketrace::Rng rng(samples[i]->seed);
                samples[i]->result = baketrace::gather(scene, samples[i]->pos, samples[i]->normal, gs, rng);
            }
        };
        runParallel((samples.size() + block - 1) / block, job);
        g_samplesTraced.fetch_add(static_cast<long long>(samples.size()), std::memory_order_relaxed);
    }

    // 3. Blend into the texels.
    {
        const std::function<void(size_t)> job = [&](size_t yy)
        {
            const int y  = static_cast<int>(yy);
            const int gy = y / step;
            int done = 0;
            for (int x = 0; x < W; ++x)
            {
                const size_t at = static_cast<size_t>(y) * W + x;
                MeshLightmap::Texel& t = lightmap.texels[at];
                if (!t.covered)
                    continue;
                ++done;

                const int gx = x / step;
                vector3df light, dir;
                float ao = 0.0f, back = 0.0f, total = 0.0f, plain = 0.0f;
                for (int cy = std::max(0, gy - 2); cy <= std::min(gridH - 1, gy + 2); ++cy)
                    for (int cx = std::max(0, gx - 2); cx <= std::min(gridW - 1, gx + 2); ++cx)
                        for (const Sample& s : cells[static_cast<size_t>(cy) * gridW + cx])
                        {
                            float w = weight(t.worldPos, t.worldNormal, s);
                            if (w <= 0.0f)
                                continue;
                            plain += w;
                            back  += w * s.result.backface;
                            // A sample buried in a wall knows nothing about the
                            // room; let its open neighbours speak for it.
                            const float open = 1.0f - s.result.backface;
                            w *= open * open + 1e-4f;
                            total += w;
                            light += s.result.light * w;
                            dir   += s.result.dir * w;
                            ao    += s.result.ao * w;
                        }
                if (total <= 0.0f)
                    continue;

                const float inv = 1.0f / total;
                float* p = &lightmap.pixels[at * C];
                p[0] += light.X * inv; p[1] += light.Y * inv; p[2] += light.Z * inv;
                p[3] += dir.X * inv;   p[4] += dir.Y * inv;   p[5] += dir.Z * inv;
                p[6]  = ao * inv;

                // Inside other geometry: hand it to dilate().
                if (back > 0.5f * plain)
                    t.filled = false;
            }
            g_texelsDone.fetch_add(done * kIndirectProgressWeight, std::memory_order_relaxed);
        };
        runParallel(static_cast<size_t>(H), job);
    }
}

// ---------------------------------------------------------------------------
// Reflection probes — see ReflectionProbes.h
// ---------------------------------------------------------------------------
namespace {

struct ProbeImage
{
    int w = 0, h = 0;
    std::vector<vector3df> px;

    // Bilinear, wrapping in u and clamping at the poles.
    vector3df sample(float u, float v) const
    {
        const float x = baketrace::wrap01(u) * w - 0.5f;
        const float y = irr::core::clamp(v, 0.0f, 1.0f) * h - 0.5f;
        const int   x0 = static_cast<int>(std::floor(x)), y0 = static_cast<int>(std::floor(y));
        const float fx = x - x0, fy = y - y0;
        auto at = [this](int ix, int iy) -> const vector3df&
        {
            ix = ((ix % w) + w) % w;
            iy = irr::core::clamp(iy, 0, h - 1);
            return px[static_cast<size_t>(iy) * w + ix];
        };
        return (at(x0, y0)     * (1.0f - fx) + at(x0 + 1, y0)     * fx) * (1.0f - fy)
             + (at(x0, y0 + 1) * (1.0f - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
    }

    ProbeImage halved() const
    {
        ProbeImage o;
        o.w = std::max(1, w / 2);
        o.h = std::max(1, h / 2);
        o.px.resize(static_cast<size_t>(o.w) * o.h);
        for (int y = 0; y < o.h; ++y)
            for (int x = 0; x < o.w; ++x)
                o.px[static_cast<size_t>(y) * o.w + x] =
                    (px[(2 * y) * w + 2 * x]     + px[(2 * y) * w + 2 * x + 1]
                   + px[(2 * y + 1) * w + 2 * x] + px[(2 * y + 1) * w + 2 * x + 1]) * 0.25f;
        return o;
    }
};

ReflectionProbe bakeReflectionProbe(const baketrace::Scene& scene, const vector3df& pos,
                                    const LightmapBaker::BakeSettings& settings, uint32_t seed)
{
    const int   W   = ReflectionProbes::BASE_W, H = ReflectionProbes::BASE_H;
    const float kFar = 50.0f;
    const int   spp  = 64;

    ProbeImage base;
    base.w = W; base.h = H;
    base.px.resize(static_cast<size_t>(W) * H);
    std::vector<vector3df> reached(base.px.size());     // offset to what a ray hit

    const baketrace::GatherSettings gs = gatherSettings(settings);
    const std::function<void(size_t)> row = [&](size_t y)
    {
        for (int x = 0; x < W; ++x)
        {
            const size_t at = y * W + x;
            baketrace::Rng rng(seed ^ static_cast<uint32_t>(at));
            {
                const vector3df d = baketrace::equirectToDirection((x + 0.5f) / W, (y + 0.5f) / H);
                baketrace::Hit hit;
                reached[at] = d * (scene.closest(pos, d, hit) ? std::min(hit.t, kFar) : kFar);
            }
            vector3df sum;
            for (int s = 0; s < spp; ++s)
            {
                const vector3df d = baketrace::equirectToDirection(
                    (x + rng.next()) / W, (y + rng.next()) / H);
                baketrace::Hit hit;
                if (!scene.closest(pos, d, hit))
                {
                    sum += scene.skyRadiance(d);
                    continue;
                }
                const baketrace::TriInfo& ti = scene.info[hit.info];
                sum += scene.emissionAt(ti, hit) + baketrace::mul(scene.albedoAt(ti, hit), scene.ambient)
                     + baketrace::bouncedLight(scene, pos, d, hit, gs.bounces + 1, gs.bias, rng);
            }
            base.px[at] = sum / static_cast<float>(spp);
        }
    };
    runParallel(static_cast<size_t>(H), row);

    // The room: for each of the six directions, the MEDIAN distance to whatever
    // the rays facing that way reached. A median shrugs off a doorway (a few
    // rays much too long) and furniture (a few much too short).
    std::vector<float> face[6];
    for (const vector3df& d : reached)
    {
        const float ax = std::fabs(d.X), ay = std::fabs(d.Y), az = std::fabs(d.Z);
        const int   k  = (ax >= ay && ax >= az) ? 0 : (ay >= az ? 1 : 2);
        const float v  = k == 0 ? d.X : (k == 1 ? d.Y : d.Z);
        face[k * 2 + (v > 0.0f ? 1 : 0)].push_back(std::fabs(v));
    }
    float extent[6];
    for (int f = 0; f < 6; ++f)
    {
        extent[f] = kFar;
        if (!face[f].empty())
        {
            std::nth_element(face[f].begin(), face[f].begin() + face[f].size() / 2, face[f].end());
            extent[f] = std::max(0.25f, face[f][face[f].size() / 2]);
        }
    }

    ReflectionProbe probe;
    probe.position = pos;
    probe.boxMin   = pos - vector3df(extent[0], extent[2], extent[4]);
    probe.boxMax   = pos + vector3df(extent[1], extent[3], extent[5]);
    probe.tile.assign(static_cast<size_t>(ReflectionProbes::TILE_W) * ReflectionProbes::TILE_H * 3, 0.0f);

    // Roughness levels: level l holds the GGX blur for roughness l / 5, taken
    // from a source already averaged down to its own size, which is what keeps
    // 64 samples free of sparkle.
    ProbeImage source = base;
    for (int l = 0; l < ReflectionProbes::LEVELS; ++l)
    {
        if (l > 0)
            source = source.halved();
        ProbeImage out = source;
        const float rough = static_cast<float>(l) / (ReflectionProbes::LEVELS - 1);
        const float a2    = rough * rough * rough * rough;
        if (l > 0)
        {
            const std::function<void(size_t)> filterRow = [&](size_t y)
            {
                for (int x = 0; x < out.w; ++x)
                {
                    const vector3df n = baketrace::equirectToDirection((x + 0.5f) / out.w, (y + 0.5f) / out.h);
                    vector3df t, b, sum;
                    baketrace::basis(n, t, b);
                    float total = 0.0f;
                    for (int i = 0; i < 64; ++i)
                    {
                        const float u1  = (i + 0.5f) / 64.0f;
                        const float phi = 2.0f * irr::core::PI * baketrace::radicalInverse2(i);
                        const float c   = std::sqrt((1.0f - u1) / (1.0f + (a2 - 1.0f) * u1));
                        const float s   = std::sqrt(std::max(0.0f, 1.0f - c * c));
                        const vector3df h = t * (s * std::cos(phi)) + b * (s * std::sin(phi)) + n * c;
                        const vector3df L = h * (2.0f * n.dotProduct(h)) - n;
                        const float NdotL = n.dotProduct(L);
                        if (NdotL <= 0.0f)
                            continue;
                        const vector2df uv = baketrace::directionToEquirect(L);
                        sum   += source.sample(uv.X, uv.Y) * NdotL;
                        total += NdotL;
                    }
                    if (total > 0.0f)
                        out.px[y * out.w + x] = sum / total;
                }
            };
            runParallel(static_cast<size_t>(out.h), filterRow);
        }

        // Into the tile, with a border: wrapped sideways, repeated at the poles.
        for (int y = -1; y <= out.h; ++y)
            for (int x = -1; x <= out.w; ++x)
            {
                const vector3df& c = out.px[static_cast<size_t>(irr::core::clamp(y, 0, out.h - 1)) * out.w
                                            + (x + out.w) % out.w];
                float* o = &probe.tile[(static_cast<size_t>(ReflectionProbes::levelOffset(l) + 1 + y)
                                        * ReflectionProbes::TILE_W + 1 + x) * 3];
                o[0] = c.X; o[1] = c.Y; o[2] = c.Z;
            }
    }

    spdlog::info("LightmapBaker: reflection probe at ({:.1f}, {:.1f}, {:.1f}), room "
                 "({:.1f}, {:.1f}, {:.1f}) to ({:.1f}, {:.1f}, {:.1f})",
                 pos.X, pos.Y, pos.Z, probe.boxMin.X, probe.boxMin.Y, probe.boxMin.Z,
                 probe.boxMax.X, probe.boxMax.Y, probe.boxMax.Z);
    return probe;
}

} // namespace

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
// PNG cache - encoding is nearly the whole cost of saving a map
// ---------------------------------------------------------------------------
const std::vector<uint8_t>& LightmapBaker::getLightmapPng(
    IVideoDriver*      driver,
    MeshLightmap&      lightmap,
    const std::string& tmpPath)
{
    if (!lightmap.png.empty() || !lightmap.texture)
        return lightmap.png;

    // createImage(ITexture*, pos, size) extracts a CPU-side software image.
    IImage* img = driver->createImage(
        lightmap.texture, core::position2di(0, 0), lightmap.texture->getSize());
    if (!img)
        return lightmap.png;

    const bool written = driver->writeImageToFile(img, tmpPath.c_str());
    img->drop();

    if (written)
    {
        std::ifstream ifs(tmpPath, std::ios::binary | std::ios::ate);
        const std::streamoff size = ifs ? static_cast<std::streamoff>(ifs.tellg()) : 0;
        if (size > 0)
        {
            lightmap.png.resize(static_cast<size_t>(size));
            ifs.seekg(0);
            if (!ifs.read(reinterpret_cast<char*>(lightmap.png.data()), size))
                lightmap.png.clear();
        }
    }
    std::remove(tmpPath.c_str());
    return lightmap.png;
}

void LightmapBaker::cacheLightmapPng(
    io::IFileSystem*   fs,
    MeshLightmap&      lightmap,
    const std::string& pngName)
{
    lightmap.png.clear();
    if (!Engine::Get()->isEditorMode())
        return;

    io::IReadFile* file = fs->createAndOpenFile(pngName.c_str());
    if (!file)
        return;

    const long size = file->getSize();
    if (size > 0)
    {
        lightmap.png.resize(static_cast<size_t>(size));
        if (static_cast<long>(file->read(lightmap.png.data(), static_cast<u32>(size))) != size)
            lightmap.png.clear();
    }
    file->drop();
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

        lf.pngBytes = LightmapBaker::getLightmapPng(
            driver, *mc.lightmap, tempDir + "/lightmap_" + std::to_string(dc.id) + "_tmp.png");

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
        auto& mc = ent.getComponent<MeshComponent>();

        // ET_STATIC is a bake target unconditionally; anything else has to opt
        // in through MeshComponent::receivesLightmap. Must match the toBake
        // gather in bakeSceneAsync() exactly, or a baked lightmap is written
        // into the pak and then never loaded back.
        if (dc.type != ET_STATIC && !mc.receivesLightmap)
            continue;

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
        cacheLightmapPng(fs, *lm, pngName);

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

// Finished reflection probes. A bake always delivers a set, even an empty one:
// that is what removes the probes of a marker that has been deleted.
std::vector<ReflectionProbe> g_pendingProbes;
bool                         g_haveProbes = false;

// CSG brush chunks block light like any other static geometry. Chunk verts
// are world-space, so no transform is applied.
void appendBrushChunkOccluders(baketrace::Scene& scene, CollectCache& cache)
{
    if (!BrushManager::Get())
        return;

    const matrix4 identity;
    for (auto* node : BrushManager::Get()->getOccluderNodes())
    {
        IAnimatedMesh* animMesh = node->getMesh();
        if (!animMesh)
            continue;
        appendOccluderMesh(scene, cache, animMesh->getMesh(0), identity, node);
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
    { std::vector<uint32_t>().swap(lightmap.encoded); }
}

} // namespace

LightmapBaker::BakeSettings LightmapBaker::BakeSettings::fromScene(const SceneDescriptor& scene)
{
    BakeSettings s;
    s.texelDensity    = scene.lightmapDensity;
    s.resolution      = scene.lightmapResolution;
    s.shadowBias      = scene.lightmapShadowBias;
    s.indirectRays    = scene.lightmapRays;
    s.bounces         = scene.lightmapBounces;
    s.aoRadius        = scene.lightmapAORadius;
    s.bounceIntensity = scene.lightmapBounceIntensity;
    s.skyIntensity    = scene.lightmapSkyIntensity;

    // Blur is measured in TEXELS, so what it smooths in world units follows the
    // density. The old radius of 4 was set when a texel was under a millimetre
    // across (the packer filled a 2048 atlas whatever the mesh's size); at 8
    // texels/m the same number would smear every shadow edge over half a metre.
    // 1 is a 3-tap smooth over roughly one texel of stair-stepping.
    s.blurRadius = (s.texelDensity > 0.0f) ? 1u : 4u;
    return s;
}

float LightmapBaker::getBakeProgress()
{
    const int total = g_texelsTotal.load(std::memory_order_relaxed);
    return total > 0 ? std::min(1.0f, static_cast<float>(g_texelsDone.load(std::memory_order_relaxed)) / static_cast<float>(total)) : 0.0f;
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

    ReflectionProbes::get().clear();

    spdlog::info("LightmapBaker::clearAllLightmaps: cleared {} entity, {} prop and {} brush chunk lightmap(s)",
                 entities, props, chunks);
}

bool LightmapBaker::isBaking()          { return g_baking.load(); }
bool LightmapBaker::hasPendingUploads() { std::lock_guard<std::mutex> lk(g_uploadMutex); return !g_pendingUploads.empty() || g_haveProbes; }

void LightmapBaker::flushPendingUploads(IVideoDriver* driver)
{
    std::vector<PendingUpload> batch;
    {
        std::lock_guard<std::mutex> lk(g_uploadMutex);
        batch = std::move(g_pendingUploads);
        g_pendingUploads.clear();
        if (g_haveProbes)
        {
            ReflectionProbes::get().set(std::move(g_pendingProbes));
            g_pendingProbes.clear();
            g_haveProbes = false;
        }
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

    // The same problem on the entity side, and worse, because the flag is
    // editable: an entity baked while it was ET_STATIC (or while Receives
    // Lightmap was ticked) still holds that lightmap after the flag goes off.
    // collectLightmapFiles() has no type filter, so it would keep writing the
    // orphan into every save for ever, and nothing below will ever replace it
    // because the entity is no longer a bake target. Drop it here, while the
    // GL context and the main thread are both ours. loadLightmaps() would
    // ignore the file anyway; this stops it being saved again.
    if (RenderManager::Get())
    {
        if (IVideoDriver* entDriver = RenderManager::Get()->driver())
            for (auto& ent : entities)
            {
                if (!ent.hasComponent<MeshComponent>() || !ent.hasComponent<DescriptorComponent>())
                    continue;

                auto& mc = ent.getComponent<MeshComponent>();
                if (!mc.lightmap)
                    continue;

                auto& dc = ent.getComponent<DescriptorComponent>();
                const bool stillATarget =
                    (dc.type == ET_STATIC || mc.receivesLightmap) && !meshIsAnimated(mc.trimesh);
                if (stillATarget)
                    continue;

                spdlog::info("LightmapBaker::bakeSceneAsync: dropping stale lightmap on entity {} "
                             "('{}') - no longer a bake target", dc.id, dc.name);
                releaseLightmap(mc.lightmap, mc.node, entDriver);
            }
    }

    // ------------------------------------------------------------------
    // Collect everything we need from the main thread before launching.
    // This avoids any concurrent access to Irrlicht scene objects — and the
    // alpha masks read texture memory, which needs the GL context.
    // ------------------------------------------------------------------

    // Occluders: ET_STATIC entities, castShadows props, brush chunks.
    // Animated meshes are skipped throughout - see meshIsAnimated().
    baketrace::Scene scene;
    CollectCache     cache;
    size_t animatedSkipped = 0;
    for (auto& ent : entities)
    {
        if (!ent.hasComponent<MeshComponent>() || !ent.hasComponent<TransformComponent>() || !ent.hasComponent<DescriptorComponent>())
            continue;
        auto& mc = ent.getComponent<MeshComponent>();
        // An opted-in non-static entity blocks light too, but only when it is
        // also a shadow caster: otherwise a lightmapped door receives light on
        // both faces and throws nothing onto the floor.
        if (ent.getComponent<DescriptorComponent>().type != ET_STATIC &&
            !(mc.receivesLightmap && mc.castShadows)) continue;
        if (!mc.trimesh || !mc.node) continue;
        if (meshIsAnimated(mc.trimesh)) { ++animatedSkipped; continue; }
        appendOccluderMesh(scene, cache, mc.trimesh->getMesh(0), mc.node->getAbsoluteTransformation(), mc.node);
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
            appendOccluderMesh(scene, cache, prop.trimesh->getMesh(0),
                               prop.node->getAbsoluteTransformation(), prop.node);
            ++propCasters;
        }
    }

    appendBrushChunkOccluders(scene, cache);

    // Sky and ambient. The skydome is what the player sees through a window, so
    // it is what lights the room through one.
    {
        const SceneDescriptor& sd = WorldManager::Get()->currentSceneDescriptor();
        scene.ambient.set(sd.ambient_light.r, sd.ambient_light.g, sd.ambient_light.b);
        scene.skyIntensity = settings.skyIntensity;
        if (settings.skyIntensity > 0.0f && !sd.skydome_texture.empty() && RenderManager::Get())
            if (ITexture* sky = RenderManager::Get()->driver()->getTexture(sd.skydome_texture.c_str()))
                readColorMap(sky, scene.sky);
    }

    // Reflection probe markers.
    std::vector<vector3df> probePositions;
    for (auto& ent : entities)
    {
        if (!ent.hasComponent<MarkerComponent>() || !ent.hasComponent<TransformComponent>())
            continue;
        if (ent.getComponent<MarkerComponent>().type != MT_REFLECTION_PROBE)
            continue;
        if (auto* node = ent.getComponent<TransformComponent>().node)
            probePositions.push_back(node->getAbsolutePosition());
    }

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
        // As the real-time path does (RenderSystem::setLightData), so a light
        // keeps its brightness when it is switched to static.
        bl.color.r  *= lc.intensity;
        bl.color.g  *= lc.intensity;
        bl.color.b  *= lc.intensity;
        bl.radius    = lc.radius;
        bl.type      = static_cast<int>(lc.type);
        bl.cosOuter  = std::cos(core::DEGTORAD * lc.outerCone);
        bl.cosInner  = std::cos(core::DEGTORAD * std::min(lc.innerCone, lc.outerCone));
        bl.sourceRadius = std::max(0.0f, lc.sourceRadius);
        bl.sourceAngle  = core::clamp(lc.sourceAngle, 0.0f, 45.0f);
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
        auto& mc = ent.getComponent<MeshComponent>();
        // Keep in step with loadLightmaps() and the stale-drop above.
        if (dc.type != ET_STATIC && !mc.receivesLightmap) continue;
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
    //
    // None of that holds once indirect light is baked: a chunk no lamp reaches
    // still gets bounced light, sky and ambient occlusion.
    const bool indirect = settings.indirectRays > 0;
    auto chunkReachedByLight = [&lights, indirect](const aabbox3df& box)
    {
        if (indirect)
            return true;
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
    g_samplesTraced = 0;
    g_baking      = true;
    { std::lock_guard<std::mutex> lk(g_uploadMutex); g_pendingUploads.clear(); g_pendingProbes.clear(); g_haveProbes = false; }

    scene.lights = std::move(lights);

    spdlog::info("LightmapBaker::bakeSceneAsync: {} entities + {} props + {} brush chunks to bake; "
                 "{} occluder tris (incl. {} shadow-casting props), {} alpha mask(s), {} lights",
                 toBake.size(), propsToBake.size(), chunksToBake.size(),
                 scene.tris.size(), propCasters, scene.masks.size(), scene.lights.size());
    spdlog::info("LightmapBaker::bakeSceneAsync: indirect {} rays x {} bounce(s) at {:.1f} samples/m, "
                 "AO {:.1f} m, bounce x{:.2f}, sky x{:.2f}; {} colour map(s), {} reflection probe(s)",
                 settings.indirectRays, settings.bounces, settings.indirectDensity, settings.aoRadius,
                 settings.bounceIntensity, settings.skyIntensity, scene.colors.size(), probePositions.size());

    if (animatedSkipped > 0)
        spdlog::info("LightmapBaker::bakeSceneAsync: skipped {} animated mesh(es) - neither baked "
                     "nor used as occluders; they take dynamic light instead", animatedSkipped);

    if (chunksUnlit > 0)
        spdlog::info("LightmapBaker::bakeSceneAsync: skipped {} brush chunk(s) no static light reaches",
                     chunksUnlit);
    if (scene.lights.empty())
        spdlog::warn("LightmapBaker::bakeSceneAsync: no STATIC lights in the scene; only lights "
                     "set to Static are baked");

    // ------------------------------------------------------------------
    // Background thread: all CPU work only
    // ------------------------------------------------------------------
    std::thread([settings,
                 scene          = std::move(scene),
                 probePositions = std::move(probePositions),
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
        scene.build();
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
        const int  perTexel = 1 + (settings.indirectRays > 0 ? kIndirectProgressWeight : 0);
        g_texelsDone.store(0, std::memory_order_relaxed);
        g_texelsTotal.store(static_cast<int>(std::min<long long>(totalCovered.load() * perTexel, 0x7fffffff)),
                            std::memory_order_relaxed);

        // Phase 2, one target at a time, each spread over the whole pool. Every
        // target sits in the upload queue until the main thread drains it, so it
        // leaves here as finished 8-bit pixels with its working memory freed:
        // holding 60 B a texel for all of them is what once ran the machine out
        // of memory at a large Res.
        double msDirect = 0.0, msIndirect = 0.0, msFinish = 0.0;
        const uint32_t dirDiv = settings.texelDensity >= 16.0f ? 2u : 1u;
        auto processTarget = [&](MeshLightmap& lm, const std::string& texName)
        {
            spdlog::info("LightmapBaker: baking '{}'...", texName);
            const uint32_t seed = seedFor(texName);

            auto t0 = Clock::now();
            bake(lm, scene, settings, seed);
            blurLightmap(lm, settings.blurRadius);
            msDirect += msSince(t0);

            t0 = Clock::now();
            bakeIndirect(lm, scene, settings, seed);
            msIndirect += msSince(t0);

            t0 = Clock::now();
            // At least one direction texel's worth, or charts bleed into each
            // other in the half-resolution part.
            dilate(lm, std::max(settings.dilationPasses, dirDiv * 2));
            encode(lm, dirDiv);
            { std::vector<MeshLightmap::Texel>().swap(lm.texels); }
            { std::vector<float>().swap(lm.pixels); }
            msFinish += msSince(t0);
        };
        auto queue = [](PendingUpload&& up)
        {
            std::lock_guard<std::mutex> lk(g_uploadMutex);
            g_pendingUploads.push_back(std::move(up));
        };

        for (auto& r : ready)
        {
            processTarget(*r.lm, r.texName);
            PendingUpload up;
            up.mc       = r.mc;
            up.lightmap = r.lm;
            up.texName  = r.texName;
            queue(std::move(up));
        }

        for (auto& r : readyChunks)
        {
            processTarget(*r.lm, r.texName);

            // In range of a light but fully shadowed: a peak below 1/255 in
            // LINEAR terms is invisible against any albedo, so the result is the
            // same as no lightmap. Send a null upload, which clears the chunk's
            // old lightmap on the main thread. Only without the indirect pass:
            // with it, even a black map carries ambient occlusion.
            if (settings.indirectRays == 0 && r.lm->peak * 255.0f < 1.0f)
            {
                spdlog::info("LightmapBaker: '{}' baked black (no static light reaches it), not kept",
                             r.texName);
                delete r.lm;
                r.lm = nullptr;
            }

            PendingUpload up;
            up.lightmap      = r.lm;
            up.texName       = r.texName;
            up.isBrushChunk  = true;
            up.chunkKey      = r.key;
            up.chunkRevision = r.revision;
            queue(std::move(up));
        }

        for (auto& r : readyProps)
        {
            processTarget(*r.lm, r.texName);
            PendingUpload up;
            up.lightmap = r.lm;
            up.texName  = r.texName;
            up.isProp   = true;
            up.propId   = r.id;
            up.propMesh = r.mesh;
            queue(std::move(up));
        }

        // Phase 3: reflection probes.
        const auto tPhase3 = Clock::now();
        {
            std::vector<ReflectionProbe> probes;
            for (size_t i = 0; i < probePositions.size(); ++i)
                probes.push_back(bakeReflectionProbe(scene, probePositions[i], settings,
                                                     0x5EED0000u + static_cast<uint32_t>(i)));
            std::lock_guard<std::mutex> lk(g_uploadMutex);
            g_pendingProbes = std::move(probes);
            g_haveProbes    = true;
        }
        spdlog::info("LightmapBaker: phase 2 = direct {:.0f} ms, indirect {:.0f} ms ({} samples, {} rays), "
                     "finish {:.0f} ms; {} probe(s) {:.0f} ms",
                     msDirect, msIndirect, g_samplesTraced.load(),
                     g_samplesTraced.load() * static_cast<long long>(settings.indirectRays), msFinish,
                     probePositions.size(), msSince(tPhase3));

        const double msPhase2 = msSince(tPhase2);

        // Cleared before `pool` goes out of scope (which joins its workers),
        // so bake() can never see a dangling pointer.
        g_bakePool = nullptr;

        g_baking = false;
        spdlog::info("LightmapBaker::bakeSceneAsync: CPU bake complete in {:.2f} s "
                     "(phase 0 {:.0f} ms, phase 1 {:.0f} ms, phase 2 {:.0f} ms); "
                     "{} covered texels, {} lights",
                     msSince(tStart) / 1000.0, msPhase0, msPhase1, msPhase2,
                     totalCovered.load(), scene.lights.size());
    }).detach();
}
