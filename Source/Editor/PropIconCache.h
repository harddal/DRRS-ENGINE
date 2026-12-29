#pragma once

#include <string>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// PropIconCache — rendered thumbnails for the prop spawn menu
// ---------------------------------------------------------------------------
//
// One PNG per mesh under content/mesh_icon/, mirroring the content/mesh/ tree:
//
//     content/mesh/prop_static/barrel.glb  ->  content/mesh_icon/prop_static/barrel.png
//
// Icons are committed with the content, so a fresh checkout has them already
// and nobody waits for a bake. Generation is the FALLBACK for meshes that have
// no icon yet, not the mechanism -- the same three-tier arrangement Garry's Mod
// uses for spawnicons (shipped -> addon-supplied -> render on demand), which is
// what lets it cope with tens of thousands of models.
//
// Generation is lazy: iconFor() queues a miss, and update() drains the queue a
// bake at a time, so browsing a cold folder fills in over a couple of seconds
// instead of blocking. See "To Do Lists/prop_icon_cache_study.md".
//
// Why it is careful about unloading (PropIconCache.cpp does this per bake):
// the texture cache is keyed per FILE, so 464 props share nothing, and a single
// three-map PBR prop costs ~67 MB of VRAM. Baking the lot without evicting
// would ask for 10-30 GB.
//
namespace PropIconCache
{
    // An icon that is not simply "this mesh as authored": an entity preset that
    // puts its own textures on a shared mesh. Registered under a key (the .ent
    // path) which then works everywhere a mesh path does.
    struct Look
    {
        std::string mesh;                                      // file to load
        std::vector<std::pair<int, std::string>> textures;     // {material slot, path}, every buffer
        std::string source;                                    // file that defines the look

        bool operator==(const Look& o) const
        {
            return mesh == o.mesh && textures == o.textures && source == o.source;
        }
    };

    // Register or update the look behind a key; cheap when nothing changed. The
    // icon is re-baked when the look changes, or when 'source' is newer than the
    // icon already on disk.
    void setLook(const std::string& key, const Look& look);

    // Per-frame. Call BEFORE the panels that call iconFor(), from the editor's
    // UI dispatch. Reads back a finished bake and arms the next one.
    void update();

    // GL texture name for this mesh's icon, or 0 when there isn't one to draw
    // yet (queued, baking, or the mesh has no renderable icon). Cheap after the
    // first call per path -- the disk probe happens once and is remembered.
    unsigned int iconFor(const std::string& meshPath);

    // "Rerender this" -- drop the cached icon and queue a fresh bake.
    void requestRebake(const std::string& meshPath);

    // Queue every mesh that has no icon yet. Used by "Bake Missing Icons".
    void enqueueMissing(const std::vector<std::string>& meshPaths);

    // "Rerender all" -- forget every icon for these meshes and bake them again.
    void rebakeAll(const std::vector<std::string>& meshPaths);

    // Queue depth, for the progress line. Includes the bake in flight.
    int pending();

    // Path of the bake in flight, or an empty string.
    const std::string& currentJob();

    // Release the scene manager, RTT and any bake in flight. Call on shutdown
    // before the driver goes away.
    void shutdown();
}
