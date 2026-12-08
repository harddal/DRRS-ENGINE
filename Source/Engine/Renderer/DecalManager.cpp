#include "Engine/Renderer/DecalManager.h"

#include <cmath>
#include <cstdlib>

#include <spdlog/spdlog.h>

#include "Engine/Brush/BrushManager.h"
#include "Engine/Prop/PropManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Engine/World/WorldManager.h"

using namespace irr;

void DecalShaderCallback::OnSetConstants(video::IMaterialRendererServices* services, s32)
{
    int decalSlot = 0, prepassSlot = 14;
    services->setPixelShaderConstant("tDecal",   &decalSlot,   1);
    services->setPixelShaderConstant("tPrepass", &prepassSlot, 1);

    // Row-major matrix4 uploaded exactly like the engine's other matrices
    // (glUniformMatrix4fv, transpose = false — matches shader-side M * v).
    services->setPixelShaderConstant("uDecalInv", decalInv.pointer(), 16);

    float dir[3] = { dirView.X, dirView.Y, dirView.Z };
    services->setPixelShaderConstant("uDecalDirView", dir, 3);
    services->setPixelShaderConstant("uFade", &fade, 1);
    services->setPixelShaderConstant("uReceiverId", &receiverId, 1);

    // Same projection extents SSAO uses for view-space reconstruction.
    float projTan[2] = { 1.0f, 1.0f };
    if (auto* cam = RenderManager::Get()->sceneManager()->getActiveCamera())
    {
        const float ty = tanf(cam->getFOV() * 0.5f);
        projTan[0] = ty * cam->getAspectRatio();
        projTan[1] = ty;
    }
    services->setPixelShaderConstant("uProjTan", projTan, 2);
}

DecalManager::DecalManager()
{
    auto* rm = RenderManager::Get();

    // Popped from the back, so ids hand out from 1 upward.
    for (u32 id = RECEIVER_UNOWNED - 1; id > RECEIVER_WORLD; --id)
        m_freeIds.push_back(id);

    m_callback = new DecalShaderCallback();
    m_material = rm->gpu()->addHighLevelShaderMaterialFromFiles(
        "content/shader/decal.vert", "main", video::EVST_VS_2_0,
        "content/shader/decal.frag", "main", video::EPST_PS_2_0,
        m_callback, video::EMT_ONETEXTURE_BLEND, 0, video::EGSL_DEFAULT);
    if (m_material < 0)
        spdlog::error("DecalManager: decal shader compile failure");

    // Hand-built unit cube (±0.5) so the shader's |local| <= 0.5 volume test is
    // guaranteed to match the rendered box.
    {
        auto* buf = new scene::SMeshBuffer();
        const video::SColor c(255, 255, 255, 255);
        const float h = 0.5f;
        const core::vector3df corners[8] = {
            {-h,-h,-h}, { h,-h,-h}, { h, h,-h}, {-h, h,-h},
            {-h,-h, h}, { h,-h, h}, { h, h, h}, {-h, h, h}
        };
        for (const auto& p : corners)
            buf->Vertices.push_back(video::S3DVertex(p.X, p.Y, p.Z, 0, 0, -1, c, 0, 0));
        const u16 idx[36] = {
            0,2,1, 0,3,2,   // -z
            4,5,6, 4,6,7,   // +z
            0,1,5, 0,5,4,   // -y
            3,6,2, 3,7,6,   // +y
            0,7,3, 0,4,7,   // -x
            1,2,6, 1,6,5    // +x
        };
        for (u16 i : idx)
            buf->Indices.push_back(i);
        buf->recalculateBoundingBox();

        m_boxMesh = new scene::SMesh();
        m_boxMesh->addMeshBuffer(buf);
        buf->drop();
        m_boxMesh->recalculateBoundingBox();
    }
}

DecalManager::~DecalManager()
{
    clear();   // drops the grab() held on every owner node

    if (m_boxMesh)
        m_boxMesh->drop();

    // Reference-counted, not owned: the decal material's GLSL renderer
    // grab()bed it and drop()s it when the driver is destroyed, which happens
    // AFTER this (RenderManager drops the device last). A delete here freed it
    // under that renderer -- see the matching note in ~RenderManager.
    if (m_callback)
    {
        m_callback->drop();
        m_callback = nullptr;
    }
}

void DecalManager::clear()
{
    for (auto& d : m_decals)
        releaseOwner(d);
    m_decals.clear();

    m_staticSurfaces.clear();
    m_staticDirty = true;
}

// Static world: brush chunks, static props (and their play-mode vegetation
// batches), and ET_STATIC entity meshes. These share receiver id 0, so a
// decal spawned on one still wraps onto its neighbours - brush chunks are
// spatial cells, and a blood pool straddling a cell boundary would otherwise
// be cut in half. Everything not listed here counts as movable.
void DecalManager::rebuildStaticSurfaces()
{
    m_staticSurfaces.clear();

    if (auto* bm = BrushManager::Get())
        bm->forEachChunkNode([this](scene::ISceneNode* n) { m_staticSurfaces.insert(n); });

    if (auto* pm = PropManager::Get())
    {
        for (const auto& prop : pm->getAllProps())
            if (prop.node)
                m_staticSurfaces.insert(prop.node);
        for (const auto& batch : pm->getVegetationBatches())
            if (batch.node)
                m_staticSurfaces.insert(batch.node);
    }

    if (auto* wm = WorldManager::Get())
    {
        for (const auto& e : wm->renderSystem()->getEntities())
        {
            if (!e.hasComponent<MeshComponent>() ||
                e.getComponent<DescriptorComponent>().type != ET_STATIC)
                continue;
            if (auto* node = e.getComponent<MeshComponent>().node)
                m_staticSurfaces.insert(node);
        }
    }

    m_staticDirty = false;
}

bool DecalManager::canCarryDecals(scene::ISceneNode* node)
{
    // Skinned = some joint actually carries vertex weights. Joint count alone
    // says nothing: the glTF/b3d loaders make a joint of every scene-graph
    // node, so a static barrel can report several.
    if (node->getType() == scene::ESNT_ANIMATED_MESH)
    {
        auto* mesh = static_cast<scene::IAnimatedMeshSceneNode*>(node)->getMesh();
        if (mesh && mesh->getMeshType() == scene::EAMT_SKINNED)
        {
            const auto& joints = static_cast<scene::ISkinnedMesh*>(mesh)->getAllJoints();
            for (u32 j = 0; j < joints.size(); ++j)
                if (joints[j] && !joints[j]->Weights.empty())
                    return false;
        }
    }

    // drawPrePass() skips transparent materials, so a node made only of them
    // never shows up there to be painted.
    auto* driver = RenderManager::Get()->driver();
    for (u32 i = 0; i < node->getMaterialCount(); ++i)
    {
        auto* rnd = driver->getMaterialRenderer(node->getMaterial(i).MaterialType);
        if (!rnd || !rnd->isTransparent())
            return true;
    }
    return false;
}

bool DecalManager::isStaticSurface(scene::ISceneNode* node)
{
    if (m_staticDirty)
        rebuildStaticSurfaces();
    return m_staticSurfaces.count(node) != 0;
}

u32 DecalManager::receiverId(scene::ISceneNode* node)
{
    if (!m_owners.empty())
    {
        auto it = m_owners.find(node);
        if (it != m_owners.end())
            return it->second.id;
    }
    return isStaticSurface(node) ? RECEIVER_WORLD : RECEIVER_UNOWNED;
}

u32 DecalManager::acquireOwner(scene::ISceneNode* node)
{
    auto it = m_owners.find(node);
    if (it != m_owners.end())
    {
        ++it->second.refs;
        return it->second.id;
    }

    // Out of ids (254 distinct movable things all carrying decals at once):
    // share one. Two owners on one id paint each other only where they overlap
    // a decal box, which is the old behaviour confined to that pair.
    u32 id;
    if (!m_freeIds.empty())
    {
        id = m_freeIds.back();
        m_freeIds.pop_back();
    }
    else
    {
        id = 1 + (m_shareCursor++ % (RECEIVER_UNOWNED - 1));
    }

    ++m_idUsers[id];
    m_owners.emplace(node, OwnerSlot{ id, 1 });
    return id;
}

void DecalManager::releaseOwner(Decal& d)
{
    if (!d.owner)
        return;

    auto it = m_owners.find(d.owner);
    if (it != m_owners.end() && --it->second.refs == 0)
    {
        const u32 id = it->second.id;
        if (--m_idUsers[id] == 0)
            m_freeIds.push_back(id);
        m_owners.erase(it);
    }

    d.owner->drop();
    d.owner = nullptr;
}

void DecalManager::eraseAt(size_t index)
{
    releaseOwner(m_decals[index]);
    m_decals.erase(m_decals.begin() + index);
}

void DecalManager::spawn(const core::vector3df& pos,
                         const core::vector3df& normal,
                         float size,
                         const std::string& texture,
                         float lifetime,
                         DECAL_CLASS cls,
                         scene::ISceneNode* surface)
{
    auto* rm  = RenderManager::Get();
    auto* tex = rm->driver()->getTexture(texture.c_str());
    if (!tex)
    {
        spdlog::warn("DecalManager: missing decal texture '{}'", texture);
        return;
    }

    core::vector3df n = normal;
    if (n.getLengthSQ() < 0.0001f)
        n.set(0, 1, 0);
    n.normalize();

    // Basis: box +Z looks INTO the surface (projection direction = -normal),
    // X/Y span the decal face, rolled by a random angle for variety.
    core::vector3df z = -n;
    core::vector3df helper = (fabsf(z.Y) < 0.99f) ? core::vector3df(0, 1, 0)
                                                  : core::vector3df(1, 0, 0);
    core::vector3df x = helper.crossProduct(z).normalize();
    core::vector3df y = z.crossProduct(x).normalize();

    const float roll = static_cast<float>(rand() % 360) * core::DEGTORAD;
    core::vector3df rx = x * cosf(roll) + y * sinf(roll);
    core::vector3df ry = y * cosf(roll) - x * sinf(roll);

    // Row-major with row basis vectors (Irrlicht convention: v * M).
    // Box depth is half the face size — enough surface tolerance without
    // grabbing unrelated geometry behind thin walls.
    Decal d;
    d.world[0] = rx.X * size;        d.world[1] = rx.Y * size;        d.world[2]  = rx.Z * size;        d.world[3]  = 0;
    d.world[4] = ry.X * size;        d.world[5] = ry.Y * size;        d.world[6]  = ry.Z * size;        d.world[7]  = 0;
    d.world[8] = z.X * size * 0.5f;  d.world[9] = z.Y * size * 0.5f;  d.world[10] = z.Z * size * 0.5f;  d.world[11] = 0;
    d.world[12] = pos.X;             d.world[13] = pos.Y;             d.world[14] = pos.Z;              d.world[15] = 1;

    if (!d.world.getInverse(d.invWorld))
        return;

    d.dir     = z;
    d.texture = tex;
    d.life    = lifetime;
    d.maxLife = lifetime;
    d.cls     = cls;

    // Which surface was hit. Most callers only have a point and a normal, so
    // re-probe a short way either side of the surface along the normal.
    if (!surface)
    {
        const float probe = core::max_(0.05f, size * 0.25f);
        const RaycastResultData hit = rm->raycastWorldPosition(pos + n * probe, pos - n * probe, true);
        if (hit.hit)
            surface = hit.node;
    }

    // Movable surface: store the box in the node's space and ride it. The hit
    // point came from the node's triangle selector, which is transformed by
    // this same absolute transformation, so the box lands where it was shot.
    // With no surface at all the decal stays world-static (receiver 0).
    if (surface && !isStaticSurface(surface) && canCarryDecals(surface))
    {
        core::matrix4 ownerInv;
        if (surface->getAbsoluteTransformation().getInverse(ownerInv))
        {
            d.local    = ownerInv * d.world;   // world = ownerAbs * local
            d.receiver = acquireOwner(surface);
            d.owner    = surface;
            surface->grab();
        }
    }

    if (m_decals.size() >= MAX_DECALS)
    {
        // Evict the oldest decal of the same class, so a gore burst cannot wipe
        // out the player's bullet holes (or vice versa). Falls back to the
        // outright oldest when this class holds nothing yet.
        size_t victim = 0;

        for (size_t i = 0; i < m_decals.size(); ++i)
        {
            if (m_decals[i].cls == cls) { victim = i; break; }
        }

        eraseAt(victim);
    }

    m_decals.push_back(d);
}

void DecalManager::update(float dt)
{
    // Once a frame: props, chunks and entities come and go.
    m_staticDirty = true;

    for (size_t i = 0; i < m_decals.size();)
    {
        Decal& d = m_decals[i];
        d.life -= dt;

        // An owner with no parent has been removed from the scene (prop
        // destroyed or fractured, gib retired); only our grab() keeps it alive.
        if (d.life <= 0.0f || (d.owner && !d.owner->getParent()))
            eraseAt(i);
        else
            ++i;
    }
}

void DecalManager::render()
{
    if (m_decals.empty() || m_material < 0 || !m_boxMesh)
        return;

    auto* driver = RenderManager::Get()->driver();
    const core::matrix4 view = driver->getTransform(video::ETS_VIEW);

    for (auto& d : m_decals)
    {
        if (d.owner)
        {
            // Hidden owner: not in the prepass, so there is nothing to paint.
            if (!d.owner->isTrulyVisible())
                continue;

            d.world = d.owner->getAbsoluteTransformation() * d.local;
            if (!d.world.getInverse(d.invWorld))
                continue;

            // Box +Z is the projection axis (row 2, see spawn()).
            d.dir.set(d.world[8], d.world[9], d.world[10]);
            d.dir.normalize();
        }

        m_callback->decalInv   = d.invWorld;
        m_callback->fade       = core::clamp(d.life / FADE_WINDOW, 0.0f, 1.0f);
        m_callback->receiverId = static_cast<float>(d.receiver);
        m_callback->dirView    = d.dir;
        view.rotateVect(m_callback->dirView);
        m_callback->dirView.normalize();

        video::SMaterial mat;
        mat.MaterialType      = static_cast<video::E_MATERIAL_TYPE>(m_material);
        // MODULATE: dst_new = dst * src; the shader outputs 1.0 outside the decal.
        mat.MaterialTypeParam = video::pack_textureBlendFunc(
            video::EBF_DST_COLOR, video::EBF_ZERO, video::EMFN_MODULATE_1X);
        mat.setTexture(0, d.texture);
        mat.ZBuffer          = video::ECFN_NEVER;   // 0 = depth test disabled
        mat.ZWriteEnable     = false;
        mat.Lighting         = false;
        // Back faces only — works with the camera inside the decal volume.
        mat.BackfaceCulling  = false;
        mat.FrontfaceCulling = true;

        driver->setTransform(video::ETS_WORLD, d.world);
        driver->setMaterial(mat);
        driver->drawMeshBuffer(m_boxMesh->getMeshBuffer(0));
    }
}
