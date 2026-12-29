#include "Engine/Prop/PropManager.h"

#include <fstream>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <map>

#include <spdlog/spdlog.h>

#include "Engine/Engine.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Renderer/FoliagePrep.h"
#include "Engine/Renderer/Lightmapper/LightmapBaker.h"
#include "Engine/Renderer/SplatMap.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Script/ScriptManager.h"
#include "Engine/Types.h"
#include "Engine/World/WorldManager.h"
#include "Engine/World/Systems/ScriptSystem.h"
#include "Utility/Utility.h"

using namespace irr;
using namespace core;
using namespace scene;
using namespace video;

PropManager* PropManager::s_Instance = nullptr;

PropManager::PropManager()
{
    s_Instance = this;
}

PropManager::~PropManager()
{
    clearAll();
    s_Instance = nullptr;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

uint32_t PropManager::addProp(StaticProp prop)
{
    prop.id = m_nextId++;

    // Runtime-only members are never inherited. Callers hand us a *copy* of an
    // existing prop (editor paste, mesh-path change, asset drop), and that copy
    // carries the source prop's lightmap / splat map / node / actor pointers.
    // Two props aliasing one MeshLightmap means the second lightmap bake frees
    // it twice (releaseLightmap in flushPendingUploads), and when the source was
    // removed first the pointer is already dangling. spawnNode fills node,
    // trimesh and (with collision on) physicsActor; the rest must start null.
    prop.lightmap     = nullptr;
    prop.splatMap     = nullptr;
    prop.node         = nullptr;
    prop.trimesh      = nullptr;
    prop.physicsActor = nullptr;
    prop.inBatch      = false;
    prop.interact     = false;
    prop.vars.clear();

    // Same reason as the pointers above: a copied ScriptInstance carries the
    // source's module name and hook pointers. detached() keeps the file, the
    // enabled flag and the tweaked [export] values, and drops the ownership.
    for (auto& script : prop.scripts)
        script = script.detached();

    spawnNode(prop);
    m_props.push_back(std::move(prop));

    compileScripts(m_props.back().id);
    return m_props.back().id;
}

void PropManager::removeProp(uint32_t id)
{
    // Scripts first, in a pass of their own: destroy() can call back in and add
    // or remove props, which reallocates m_props. Nothing below may hold an
    // iterator across it.
    teardownScripts(id);

    for (auto it = m_props.begin(); it != m_props.end(); ++it)
    {
        if (it->id != id) continue;

        // Clean up lightmap GPU texture
        if (it->lightmap && it->lightmap->texture && it->node)
        {
            for (u32 m = 0; m < it->node->getMaterialCount(); m++)
            {
                if (it->node->getMaterial(m).TextureLayer[1].Texture == it->lightmap->texture)
                    it->node->getMaterial(m).setTexture(1, nullptr);
            }
            RenderManager::Get()->driver()->removeTexture(it->lightmap->texture);
        }
        delete it->lightmap;

        if (it->physicsActor)
        {
            it->physicsActor->release();
            it->physicsActor = nullptr;
        }

        if (it->node)
        {
            RenderManager::forgetNodeTriangleCache(it->node);
            it->node->remove();
        }

        m_props.erase(it);
        return;
    }
}

void PropManager::clearAll()
{
    for (auto& batch : m_vegetationBatches)
        if (batch.node)
        {
            RenderManager::forgetNodeTriangleCache(batch.node);
            batch.node->remove();
        }
    m_vegetationBatches.clear();
    m_batchedMode = false;

    // Same reason as removeProp: destroy() can add or remove props, so every
    // script comes down first, by index, before anything holds a reference.
    for (size_t i = 0; i < m_props.size(); ++i)
        if (!m_props[i].scripts.empty())
            teardownScripts(m_props[i].id);

    for (auto& prop : m_props)
    {
        if (prop.lightmap)
        {
            if (prop.lightmap->texture && prop.node)
            {
                for (u32 m = 0; m < prop.node->getMaterialCount(); m++)
                {
                    if (prop.node->getMaterial(m).TextureLayer[1].Texture == prop.lightmap->texture)
                        prop.node->getMaterial(m).setTexture(1, nullptr);
                }
                RenderManager::Get()->driver()->removeTexture(prop.lightmap->texture);
            }
            delete prop.lightmap;
        }

        if (prop.physicsActor)
        {
            prop.physicsActor->release();
            prop.physicsActor = nullptr;
        }

        if (prop.node)
        {
            RenderManager::forgetNodeTriangleCache(prop.node);
            prop.node->remove();
        }
    }
    m_props.clear();
    m_nextId = 0;
}

// ---------------------------------------------------------------------------
// Access
// ---------------------------------------------------------------------------

StaticProp* PropManager::getProp(uint32_t id)
{
    for (auto& prop : m_props)
        if (prop.id == id) return &prop;
    return nullptr;
}

void PropManager::applyTransform(uint32_t id)
{
    StaticProp* prop = getProp(id);
    if (!prop || !prop->node) return;

    prop->node->setPosition(prop->position);
    prop->node->setRotation(prop->rotation);
    prop->node->setScale(prop->scale);
    prop->node->updateAbsolutePosition();

    if (prop->physicsActor)
    {
        physx::PxTransform t(
            physx::PxVec3(prop->position.X, prop->position.Y, prop->position.Z),
            Math::EulerToQuaternion(prop->rotation));
        prop->physicsActor->setGlobalPose(t);
    }
}

void PropManager::applyShaders(uint32_t id)
{
    StaticProp* prop = getProp(id);
    if (!prop || !prop->node) return;
    applyNodeShaders(*prop);
}

void PropManager::applyAnimation(uint32_t id)
{
    StaticProp* prop = getProp(id);
    if (!prop) return;
    applyNodeAnimation(*prop);
}

void PropManager::applyCollision(uint32_t id)
{
    StaticProp* prop = getProp(id);
    if (!prop || !prop->trimesh || !PhysicsManager::Get()) return;

    if (prop->physicsActor)
    {
        prop->physicsActor->release();
        prop->physicsActor = nullptr;
    }

    if (!prop->hasCollision) return;

    physx::PxVec3 pxPos(prop->position.X, prop->position.Y, prop->position.Z);
    physx::PxVec3 pxScale(prop->scale.X, prop->scale.Y, prop->scale.Z);
    physx::PxQuat pxRot = Math::EulerToQuaternion(prop->rotation);

    irr::scene::IMesh* cookedMesh = prop->trimesh->getMesh(0);
    if (prop->useConvexCollision)
        PhysicsManager::Get()->cookConvexMeshFromMemory(cookedMesh, prop->physicsActor, pxPos, pxRot, pxScale);
    else
        PhysicsManager::Get()->cookStaticTriangleMeshFromMemory(cookedMesh, prop->physicsActor, pxPos, pxRot, pxScale);
}

StaticProp* PropManager::getPropFromNode(irr::scene::ISceneNode* node)
{
    if (!node) return nullptr;
    for (auto& prop : m_props)
        if (prop.node == node) return &prop;
    return nullptr;
}

// ---------------------------------------------------------------------------
// Scripting
// ---------------------------------------------------------------------------

StaticProp* PropManager::getPropFromHandle(unsigned int handle)
{
    if (!isPropHandle(handle)) return nullptr;
    return getProp(propIdFromHandle(handle));
}

void PropManager::compileScripts(uint32_t id)
{
    StaticProp* prop = getProp(id);
    if (!prop) return;

    auto* world = WorldManager::Get();
    if (!world || !ScriptManager::Get()) return;

    for (auto& script : prop->scripts)
    {
        // An instance the editor already compiled keeps its module.
        if (script.file.empty() || !script.module.empty()) continue;

        // compileInstance, not compile: it registers the file for hot reload.
        world->scriptSystem()->compileInstance(script);
    }
}

void PropManager::teardownScripts(uint32_t id)
{
    if (!ScriptManager::Get()) return;

    const int handle = static_cast<int>(propHandleFromId(id));

    StaticProp* prop = getProp(id);
    if (!prop) return;

    // Reverse list order, mirroring setup. The prop is re-resolved on every
    // step: destroy() can add or remove props and reallocate m_props.
    for (size_t i = prop->scripts.size(); i-- > 0; )
    {
        // A previous destroy() may have removed instances from this very prop.
        if (i >= prop->scripts.size()) continue;

        ScriptSystem::teardownInstance(prop->scripts[i], handle);

        prop = getProp(id);
        if (!prop) return;
    }

    prop->vars.clear();
    prop->interact = false;
}

bool PropManager::hasAnyScripts() const
{
    for (const auto& prop : m_props)
        if (!prop.scripts.empty()) return true;
    return false;
}

bool PropManager::requestInteract(irr::scene::ISceneNode* node)
{
    StaticProp* prop = getPropFromNode(node);
    if (!prop) return false;

    bool any = false;
    for (const auto& script : prop->scripts)
        if (script.enabled && script.hook(ScriptHook::Interaction)) { any = true; break; }

    if (!any) return false;

    prop->interact = true;
    return true;
}

bool PropManager::isInteractableNode(irr::scene::ISceneNode* node)
{
    StaticProp* prop = getPropFromNode(node);
    if (!prop) return false;

    for (const auto& script : prop->scripts)
        if (script.enabled && script.hook(ScriptHook::Interaction)) return true;

    return false;
}

// ---------------------------------------------------------------------------
// Internal — node spawning
// ---------------------------------------------------------------------------

// Irrlicht's selectors read the raw vertices, but the parts of an animated glTF
// carry their node transform on the buffer (see bufferTransform() in
// PhysicsManager.cpp), so shots hit a phantom at the wrong place and scale. Such
// a prop gets a selector over its first frame instead; its raw vertices never
// moved with the animation either.
static ITriangleSelector* createPropSelector(ISceneManager* smgr, const StaticProp& prop)
{
    IMesh* mesh = prop.trimesh->getMeshType() == EAMT_SKINNED ? prop.trimesh->getMesh(0) : nullptr;

    bool offset = false;
    for (u32 b = 0; mesh && b < mesh->getMeshBufferCount(); ++b)
        offset |= !static_cast<SSkinMeshBuffer*>(mesh->getMeshBuffer(b))->Transformation.isIdentity();
    if (!offset)
        return smgr->createTriangleSelector(prop.node);

    SMesh* placed = new SMesh();
    for (u32 b = 0; b < mesh->getMeshBufferCount(); ++b)
    {
        const auto* src = static_cast<SSkinMeshBuffer*>(mesh->getMeshBuffer(b));
        auto* dst = new SMeshBuffer();
        dst->Vertices.set_used(src->getVertexCount());
        for (u32 v = 0; v < src->getVertexCount(); ++v)
        {
            dst->Vertices[v].Pos = src->getPosition(v);
            src->Transformation.transformVect(dst->Vertices[v].Pos);
        }
        dst->Indices = src->Indices;
        placed->addMeshBuffer(dst);
        dst->drop();
    }

    ITriangleSelector* selector = smgr->createTriangleSelector(placed, prop.node);   // copies the triangles
    placed->drop();
    return selector;
}

void PropManager::spawnNode(StaticProp& prop)
{
    if (prop.mesh.empty()) return;

    auto* smgr   = RenderManager::Get()->sceneManager();
    auto* driver = RenderManager::Get()->driver();

    // Extension-routed load. Goes through RenderManager::loadMesh so props get
    // the same backend routing AND the same exception containment as every
    // other caller — this used to hand-roll the dispatch, leaving the glTF
    // branch unguarded while only the fbx branch had a try/catch.
    prop.trimesh = RenderManager::Get()->loadMesh(prop.mesh);
    if (!prop.trimesh)
    {
        spdlog::error("PropManager::spawnNode: failed to load '{}'", prop.mesh);
        return;
    }

    if (!prop.trimesh)
    {
        spdlog::error("PropManager::spawnNode: failed to load mesh '{}'", prop.mesh);
        return;
    }

    // Upload once into VBOs. The importers' skinned buffers default to
    // EHM_NEVER, which makes the GL driver re-send every vertex from system
    // memory on EVERY draw of EVERY pass — with ~2,600 7-9k-vertex trees that
    // was most of the frame. Entities get the same hint in RenderSystem.
    // FoliagePrep edits these vertices later and marks them dirty itself.
    prop.trimesh->setHardwareMappingHint(EHM_STATIC);

    // Leave node ID at -1 (Irrlicht default) — props are selected by node pointer,
    // not by numeric ID, so they never conflict with ECS entity IDs.
    prop.node = smgr->addAnimatedMeshSceneNode(prop.trimesh);
    if (!prop.node) return;

    // Real frustum-plane test. Irrlicht's default EAC_BOX tests against the
    // frustum's own AABB, which for a long perspective frustum spans most of
    // the level, so drawAll() drew trees behind the camera.
    prop.node->setAutomaticCulling(EAC_FRUSTUM_BOX);

    // Apply textures
    for (auto i = 0U; i < prop.textures.size(); ++i)
        prop.node->setMaterialTexture(i, driver->getTexture(prop.textures[i].c_str()));

    // Material flags — same as RenderSystem
    prop.node->setMaterialFlag(EMF_ANTI_ALIASING,       true);
    prop.node->setMaterialFlag(EMF_GOURAUD_SHADING,     false);
    prop.node->setMaterialFlag(EMF_LIGHTING,             true);
    prop.node->setMaterialFlag(EMF_NORMALIZE_NORMALS,    true);
    prop.node->setMaterialFlag(EMF_BILINEAR_FILTER,      false);
    prop.node->setMaterialFlag(EMF_TRILINEAR_FILTER,     true);
    prop.node->setMaterialFlag(EMF_ANISOTROPIC_FILTER,   true);

	for (auto i = 0; i < prop.node->getMaterialCount(); i++)
	{
		prop.node->getMaterial(i).Shininess = prop.roughness;
		prop.node->getMaterial(i).SpecularColor.setAlpha(static_cast<irr::u32>(prop.emissive * 255.0f));
	}

    // Apply transform
    prop.node->setPosition(prop.position);
    prop.node->setRotation(prop.rotation);
    prop.node->setScale(prop.scale);
    prop.node->updateAbsolutePosition();

    applyNodeAnimation(prop);

    // Triangle selector: editor picking and bullet traces, mesh-exact.
    ITriangleSelector* selector = createPropSelector(smgr, prop);
    if (selector)
    {
        prop.node->setTriangleSelector(selector);
        selector->drop();
    }

    applyNodeShaders(prop);

    if (prop.hasCollision && prop.trimesh && PhysicsManager::Get())
    {
        physx::PxVec3 pxPos(prop.position.X, prop.position.Y, prop.position.Z);
        physx::PxVec3 pxScale(prop.scale.X, prop.scale.Y, prop.scale.Z);
        physx::PxQuat pxRot = Math::EulerToQuaternion(prop.rotation);

        irr::scene::IMesh* cookedMesh = prop.trimesh->getMesh(0);
        if (prop.useConvexCollision)
            PhysicsManager::Get()->cookConvexMeshFromMemory(cookedMesh, prop.physicsActor, pxPos, pxRot, pxScale);
        else
            PhysicsManager::Get()->cookStaticTriangleMeshFromMemory(cookedMesh, prop.physicsActor, pxPos, pxRot, pxScale);
    }
}

// ---------------------------------------------------------------------------
// applyNodeAnimation
// A prop node is an IAnimatedMeshSceneNode whether or not its mesh moves, and
// by default it plays at the rate the importer stamped on the mesh
// (IAnimatedMesh::getAnimationSpeed). animationFPS overrides that per prop so
// the same .glb can tick slowly in one place and fast in another; 0 hands the
// node back to the mesh's own rate. Harmless on a one-frame mesh.
// ---------------------------------------------------------------------------
void PropManager::applyNodeAnimation(StaticProp& prop)
{
    if (!prop.node) return;

    const irr::f32 meshRate = prop.trimesh ? prop.trimesh->getAnimationSpeed() : 0.0f;
    prop.node->setAnimationSpeed(prop.animationFPS != 0.0f
                                 ? static_cast<irr::f32>(prop.animationFPS)
                                 : meshRate);
}

void PropManager::applyNodeShaders(StaticProp& prop)
{
    if (!prop.node) return;

    const irr::s32 defaultMat = static_cast<irr::s32>(ShaderMaterialManager::get(prop.defaultShader));

    for (u32 b = 0; b < prop.node->getMaterialCount(); ++b)
        prop.node->getMaterial(b).MaterialType = static_cast<E_MATERIAL_TYPE>(defaultMat);

    for (auto& ovr : prop.bufferShaderOverrides)
    {
        if (ovr.bufferIndex < prop.node->getMaterialCount())
        {
            const irr::s32 ovrMat = static_cast<irr::s32>(ShaderMaterialManager::get(ovr.shaderName));
            prop.node->getMaterial(ovr.bufferIndex).MaterialType = static_cast<E_MATERIAL_TYPE>(ovrMat);
        }
    }

    prop.node->setMaterialFlag(EMF_BACK_FACE_CULLING, !prop.isVegetation);

    // Apply generic MaterialTypeParams to all buffers; shader-specific blocks below may override.
    for (u32 b = 0; b < prop.node->getMaterialCount(); ++b)
        for (u32 p = 0; p < 8; ++p)
            prop.node->getMaterial(b).MaterialTypeParams[p] = prop.materialTypeParams[p];

    if (prop.defaultShader == "crystal" || prop.defaultShader == "phong_perpixel_transparent")
    {
        const irr::s32 crystalMat = static_cast<irr::s32>(
            ShaderMaterialManager::get("phong_perpixel_transparent"));

        for (u32 b = 0; b < prop.node->getMaterialCount(); ++b)
        {
            auto& m = prop.node->getMaterial(b);
            m.MaterialType              = static_cast<E_MATERIAL_TYPE>(crystalMat);
            m.MaterialTypeParams[2]     = prop.crystalGlow;    // uFresnelStrength
            m.MaterialTypeParams[3]     = prop.crystalShimmer; // uFresnelPower
            m.DiffuseColor.setAlpha(static_cast<irr::u32>(prop.crystalTransparency * 255.0f));
            m.BackfaceCulling           = false;
        }
    }

    // Canopy normals + canopy AO on leaf buffers (see FoliagePrep.h). Runs on
    // the shared mesh at spawn, so rebuildVegetationBatches() — which copies
    // these vertices — always sees the prepared data.
    if (prop.trimesh && FoliagePrep::usesFoliageShader(prop.node))
        FoliagePrep::prepareMesh(prop.trimesh, prop.node);
}

// ---------------------------------------------------------------------------
// Per-frame update — vegetation distance culling
// ---------------------------------------------------------------------------

void PropManager::update()
{
    auto* cam = RenderManager::Get()->sceneManager()->getActiveCamera();
    if (!cam) return;

    const vector3df camPos = cam->getAbsolutePosition();

    // The global draw distance (RenderConfiguration::propCullDistance) covers
    // props without a distance of their own. Not vegetation, which is painted
    // with one. Off while editing: a level is laid out from far away.
    float drawDistance = RenderManager::Get()->propCullDistance();
    if (Engine::Get()->stateManager()->current() == ESID_EDITOR)
        drawDistance = 0.0f;
    // A scope brings the distance closer: keep a prop the same size on screen
    // when it goes, whatever the zoom. 72 degrees is the unzoomed view.
    drawDistance *= std::max(1.0f, std::tan(36.0f * DEGTORAD) / std::tan(cam->getFOV() * 0.5f));

    for (auto& prop : m_props)
    {
        if (!prop.node) continue;
        if (m_batchedMode && prop.inBatch) continue;
        const float dist = (prop.node->getAbsolutePosition() - camPos).getLength();

        if (prop.cullDistance > 0.0f)
            prop.node->setVisible(dist <= prop.cullDistance);

        bool tooFar = drawDistance > 0.0f && prop.cullDistance <= 0.0f && !prop.isVegetation &&
                      dist > drawDistance;
        if (tooFar)
        {
            // Big props are still big on screen at that distance, so they stay in
            // proportion: a 12 m machine goes at three times the setting.
            const float FULL_SIZE = 4.0f;
            const vector3df extent = prop.node->getTransformedBoundingBox().getExtent();
            const float size = std::max(extent.X, std::max(extent.Y, extent.Z));
            tooFar = dist > drawDistance * std::max(1.0f, size / FULL_SIZE);
        }

        // Not setVisible(): ray queries skip invisible nodes, so shots would pass
        // through a distant prop.
        const u32 culling = prop.node->getAutomaticCulling();
        const u32 wanted  = tooFar ? (culling | EAC_APP_HIDDEN) : (culling & ~static_cast<u32>(EAC_APP_HIDDEN));
        if (wanted != culling)
            prop.node->setAutomaticCulling(wanted);
    }

    // Batches sit at the origin with world-space vertices, so the mesh box is
    // the world box. Cull on the distance to its nearest point.
    for (auto& batch : m_vegetationBatches)
    {
        if (!batch.node || batch.cullDistance <= 0.0f) continue;
        const aabbox3df& bb = batch.node->getBoundingBox();
        const vector3df nearest(core::clamp(camPos.X, bb.MinEdge.X, bb.MaxEdge.X),
                                core::clamp(camPos.Y, bb.MinEdge.Y, bb.MaxEdge.Y),
                                core::clamp(camPos.Z, bb.MinEdge.Z, bb.MaxEdge.Z));
        batch.node->setVisible(nearest.getDistanceFromSQ(camPos) <=
                               batch.cullDistance * batch.cullDistance);
    }
}

// ---------------------------------------------------------------------------
// Vegetation batching
// ---------------------------------------------------------------------------

void PropManager::rebuildVegetationBatches()
{
    for (auto& batch : m_vegetationBatches)
        if (batch.node)
        {
            RenderManager::forgetNodeTriangleCache(batch.node);
            batch.node->remove();
        }
    m_vegetationBatches.clear();

    // Keyed by (mesh, castShadows): the shadow pass can only skip a whole batch
    // node, so casting and non-casting props must not share one.
    std::map<std::pair<std::string, bool>, std::vector<StaticProp*>> groups;
    for (auto& prop : m_props)
    {
        prop.inBatch = false;
        if (prop.isVegetation && prop.trimesh && prop.node)
            groups[{ prop.mesh, prop.castShadows }].push_back(&prop);
    }

    if (groups.empty()) return;

    auto* smgr   = RenderManager::Get()->sceneManager();
    auto* driver = RenderManager::Get()->driver();

    // Maximum vertices per merged mesh buffer before splitting into a new node.
    // u16 indices cap out at 65535; 60000 gives a small safety margin.
    const u32 MAX_VERTS = 60000u;

    // Merging copies every instance's vertices. A full tree (7-9k verts) fits
    // only ~8 to a batch, so merging saves few draw calls and costs a copy of
    // each tree. Heavy meshes stay as individual nodes that share one mesh
    // and keep their per-prop cullDistance.
    const u32 MAX_BATCHED_VERTS_PER_PROP = 2048u;

    for (auto it = groups.begin(); it != groups.end(); ++it)
    {
        const std::string& meshPath            = it->first.first;
        const bool         castShadows         = it->first.second;
        std::vector<StaticProp*>& propList     = it->second;

        if (propList.empty()) continue;

        StaticProp* first = propList[0];
        IMesh* templateMesh = first->trimesh->getMesh(0);
        if (!templateMesh) continue;

        const u32 bufCount = templateMesh->getMeshBufferCount();

        // Total vertices per prop instance (sum across all buffers)
        u32 vertsPerProp = 0;
        for (u32 b = 0; b < bufCount; ++b)
            vertsPerProp += templateMesh->getMeshBuffer(b)->getVertexCount();
        if (vertsPerProp == 0 || vertsPerProp > MAX_BATCHED_VERTS_PER_PROP) continue;

        const u32 propsPerBatch = std::max(1u, MAX_VERTS / vertsPerProp);
        const u32 totalProps    = static_cast<u32>(propList.size());

        // Per-buffer joint correction: IrrAssimp stores each Assimp node's transform as a
        // joint LocalMatrix/GlobalMatrix and links mesh buffers via AttachedMeshes.  Irrlicht
        // applies this during skinMesh(), but the raw IMeshBuffer vertices are in Assimp-local
        // space.  We must bake the joint GlobalMatrix into the batch vertices so the result
        // matches what IAnimatedMeshSceneNode would render.
        std::vector<matrix4> bufferJointMatrix(bufCount); // identity by default
        irr::scene::ISkinnedMesh* skinned =
            dynamic_cast<irr::scene::ISkinnedMesh*>(first->trimesh);
        if (skinned)
        {
            const irr::core::array<irr::scene::ISkinnedMesh::SJoint*>& joints =
                skinned->getAllJoints();
            for (u32 j = 0; j < joints.size(); ++j)
            {
                for (u32 k = 0; k < joints[j]->AttachedMeshes.size(); ++k)
                {
                    const u32 bufIdx = joints[j]->AttachedMeshes[k];
                    if (bufIdx < bufCount)
                        bufferJointMatrix[bufIdx] = joints[j]->GlobalMatrix;
                }
            }
        }

        for (u32 start = 0; start < totalProps; start += propsPerBatch)
        {
            const u32 end = start + propsPerBatch < totalProps ? start + propsPerBatch : totalProps;

            SMesh* mergedMesh = new SMesh();

            for (u32 b = 0; b < bufCount; ++b)
            {
                IMeshBuffer* tmpl      = templateMesh->getMeshBuffer(b);
                const u32 srcVCount    = tmpl->getVertexCount();
                const u32 srcICount    = tmpl->getIndexCount();
                const u16* srcIndices  = static_cast<const u16*>(tmpl->getIndices());

                if (tmpl->getVertexType() == EVT_2TCOORDS)
                {
                    const S3DVertex2TCoords* srcVerts =
                        static_cast<const S3DVertex2TCoords*>(tmpl->getVertices());

                    SMeshBufferLightMap* out = new SMeshBufferLightMap();
                    out->Vertices.reallocate(srcVCount * (end - start));
                    out->Indices.reallocate(srcICount  * (end - start));

                    for (u32 pi = start; pi < end; ++pi)
                    {
                        matrix4 fullTransform = propList[pi]->node->getAbsoluteTransformation();
                        fullTransform *= bufferJointMatrix[b];
                        const u16 base = static_cast<u16>(out->Vertices.size());
                        for (u32 vi = 0; vi < srcVCount; ++vi)
                        {
                            S3DVertex2TCoords v = srcVerts[vi];
                            fullTransform.transformVect(v.Pos);
                            fullTransform.rotateVect(v.Normal);
                            out->Vertices.push_back(v);
                        }
                        for (u32 ii = 0; ii < srcICount; ++ii)
                            out->Indices.push_back(base + srcIndices[ii]);
                    }
                    out->recalculateBoundingBox();
                    mergedMesh->addMeshBuffer(out);
                    out->drop();
                }
                else
                {
                    // EVT_STANDARD or EVT_TANGENTS (downcast tangents to standard)
                    SMeshBuffer* out = new SMeshBuffer();
                    out->Vertices.reallocate(srcVCount * (end - start));
                    out->Indices.reallocate(srcICount  * (end - start));

                    for (u32 pi = start; pi < end; ++pi)
                    {
                        matrix4 fullTransform = propList[pi]->node->getAbsoluteTransformation();
                        fullTransform *= bufferJointMatrix[b];
                        const u16 base = static_cast<u16>(out->Vertices.size());

                        if (tmpl->getVertexType() == EVT_TANGENTS)
                        {
                            const S3DVertexTangents* srcVerts =
                                static_cast<const S3DVertexTangents*>(tmpl->getVertices());
                            for (u32 vi = 0; vi < srcVCount; ++vi)
                            {
                                S3DVertex v;
                                v.Pos     = srcVerts[vi].Pos;    fullTransform.transformVect(v.Pos);
                                v.Normal  = srcVerts[vi].Normal; fullTransform.rotateVect(v.Normal);
                                v.Color   = srcVerts[vi].Color;
                                v.TCoords = srcVerts[vi].TCoords;
                                out->Vertices.push_back(v);
                            }
                        }
                        else
                        {
                            const S3DVertex* srcVerts =
                                static_cast<const S3DVertex*>(tmpl->getVertices());
                            for (u32 vi = 0; vi < srcVCount; ++vi)
                            {
                                S3DVertex v = srcVerts[vi];
                                fullTransform.transformVect(v.Pos);
                                fullTransform.rotateVect(v.Normal);
                                out->Vertices.push_back(v);
                            }
                        }
                        for (u32 ii = 0; ii < srcICount; ++ii)
                            out->Indices.push_back(base + srcIndices[ii]);
                    }
                    out->recalculateBoundingBox();
                    mergedMesh->addMeshBuffer(out);
                    out->drop();
                }
            }

            mergedMesh->recalculateBoundingBox();
            // Never edited after the merge, so upload it once.
            mergedMesh->setHardwareMappingHint(EHM_STATIC);

            IMeshSceneNode* batchNode = smgr->addMeshSceneNode(mergedMesh);
            mergedMesh->drop();
            if (batchNode)
                batchNode->setAutomaticCulling(EAC_FRUSTUM_BOX);   // see spawnNode

            if (!batchNode) continue;

            float batchCull = 0.0f;
            bool  neverCulled = false;
            for (u32 pi = start; pi < end; ++pi)
            {
                propList[pi]->inBatch = true;
                neverCulled = neverCulled || propList[pi]->cullDistance <= 0.0f;
                batchCull   = std::max(batchCull, propList[pi]->cullDistance);
            }

            batchNode->setMaterialFlag(EMF_ANTI_ALIASING,     true);
            batchNode->setMaterialFlag(EMF_GOURAUD_SHADING,   false);
            batchNode->setMaterialFlag(EMF_LIGHTING,           true);
            batchNode->setMaterialFlag(EMF_NORMALIZE_NORMALS,  true);
            batchNode->setMaterialFlag(EMF_BILINEAR_FILTER,    false);
            batchNode->setMaterialFlag(EMF_TRILINEAR_FILTER,   true);
            batchNode->setMaterialFlag(EMF_ANISOTROPIC_FILTER, true);
            batchNode->setMaterialFlag(EMF_BACK_FACE_CULLING,  false);

            // Copy textures from the template mesh buffer materials.  Assimp-loaded meshes
            // embed textures directly in the mesh buffer's SMaterial — prop.textures is
            // only populated for meshes that have their textures set explicitly in the editor.
            for (u32 b = 0; b < batchNode->getMaterialCount() && b < bufCount; ++b)
            {
                const video::SMaterial& tmplMat = templateMesh->getMeshBuffer(b)->getMaterial();
                for (u32 t = 0; t < video::MATERIAL_MAX_TEXTURES; ++t)
                    batchNode->getMaterial(b).setTexture(t, tmplMat.TextureLayer[t].Texture);
            }
            // Also apply any explicitly-assigned textures (slot 0 override from the editor)
            for (u32 i = 0; i < static_cast<u32>(first->textures.size()); ++i)
                batchNode->setMaterialTexture(i, driver->getTexture(first->textures[i].c_str()));

            const s32 defaultMat = static_cast<s32>(ShaderMaterialManager::get(first->defaultShader));
            for (u32 b = 0; b < batchNode->getMaterialCount(); ++b)
            {
                batchNode->getMaterial(b).MaterialType = static_cast<E_MATERIAL_TYPE>(defaultMat);
                batchNode->getMaterial(b).Shininess = 0.f;
                batchNode->getMaterial(b).SpecularColor.setAlpha(0);
            }
            for (auto& ovr : first->bufferShaderOverrides)
            {
                if (ovr.bufferIndex < batchNode->getMaterialCount())
                {
                    const s32 ovrMat = static_cast<s32>(ShaderMaterialManager::get(ovr.shaderName));
                    batchNode->getMaterial(ovr.bufferIndex).MaterialType =
                        static_cast<E_MATERIAL_TYPE>(ovrMat);
                }
            }

            VegetationBatch batch;
            batch.meshPath    = meshPath;
            batch.node        = batchNode;
            batch.castShadows = castShadows;
            batch.cullDistance = neverCulled ? 0.0f : batchCull;
            m_vegetationBatches.push_back(std::move(batch));
        }
    }

    spdlog::info("PropManager: built {} vegetation batch node(s)", m_vegetationBatches.size());
}

void PropManager::collectNonShadowCasters(std::unordered_set<irr::scene::ISceneNode*>& out) const
{
    for (const auto& prop : m_props)
        if (!prop.castShadows && prop.node)
            out.insert(prop.node);
    for (const auto& batch : m_vegetationBatches)
        if (!batch.castShadows && batch.node)
            out.insert(batch.node);
}

void PropManager::setVegetationBatched(bool batched)
{
    m_batchedMode = batched;

    if (batched)
    {
        rebuildVegetationBatches();
        for (auto& prop : m_props)
            if (prop.inBatch && prop.node)
                prop.node->setVisible(false);
    }
    else
    {
        for (auto& batch : m_vegetationBatches)
            if (batch.node) batch.node->remove();
        m_vegetationBatches.clear();

        for (auto& prop : m_props)
        {
            prop.inBatch = false;
            if (prop.isVegetation && prop.node)
                prop.node->setVisible(true);
        }
    }
}

// ---------------------------------------------------------------------------
// Lightmap integration
// ---------------------------------------------------------------------------

std::vector<PropManager::BakeTarget> PropManager::getBakeTargets()
{
    std::vector<BakeTarget> targets;
    std::map<std::string, size_t> animatedSkipped;   // mesh -> instance count
    for (auto& prop : m_props)
    {
        if (!prop.receivesLightmap || !prop.node || !prop.trimesh) continue;
        // An animated prop cannot be baked: the baker reads vertex buffers
        // straight, which for an animated mesh is a bind pose or a transform
        // the joint has not applied yet, and applyLightmapUVsToNode() would
        // rebuild the node's mesh without its skeleton. See
        // LightmapBaker::meshIsAnimated().
        if (LightmapBaker::meshIsAnimated(prop.trimesh))
        {
            ++animatedSkipped[prop.mesh];
            continue;
        }
        BakeTarget bt;
        bt.prop           = &prop;
        bt.worldTransform = prop.node->getAbsoluteTransformation();
        targets.push_back(bt);
    }

    for (const auto& entry : animatedSkipped)   // project builds at /std:c++14
        spdlog::info("PropManager::getBakeTargets: '{}' is animated - skipping lightmap bake "
                     "for {} instance(s); it takes dynamic light instead",
                     entry.first, entry.second);

    return targets;
}

std::vector<PropManager::PropLightmapFiles> PropManager::collectPropLightmapFiles(
    irr::video::IVideoDriver* driver,
    const std::string&        tempDir)
{
    std::vector<PropLightmapFiles> result;

    for (auto& prop : m_props)
    {
        if (!prop.lightmap || !prop.lightmap->texture || !prop.node) continue;

        PropLightmapFiles plf;
        plf.propId = prop.id;

        plf.pngBytes = LightmapBaker::getLightmapPng(
            driver, *prop.lightmap, tempDir + "/prop_lightmap_" + std::to_string(prop.id) + "_tmp.png");

        // --- UVMesh: extract from EVT_2TCOORDS mesh (LMSV binary format) ---
        {
            IMesh* mesh = prop.node->getMesh() ? prop.node->getMesh()->getMesh(0) : nullptr;
            if (!mesh)
            {
                spdlog::warn("PropManager::collectPropLightmapFiles: no mesh on prop {}", prop.id);
                continue;
            }

            const u32 bufCount = mesh->getMeshBufferCount();

            // BinWriter inline helper
            std::vector<uint8_t> buf;
            auto write32 = [&](uint32_t v) {
                buf.insert(buf.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4);
            };
            auto write16 = [&](uint16_t v) {
                buf.insert(buf.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 2);
            };
            auto writeF = [&](float v) {
                buf.insert(buf.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4);
            };

            write32(0x4C4D5356); // magic 'LMSV'
            write32(1);          // version
            write32(bufCount);

            for (u32 b = 0; b < bufCount; b++)
            {
                IMeshBuffer* mbuf = mesh->getMeshBuffer(b);
                const u32 vertCount  = mbuf->getVertexCount();
                const u32 indexCount = mbuf->getIndexCount();

                write32(vertCount);
                write32(indexCount);

                const S3DVertex2TCoords* verts =
                    static_cast<const S3DVertex2TCoords*>(mbuf->getVertices());

                for (u32 i = 0; i < vertCount; i++)
                {
                    writeF(verts[i].Pos.X);      writeF(verts[i].Pos.Y);      writeF(verts[i].Pos.Z);
                    writeF(verts[i].Normal.X);   writeF(verts[i].Normal.Y);   writeF(verts[i].Normal.Z);
                    writeF(verts[i].TCoords.X);  writeF(verts[i].TCoords.Y);
                    writeF(verts[i].TCoords2.X); writeF(verts[i].TCoords2.Y);
                }

                const u16* indices = static_cast<const u16*>(mbuf->getIndices());
                for (u32 i = 0; i < indexCount; i++)
                    write16(static_cast<uint16_t>(indices[i]));
            }

            plf.uvmeshBytes = std::move(buf);
        }

        if (!plf.pngBytes.empty() && !plf.uvmeshBytes.empty())
        {
            spdlog::info("PropManager::collectPropLightmapFiles: collected prop {} ({} PNG, {} uvmesh bytes)",
                prop.id, plf.pngBytes.size(), plf.uvmeshBytes.size());
            result.push_back(std::move(plf));
        }
        else
        {
            spdlog::warn("PropManager::collectPropLightmapFiles: skipping prop {} — data empty", prop.id);
        }
    }

    return result;
}

void PropManager::loadPropLightmaps(irr::io::IFileSystem* fs, irr::video::IVideoDriver* driver)
{
    for (auto& prop : m_props)
    {
        if (!prop.node) continue;

        // Applying a stored lightmap means replacing the node's mesh with the
        // baked EVT_2TCOORDS rebuild, which for an animated mesh drops the
        // skeleton and loses the per-buffer Transformation. Maps saved before
        // animated props were excluded from the bake can still carry such a
        // file; ignoring it here lets those props come back intact.
        if (LightmapBaker::meshIsAnimated(prop.trimesh))
        {
            spdlog::info("PropManager::loadPropLightmaps: prop {} ('{}') is animated - ignoring its "
                         "stored lightmap; re-bake and re-save to drop it from the pak",
                         prop.id, prop.mesh);
            continue;
        }

        const std::string uvmeshName = "prop_lightmap_" + std::to_string(prop.id) + ".uvmesh";
        irr::io::IReadFile* uvFile = fs->createAndOpenFile(uvmeshName.c_str());
        if (!uvFile) continue; // no lightmap baked for this prop

        std::vector<uint8_t> uvData(static_cast<size_t>(uvFile->getSize()));
        uvFile->read(uvData.data(), static_cast<u32>(uvData.size()));
        uvFile->drop();

        // Parse LMSV binary (same format as LightmapBaker)
        const uint8_t* ptr = uvData.data();
        const uint8_t* end = ptr + uvData.size();

        auto readU32 = [&]() -> uint32_t { uint32_t v; memcpy(&v, ptr, 4); ptr += 4; return v; };
        auto readU16 = [&]() -> uint16_t { uint16_t v; memcpy(&v, ptr, 2); ptr += 2; return v; };
        auto readF32 = [&]() -> float    { float    v; memcpy(&v, ptr, 4); ptr += 4; return v; };

        if (readU32() != 0x4C4D5356)
        {
            spdlog::warn("PropManager::loadPropLightmaps: bad magic for prop {}, skipping", prop.id);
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

        const std::string pngName = "prop_lightmap_" + std::to_string(prop.id) + ".png";
        lm->texture = driver->getTexture(pngName.c_str());
        if (!lm->texture)
        {
            spdlog::warn("PropManager::loadPropLightmaps: texture '{}' not found for prop {}", pngName, prop.id);
            delete lm;
            continue;
        }
        lm->width  = lm->texture->getSize().Width;
        lm->height = lm->texture->getSize().Height;
        LightmapBaker::cacheLightmapPng(fs, *lm, pngName);

        // Remove old lightmap if any
        if (prop.lightmap)
        {
            if (prop.lightmap->texture && prop.node)
            {
                for (u32 m = 0; m < prop.node->getMaterialCount(); m++)
                {
                    if (prop.node->getMaterial(m).TextureLayer[1].Texture == prop.lightmap->texture)
                        prop.node->getMaterial(m).setTexture(1, nullptr);
                }
                driver->removeTexture(prop.lightmap->texture);
            }
            delete prop.lightmap;
        }
        prop.lightmap = lm;

        LightmapBaker::applyLightmapUVsToNode(*prop.lightmap, prop.node);

        // Free CPU vertex data — now on GPU
        { std::vector<MeshLightmap::BufferData>().swap(prop.lightmap->buffers); }

        spdlog::info("PropManager::loadPropLightmaps: applied lightmap to prop {}", prop.id);
    }
}

// ---------------------------------------------------------------------------
// Serialization
// ---------------------------------------------------------------------------

void PropManager::serialize(cereal::XMLOutputArchive& ar)
{
    ar.setNextName("props");
    ar.startNode();
    ar(cereal::make_nvp("count", static_cast<uint32_t>(m_props.size())));
    for (auto& prop : m_props)
        ar(cereal::make_nvp("prop", prop));
    ar.finishNode();
}

void PropManager::deserialize(cereal::XMLInputArchive& ar)
{
    clearAll();

    try
    {
        ar.startNode(); // <props>

        uint32_t count = 0;
        ar(cereal::make_nvp("count", count));

        m_props.reserve(count);
        uint32_t maxId = 0;

        for (uint32_t i = 0; i < count; i++)
        {
            StaticProp prop;
            ar(cereal::make_nvp("prop", prop));

            if (prop.id > maxId)
                maxId = prop.id;

            spawnNode(prop);
            m_props.push_back(std::move(prop));
            compileScripts(m_props.back().id);
        }

        // Restore m_nextId so new props get IDs after existing ones
        m_nextId = maxId + 1;

        ar.finishNode(); // </props>
    }
    catch (cereal::Exception& ex)
    {
        spdlog::warn("PropManager::deserialize: failed to read props — {}", ex.what());
    }
}

// ---------------------------------------------------------------------------
// Texture painting
// ---------------------------------------------------------------------------

void PropManager::enablePainting(uint32_t id, int splatResolution)
{
    StaticProp* prop = getProp(id);
    if (!prop || !prop->node || !prop->trimesh) return;

    auto* driver = RenderManager::Get()->driver();
    auto* smgr   = RenderManager::Get()->sceneManager();

    // Ensure UV1 exists — generate it via the lightmap unwrapper if absent.
    bool hasUV1 = false;
    if (prop->trimesh->getMeshBufferCount() > 0)
        hasUV1 = (prop->trimesh->getMeshBuffer(0)->getVertexType() == EVT_2TCOORDS);

    if (!hasUV1)
    {
        // Generating UV1 goes through applyLightmapUVsToNode(), which rebuilds
        // the node's mesh as a plain SAnimatedMesh - fatal for an animated prop
        // (no skeleton, and buffers stamped at their un-transformed positions).
        // A mesh that already carries UV1 skips this and paints fine.
        if (LightmapBaker::meshIsAnimated(prop->trimesh))
        {
            spdlog::error("PropManager::enablePainting: prop {} ('{}') is animated and has no UV1 - "
                          "generating one needs a mesh rebuild that would break its animation; "
                          "author a second UV set in the source asset instead", id, prop->mesh);
            return;
        }

        MeshLightmap lm;
        LightmapBaker::BakeSettings settings;
        settings.resolution = static_cast<uint32_t>(splatResolution);

        if (!LightmapBaker::unwrapMesh(prop->trimesh,
                                       prop->node->getAbsoluteTransformation(),
                                       settings, lm))
        {
            spdlog::error("PropManager::enablePainting: UV unwrap failed for prop {}", id);
            return;
        }

        LightmapBaker::applyLightmapUVsToNode(lm, prop->node);

        // Rebuild triangle selector — mesh buffers were replaced by applyLightmapUVsToNode.
        auto* sel = smgr->createTriangleSelector(prop->node);
        if (sel) { prop->node->setTriangleSelector(sel); sel->drop(); }
    }

    // Create blank splat map.
    prop->splatMap = new SplatMap();
    prop->splatMap->savePath = "content/texture/splat/prop_" + std::to_string(id) + ".png";
    prop->splatMap->create(splatResolution, driver,
                           "splat_prop_" + std::to_string(id));

    prop->splatMapPath  = prop->splatMap->savePath;
    prop->isPaintable   = true;
    prop->defaultShader = "terrain_blend";
    applyNodeShaders(*prop);

    // Bind splat map to slot 2, detail textures to slots 3-6.
    for (u32 b = 0; b < prop->node->getMaterialCount(); ++b)
    {
        prop->node->getMaterial(b).setTexture(2, prop->splatMap->gpuTexture);
        for (int d = 0; d < 4; ++d)
        {
            if (!prop->detailTextures[d].empty())
                prop->node->getMaterial(b).setTexture(3 + d,
                    driver->getTexture(prop->detailTextures[d].c_str()));
        }
    }
}

void PropManager::saveSplatMaps()
{
    auto* driver = RenderManager::Get()->driver();
    for (auto& prop : m_props)
    {
        if (prop.isPaintable && prop.splatMap)
            prop.splatMap->save(driver);
    }
}

void PropManager::loadSplatMaps()
{
    auto* driver = RenderManager::Get()->driver();
    for (auto& prop : m_props)
    {
        if (!prop.isPaintable || prop.splatMapPath.empty() || !prop.node) continue;

        if (!prop.splatMap)
            prop.splatMap = new SplatMap();

        if (!prop.splatMap->load(prop.splatMapPath, driver))
        {
            spdlog::warn("PropManager::loadSplatMaps: could not load '{}'", prop.splatMapPath);
            continue;
        }

        // createTexture, NOT create: create() blanks `pixels`, which would throw
        // away the painting load() just read and upload an empty map.  It takes
        // the resolution from the file the load set.
        prop.splatMap->createTexture(driver,
                                     "splat_prop_" + std::to_string(prop.id));

        for (u32 b = 0; b < prop.node->getMaterialCount(); ++b)
        {
            prop.node->getMaterial(b).setTexture(2, prop.splatMap->gpuTexture);
            for (int d = 0; d < 4; ++d)
            {
                if (!prop.detailTextures[d].empty())
                    prop.node->getMaterial(b).setTexture(3 + d,
                        driver->getTexture(prop.detailTextures[d].c_str()));
            }
        }
    }
}
