#pragma once

#include <string>

// ---------------------------------------------------------------------------
// EntityVisual -- what an .ent preset looks like, read from its XML
// ---------------------------------------------------------------------------
//
// The Entity Spawn Menu needs a picture per preset and the viewport drag needs
// a preview box, both without deserializing (and so spawning) the entity. The
// file is parsed once and remembered until invalidate().
//
// Not every entity has a model, so the icon comes from the first of these the
// preset has:
//
//   MESH        MeshComponent         -> rendered by PropIconCache
//   SPRITE      DebugSpriteComponent  -> the sprite texture itself
//   DEBUG_MESH  DebugMeshComponent    -> rendered (trigger zones, waypoints)
//   NONE        nothing to draw       -> the menu shows a text tile
//
namespace EntityVisual
{
    enum class Kind
    {
        MESH,
        SPRITE,
        DEBUG_MESH,
        NONE
    };

    struct Info
    {
        Kind        kind = Kind::NONE;

        // MESH / DEBUG_MESH. "_primitive_*" names are resolved to the .obj they
        // load, and 'primitive' records that the .ent named one.
        std::string meshPath;
        bool        primitive   = false;
        bool        meshMissing = false;   // the .ent names a file that is not there

        // What to ask PropIconCache for: the mesh itself, or the .ent when the
        // entity puts its own textures on the mesh. Empty when there is nothing
        // to render.
        std::string iconKey;

        // SPRITE. Lights tint their sprite with the light colour, as in the scene.
        std::string spritePath;
        float       tint[3] = { 1.0f, 1.0f, 1.0f };
    };

    // entStem is the path _asset_ent() takes: relative to content/entity/, no
    // extension. The reference is good until the next invalidate().
    const Info& get(const std::string& entStem);

    // GL texture name of the preset's icon, or 0 when there is none (yet).
    unsigned int iconFor(const Info& info);

    // Forget every parsed preset, so edited .ent files are read again.
    void invalidate();
}
