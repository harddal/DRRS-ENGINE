#pragma once

// Screen-space decals (bullet holes, scorch marks, blood).
//
// Each decal is an oriented box volume. A fragment shader reconstructs the
// world position of whatever the geometry prepass (raw unit 14) says is at
// each covered pixel, rejects positions outside the box, and projects the
// decal texture onto the surviving surface — so decals wrap corners, stairs,
// and curved geometry with no per-triangle work and no z-fighting.
//
// SURFACE OWNERSHIP. A projection box claims whatever the prepass shows inside
// it, so a box parked in world space has two failure modes: it does not follow
// the prop it was shot onto, and anything that later moves through it (a crate
// pushed across a blood pool) gets painted. Each decal therefore remembers the
// surface it was spawned on:
//
//   * static world (brush chunks, static props, ET_STATIC meshes) — receiver
//     id 0, shared by all of them so a decal still wraps across chunk seams.
//   * anything else — the decal is parented to that node (box re-derived from
//     the node's transform every frame) and the node gets a receiver id of its
//     own, 1..254, while it carries decals. Nodes with no decals get 255.
//   * except characters (skinned, with joints) and nodes with nothing opaque
//     (the player hitbox): a hit on one spawns a world-static decal instead,
//     which can only land on the world behind it. A box parented to a node
//     cannot follow bones, and the gore pool ray starts inside the corpse.
//
// The prepass stamps each node's receiver id into the LENGTH of its stored
// normal (1 + id); the decal shader discards every pixel whose id is not its
// own. See prepass.frag for why that encoding is lossless.
//
// Boxes render with depth test off (back faces, so the camera can sit inside
// the volume) using MODULATE blending (dst * src) onto the tonemapped
// backbuffer after the post-process chain: unaffected pixels multiply by 1.0,
// decaled pixels darken toward the decal color. Like SSAO, applying this
// pre-tonemap would be crushed by the filmic curve at high exposure.

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "irrlicht.h"

// Decals compete for one fixed budget. Without a class, a single gib burst —
// which spends a dozen slots at once, plus more on every bounce — silently
// evicts every bullet hole in the level. Eviction prefers the oldest decal of
// the SAME class, so gore and gunfire each keep their own share.
enum DECAL_CLASS
{
    DECAL_GENERIC = 0,   // bullet holes, scorch marks
    DECAL_BLOOD   = 1
};

class DecalShaderCallback : public irr::video::IShaderConstantSetCallBack
{
public:
    // Set per decal by DecalManager::render() before each draw.
    irr::core::matrix4   decalInv;   // world -> decal local (unit cube)
    irr::core::vector3df dirView;    // projection direction in view space
    float                fade = 1.0f;
    float                receiverId = 0.0f;  // DecalManager receiver id of the owning surface

    void OnSetMaterial(const irr::video::SMaterial&) override {}
    void OnSetConstants(irr::video::IMaterialRendererServices* services, irr::s32) override;
};

class DecalManager
{
public:
    // Requires RenderManager to be fully constructed (compiles the decal shader).
    DecalManager();
    ~DecalManager();

    // Project a decal onto the geometry around 'pos'. The decal projects along
    // -normal; size is the world-space edge length of the projection box.
    //
    // 'surface' is the scene node that was hit (RaycastResultData::node). Pass
    // it whenever the caller has it; when it is null, spawn() re-probes along
    // the normal to find it, at the cost of one extra raycast.
    void spawn(const irr::core::vector3df& pos,
               const irr::core::vector3df& normal,
               float size,
               const std::string& texture,
               float lifetime = 60.0f,
               DECAL_CLASS cls = DECAL_GENERIC,
               irr::scene::ISceneNode* surface = nullptr);

    void update(float dt);
    void render();   // call after the post-process chain (tonemapped backbuffer)

    void clear();
    size_t count() const { return m_decals.size(); }

    // Receiver id drawPrePass() stamps for 'node' (see the header comment).
    static constexpr irr::u32 RECEIVER_WORLD   = 0;
    static constexpr irr::u32 RECEIVER_UNOWNED = 255;
    irr::u32 receiverId(irr::scene::ISceneNode* node);

private:
    struct Decal
    {
        irr::core::matrix4    world;     // decal local (unit cube) -> world
        irr::core::matrix4    invWorld;  // world -> decal local
        irr::core::vector3df  dir;       // world-space projection direction (-normal)
        irr::video::ITexture* texture;
        float life, maxLife;
        DECAL_CLASS cls;

        // Non-null: the decal rides this node. 'local' is the box in the
        // node's space and world/invWorld/dir are re-derived from it every
        // render. Holds a grab() on the node, released by releaseOwner().
        irr::scene::ISceneNode* owner = nullptr;
        irr::core::matrix4      local;
        irr::u32                receiver = RECEIVER_WORLD;
    };

    struct OwnerSlot
    {
        irr::u32 id;
        irr::u32 refs;
    };

    bool     isStaticSurface(irr::scene::ISceneNode* node);
    static bool canCarryDecals(irr::scene::ISceneNode* node);
    void     rebuildStaticSurfaces();
    irr::u32 acquireOwner(irr::scene::ISceneNode* node);
    void     releaseOwner(Decal& d);
    void     eraseAt(size_t index);

    // Raised from 64 for the gore system. A single gib kill spends roughly 80
    // between the radial fan, the pool and the gibs' own bounce trails, so this
    // holds about four of them before blood starts evicting blood.
    //
    // Each decal is one draw call (a box, depth test off, sampling the prepass),
    // so this is the first number to lower if the frame rate dips in a fight.
    static constexpr size_t MAX_DECALS   = 512;   // oldest of its class evicted beyond this
    static constexpr float  FADE_WINDOW  = 5.0f;  // fade-out seconds at end of life

    std::vector<Decal>        m_decals;

    // Nodes that currently carry decals -> their receiver id.
    std::unordered_map<irr::scene::ISceneNode*, OwnerSlot> m_owners;
    std::vector<irr::u32>     m_freeIds;          // unused ids in 1..254
    irr::u32                  m_idUsers[256] = {};// owners per id (>1 only once all 254 are taken)
    irr::u32                  m_shareCursor = 0;  // id reuse when all 254 are taken

    // Static-world nodes. Marked stale by update() once a frame and rebuilt by
    // the next lookup, so spawn() and drawPrePass() classify from the same set.
    std::unordered_set<irr::scene::ISceneNode*> m_staticSurfaces;
    bool                      m_staticDirty = true;
    irr::scene::SMesh*        m_boxMesh  = nullptr;
    irr::s32                  m_material = -1;
    DecalShaderCallback*      m_callback = nullptr;
};
