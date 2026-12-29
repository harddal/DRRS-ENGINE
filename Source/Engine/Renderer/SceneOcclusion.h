#pragma once

// Connects OcclusionCuller to the scene: feeds it the brush chunks as walls and
// answers "is this node hidden?" for the main view. See OcclusionCuller.h for
// how it works and what it guarantees.
//
// Only the main camera's drawAll() and the depth pre-pass use it. The shadow pass
// looks from somewhere else, the transparent pass draws little, and ray queries
// must keep hitting props the player cannot see.

#include <memory>
#include <unordered_map>
#include <vector>

#include "irrlicht.h"

#include "Engine/Renderer/OcclusionCuller.h"

class SceneOcclusion
{
public:
    SceneOcclusion() = default;
    ~SceneOcclusion();
    SceneOcclusion(const SceneOcclusion&) = delete;
    SceneOcclusion& operator=(const SceneOcclusion&) = delete;

    // r_occlusion
    void setEnabled(bool e) { m_enabled = e; }
    bool isEnabled() const  { return m_enabled; }

    // Once per frame, before the main scene pass. Forgets the last frame's walls;
    // the new ones are drawn by the first hides() call.
    void beginFrame(irr::scene::ISceneManager* smgr, irr::video::IVideoDriver* driver);

    // True when a mesh node cannot be seen from the active camera.
    bool hides(const irr::scene::ISceneNode* node);

    // While alive, drawAll() skips hidden nodes.
    struct ScopedNodeCull
    {
        explicit ScopedNodeCull(SceneOcclusion* occlusion);
        ~ScopedNodeCull();
        ScopedNodeCull(const ScopedNodeCull&) = delete;
        ScopedNodeCull& operator=(const ScopedNodeCull&) = delete;
    };

    // Last frame, main pass and pre-pass together.
    struct Stats
    {
        int      tested    = 0;
        int      hidden    = 0;
        irr::u32 triangles = 0;      // wall triangles drawn
        double   buildMs   = 0.0;
    };
    const Stats& lastFrame() const { return m_last; }

private:
    struct Occluder
    {
        OcclusionCuller::Mesh mesh;
        irr::u32              frame = 0;     // last frame a chunk used it
    };

    void build();
    const Occluder& occluderFor(irr::scene::IMesh* mesh);
    void prune();

    bool m_enabled = true;
    bool m_built   = false;                  // this frame's walls are drawn
    bool m_usable  = false;                  // false: treat everything as visible
    irr::u32 m_frame = 0;

    irr::scene::ISceneManager* m_smgr   = nullptr;
    irr::video::IVideoDriver*  m_driver = nullptr;

    OcclusionCuller m_culler;
    // Keyed by the chunk's compiled mesh, which is replaced on every edit. Each
    // key is grab()bed: a freed mesh's address could be handed to the next one,
    // and the walls of a deleted room would go on hiding things.
    std::unordered_map<irr::scene::IMesh*, std::unique_ptr<Occluder>> m_occluders;
    std::vector<char> m_opaqueBuffers;       // scratch

    Stats m_current, m_last;
};
