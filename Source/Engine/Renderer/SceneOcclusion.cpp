#include "Engine/Renderer/SceneOcclusion.h"

#include <chrono>
#include <cmath>

#include <IRenderFastPaths.h>

#include "Engine/Brush/BrushManager.h"
#include "Engine/Debug/FrameProfiler.h"
#include "Engine/Renderer/RenderManager.h"

using namespace irr;

namespace
{
    bool cullHook(const scene::ISceneNode* node, void* user)
    {
        return static_cast<SceneOcclusion*>(user)->hides(node);
    }

    // Does this buffer paint solid, depth-writing pixels everywhere it is drawn?
    bool isSolidWall(video::IVideoDriver* driver, const video::SMaterial& m)
    {
        if (m.Wireframe || m.PointCloud || !m.ZWriteEnable || m.ZBuffer == video::ECFN_NEVER ||
            m.FrontfaceCulling || m.ColorMask != video::ECP_ALL)
            return false;
        video::IMaterialRenderer* renderer = driver->getMaterialRenderer(m.MaterialType);
        if (renderer && renderer->isTransparent())
            return false;
        return ShaderMaterialManager::cutoutRef(m) <= 0.0f;     // grates, fences
    }
}

SceneOcclusion::~SceneOcclusion()
{
    for (auto& entry : m_occluders)
        entry.first->drop();
}

SceneOcclusion::ScopedNodeCull::ScopedNodeCull(SceneOcclusion* occlusion)
{
    if (occlusion && occlusion->isEnabled())
        scene::setNodeCullHook(cullHook, occlusion);
}

SceneOcclusion::ScopedNodeCull::~ScopedNodeCull()
{
    scene::setNodeCullHook(nullptr, nullptr);
}

void SceneOcclusion::beginFrame(scene::ISceneManager* smgr, video::IVideoDriver* driver)
{
    m_smgr    = smgr;
    m_driver  = driver;
    m_built   = false;
    m_usable  = false;
    m_last    = m_current;
    m_current = Stats();
    ++m_frame;
}

const SceneOcclusion::Occluder& SceneOcclusion::occluderFor(scene::IMesh* mesh)
{
    std::unique_ptr<Occluder>& slot = m_occluders[mesh];
    if (!slot)
    {
        slot.reset(new Occluder());
        mesh->grab();

        std::vector<core::vector3df> positions;
        for (u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
        {
            const scene::IMeshBuffer* buffer = mesh->getMeshBuffer(b);
            if (buffer->getIndexType() != video::EIT_16BIT)
                continue;
            const u32 count = buffer->getVertexCount();
            positions.resize(count);
            for (u32 v = 0; v < count; ++v)
                positions[v] = buffer->getPosition(v);
            OcclusionCuller::addTriangles(slot->mesh, b, positions.data(), count,
                                          buffer->getIndices(), buffer->getIndexCount());
        }
        OcclusionCuller::finishMesh(slot->mesh);
    }
    slot->frame = m_frame;
    return *slot;
}

// Drops meshes no chunk has used this frame: edited, or from the last level.
void SceneOcclusion::prune()
{
    for (auto it = m_occluders.begin(); it != m_occluders.end(); )
    {
        if (it->second->frame == m_frame)
        {
            ++it;
            continue;
        }
        it->first->drop();
        it = m_occluders.erase(it);
    }
}

// Runs inside the first hides() of the frame. drawAll() has installed the
// camera's matrices by then, so these are the very ones the GPU will use.
void SceneOcclusion::build()
{
    m_built = true;

    BrushManager* brushes = BrushManager::Get();
    const scene::ICameraSceneNode* camera = m_smgr ? m_smgr->getActiveCamera() : nullptr;
    if (!m_enabled || !brushes || !camera)
        return;

    // Only a plain, centred perspective view is supported.
    const core::matrix4& projection = camera->getProjectionMatrix();
    if (projection[11] != 1.0f || projection[8] != 0.0f || projection[9] != 0.0f ||
        projection[0] <= 0.0f || projection[5] <= 0.0f)
        return;

    const auto start = std::chrono::steady_clock::now();

    m_culler.begin(m_driver->getTransform(video::ETS_VIEW),
                   1.0f / projection[0], 1.0f / projection[5], camera->getNearValue());

    brushes->forEachChunkNode([this](scene::IAnimatedMeshSceneNode* node)
    {
        scene::IMesh* mesh = node->getMesh() ? node->getMesh()->getMesh(0) : nullptr;
        if (!mesh)
            return;
        const Occluder& occluder = occluderFor(mesh);
        if (!node->isVisible())
            return;

        // Asked every frame: a material edit can turn a wall into a grate
        // without recompiling the chunk.
        m_opaqueBuffers.assign(mesh->getMeshBufferCount(), 0);
        for (u32 b = 0; b < mesh->getMeshBufferCount() && b < node->getMaterialCount(); ++b)
            m_opaqueBuffers[b] = isSolidWall(m_driver, node->getMaterial(b)) ? 1 : 0;
        m_culler.draw(occluder.mesh, m_opaqueBuffers);      // chunk vertices are world space
    });
    m_culler.end();
    prune();

    m_usable = m_culler.trianglesDrawn() > 0;
    m_current.triangles = m_culler.trianglesDrawn();
    m_current.buildMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    FrameProfiler::add(FrameProfiler::CPU_OCCLUSION, m_current.buildMs);
}

bool SceneOcclusion::hides(const scene::ISceneNode* node)
{
    if (!m_enabled)
        return false;

    // Mesh nodes only: they are nearly all the draw calls, and their boxes can be
    // trusted (particles and beams draw outside theirs).
    const scene::ESCENE_NODE_TYPE type = node->getType();
    if (type != scene::ESNT_ANIMATED_MESH && type != scene::ESNT_MESH && type != scene::ESNT_OCTREE)
        return false;
    if (node->getAutomaticCulling() == scene::EAC_OFF)
        return false;

    if (!m_built)
        build();
    if (!m_usable)
        return false;

    core::aabbox3df box = node->getBoundingBox();
    node->getAbsoluteTransformation().transformBoxEx(box);

    // A little slack for vertex-shader sway. A character gets more: its box is
    // from the last pose it was skinned in, which goes stale while it is hidden.
    float slack = 0.05f;
    if (type == scene::ESNT_ANIMATED_MESH)
    {
        // getMesh() has no const overload.
        scene::IAnimatedMesh* mesh = static_cast<scene::IAnimatedMeshSceneNode*>(const_cast<scene::ISceneNode*>(node))->getMesh();
        if (mesh && mesh->getFrameCount() > 1)
            slack = 0.75f;
    }
    box.MinEdge -= core::vector3df(slack);
    box.MaxEdge += core::vector3df(slack);

    ++m_current.tested;
    if (!m_culler.isOccluded(box))
        return false;
    ++m_current.hidden;
    return true;
}
