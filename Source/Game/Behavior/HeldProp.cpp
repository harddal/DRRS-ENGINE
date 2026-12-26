#include "Game/Behavior/HeldProp.h"

#include "Engine/Engine.h"
#include "Engine/Physics/ImpactEvents.h"
#include "Engine/Physics/PhysicsManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/World/Components/DescriptorComponent.h"
#include "Game/Components/DamageReceiverComponent.h"
#include "Utility/Utility.h"

#include <PxPhysicsAPI.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <unordered_map>

#undef max
#undef min

using irr::core::matrix4;
using irr::core::vector3df;
using irr::core::aabbox3df;

namespace
{
    // A dropped prop's body is released once PhysX has had it asleep this
    // long, or after the age cap whatever it is doing.
    const float k_settleMs = 1000.0f;
    const float k_maxAgeMs = 20000.0f;

    // Every node detachToRoot() has let go of, GRABBED, until clearDropped().
    std::vector<irr::scene::ISceneNode*> s_dropped;

    float jitter(float lo, float hi)
    {
        return Engine::Get()->rng()->getFloat(lo, hi);
    }

    // -----------------------------------------------------------------------
    // DropAnimator
    //
    // Drives a dropped, root-level prop node from its PhysX body until the body
    // settles, then releases the body and leaves the node where it came to rest.
    // The NODE owns this animator and the scene owns the node, so the prop
    // outlives whoever dropped it.
    // -----------------------------------------------------------------------
    class DropAnimator : public irr::scene::ISceneNodeAnimator
    {
    public:
        DropAnimator(physx::PxRigidDynamic* actor, physx::PxScene* scene)
            : m_actor(actor), m_scene(scene) {}

        ~DropAnimator() override { release(); }

        void animateNode(irr::scene::ISceneNode* node, irr::u32 timeMs) override
        {
            if (!m_actor) return;

            // The scene it was added to is gone (scene switch). Not ours to
            // touch any more; PxPhysics owns it either way.
            if (!sceneAlive())
            {
                m_actor = nullptr;
                m_scene = nullptr;
                return;
            }

            const float dt = m_lastMs ? static_cast<float>(timeMs - m_lastMs) : 0.0f;
            m_lastMs = timeMs;

            const physx::PxTransform pose = m_actor->getGlobalPose();
            node->setPosition(vector3df(pose.p.x, pose.p.y, pose.p.z));
            node->setRotation(Math::QuaternionToEuler(pose.q));

            // Fell out of the world. Hidden nodes are not animated again, so
            // the body goes now rather than with the node.
            if (pose.p.y < -1000.0f)
            {
                spdlog::warn("HeldProp: a dropped prop fell out of the world");
                node->setVisible(false);
                release();
                return;
            }

            m_ageMs  += dt;
            m_sleepMs = m_actor->isSleeping() ? m_sleepMs + dt : 0.0f;

            // Settled: keep the node, drop the body. A floor of dead men's
            // props must not stay in the broadphase forever.
            if (m_sleepMs > k_settleMs || m_ageMs > k_maxAgeMs)
                release();
        }

        irr::scene::ISceneNodeAnimator* createClone(irr::scene::ISceneNode*,
                                                    irr::scene::ISceneManager* = 0) override
        {
            return nullptr;
        }

    private:
        physx::PxRigidDynamic* m_actor;
        physx::PxScene*        m_scene;
        irr::u32               m_lastMs  = 0;
        float                  m_ageMs   = 0.0f;
        float                  m_sleepMs = 0.0f;

        // The actor's own getScene() as well as the manager's: a new scene
        // allocated at the old one's address must not be handed an actor that
        // was never in it.
        bool sceneAlive() const
        {
            PhysicsManager* pm = PhysicsManager::Get();
            return pm && m_scene && pm->scene() == m_scene && m_actor->getScene() == m_scene;
        }

        void release()
        {
            if (!m_actor) return;
            if (sceneAlive())
            {
                m_scene->removeActor(*m_actor);
                m_actor->release();
            }
            m_actor = nullptr;
            m_scene = nullptr;
        }
    };
}

namespace HeldProp
{
    // -----------------------------------------------------------------------
    // The prop node
    // -----------------------------------------------------------------------

    irr::scene::IAnimatedMeshSceneNode* createPropNode(const std::string& meshPath,
                                                       irr::scene::ISceneNode* parent,
                                                       const char* owner)
    {
        irr::scene::IAnimatedMesh* mesh = RenderManager::Get()->loadMesh(meshPath);
        if (!mesh)
        {
            spdlog::warn("{}: could not load prop mesh '{}'", owner, meshPath);
            return nullptr;
        }

        // One VBO, shared by every carrier. The default EHM_NEVER re-uploads
        // the vertices on every draw.
        mesh->setHardwareMappingHint(irr::scene::EHM_STATIC);

        irr::scene::IAnimatedMeshSceneNode* node =
            RenderManager::Get()->sceneManager()->addAnimatedMeshSceneNode(mesh, parent);
        if (!node)
            return nullptr;
        node->grab();

        // MATERIALS BY HAND: RenderSystem only ever sees meshes that belong to
        // an entity. This is the same setup it applies to every entity mesh, and
        // the SpecularColor alpha is the part that cannot be skipped --
        // phong_perpixel reads metallic from it, Irrlicht defaults it to 255,
        // and the prop would render BLACK.
        node->setMaterialFlag(irr::video::EMF_NORMALIZE_NORMALS, true);
        node->setMaterialFlag(irr::video::EMF_BILINEAR_FILTER, false);
        node->setMaterialFlag(irr::video::EMF_TRILINEAR_FILTER, true);
        node->setMaterialFlag(irr::video::EMF_ANISOTROPIC_FILTER, true);

        const irr::video::E_MATERIAL_TYPE solid  = ShaderMaterialManager::get("phong_perpixel");
        const irr::video::E_MATERIAL_TYPE masked = ShaderMaterialManager::get("phong_perpixel_masked");

        for (irr::u32 i = 0; i < node->getMaterialCount(); ++i)
        {
            irr::video::SMaterial& mat = node->getMaterial(i);
            mat.Shininess = 0.0f;
            mat.SpecularColor.setAlpha(0);
            mat.DiffuseColor.setAlpha(255);
            for (irr::u32 p = 0; p < 8; ++p)
                mat.MaterialTypeParams[p] = 0.0f;

            // Keep a buffer GltfImport made alpha-tested; everything else gets
            // the default lit shader. Same rule as RenderSystem::applyMeshShaders.
            const bool keepMasked = masked != irr::video::EMT_SOLID && mat.MaterialType == masked;
            if (solid != irr::video::EMT_SOLID && !keepMasked)
                mat.MaterialType = solid;
        }
        return node;
    }

    // -----------------------------------------------------------------------
    // JointPath
    // -----------------------------------------------------------------------

    bool JointPath::resolve(irr::scene::ISkinnedMesh* sk, const std::string& joint, const char* owner)
    {
        m_path.clear();
        if (!sk) return false;

        auto& joints = sk->getAllJoints();

        const irr::s32 j = sk->getJointNumber(joint.c_str());
        if (j < 0)
        {
            spdlog::warn("{}: no joint '{}' on the character - the prop cannot be held", owner, joint);
            return false;
        }

        std::unordered_map<const irr::scene::ISkinnedMesh::SJoint*, irr::u32> index;
        for (irr::u32 i = 0; i < joints.size(); ++i)
            index[joints[i]] = i;

        std::vector<int> parentOf(joints.size(), -1);
        for (irr::u32 i = 0; i < joints.size(); ++i)
            for (irr::u32 c = 0; c < joints[i]->Children.size(); ++c)
            {
                auto it = index.find(joints[i]->Children[c]);
                if (it != index.end())
                    parentOf[it->second] = static_cast<int>(i);
            }

        for (int k = j; k >= 0; k = parentOf[k])
        {
            m_path.push_back(static_cast<irr::u32>(k));
            if (m_path.size() > joints.size()) { m_path.clear(); return false; }   // cycle guard
        }
        std::reverse(m_path.begin(), m_path.end());
        return true;
    }

    // CSkinnedMesh::buildAllGlobalAnimatedMatrices for one branch. Its
    // GlobalSkinningSpace reset is private in this fork and only ever true for
    // joint-node skinning in EBSS_GLOBAL, which these meshes never use.
    bool JointPath::global(irr::scene::ISkinnedMesh* sk, matrix4& out) const
    {
        auto& joints = sk->getAllJoints();
        for (size_t i = 0; i < m_path.size(); ++i)
        {
            if (m_path[i] >= joints.size()) return false;
            const irr::scene::ISkinnedMesh::SJoint* j = joints[m_path[i]];
            if (i == 0)
                out = j->LocalAnimatedMatrix;
            else
                out = out * j->LocalAnimatedMatrix;
        }
        return !m_path.empty();
    }

    // -----------------------------------------------------------------------
    // Placement
    // -----------------------------------------------------------------------

    irr::scene::ISkinnedMesh* posedParentMesh(irr::scene::ISceneNode* node)
    {
        irr::scene::ISceneNode* parent = node ? node->getParent() : nullptr;
        if (!parent || parent->getType() != irr::scene::ESNT_ANIMATED_MESH)
            return nullptr;

        auto* body = static_cast<irr::scene::IAnimatedMeshSceneNode*>(parent);
        irr::scene::IAnimatedMesh* am = body->getMesh();
        if (!am || am->getMeshType() != irr::scene::EAMT_SKINNED)
            return nullptr;

        // A prop's OnAnimate runs after the body's (CAnimatedMeshSceneNode::
        // OnAnimate advances its own frame and poses the shared mesh first), so
        // this normally hits CSkinnedMesh's same-frame early-out and costs
        // nothing. If a second character sharing the mesh was posed in between,
        // it re-poses it for THIS body's frame -- what its render does next anyway.
        auto* sk = static_cast<irr::scene::ISkinnedMesh*>(am);
        sk->animateMesh(body->getFrameNr(), 1.0f);
        return sk;
    }

    bool makeFrame(vector3df axis, vector3df ref, Frame& out)
    {
        if (axis.getLengthSQ() < 1.0e-12f) return false;
        axis.normalize();

        vector3df e2 = ref - axis * axis.dotProduct(ref);
        if (e2.getLengthSQ() < 1.0e-12f) return false;
        e2.normalize();

        out.e1 = axis;
        out.e2 = e2;
        out.e3 = axis.crossProduct(e2);
        return true;
    }

    void place(irr::scene::ISceneNode* node, const Frame& hand, const Frame& prop,
               const vector3df& at, const vector3df& propGrip)
    {
        // R = [E1 E2 E3] * [e1 e2 e3]^T maps the prop's frame onto the hand's.
        // Irrlicht stores the image of each basis vector in a ROW
        // (transformVect: out = x*M[0..2] + y*M[4..6] + z*M[8..10]).
        const vector3df rx = hand.e1 * prop.e1.X + hand.e2 * prop.e2.X + hand.e3 * prop.e3.X;
        const vector3df ry = hand.e1 * prop.e1.Y + hand.e2 * prop.e2.Y + hand.e3 * prop.e3.Y;
        const vector3df rz = hand.e1 * prop.e1.Z + hand.e2 * prop.e2.Z + hand.e3 * prop.e3.Z;

        matrix4 m;
        m[0] = rx.X; m[1] = rx.Y; m[2]  = rx.Z;
        m[4] = ry.X; m[5] = ry.Y; m[6]  = ry.Z;
        m[8] = rz.X; m[9] = rz.Y; m[10] = rz.Z;

        const vector3df g = propGrip * node->getScale();
        node->setRotation(m.getRotationDegrees());
        node->setPosition(at - (rx * g.X + ry * g.Y + rz * g.Z));
    }

    // -----------------------------------------------------------------------
    // OneHandAnimator
    // -----------------------------------------------------------------------

    OneHandAnimator::OneHandAnimator(const Params& p) : m_p(p)
    {
        m_propOk = makeFrame(p.propAxis, p.propRef, m_prop);
        if (!m_propOk)
            spdlog::warn("HeldProp: prop axis and reference are parallel - the prop cannot be held");
    }

    void OneHandAnimator::animateNode(irr::scene::ISceneNode* node, irr::u32 /*timeMs*/)
    {
        if (!m_propOk) return;

        irr::scene::ISkinnedMesh* sk = posedParentMesh(node);
        if (!sk) return;

        if (sk != m_mesh)
        {
            m_mesh = sk;
            m_path.resolve(sk, m_p.joint, "HeldProp");
        }
        if (m_path.empty()) return;

        matrix4 G;
        if (!m_path.global(sk, G)) return;

        vector3df at  = m_p.handGrip; G.transformVect(at);
        vector3df ax  = m_p.handAxis; G.rotateVect(ax);
        vector3df ref = m_p.handRef;  G.rotateVect(ref);

        // A degenerate pose keeps last frame's transform rather than snapping.
        Frame hand;
        if (!makeFrame(ax, ref, hand)) return;

        place(node, hand, m_prop, at, m_p.propGrip);
    }

    // -----------------------------------------------------------------------
    // Letting go
    // -----------------------------------------------------------------------

    void detachToRoot(irr::scene::ISceneNode* node)
    {
        if (!node) return;

        node->removeAnimators();

        // With no parent (the body node went first) the cached absolute
        // transform is the last drawn one, and recomputing it would collapse it
        // to the prop's hand-relative local transform.
        if (node->getParent())
            node->updateAbsolutePosition();

        const matrix4   abs = node->getAbsoluteTransformation();
        const vector3df pos = abs.getTranslation();
        const vector3df rot = abs.getRotationDegrees();
        const vector3df scl = abs.getScale();

        // setParent keeps the caller's reference intact (it grabs across the move).
        node->setParent(RenderManager::Get()->sceneManager()->getRootSceneNode());
        node->setPosition(pos);
        node->setRotation(rot);
        node->setScale(scl);
        node->updateAbsolutePosition();

        if (std::find(s_dropped.begin(), s_dropped.end(), node) == s_dropped.end())
        {
            node->grab();
            s_dropped.push_back(node);
        }
    }

    void clearDropped()
    {
        if (!s_dropped.empty())
            spdlog::info("HeldProp: retiring {} dropped prop(s)", s_dropped.size());

        // remove() runs each node's DropAnimator destructor (once the last
        // reference goes), which releases a still-falling body -- hence before
        // PhysicsManager::destroyScene(). remove() is a no-op for a node its
        // owner already took off the scene.
        for (irr::scene::ISceneNode* node : s_dropped)
        {
            node->removeAnimators();
            node->remove();
            node->drop();
        }
        s_dropped.clear();
    }

    bool addDropBody(irr::scene::IAnimatedMeshSceneNode* node, const DropParams& p)
    {
        PhysicsManager* pm = PhysicsManager::Get();
        if (!node || !pm || !pm->physics() || !pm->scene() || !node->getMesh())
            return false;

        const vector3df pos = node->getPosition();
        const vector3df rot = node->getRotation();
        const vector3df scl = node->getScale();

        // Box round the mesh's own bounds, offset to their centre: a held prop's
        // origin is usually its grip, nowhere near its middle.
        const aabbox3df bb      = node->getMesh()->getBoundingBox();
        const vector3df centre  = bb.getCenter() * scl;
        vector3df       halfExt = bb.getExtent() * scl * 0.5f;
        halfExt.X = std::max(halfExt.X, 0.01f);
        halfExt.Y = std::max(halfExt.Y, 0.01f);
        halfExt.Z = std::max(halfExt.Z, 0.01f);

        using namespace physx;

        PxRigidDynamic* actor = pm->physics()->createRigidDynamic(
            PxTransform(PxVec3(pos.X, pos.Y, pos.Z), Math::EulerToQuaternion(rot)));
        if (!actor) return false;

        PxShape* shape = PxRigidActorExt::createExclusiveShape(
            *actor, PxBoxGeometry(halfExt.X, halfExt.Y, halfExt.Z), *pm->getDefaultMaterial());
        if (!shape)
        {
            actor->release();
            return false;
        }
        shape->setLocalPose(PxTransform(PxVec3(centre.X, centre.Y, centre.Z)));

        // The corpses' query word: every AI ground/wall probe, foot IK and the
        // player's capsule sweep ignore it, so a prop on the floor is never
        // mistaken for a step or a wall. It still COLLIDES with everything.
        shape->setQueryFilterData(PxFilterData(RHG_RAGDOLL, 0, 0, 0));

        PxRigidBodyExt::setMassAndUpdateInertia(*actor, std::max(p.mass, 0.05f));

        // It starts INSIDE the dead man's hand capsules (the ragdoll is created
        // on this same frame), and PhysX's default depenetration would fire it
        // across the room. Ease it out instead.
        actor->setMaxDepenetrationVelocity(1.0f);

        // A rifle or a stick is thinner than one step's fall, and a brush floor
        // has no thickness, so without this it drops straight through. The same
        // flag PhysicsSystem gives small entity bodies.
        actor->setRigidBodyFlag(PxRigidBodyFlag::eENABLE_SPECULATIVE_CCD, true);

        actor->setLinearVelocity(PxVec3(p.velocity.X, p.velocity.Y, p.velocity.Z));
        actor->setAngularVelocity(PxVec3(p.angularVelocity.X, p.angularVelocity.Y, p.angularVelocity.Z));

        // Impact sounds through the contact-event layer, the same as any prop.
        // Before addActor: tagging after the first simulate needs a refilter.
        ImpactEvents::tagActor(actor, BodyKind::UNKNOWN, -1, IMPACT_REPORT, p.material);

        pm->scene()->addActor(*actor);

        // The node drives itself from here; it owns the animator, and the scene
        // owns the node.
        DropAnimator* anim = new DropAnimator(actor, pm->scene());
        node->addAnimator(anim);
        anim->drop();
        return true;
    }

    vector3df tossVelocity(const vector3df& carrierVelocity, const DamageReceiverComponent* drc)
    {
        vector3df v = carrierVelocity +
                      vector3df(jitter(-0.6f, 0.6f), jitter(0.5f, 1.5f), jitter(-0.6f, 0.6f));

        // Blown apart: the prop rides the blast, downrange and up, like the gibs.
        if (drc && drc->gibbed && drc->lastHit.valid &&
            drc->lastHit.direction.getLengthSQ() > 1.0e-6f)
        {
            vector3df push = drc->lastHit.direction;
            push.normalize();
            v += push * jitter(2.0f, 3.5f) + vector3df(0.0f, jitter(1.5f, 2.5f), 0.0f);
        }
        return v;
    }

    bool carrierDied(anax::Entity& entity)
    {
        if (entity.hasComponent<DamageReceiverComponent>())
        {
            const auto& drc = entity.getComponent<DamageReceiverComponent>();
            if (drc.health <= 0 || drc.gibbed)
                return true;
        }
        // GoreManager::removeBody clears it on a gib.
        return entity.hasComponent<DescriptorComponent>() &&
               !entity.getComponent<DescriptorComponent>().isAlive;
    }

    vector3df tossSpin(float maxRadPerSec)
    {
        return vector3df(jitter(-maxRadPerSec, maxRadPerSec),
                         jitter(-maxRadPerSec, maxRadPerSec),
                         jitter(-maxRadPerSec, maxRadPerSec));
    }
}
