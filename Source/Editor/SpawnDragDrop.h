#pragma once

#include <string>

#include <aabbox3d.h>
#include <vector3d.h>

#include "Engine/Prop/PropManager.h"   // StaticProp

// Drag-and-drop placement for the Entity and Prop spawn menus.
//
// Clicking an item in either spawn menu drops it at the world origin, which is
// almost never where it belongs: every placement then starts with "find the
// thing at 0,0,0 and drag it across the level". This module adds the obvious
// alternative -- press an entry, drag it into the 3D viewport, release -- so the
// asset arrives where the cursor is pointing.
//
// Shape of it:
//   * The spawn menus call beginEntitySource() / beginPropSource() right after
//     the widget for an entry. Those start an ImGui drag and park the asset in
//     module state (see the payload note in the .cpp -- an ImGui payload cannot
//     carry a std::string).
//   * draw_window_viewport() calls drawDropPreview() and acceptViewportDrop()
//     while the Viewport window is current. The viewport deliberately registers
//     no ImGui item (that would poison IsAnyItemHovered() for every scene tool --
//     see EditorViewport::acceptsSceneInput), so the drop target is a custom rect
//     over the pane rather than an item target.
//
// The drag holds ImGui's ActiveId on the source widget for its whole duration,
// so acceptsSceneInput() is false throughout and no scene tool, gizmo or camera
// also reacts to the press. Nothing extra is needed to keep them out of the way.
namespace SpawnDragDrop
{
    // ImGui payload type ids. Public so another panel can offer a drop target.
    extern const char* const kPayloadEntity;
    extern const char* const kPayloadProp;

    // What a completed drop produced, so the caller can reveal the right panel.
    enum class DropResult
    {
        NONE,
        ENTITY,
        PROP
    };

    // --- spawn-menu side -------------------------------------------------

    // Settings the Prop Spawn Menu would apply to a click-placed prop (shader,
    // lightmap/shadow/collision flags, ...). Push this before beginPropSource()
    // so a dropped prop is configured exactly like a clicked one.
    // dropOnSurface lifts the prop so its bounding box rests on the surface it
    // was dropped onto, instead of burying meshes whose origin sits mid-body.
    void setPropTemplate(const StaticProp& tpl, bool dropOnSurface);

    // Call immediately after the entry's widget, before any BeginPopupContextItem:
    // both read the last-item id. Returns true on the frame a drag begins.
    // iconGLTexture (0 for none) is shown on the drag tooltip.
    bool beginEntitySource(const std::string& entPath, const std::string& label,
                           unsigned int iconGLTexture);
    bool beginPropSource(const std::string& meshPath, const std::string& label,
                         unsigned int iconGLTexture);

    // --- viewport side ----------------------------------------------------

    // True while one of our drags is in flight.
    bool dragging();

    // ...and the cursor is inside the 3D viewport pane. EditorCamera uses this to
    // keep WASD alive mid-drag: ImGui pins ActiveId to the source widget for the
    // whole press, so acceptsSceneInput() is false and movement would otherwise be
    // dead exactly when you want to fly somewhere holding an asset.
    bool draggingOverViewport();

    // Marker (and, once the mesh's extents are known, a wireframe box) at the
    // world point under the cursor. Call with the Viewport window current.
    void drawDropPreview();

    // Register the drop target over the viewport pane and, on release, spawn.
    // Call with the Viewport window current.
    DropResult acceptViewportDrop();
}
