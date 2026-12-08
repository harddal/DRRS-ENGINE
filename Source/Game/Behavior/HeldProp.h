#pragma once
#include <irrlicht.h>
#include <cstdint>
#include <string>
#include <vector>

struct DamageReceiverComponent;
namespace anax { class Entity; }

// Things a character carries in its hands -- the rifleman's rifle, the suicide
// cultist's dynamite -- placed from the skinned skeleton every frame, and let go
// of when the carrier dies.
//
// No joint nodes anywhere: getJointNode() needs EJUOR_READ and a joint-node
// hierarchy, and a mesh with joint nodes blocks RagdollSystem::bake(). The joint
// transform is rebuilt instead from the LocalAnimatedMatrix chain that the body's
// own animateMesh() leaves behind.
//
// All "hand space" values are in the joint's own frame, Irrlicht convention
// (glTF Z already mirrored), in the units the joint's matrices carry. All "prop
// space" values are in the prop mesh's own units, BEFORE the prop node's scale.
namespace HeldProp
{
    // Load 'meshPath' and add it under 'parent' (usually the character's mesh
    // node), lit the way RenderSystem lights an entity mesh. The returned node
    // is GRABBED for the caller, who must remove() and drop() it. Null, with one
    // warning naming 'owner', if the mesh cannot be loaded.
    irr::scene::IAnimatedMeshSceneNode* createPropNode(const std::string& meshPath,
                                                       irr::scene::ISceneNode* parent,
                                                       const char* owner);

    // Root -> joint path through a skinned mesh's joint tree. SJoint has Children
    // but no parent pointer, so the path is worked out once per mesh and replayed
    // each frame.
    class JointPath
    {
    public:
        // False, with one warning naming 'owner', if the mesh has no such joint.
        bool resolve(irr::scene::ISkinnedMesh* sk, const std::string& joint, const char* owner);

        // The joint's animated transform in the mesh's space.
        bool global(irr::scene::ISkinnedMesh* sk, irr::core::matrix4& out) const;

        bool empty() const { return m_path.empty(); }

    private:
        std::vector<irr::u32> m_path;
    };

    // The skinned mesh of 'node's parent, posed for the parent's current frame.
    // Null if the parent is not an animated node with a skinned mesh.
    irr::scene::ISkinnedMesh* posedParentMesh(irr::scene::ISceneNode* node);

    // Orthonormal right-handed frame: e1 along 'axis', e2 the part of 'ref'
    // orthogonal to it. False if either is degenerate.
    struct Frame { irr::core::vector3df e1, e2, e3; };
    bool makeFrame(irr::core::vector3df axis, irr::core::vector3df ref, Frame& out);

    // Pose 'node' (relative to its parent) so the prop's frame lies on the
    // hand's frame and 'propGrip' lands on 'at'. Honours the node's own scale.
    void place(irr::scene::ISceneNode* node, const Frame& hand, const Frame& prop,
               const irr::core::vector3df& at, const irr::core::vector3df& propGrip);

    // A prop held in ONE hand: a fixed offset from one joint. Lives on the prop
    // node, which must be a child of the character's animated mesh node. Holds no
    // pointer back into its owner -- the node owns it.
    class OneHandAnimator : public irr::scene::ISceneNodeAnimator
    {
    public:
        struct Params
        {
            std::string          joint;
            irr::core::vector3df handGrip;   // where the fist closes, hand space
            irr::core::vector3df handAxis;   // the line the prop runs through the fist
            irr::core::vector3df handRef;    // fixes the roll about that line
            irr::core::vector3df propGrip;   // the point of the prop held, prop space
            irr::core::vector3df propAxis;   // lies along handAxis
            irr::core::vector3df propRef;    // lies along handRef
        };

        explicit OneHandAnimator(const Params& p);

        void animateNode(irr::scene::ISceneNode* node, irr::u32 timeMs) override;
        irr::scene::ISceneNodeAnimator* createClone(irr::scene::ISceneNode*,
                                                    irr::scene::ISceneManager* = 0) override { return nullptr; }

    private:
        Params                    m_p;
        Frame                     m_prop{};
        bool                      m_propOk = false;
        irr::scene::ISkinnedMesh* m_mesh   = nullptr;
        JointPath                 m_path;
    };

    // ---- Letting go -------------------------------------------------------

    // Strip the node's animators and move it under the scene root at the
    // transform it was last drawn with. The caller's reference survives.
    // The node is also registered here, so clearDropped() can retire it.
    void detachToRoot(irr::scene::ISceneNode* node);

    // Remove every prop detachToRoot() has let go of. They are raw nodes owned
    // by no entity, so killAllEntities() leaves them behind across a scene
    // load or a game<->editor switch. Engine::clearScene() calls this AFTER
    // the entities die (a carrier dying in teardown can still drop one) and
    // BEFORE the PhysX scene goes (their bodies are released against it).
    void clearDropped();

    struct DropParams
    {
        float                mass     = 1.0f;   // kg
        uint16_t             material = 0;      // E_MANAGED_MATERIAL, for impact sounds
        irr::core::vector3df velocity;
        irr::core::vector3df angularVelocity;
    };

    // Give a node detachToRoot() has freed a PhysX box round its mesh bounds and
    // let it fall. The node follows the body until it settles, then the body is
    // released and the node stays put. From here on the SCENE owns the prop: it
    // outlives the carrier, its corpse and a gib. False if there is no physics;
    // the node is then left where it was let go.
    bool addDropBody(irr::scene::IAnimatedMeshSceneNode* node, const DropParams& p);

    // Velocity for a prop leaving a dying carrier's hand: the carrier's own
    // motion, a small random toss, and -- if it was blown apart -- a push down
    // the killing hit's line.
    irr::core::vector3df tossVelocity(const irr::core::vector3df& carrierVelocity,
                                      const DamageReceiverComponent* drc);

    // True when a carrier's entity is going away because it DIED -- killed,
    // or gibbed and removed at the end of that frame -- rather than being
    // unloaded or deleted alive. A dead carrier lets go of its props; a living
    // one takes them with it.
    bool carrierDied(anax::Entity& entity);

    // A random spin to go with it, rad/s.
    irr::core::vector3df tossSpin(float maxRadPerSec);
}
