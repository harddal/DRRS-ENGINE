#include "Editor/SpawnDragDrop.h"

#include <cmath>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <unordered_map>

#include <IMGUI/imgui.h>
#include <IMGUI/imgui_internal.h>

#include <plane3d.h>

#include <spdlog/spdlog.h>

#include "Editor/EditorState.h"          // g_sceneInteractor
#include "Editor/EditorViewport.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Resource/FilePaths.h"       // _asset_ent
#include "Engine/World/WorldManager.h"

using namespace irr;
using namespace core;
using namespace video;

namespace
{
    const SColor kColSurface (255,  90, 230, 120);   // dropping onto real geometry
    const SColor kColGround  (255, 255, 190,  70);   // nothing hit; y=0 fallback
    const SColor kColBox     (255, 200, 255, 220);

    // ------------------------------------------------------------------
    // Drag state
    // ------------------------------------------------------------------
    // ImGui copies a payload byte-for-byte into a fixed buffer, so a payload
    // cannot own a std::string and a StaticProp cannot travel in one at all.
    // The payload therefore carries a serial number only and the asset lives
    // here; the serial is checked on delivery so a stale payload (a drag that
    // outlived a scene change, say) can never place the wrong thing.
    struct DragState
    {
        SpawnDragDrop::DropResult kind   = SpawnDragDrop::DropResult::NONE;
        int                       serial = 0;

        std::string path;                // .ent stem for an entity, mesh path for a prop
        std::string label;

        StaticProp  propTemplate;        // valid when kind == PROP
        bool        dropOnSurface = true;
    };

    DragState s_drag;
    int       s_nextSerial = 1;

    // Prop template the Prop Spawn Menu last published, mirrored out of the
    // panel's function-local statics.
    StaticProp s_propTemplate;
    bool       s_propDropOnSurface = true;

    // Mesh extents, keyed by mesh path, for the wireframe preview.
    //
    // A miss is cached too (valid == false), so a mesh that cannot be imported is
    // not re-attempted on every frame of every later drag.
    struct CachedBounds
    {
        bool      valid = false;
        aabbox3df box;
    };
    std::unordered_map<std::string, CachedBounds> s_meshBounds;

    bool meshBounds(const std::string& meshPath, aabbox3df& out)
    {
        if (meshPath.empty())
            return false;

        auto it = s_meshBounds.find(meshPath);
        if (it != s_meshBounds.end())
        {
            out = it->second.box;
            return it->second.valid;
        }

        CachedBounds cb;

        // A prop already in the scene has the mesh in hand; take its extents and
        // skip the import entirely.
        auto* pm = PropManager::Get();
        if (pm)
        {
            for (const auto& p : pm->getAllProps())
            {
                if (p.mesh != meshPath || !p.trimesh)
                    continue;

                cb.valid = true;
                cb.box   = p.trimesh->getBoundingBox();
                break;
            }
        }

        // Otherwise import it. This costs one load the first time a given asset is
        // dragged -- but it is the SAME load the drop itself would pay for, and both
        // importers register the result in the scene manager's mesh cache
        // (GltfImport::getMesh, IrrAssimp::getMesh), so the drop then finds it there
        // and nothing is loaded twice. The result is cached here as well, so the
        // cost is paid once per asset per session however many times it is dragged.
        if (!cb.valid)
        {
            auto* rm = RenderManager::Get();
            scene::IAnimatedMesh* mesh = rm ? rm->loadMesh(meshPath) : nullptr;
            if (mesh)
            {
                // getMesh(0), NOT getBoundingBox() on the freshly imported mesh.
                //
                // CSkinnedMesh::finalize() computes its box from each buffer's
                // Transformation, which is copied from the joints'
                // GlobalAnimatedMatrix -- and those have not been evaluated yet on a
                // just-imported mesh, so the box comes out wildly wrong (a barrel
                // measured hundreds of units across). getMesh(0) runs
                // animateMesh() + skinMesh(), and animateMesh ends in
                // updateBoundingBox() with the matrices actually built. This is the
                // same call CAnimatedMeshSceneNode makes every frame, which is why a
                // mesh already in the scene reports a correct box above and only the
                // load path needed this.
                scene::IMesh* posed = mesh->getMesh(0);
                cb.valid = true;
                cb.box   = posed ? posed->getBoundingBox() : mesh->getBoundingBox();
            }
            else
            {
                spdlog::warn("SpawnDragDrop: no preview box for '{}' (mesh failed to load)", meshPath);
            }
        }

        if (cb.valid)
        {
            spdlog::debug("SpawnDragDrop: '{}' bounds ({:.2f},{:.2f},{:.2f})-({:.2f},{:.2f},{:.2f})",
                          meshPath,
                          cb.box.MinEdge.X, cb.box.MinEdge.Y, cb.box.MinEdge.Z,
                          cb.box.MaxEdge.X, cb.box.MaxEdge.Y, cb.box.MaxEdge.Z);
        }

        s_meshBounds[meshPath] = cb;
        out = cb.box;
        return cb.valid;
    }

    void rememberBounds(const StaticProp& prop)
    {
        if (!prop.trimesh || prop.mesh.empty())
            return;

        CachedBounds cb;
        cb.valid = true;
        cb.box   = prop.trimesh->getBoundingBox();
        s_meshBounds[prop.mesh] = cb;
    }

    // The mesh an .ent will render, pulled straight out of its XML.
    //
    // Cheaper and far less invasive than deserializing the entity: the file is a
    // flat cereal dump, and all the preview needs is MeshComponent::mesh. Entities
    // with no mesh (lights, markers, zones) cache an empty string and get the
    // cursor marker alone.
    std::unordered_map<std::string, std::string> s_entityMesh;

    bool entityMeshPath(const std::string& entStem, std::string& out)
    {
        auto it = s_entityMesh.find(entStem);
        if (it != s_entityMesh.end())
        {
            out = it->second;
            return !out.empty();
        }

        std::string found;

        std::ifstream in(_asset_ent(entStem).c_str(), std::ios::binary);
        if (in)
        {
            const std::string xml((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());

            // "<mesh>" appears three ways in these files: the MeshComponent tag,
            // the path field inside it, and the identical path field inside
            // <debugmesh> (a light's is "_primitive_sphere"). Matching the first
            // plain-text one would therefore read a light's debug sphere as its
            // model, so find the COMPONENT first -- it is the only <mesh> whose
            // body opens with cereal's <value0> wrapper -- and take the next
            // <mesh> after that as the path.
            size_t at = 0;
            while ((at = xml.find("<mesh>", at)) != std::string::npos)
            {
                // Explicit test, not isspace(): something in the include chain pulls
                // in std::isspace(charT, const locale&) alongside ::isspace(int) and
                // the call is then ambiguous.
                size_t cursor = at + 6;
                while (cursor < xml.size())
                {
                    const char c = xml[cursor];
                    if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
                        break;
                    ++cursor;
                }

                if (xml.compare(cursor, 8, "<value0>") != 0)
                {
                    at += 6;     // a path field, not the component: keep looking
                    continue;
                }

                const size_t fieldAt = xml.find("<mesh>", cursor);
                if (fieldAt == std::string::npos)
                    break;

                const size_t from = fieldAt + 6;
                const size_t to   = xml.find("</mesh>", from);
                if (to == std::string::npos)
                    break;

                const std::string body = xml.substr(from, to - from);
                if (!body.empty() && body.find('<') == std::string::npos)
                    found = body;
                break;
            }

            // Built-in primitives ("_primitive_cube", ...) are generated, not files.
            // There is nothing to load and nothing to warn about.
            if (!found.empty() && found[0] == '_')
                found.clear();
        }

        s_entityMesh[entStem] = found;
        out = found;
        return !found.empty();
    }

    // ------------------------------------------------------------------
    // Where the cursor is pointing
    // ------------------------------------------------------------------
    struct DropPoint
    {
        bool      valid   = false;
        bool      onSurface = false;     // false == the y=0 fallback plane
        vector3df point   = { 0.f, 0.f, 0.f };
        vector3df normal  = { 0.f, 1.f, 0.f };
    };

    DropPoint cursorDropPoint()
    {
        DropPoint dp;

        auto* rm = RenderManager::Get();
        if (!rm)
            return dp;

        auto* cam = rm->sceneManager()->getActiveCamera();
        if (!cam)
            return dp;

        const line3df ray = EditorViewport::rayFromMouse(cam);
        if ((ray.end - ray.start).getLengthSQ() < 1e-6f)
            return dp;

        // Same two-step as BrushTool::cursorWorldPoint: a real surface if the ray
        // finds one, else the ground plane, so a drop into open sky still lands
        // somewhere predictable instead of being swallowed.
        const RaycastResultData hit = rm->raycastWorldPosition(ray.start, ray.end,
                                                              /*excludeDebugNodes=*/true);
        if (hit.hit)
        {
            dp.point     = hit.point;
            dp.normal    = hit.normal;
            dp.onSurface = true;
            dp.valid     = true;
        }
        else
        {
            const plane3df ground(vector3df(0.f, 0.f, 0.f), vector3df(0.f, 1.f, 0.f));
            if (!ground.getIntersectionWithLimitedLine(ray.start, ray.end, dp.point))
                return dp;

            dp.normal    = vector3df(0.f, 1.f, 0.f);
            dp.onSurface = false;
            dp.valid     = true;
        }

        // Grid snap, when the editor has it on, in X/Z only. Snapping Y as well
        // would fight the surface the point was just taken from -- a drop onto a
        // 1.37 m ledge would sink into it or hover above it.
        if (g_sceneInteractor.isSnap())
        {
            const EditorConfiguration cfg = g_sceneInteractor.getConfiguration();
            auto snapAxis = [](float v, float s)
            {
                return (s > 1e-5f) ? std::floor(v / s + 0.5f) * s : v;
            };
            dp.point.X = snapAxis(dp.point.X, cfg.snapX);
            dp.point.Z = snapAxis(dp.point.Z, cfg.snapZ);
        }

        return dp;
    }

    // The viewport pane's rect, in the ImGui screen pixels io.MousePos uses.
    bool paneRect(ImRect& out)
    {
        const EditorViewport::Pane& pane = EditorViewport::live();
        if (!pane.valid || pane.size.x < 1.0f || pane.size.y < 1.0f)
            return false;

        out = ImRect(pane.pos,
                     ImVec2(pane.pos.x + pane.size.x, pane.pos.y + pane.size.y));
        return true;
    }

    // ------------------------------------------------------------------
    // Preview geometry
    // ------------------------------------------------------------------
    void drawMarker(const DropPoint& dp, scene::ICameraSceneNode* cam)
    {
        auto* rm = RenderManager::Get();
        const SColor col = dp.onSurface ? kColSurface : kColGround;

        // Sized in SCREEN terms, not world terms. A fixed world radius is either
        // a full-screen hoop when you place something against a wall a metre away
        // or an invisible speck across a courtyard; this keeps the ring at roughly
        // a tenth of the view height wherever the point lands. Clamped so it stays
        // sane at grazing angles, where the distance runs away.
        float ref = 0.35f;
        if (cam)
        {
            const float dist = (dp.point - cam->getAbsolutePosition()).getLength();
            ref = dist * std::tan(cam->getFOV() * 0.5f) * 0.10f;
            if (ref < 0.05f) ref = 0.05f;
            if (ref > 3.00f) ref = 3.00f;
        }

        const float kRadius = ref;
        const float kStem   = ref * 2.15f;
        const float kAxis   = ref * 1.30f;

        // A ring lying on the surface, so the marker reads as "on this face"
        // rather than floating in space.
        vector3df n = dp.normal;
        if (n.getLengthSQ() < 1e-6f)
            n = vector3df(0.f, 1.f, 0.f);
        n.normalize();

        vector3df u = n.crossProduct(vector3df(0.f, 1.f, 0.f));
        if (u.getLengthSQ() < 1e-4f)
            u = n.crossProduct(vector3df(1.f, 0.f, 0.f));
        u.normalize();
        const vector3df v = n.crossProduct(u);

        const int kSegments = 20;
        vector3df prev;
        for (int i = 0; i <= kSegments; ++i)
        {
            const float a = (core::PI * 2.0f * i) / kSegments;
            const vector3df p = dp.point
                              + u * (std::cos(a) * kRadius)
                              + v * (std::sin(a) * kRadius);
            if (i > 0)
                rm->renderLine3DOverlayOnTop(Line3D(line3df(prev, p), col));
            prev = p;
        }

        // Stem along the normal plus a small world-axis cross, so the exact
        // point is unambiguous even when the ring is edge-on to the camera.
        rm->renderLine3DOverlayOnTop(Line3D(line3df(dp.point, dp.point + n * kStem), col));
        rm->renderLine3DOverlayOnTop(Line3D(line3df(dp.point - vector3df(kAxis, 0, 0),
                                                    dp.point + vector3df(kAxis, 0, 0)), col));
        rm->renderLine3DOverlayOnTop(Line3D(line3df(dp.point - vector3df(0, 0, kAxis),
                                                    dp.point + vector3df(0, 0, kAxis)), col));
    }

    // Where the dragged model's bounding box would end up, given the drop point.
    bool previewBox(const DropPoint& dp, aabbox3df& out)
    {
        std::string meshPath;
        vector3df   scale(1.f, 1.f, 1.f);
        bool        groundAlign = false;

        if (s_drag.kind == SpawnDragDrop::DropResult::PROP)
        {
            meshPath    = s_drag.path;
            scale       = s_drag.propTemplate.scale;
            groundAlign = s_drag.dropOnSurface;
        }
        else if (s_drag.kind == SpawnDragDrop::DropResult::ENTITY)
        {
            if (!entityMeshPath(s_drag.path, meshPath))
                return false;   // a light, marker or zone: marker only

            // Scale stays 1: spawnEntity is called with preserve_transform = false,
            // which overwrites the .ent's own scale with the argument. The preview
            // therefore has to show what will actually appear, not what the file says.
            // Entities are placed exactly on the point -- no ground alignment.
        }
        else
        {
            return false;
        }

        aabbox3df raw;
        if (!meshBounds(meshPath, raw))
            return false;

        aabbox3df box(vector3df(raw.MinEdge.X * scale.X, raw.MinEdge.Y * scale.Y, raw.MinEdge.Z * scale.Z),
                      vector3df(raw.MaxEdge.X * scale.X, raw.MaxEdge.Y * scale.Y, raw.MaxEdge.Z * scale.Z));
        box.repair();   // a negative scale flips an edge pair

        // A fresh drop has no rotation, so the box needs no orientation here.
        vector3df offset = dp.point;
        if (groundAlign)
            offset.Y -= box.MinEdge.Y;

        box.MinEdge += offset;
        box.MaxEdge += offset;
        out = box;
        return true;
    }

    // ------------------------------------------------------------------
    // Placement
    // ------------------------------------------------------------------
    void placeEntity(const DropPoint& dp)
    {
        // preserve_transform = false is what makes the position argument take
        // effect: deserializeEntity only overwrites the .ent's saved transform
        // when it is told not to use it (see DeserializeEntity.cpp).
        WorldManager::Get()->spawnEntity(_asset_ent(s_drag.path), "", /*preserve_transform=*/false,
                                        dp.point);
        g_sceneInteractor.selectNewSpawnedEntityNextFrame();

        spdlog::info("Dropped entity '{}' at {:.2f}, {:.2f}, {:.2f}",
                     s_drag.path, dp.point.X, dp.point.Y, dp.point.Z);
    }

    void placeProp(const DropPoint& dp)
    {
        auto* pm = PropManager::Get();
        if (!pm)
            return;

        StaticProp prop = s_drag.propTemplate;
        prop.mesh     = s_drag.path;
        prop.position = dp.point;

        const uint32_t newId = pm->addProp(prop);
        if (newId == UINT32_MAX)
            return;

        StaticProp* placed = pm->getProp(newId);
        if (placed)
        {
            rememberBounds(*placed);

            // Sit the mesh on the surface rather than impaling it on the drop
            // point. Done from the spawned node's own transformed box, which
            // already carries the prop's scale, so no mesh is loaded twice.
            if (s_drag.dropOnSurface && placed->node)
            {
                placed->node->updateAbsolutePosition();
                const aabbox3df box = placed->node->getTransformedBoundingBox();
                const float lift = dp.point.Y - box.MinEdge.Y;
                if (std::fabs(lift) > 0.0001f)
                {
                    placed->position.Y += lift;
                    pm->applyTransform(newId);
                }
            }
        }

        g_sceneInteractor.setSelectedProp(newId);

        spdlog::info("Dropped prop '{}' at {:.2f}, {:.2f}, {:.2f}",
                     s_drag.path, dp.point.X, dp.point.Y, dp.point.Z);
    }
}

namespace SpawnDragDrop
{

const char* const kPayloadEntity = "EDITOR_SPAWN_ENTITY";
const char* const kPayloadProp   = "EDITOR_SPAWN_PROP";

void setPropTemplate(const StaticProp& tpl, bool dropOnSurface)
{
    s_propTemplate      = tpl;
    s_propDropOnSurface = dropOnSurface;
}

bool dragging()
{
    ImGuiContext* g = ImGui::GetCurrentContext();
    if (!g || !g->DragDropActive || s_drag.kind == DropResult::NONE)
        return false;

    // The type check matters: a cancelled drag leaves s_drag populated (nothing
    // clears it but a successful drop), so without it an unrelated drag started
    // later would draw a preview for whatever was dragged last.
    return g->DragDropPayload.IsDataType(s_drag.kind == DropResult::ENTITY
                                         ? kPayloadEntity : kPayloadProp);
}

static bool beginSource(DropResult kind, const char* payloadType,
                        const std::string& path, const std::string& label,
                        unsigned int iconGLTexture)
{
    // SourceNoPreviewTooltip is NOT set: the tooltip below is the only thing
    // that says what is being dragged once the cursor leaves the panel.
    if (!ImGui::BeginDragDropSource(ImGuiDragDropFlags_None))
        return false;

    const bool fresh = (s_drag.kind != kind || s_drag.path != path);
    if (fresh)
    {
        s_drag.kind   = kind;
        s_drag.path   = path;
        s_drag.label  = label;
        s_drag.serial = s_nextSerial++;

        if (kind == DropResult::PROP)
        {
            s_drag.propTemplate = s_propTemplate;
            s_drag.dropOnSurface = s_propDropOnSurface;
        }
    }

    // Serial only -- see the DragState comment.
    ImGui::SetDragDropPayload(payloadType, &s_drag.serial, sizeof(s_drag.serial));

    if (iconGLTexture)
    {
        const float dpi = RenderManager::Get()->getConfiguration().dpi_scale;
        ImGui::Image(ImTextureRef((ImTextureID)(uintptr_t)iconGLTexture),
                     ImVec2(64.0f * dpi, 64.0f * dpi));
    }
    ImGui::TextUnformatted(label.c_str());
    ImGui::TextDisabled("Drop in the 3D view to place");

    ImGui::EndDragDropSource();
    return fresh;
}

bool beginEntitySource(const std::string& entPath, const std::string& label)
{
    return beginSource(DropResult::ENTITY, kPayloadEntity, entPath, label, 0);
}

bool beginPropSource(const std::string& meshPath, const std::string& label,
                     unsigned int iconGLTexture)
{
    return beginSource(DropResult::PROP, kPayloadProp, meshPath, label, iconGLTexture);
}

bool draggingOverViewport()
{
    if (!dragging())
        return false;

    ImRect bb;
    if (!paneRect(bb))
        return false;

    // clip = false: this is called from the camera update, outside any ImGui window,
    // so there is no meaningful current-window clip rect to test against.
    return ImGui::IsMouseHoveringRect(bb.Min, bb.Max, false);
}

void drawDropPreview()
{
    if (!dragging())
        return;

    ImRect bb;
    if (!paneRect(bb))
        return;
    if (!ImGui::IsMouseHoveringRect(bb.Min, bb.Max, /*clip=*/false))
        return;

    const DropPoint dp = cursorDropPoint();
    if (!dp.valid)
        return;

    drawMarker(dp, RenderManager::Get()->sceneManager()->getActiveCamera());

    aabbox3df box;
    if (previewBox(dp, box))
        RenderManager::Get()->renderBox3DOverlay(box, kColBox);

    // Readout under the cursor. The drag tooltip sits above/right of the mouse,
    // so this goes below it; it is drawn on the foreground list to stay on top
    // of the tooltip window if a narrow pane forces them together.
    // ImFormatString, not snprintf: irrTypes.h #defines snprintf to sprintf_s,
    // which takes no size argument and does not exist in namespace std.
    char text[96];
    ImFormatString(text, sizeof(text), "%.2f, %.2f, %.2f%s",
                   dp.point.X, dp.point.Y, dp.point.Z,
                   dp.onSurface ? "" : "  (ground plane)");

    // ABOVE the cursor: ImGui parks the drag tooltip below-right of the mouse,
    // and the two overlapped when this sat below it.
    const ImVec2 mouse = ImGui::GetMousePos();
    const ImVec2 size  = ImGui::CalcTextSize(text);
    ImVec2 at(mouse.x + 18.0f, mouse.y - size.y - 12.0f);
    if (at.y < 4.0f)
        at.y = 4.0f;

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(ImVec2(at.x - 4.0f, at.y - 2.0f),
                      ImVec2(at.x + size.x + 4.0f, at.y + size.y + 2.0f),
                      IM_COL32(0, 0, 0, 160), 3.0f);
    dl->AddText(at, IM_COL32(235, 245, 255, 255), text);
}

DropResult acceptViewportDrop()
{
    ImRect bb;
    if (!paneRect(bb))
        return DropResult::NONE;

    // A custom rect rather than an item target: the viewport owns no ImGui item
    // on purpose (EditorViewport::acceptsSceneInput explains why), and one
    // registered here would make every scene tool stand down whenever the
    // cursor is over the 3D view.
    if (!ImGui::BeginDragDropTargetCustom(bb, ImGui::GetID("##spawnDropTarget")))
        return DropResult::NONE;

    DropResult result = DropResult::NONE;

    auto deliver = [&](const ImGuiPayload* payload, DropResult kind) -> bool
    {
        if (!payload)
            return false;
        if (payload->DataSize != (int)sizeof(int))
            return false;
        // Reject a payload that is not the drag we are tracking.
        if (s_drag.kind != kind || *(const int*)payload->Data != s_drag.serial)
            return false;

        const DropPoint dp = cursorDropPoint();
        if (!dp.valid)
            return false;

        if (kind == DropResult::ENTITY)
            placeEntity(dp);
        else
            placeProp(dp);

        return true;
    };

    if (deliver(ImGui::AcceptDragDropPayload(kPayloadEntity), DropResult::ENTITY))
        result = DropResult::ENTITY;
    else if (deliver(ImGui::AcceptDragDropPayload(kPayloadProp), DropResult::PROP))
        result = DropResult::PROP;

    ImGui::EndDragDropTarget();

    if (result != DropResult::NONE)
        s_drag.kind = DropResult::NONE;

    return result;
}

}
