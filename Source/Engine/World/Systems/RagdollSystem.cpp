#include "Engine/World/Systems/RagdollSystem.h"

#include "Engine/Animation/AnimSampler.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Physics/ImpactEvents.h"
#include "Engine/World/WorldManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/World/Components/AnimationComponent.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Engine/World/Components/MeshComponent.h"
#include "Engine/World/Components/TransformComponent.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>

using namespace irr;
using namespace physx;
using namespace RagdollMath;

bool  RagdollSystem::enabled           = true;
bool  RagdollSystem::debugDraw         = false;
int   RagdollSystem::maxActive         = 12;
float RagdollSystem::maxTimeMs         = 8000.0f;
float RagdollSystem::gravityScale      = 1.0f;
float RagdollSystem::hitImpulseScale   = 0.8f;
float RagdollSystem::blastImpulseScale = 4.0f;
bool  RagdollSystem::autoGenerate      = true;
float RagdollSystem::floatRatio        = 0.95f;
bool  RagdollSystem::bakeFrozen        = true;
bool  RagdollSystem::panelOpen         = false;
RagdollTuning RagdollSystem::tuning;
RagdollGeneratorOptions RagdollSystem::generatorOptions;

namespace
{
    // How far back the second sample for the velocity estimate is taken. Long
    // enough that a 30fps clip's keys are actually different, short enough to
    // still be the motion at the moment of death.
    const float k_prevSampleSeconds = 1.0f / 30.0f;

    bool customGravity()
    {
        return fabsf(RagdollSystem::gravityScale - 1.0f) > 1e-3f;
    }

    std::string strFormat(const char* fmt, ...)
    {
        char buf[512];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        return buf;
    }

    // Rigid buffers only: CSkinnedMesh leaves a buffer weighted 1:1 to one joint
    // at its bind pose and carries the joint in SSkinMeshBuffer::Transformation.
    // A static copy is drawn with the node's transform alone, so that matrix is
    // folded into the vertices. Tangent frames follow the geometry (xf); the
    // normal takes the inverse transpose.
    inline void transformTangents(video::S3DVertex&, const core::matrix4&) {}
    inline void transformTangents(video::S3DVertexTangents& v, const core::matrix4& xf)
    {
        xf.rotateVect(v.Tangent);
        xf.rotateVect(v.Binormal);
        v.Tangent.normalize();
        v.Binormal.normalize();
    }

    template <class TBuffer, class TVertex>
    scene::IMeshBuffer* copyPosedBuffer(const scene::IMeshBuffer* src, const core::matrix4& xf)
    {
        const bool    identity = xf.isIdentity();
        core::matrix4 normalXf;
        if (!identity)
        {
            xf.getInverse(normalXf);
            normalXf = normalXf.getTransposed();
        }

        TBuffer* dst = new TBuffer();

        const TVertex* vertices = static_cast<const TVertex*>(src->getVertices());
        const u32      vcount   = src->getVertexCount();
        dst->Vertices.reallocate(vcount);
        for (u32 i = 0; i < vcount; ++i)
        {
            TVertex v = vertices[i];
            if (!identity)
            {
                xf.transformVect(v.Pos);
                normalXf.rotateVect(v.Normal);
                v.Normal.normalize();
                transformTangents(v, xf);
            }
            dst->Vertices.push_back(v);
        }

        const u16* indices = static_cast<const u16*>(src->getIndices());
        const u32  icount  = src->getIndexCount();
        dst->Indices.reallocate(icount);
        for (u32 i = 0; i < icount; ++i)
            dst->Indices.push_back(indices[i]);

        dst->recalculateBoundingBox();
        return dst;
    }

    scene::IMeshBuffer* copyPosedBuffer(const scene::IMeshBuffer* src, const core::matrix4& xf)
    {
        // SSkinMeshBuffer indices are always 16-bit.
        if (src->getIndexType() != video::EIT_16BIT)
            return nullptr;

        switch (src->getVertexType())
        {
        case video::EVT_STANDARD: return copyPosedBuffer<scene::SMeshBuffer,         video::S3DVertex>        (src, xf);
        case video::EVT_2TCOORDS: return copyPosedBuffer<scene::SMeshBufferLightMap, video::S3DVertex2TCoords>(src, xf);
        case video::EVT_TANGENTS: return copyPosedBuffer<scene::SMeshBufferTangents, video::S3DVertexTangents>(src, xf);
        }
        return nullptr;
    }

    // Largest translation and rotation-column differences between two joint
    // matrices.
    void matrixError(const core::matrix4& a, const core::matrix4& b, float& pos, float& rot)
    {
        pos = core::vector3df(a[12] - b[12], a[13] - b[13], a[14] - b[14]).getLength();
        rot = 0.0f;
        for (int c = 0; c < 3; ++c)
            for (int r = 0; r < 3; ++r)
                rot = std::max(rot, fabsf(a[c * 4 + r] - b[c * 4 + r]));
    }
}

// ---------------------------------------------------------------------------
// Profiles
// ---------------------------------------------------------------------------

std::shared_ptr<RagdollRig> RagdollSystem::rigFor(anax::Entity& entity, scene::ISkinnedMesh*& skinned)
{
    skinned = nullptr;

    if (!entity.isValid() || !entity.hasComponent<MeshComponent>())
        return nullptr;

    auto& mc = entity.getComponent<MeshComponent>();
    if (!mc.node || mc.mesh.empty())
        return nullptr;

    scene::IAnimatedMesh* animated = mc.node->getMesh();
    if (!animated || animated->getMeshType() != scene::EAMT_SKINNED)
        return nullptr;

    skinned = static_cast<scene::ISkinnedMesh*>(animated);

    CacheEntry& e = m_cache[mc.mesh];

    if (!e.loaded)
    {
        e.loaded = true;

        const std::string path = RagdollProfile::sidecarPath(mc.mesh);
        e.valid = e.profile.load(path);

        // No sidecar: generate one in memory from the mesh and its clips. It is
        // the same profile 'ragdoll_generate write' would save, so a mesh only
        // needs a file once someone wants to hand-tune it.
        if (!e.valid && autoGenerate)
        {
            float fps = 30.0f;
            const std::vector<RagdollClip> clips = clipsOf(entity, fps);

            e.profile      = RagdollProfile();
            e.profile.path = path + " (generated in memory)";
            e.valid = RagdollGenerator::generate(skinned, clips, fps, generatorOptions, e.profile);

            if (e.valid)
                spdlog::info("RagdollSystem: no '{}' - generated a {}-body ragdoll in memory",
                             path, e.profile.bodies.size());
        }

        // Info, not a warning: a mesh with no profile is a supported state -
        // it dies on its animation, exactly as before ragdolls existed.
        if (!e.valid)
            spdlog::info("RagdollSystem: no usable profile '{}' - '{}' dies animated", path, mc.mesh);
    }

    if (!e.valid)
        return nullptr;

    if (!e.rig || e.mesh != skinned)
    {
        auto rig = std::make_shared<RagdollRig>();
        if (!rig->build(e.profile, skinned))
        {
            e.valid = false;
            return nullptr;
        }

        e.rig  = rig;
        e.mesh = skinned;
    }

    return e.rig;
}

std::vector<RagdollClip> RagdollSystem::clipsOf(anax::Entity& entity, float& fps)
{
    std::vector<RagdollClip> clips;
    fps = 30.0f;

    if (!entity.hasComponent<MeshComponent>())
        return clips;

    auto& mc = entity.getComponent<MeshComponent>();
    if (mc.fps > 0)
        fps = static_cast<float>(mc.fps);

    for (const sAnimationData& a : mc.animationList)
    {
        RagdollClip c;
        c.name  = a.name;
        c.first = static_cast<float>(a.frames.X);
        c.last  = static_cast<float>(a.frames.Y);
        clips.push_back(c);
    }

    return clips;
}

std::string RagdollSystem::generate(anax::Entity& entity, const std::string& mode)
{
    if (!entity.isValid() || !entity.hasComponent<MeshComponent>())
        return "not a mesh entity";

    auto& mc = entity.getComponent<MeshComponent>();
    if (!mc.node || mc.mesh.empty())
        return "entity has no mesh node";

    scene::IAnimatedMesh* animated = mc.node->getMesh();
    if (!animated || animated->getMeshType() != scene::EAMT_SKINNED)
        return "not a skinned mesh";

    scene::ISkinnedMesh* skinned = static_cast<scene::ISkinnedMesh*>(animated);

    float fps = 30.0f;
    const std::vector<RagdollClip> clips = clipsOf(entity, fps);

    const std::string sidecar = RagdollProfile::sidecarPath(mc.mesh);

    RagdollProfile profile;
    profile.path = sidecar + " (generated)";

    std::string report;
    if (!RagdollGenerator::generate(skinned, clips, fps, generatorOptions, profile, &report))
        return "generation FAILED (see the log)";

    report = mc.mesh + ", " + std::to_string(clips.size()) + " clips\n" + report;

    if (mode == "use")
    {
        // Live ragdolls keep the rig they were built from (shared_ptr), so the
        // cache entry can simply be replaced.
        CacheEntry& e = m_cache[mc.mesh];
        e.loaded  = true;
        e.valid   = true;
        e.profile = profile;
        e.rig.reset();
        e.mesh    = nullptr;
        return report + "in use for this mesh until 'ragdoll_reload' (not written)";
    }

    if (mode != "write")
        return report + "(not used - 'ragdoll_generate use' tries it, 'ragdoll_generate write' saves it)";

    // Never overwrite a hand-written profile.
    std::string target = sidecar;
    {
        RagdollProfile existing;
        if (existing.load(sidecar) && !existing.generated)
            target = sidecar.substr(0, sidecar.size() - std::string(".ragdoll").size()) + ".generated.ragdoll";
    }

    if (!profile.save(target))
        return report + "WRITE FAILED: " + target;

    if (target == sidecar)
    {
        reloadProfiles();
        return report + "wrote " + target + " and reloaded";
    }

    return report + "hand-written profile kept; wrote " + target + " for comparison";
}

bool RagdollSystem::hasProfile(anax::Entity& entity)
{
    scene::ISkinnedMesh* skinned = nullptr;
    return rigFor(entity, skinned) != nullptr;
}

void RagdollSystem::reloadProfiles()
{
    // Live instances point into the rigs; freeze them (keeping their poses on
    // screen) before the rigs can go. A frozen corpse re-resolves its rig when
    // it is next woken.
    for (auto& r : m_ragdolls)
        freeze(*r);

    m_cache.clear();
}

// ---------------------------------------------------------------------------
// Capture
// ---------------------------------------------------------------------------

bool RagdollSystem::capturePose(anax::Entity& entity, scene::ISkinnedMesh* skinned,
                                AnimPose& pose, AnimPose& prev, float& prevDt, bool& havePrev)
{
    havePrev = false;
    prevDt   = 0.0f;

    auto& mc = entity.getComponent<MeshComponent>();
    if (!mc.node)
        return false;

    const u32 count = skinned->getJointCount();

    // An AnimGraph character: its final pose IS what is on screen, IK and all.
    if (entity.hasComponent<AnimationComponent>())
    {
        auto& ac = entity.getComponent<AnimationComponent>();
        if (ac.enabled && ac.graph.playing() && ac.graph.finalPose().size() == count)
        {
            pose = ac.graph.finalPose();
            return true;
        }
    }

    // A setFrameLoop character: re-sample the clip the node is playing at the
    // frame it is on. NEVER read SJoint::Animated* - the mesh is shared, and
    // those fields hold whichever node was animated last.
    AnimSampler sampler;
    if (!sampler.bind(skinned))
        return false;

    const float first = static_cast<float>(mc.node->getStartFrame());
    const float last  = static_cast<float>(mc.node->getEndFrame());
    const bool  loop  = mc.node->getLoopMode();
    const float frame = mc.node->getFrameNr();

    sampler.sample(frame, first, last, loop, pose);

    const float speed = fabsf(mc.node->getAnimationSpeed());
    if (speed <= 0.0f || last <= first)
        return true;

    const float back = speed * k_prevSampleSeconds;
    float prevFrame  = frame - back;
    float covered    = back;

    if (prevFrame < first)
    {
        if (loop)
        {
            prevFrame += (last - first);
        }
        else
        {
            prevFrame = first;
            covered   = frame - first;
        }
    }

    if (covered > 1e-3f)
    {
        sampler.sample(prevFrame, first, last, loop, prev);
        prevDt   = covered / speed;
        havePrev = true;
    }

    return true;
}

// ---------------------------------------------------------------------------
// Activation
// ---------------------------------------------------------------------------

bool RagdollSystem::startInstance(Ragdoll& r, const AnimPose& pose, const AnimPose* prev, float prevDt,
                                  const core::vector3df& nodeVelocity, const RagdollHit* hit)
{
    anax::Entity& entity = r.entity;
    if (!entity.hasComponent<MeshComponent>() || !entity.hasComponent<TransformComponent>())
        return false;

    auto& mc = entity.getComponent<MeshComponent>();
    auto& tc = entity.getComponent<TransformComponent>();
    if (!mc.node || !tc.node || !r.rig)
        return false;

    // The transform node is synced from the component in the fixed step; make
    // sure the absolute matrix the capture composes against is this one.
    tc.node->updateAbsolutePosition();
    mc.node->updateAbsolutePosition();

    RagdollTuning t   = tuning;
    t.disableGravity  = customGravity();

    auto inst = std::make_unique<RagdollInstance>();
    if (!inst->activate(*r.rig, mc.node->getAbsoluteTransformation(), pose, prev, prevDt,
                        nodeVelocity, t))
        return false;

    // Contact events: limbs report their own landings (body thuds later).
    // Tagged before the first simulate(), so no refilter.
    {
        const int id = entity.hasComponent<DescriptorComponent>()
            ? static_cast<int>(entity.getComponent<DescriptorComponent>().id) : -1;
        for (size_t k = 0; k < inst->bodyCount(); ++k)
            ImpactEvents::tagActor(inst->body(k), BodyKind::RAGDOLL, id, IMPACT_REPORT);
    }

    if (hit)
        inst->applyHit(*hit, tuning.maxImpulse);

    r.pose       = pose;
    r.nodeOrigin = tc.position;
    r.rootOrigin = inst->rootCaptured();
    r.rootWorld  = r.rootOrigin;
    r.ageMs      = 0.0f;
    r.serial     = ++m_serial;
    r.instance   = std::move(inst);

    // Pin the node now, so a setFrameLoop clip cannot advance another frame
    // before the first readback.
    mc.node->setExternalPose(r.pose.joints);
    return true;
}

bool RagdollSystem::activate(anax::Entity& entity, const RagdollHit* hit, const core::vector3df& nodeVelocity)
{
    if (!enabled)
        return false;

    PhysicsManager* pm = PhysicsManager::Get();
    if (!pm || !pm->scene())
        return false;

    if (!entity.isValid() || !entity.hasComponent<DescriptorComponent>() ||
        !entity.hasComponent<MeshComponent>() || !entity.hasComponent<TransformComponent>())
        return false;

    const entityid id = entity.getComponent<DescriptorComponent>().id;

    if (Ragdoll* existing = find(id))
    {
        // Already a ragdoll, live or frozen. A frozen one is only woken by a
        // real hit; either way the answer is "yes, this body is a ragdoll", so
        // the caller must not play a death clip over it.
        if (!existing->instance && hit && hit->valid)
            applyHit(id, *hit);
        return true;
    }

    scene::ISkinnedMesh* skinned = nullptr;
    std::shared_ptr<RagdollRig> rig = rigFor(entity, skinned);
    if (!rig)
        return false;

    AnimPose pose, prev;
    float prevDt   = 0.0f;
    bool  havePrev = false;
    if (!capturePose(entity, skinned, pose, prev, prevDt, havePrev))
        return false;

    enforceBudget(1);

    auto r = std::make_unique<Ragdoll>();
    r->entity = entity;
    r->id     = id;
    r->rig    = rig;

    // Take the node off the AnimGraph. AnimationSystem's next update calls
    // release() (clearExternalPose) and then leaves it alone, and it runs
    // BEFORE readback() in WorldManager::updateAnimation - so the ragdoll's
    // setExternalPose is always the last write of the frame.
    bool hadGraph = false;
    if (entity.hasComponent<AnimationComponent>())
    {
        auto& ac = entity.getComponent<AnimationComponent>();
        hadGraph   = ac.enabled;
        ac.enabled = false;
    }

    if (!startInstance(*r, pose, havePrev ? &prev : nullptr, prevDt, nodeVelocity, hit))
    {
        if (hadGraph)
            entity.getComponent<AnimationComponent>().enabled = true;

        spdlog::warn("RagdollSystem: activation failed for entity {} - it dies animated", id);
        return false;
    }

    m_ragdolls.push_back(std::move(r));
    return true;
}

bool RagdollSystem::applyHit(entityid id, const RagdollHit& hit)
{
    Ragdoll* r = find(id);
    if (!r || !r->entity.isValid())
        return false;

    if (r->instance)
    {
        r->instance->applyHit(hit, tuning.maxImpulse);

        // Being shot is being disturbed: restart the settle clock so the body
        // is not frozen mid-tumble by an age it built up lying still.
        r->ageMs = 0.0f;
        return true;
    }

    // Frozen: wake it from the pose it froze in, at rest, plus the hit. The
    // rig is re-resolved in case the profiles were reloaded since - which needs
    // the skinned mesh back on the node first.
    if (!enabled || !hit.valid)
        return false;

    unbake(*r);

    scene::ISkinnedMesh* skinned = nullptr;
    std::shared_ptr<RagdollRig> rig = rigFor(r->entity, skinned);
    if (!rig || rig->skeleton.count() != r->pose.size())
    {
        if (bakeFrozen)
            bake(*r);
        return false;
    }

    enforceBudget(1);

    r->rig = rig;
    const AnimPose frozenPose = r->pose;
    if (startInstance(*r, frozenPose, nullptr, 0.0f, core::vector3df(0.0f, 0.0f, 0.0f), &hit))
        return true;

    if (bakeFrozen)
        bake(*r);
    return false;
}

// ---------------------------------------------------------------------------
// Budget / freeze
// ---------------------------------------------------------------------------

void RagdollSystem::enforceBudget(size_t incoming)
{
    const size_t cap = static_cast<size_t>(std::max(1, maxActive));

    while (activeCount() + incoming > cap)
    {
        // Recycle the OLDEST, the same rule as GoreManager::acquireGib: a
        // rocket into a crowd is exactly when the budget runs out, and the
        // newest bodies are the ones being looked at.
        Ragdoll* oldest = nullptr;
        for (auto& r : m_ragdolls)
            if (r->instance && (!oldest || r->serial < oldest->serial))
                oldest = r.get();

        if (!oldest)
            break;

        freeze(*oldest);
    }
}

void RagdollSystem::freeze(Ragdoll& r)
{
    if (!r.instance)
        return;

    // One last readback, so the pose left on the node is where the body
    // actually came to rest rather than where it was a frame ago.
    if (r.entity.isValid())
    {
        core::vector3df shift;
        r.instance->readback(r.pose, shift);
        writePose(r, shift);
    }

    r.instance.reset();

    if (bakeFrozen)
        bake(r);
}

bool RagdollSystem::bake(Ragdoll& r)
{
    if (r.skinnedMesh || r.instance || !r.entity.isValid() || !r.entity.hasComponent<MeshComponent>())
        return false;

    scene::IAnimatedMeshSceneNode* node = r.entity.getComponent<MeshComponent>().node;

    // Hidden = gibbed and queued for removal; not worth a copy.
    if (!node || !node->isVisible())
        return false;

    scene::IAnimatedMesh* skinned = node->getMesh();
    if (!skinned || skinned->getMeshType() != scene::EAMT_SKINNED)
        return false;

    // Joint scene nodes exist (someone called getJointNode). setMesh() onto a
    // static mesh drops JointsUsed without removing them, and the next
    // getJointNode() would delete them along with anything attached. Leave
    // this body skinned - correct, just not cheap.
    for (scene::ISceneNode* child : node->getChildren())
        if (dynamic_cast<scene::IBoneSceneNode*>(child))
            return false;

    // Skin the shared mesh in THIS node's pose (writePose left it installed).
    scene::IMesh* posed = node->getPosedMesh();
    if (!posed)
        return false;

    scene::SMesh* baked = new scene::SMesh();
    for (u32 b = 0; b < posed->getMeshBufferCount(); ++b)
    {
        const scene::IMeshBuffer* src = posed->getMeshBuffer(b);
        const core::matrix4& xf = static_cast<const scene::SSkinMeshBuffer*>(src)->Transformation;

        scene::IMeshBuffer* dst = copyPosedBuffer(src, xf);
        if (!dst)
        {
            baked->drop();
            return false;
        }

        // The NODE's material, not the mesh's: the engine sets material types,
        // textures and alpha modes per node.
        dst->getMaterial() = (b < node->getMaterialCount()) ? node->getMaterial(b) : src->getMaterial();
        dst->setHardwareMappingHint(scene::EHM_STATIC);
        baked->addMeshBuffer(dst);
        dst->drop();
    }
    baked->recalculateBoundingBox();

    scene::SAnimatedMesh* animated = new scene::SAnimatedMesh(baked);
    baked->drop();

    r.materials.clear();
    for (u32 i = 0; i < node->getMaterialCount(); ++i)
        r.materials.push_back(node->getMaterial(i));

    skinned->grab();
    r.skinnedMesh = skinned;

    // setMesh copies materials from the buffers, which are the node's own -
    // but a copy is what it is, so put the saved ones back explicitly.
    node->setMesh(animated);
    animated->drop();
    for (u32 i = 0; i < node->getMaterialCount() && i < r.materials.size(); ++i)
        node->getMaterial(i) = r.materials[i];

    return true;
}

void RagdollSystem::unbake(Ragdoll& r)
{
    if (!r.skinnedMesh)
        return;

    if (r.entity.isValid() && r.entity.hasComponent<MeshComponent>())
    {
        if (scene::IAnimatedMeshSceneNode* node = r.entity.getComponent<MeshComponent>().node)
        {
            node->setMesh(r.skinnedMesh);
            for (u32 i = 0; i < node->getMaterialCount() && i < r.materials.size(); ++i)
                node->getMaterial(i) = r.materials[i];

            // Still installed (the static path never reads it); restated so the
            // node cannot fall back to frame playback for a frame.
            node->setExternalPose(r.pose.joints);
        }
    }

    r.skinnedMesh->drop();
    r.skinnedMesh = nullptr;
    r.materials.clear();
}

void RagdollSystem::applyBakeSetting()
{
    for (auto& r : m_ragdolls)
    {
        if (r->instance)
            continue;

        if (bakeFrozen)
            bake(*r);
        else
            unbake(*r);
    }
}

void RagdollSystem::writePose(Ragdoll& r, const core::vector3df& nodeShift)
{
    anax::Entity& entity = r.entity;
    if (!entity.hasComponent<TransformComponent>() || !entity.hasComponent<MeshComponent>())
        return;

    auto& tc = entity.getComponent<TransformComponent>();
    auto& mc = entity.getComponent<MeshComponent>();

    // Through the component, never node->setPosition alone: TransformSystem
    // rewrites the node from tc.position every fixed step. Moving the node with
    // the root body is what keeps its bounding box - and so hitscan on the
    // corpse, bodyCentre, blood and decals - where the body actually is.
    tc.setPosition(r.nodeOrigin + nodeShift);
    r.rootWorld = r.rootOrigin + nodeShift;

    if (tc.node)
        tc.node->updateAbsolutePosition();

    if (mc.node)
    {
        mc.node->updateAbsolutePosition();
        mc.node->setExternalPose(r.pose.joints);
    }
}

// ---------------------------------------------------------------------------
// Per step / per frame
// ---------------------------------------------------------------------------

void RagdollSystem::step(f32 dtMs)
{
    PhysicsManager* pm = PhysicsManager::Get();
    if (!pm || !pm->scene())
        return;

    const bool   scaled  = customGravity();
    const PxVec3 gravity = pm->scene()->getGravity() * gravityScale;

    // Water zones are owned by the game layer; WorldManager already depends on
    // it, and so does PhysicsSystem's prop buoyancy, which this mirrors.
    static const std::vector<std::pair<core::vector3df, core::vector3df>> s_noZones;
    const auto& zones = WorldManager::Get() ? WorldManager::Get()->gameplaySystem()->waterZones() : s_noZones;

    for (auto& r : m_ragdolls)
    {
        if (!r->instance || !r->entity.isValid())
            continue;

        r->ageMs += dtMs;

        if (scaled)
            r->instance->addAcceleration(gravity);

        // A body in water is kept awake by its buoyancy, so it ends on
        // maxTimeMs rather than on sleep - floating corpses freeze where they
        // drifted to.
        if (floatRatio > 0.0f && !zones.empty())
            r->instance->applyBuoyancy(zones, floatRatio, gravityScale);

        if (r->instance->sleeping() || r->ageMs > maxTimeMs)
        {
            freeze(*r);
            continue;
        }

        if (debugDraw)
            drawDebug(*r->instance);
    }
}

void RagdollSystem::readback()
{
    for (size_t i = 0; i < m_ragdolls.size(); )
    {
        Ragdoll& r = *m_ragdolls[i];

        // Killed (gibbed, despawned, scene cleared). The node may already be in
        // the deletion queue, so it is not touched - only the articulation goes.
        if (!r.entity.isValid())
        {
            m_ragdolls.erase(m_ragdolls.begin() + i);
            continue;
        }

        if (r.instance)
        {
            core::vector3df shift;
            r.instance->readback(r.pose, shift);
            writePose(r, shift);
        }

        ++i;
    }
}

void RagdollSystem::clear()
{
    m_ragdolls.clear();
}

size_t RagdollSystem::activeCount() const
{
    size_t n = 0;
    for (const auto& r : m_ragdolls)
        n += r->instance ? 1 : 0;
    return n;
}

size_t RagdollSystem::frozenCount() const
{
    return m_ragdolls.size() - activeCount();
}

size_t RagdollSystem::bakedCount() const
{
    size_t n = 0;
    for (const auto& r : m_ragdolls)
        n += r->skinnedMesh ? 1 : 0;
    return n;
}

bool RagdollSystem::isRagdoll(entityid id) const
{
    return find(id) != nullptr;
}

bool RagdollSystem::rootPosition(entityid id, core::vector3df& out) const
{
    const Ragdoll* r = find(id);
    if (!r)
        return false;
    out = r->rootWorld;
    return true;
}

void RagdollSystem::restartMesh(const std::string& meshPath)
{
    for (auto& r : m_ragdolls)
    {
        if (!r->entity.isValid() || !r->entity.hasComponent<MeshComponent>())
            continue;
        if (r->entity.getComponent<MeshComponent>().mesh != meshPath)
            continue;

        // Take the pose it is in now, drop the old articulation, and build a new
        // one on the current rig at rest. Same as being woken, without a hit.
        freeze(*r);
        unbake(*r);

        scene::ISkinnedMesh* skinned = nullptr;
        std::shared_ptr<RagdollRig> rig = rigFor(r->entity, skinned);
        if (!rig || rig->skeleton.count() != r->pose.size())
        {
            if (bakeFrozen)
                bake(*r);
            continue;
        }

        r->rig = rig;
        const AnimPose pose = r->pose;
        if (!startInstance(*r, pose, nullptr, 0.0f, core::vector3df(0.0f, 0.0f, 0.0f), nullptr) && bakeFrozen)
            bake(*r);
    }
}

bool RagdollSystem::isActive(entityid id) const
{
    const Ragdoll* r = find(id);
    return r && r->instance;
}

RagdollSystem::Ragdoll* RagdollSystem::find(entityid id)
{
    for (auto& r : m_ragdolls)
        if (r->id == id && r->entity.isValid())
            return r.get();
    return nullptr;
}

const RagdollSystem::Ragdoll* RagdollSystem::find(entityid id) const
{
    for (const auto& r : m_ragdolls)
        if (r->id == id && r->entity.isValid())
            return r.get();
    return nullptr;
}

// ---------------------------------------------------------------------------
// Debug
// ---------------------------------------------------------------------------

void RagdollSystem::drawDebug(const RagdollInstance& inst) const
{
    RenderManager* rm = RenderManager::Get();
    if (!rm)
        return;

    const video::SColor capsuleCol(255, 255, 220, 40);
    const video::SColor parentCol (255, 255,  60, 60);
    const video::SColor childCol  (255,  60, 255, 60);

    for (size_t i = 0; i < inst.bodyCount(); ++i)
    {
        core::vector3df a, b;
        float r = 0.0f;
        if (!inst.bodyCapsule(i, a, b, r))
            continue;

        // Axis plus four generators - enough to read size and orientation
        // without drawing hemispheres.
        rm->renderLine3D(Line3D(core::line3df(a, b), capsuleCol));

        PxVec3 axis = px(b - a);
        if (axis.magnitudeSquared() < 1e-8f)
            axis = PxVec3(1.0f, 0.0f, 0.0f);
        axis.normalize();

        const PxVec3 ref = (fabsf(axis.y) < 0.9f) ? PxVec3(0.0f, 1.0f, 0.0f) : PxVec3(1.0f, 0.0f, 0.0f);
        const PxVec3 u   = axis.cross(ref).getNormalized() * r;
        const PxVec3 v   = axis.cross(u).getNormalized() * r;

        const core::vector3df offsets[4] = { irrv(u), -irrv(u), irrv(v), -irrv(v) };
        for (const core::vector3df& o : offsets)
            rm->renderLine3D(Line3D(core::line3df(a + o - irrv(axis) * r, b + o + irrv(axis) * r), capsuleCol));

        PxTransform ps, cs;
        if (inst.jointFrames(i, ps, cs))
        {
            const float len = 0.12f * inst.nodeScale();
            rm->renderLine3D(Line3D(core::line3df(irrv(ps.p), irrv(ps.transform(PxVec3(len, 0.0f, 0.0f)))), parentCol));
            rm->renderLine3D(Line3D(core::line3df(irrv(cs.p), irrv(cs.transform(PxVec3(len, 0.0f, 0.0f)))), childCol));
        }
    }
}

std::string RagdollSystem::roundtrip(anax::Entity& entity)
{
    if (!entity.isValid() || !entity.hasComponent<MeshComponent>() || !entity.hasComponent<TransformComponent>())
        return "not a mesh entity";

    scene::ISkinnedMesh* skinned = nullptr;
    std::shared_ptr<RagdollRig> rig = rigFor(entity, skinned);
    if (!rig)
        return "no ragdoll profile for this mesh (see the log)";

    if (Ragdoll* r = find(entity.getComponent<DescriptorComponent>().id))
        if (r->instance)
            return "entity is already a live ragdoll - roundtrip a standing one";

    auto& mc = entity.getComponent<MeshComponent>();

    AnimPose pose, prev;
    float prevDt   = 0.0f;
    bool  havePrev = false;
    if (!capturePose(entity, skinned, pose, prev, prevDt, havePrev))
        return "pose capture failed";

    const SkeletonTopology& sk    = rig->skeleton;
    const u32               count = sk.count();
    const auto&             joints = skinned->getAllJoints();

    std::string report;

    // --- 1. The matrix mirror against CSkinnedMesh itself ----------------------
    // applyPose + skinMesh touch the SHARED mesh; every node re-applies its own
    // pose before it is next skinned (applyPose resets LastAnimatedFrame), so
    // nothing on screen is disturbed.
    std::vector<core::matrix4> mine, theirs(count);
    sk.composeGlobals(pose, mine);

    skinned->applyPose(pose.joints);
    skinned->skinMesh();
    for (u32 j = 0; j < count; ++j)
        theirs[j] = joints[j]->GlobalAnimatedMatrix;

    float worstPos = 0.0f, worstRot = 0.0f;
    int   worstJ   = -1;
    for (u32 j = 0; j < count; ++j)
    {
        float p, r;
        matrixError(mine[j], theirs[j], p, r);
        if (p > worstPos) { worstPos = p; worstJ = static_cast<int>(j); }
        worstRot = std::max(worstRot, r);
    }

    report += strFormat("[1] mirror vs CSkinnedMesh: pos %.6f (joint '%s'), rot %.6f  -> %s\n",
                     worstPos, worstJ >= 0 ? sk.name(worstJ) : "-", worstRot,
                     (worstPos < 1e-3f && worstRot < 1e-3f) ? "OK" : "MISMATCH");

    // --- 2. Capture -> articulation -> readback, no simulation ----------------
    mc.node->updateAbsolutePosition();

    RagdollTuning t  = tuning;
    t.disableGravity = true;

    RagdollInstance inst;
    if (!inst.activate(*rig, mc.node->getAbsoluteTransformation(), pose, nullptr, 0.0f,
                       core::vector3df(0.0f, 0.0f, 0.0f), t))
        return report + "[2] activation FAILED (see the log)";

    AnimPose back;
    core::vector3df shift;
    inst.readback(back, shift);

    skinned->applyPose(back.joints);
    skinned->skinMesh();

    float backPos = 0.0f, backRot = 0.0f;
    int   backJ   = -1;
    for (u32 j = 0; j < count; ++j)
    {
        float p, r;
        matrixError(joints[j]->GlobalAnimatedMatrix, theirs[j], p, r);
        if (p > backPos) { backPos = p; backJ = static_cast<int>(j); }
        backRot = std::max(backRot, r);
    }

    report += strFormat("[2] readback vs captured (skinned): pos %.6f (joint '%s'), rot %.6f, node shift %.6f  -> %s\n",
                     backPos, backJ >= 0 ? sk.name(backJ) : "-", backRot, shift.getLength(),
                     (backPos < 1e-3f && backRot < 1e-3f && shift.getLength() < 1e-3f) ? "OK" : "MISMATCH");

    // --- 3. Anchors and limits at the starting pose ---------------------------
    int outside = 0;
    for (size_t k = 0; k < rig->bodies.size(); ++k)
    {
        PxTransform ps, cs;
        if (!inst.jointFrames(k, ps, cs))
            continue;

        const RagdollRigBody& rb = rig->bodies[k];
        const float gap = (ps.p - cs.p).magnitude();

        // Child X in the parent frame: swing about Y moves it toward Z, swing
        // about Z toward Y. An approximation of PhysX's elliptical test, good
        // enough to name the joints that will pop on the first step.
        const PxQuat rel = ps.q.getConjugate() * cs.q;
        const PxVec3 d   = rel.rotate(PxVec3(1.0f, 0.0f, 0.0f));
        const float  ay  = atan2f(fabsf(d.z), d.x);
        const float  az  = atan2f(fabsf(d.y), d.x);
        const float  e   = (ay / rb.swingY) * (ay / rb.swingY) + (az / rb.swingZ) * (az / rb.swingZ);

        // Twist: the rotation about X left after the swing is removed.
        const PxQuat swing = PxShortestRotation(PxVec3(1.0f, 0.0f, 0.0f), d);
        const PxQuat twist = swing.getConjugate() * rel;
        const float  tw    = 2.0f * atan2f(twist.x, twist.w);
        const bool   twOut = tw < rb.twistLo || tw > rb.twistHi;

        if (gap > 1e-3f || e > 1.0f || twOut)
        {
            ++outside;
            report += strFormat("    '%s': anchor gap %.4f, swing Y %.0f/%.0f Z %.0f/%.0f, twist %.0f in [%.0f,%.0f]%s\n",
                             rb.name.c_str(), gap,
                             ay * 57.2958f, rb.swingY * 57.2958f,
                             az * 57.2958f, rb.swingZ * 57.2958f,
                             tw * 57.2958f, rb.twistLo * 57.2958f, rb.twistHi * 57.2958f,
                             e > 1.0f || twOut ? "  <- OUTSIDE LIMIT" : "");
        }
    }

    report += strFormat("[3] %d of %zu joints have an anchor gap or start outside their limits\n",
                     outside, rig->bodies.size() > 0 ? rig->bodies.size() - 1 : 0);

    return report;
}
