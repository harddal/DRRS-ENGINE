#pragma once

#include "EditorInterface.h"
#include <map>
#include <vector>
#include <string>

// Recursive folder tree node used by the prop/vegetation mesh browsers.
// Defined here so both EditorInterface_Assets.cpp and EditorInterface_Painting.cpp can share it.
struct PropMeshFolder
{
    std::map<std::string, PropMeshFolder> subfolders;
    std::vector<std::pair<std::string, std::string>> files; // {display name, full path}
};

// --------------------------------------------------------------------------
// Cross-file state — defined in their respective .cpp, shared via extern
// --------------------------------------------------------------------------

#include "Engine/Types.h"

// Defined in EditorInterface.cpp
extern EditorWindowData m_windowData;
extern bool g_resetDockLayout;
extern std::string g_currentScenePath;
extern std::vector<entityid> g_undoEntities;

// Defined in EditorInterface_EntityBuilder.cpp
// True after "Create Entity" is pressed, cleared when the builder is reset/closed.
extern bool s_builderEntityCreated;

// Defined in EditorInterface_Assets.cpp
extern PropMeshFolder s_propMeshRoot;

// Defined in EditorInterface_EntityBuilder.cpp
// The mesh node currently displayed in the builder preview scene.
// draw_component_properties (MESH case) drives the animation preview through this.
namespace irr { namespace scene { class IAnimatedMeshSceneNode; } }
extern irr::scene::IAnimatedMeshSceneNode* s_previewNode;

// --------------------------------------------------------------------------
// Shared free functions
// --------------------------------------------------------------------------

// Rescans content/mesh/ and rebuilds s_propMeshRoot.
// Defined in EditorInterface_Assets.cpp, called from Painting.cpp as well.
void s_loadPropMeshList();

// Defined in EditorInterface_Material.cpp — PBR material editor window.
// openMaterialEditor takes a .mat path or a plain image path (the latter
// edits the suffix-discovered material and can be saved as a new .mat).
void openMaterialEditor(const std::string& materialName);
void drawMaterialEditorWindow();

// Defined in EditorInterface_Material.cpp — modal that writes <name>Height.png
// for every normal map in a "content/texture/..." folder (HeightFromNormal).
void openHeightBatchDialog(const std::string& folder);

// Defined in EditorInterface_Assets.cpp — re-scan the texture tree and drop
// cached material thumbnails / claimed-map sets after .mat files change.
void refreshTextureBrowser();

// Defined in EditorInterface_Assets.cpp — forget one cached browser thumbnail
// (the image was rewritten on disk).
void invalidateTextureThumbnail(const std::string& fullPath);

// Defined in EditorInterface_Assets.cpp — cold-fill benchmark for the texture
// browser's icon loader, behind the `thumbbench` console command. Frees every
// thumbnail it owns first, so a run always starts cold, then times the folder
// down both the old synchronous path and the worker pipeline.
std::string thumbnailBenchmark(const std::string& folder, int limit);

// Defined in EditorInterface_Assets.cpp — the `thumbcache` console command:
// no argument reports the icon cache's size on disk and how many icons are
// live, "clear" deletes the files, "off"/"on" switch the disk cache for A/B
// timing, "cap <n>" sets how many icons may be live at once.
std::string thumbnailCacheCommand(const std::string& arg);

// Defined in EditorInterface_Assets.cpp — joins the thumbnail decode workers and
// drops anything still in flight. MUST run before the video driver goes away: a
// worker mid-decode holds an IImage the driver allocated. Restartable; the
// browser spins the pool back up on the next icon it needs.
void shutdownTextureThumbnails();

// Defined in EditorInterface_ScriptEditor.cpp — renders any pending script
// editor modals at the top level, above all docked windows.
void drawScriptEditorPopups();

// Defined in EditorInterface_Components.cpp — removable token chips for a
// comma-separated entity-name list (red = unresolved, yellow = duplicate).
// Shared by the component panels and the brush editor's trigger section.
void s_drawNameListChips(std::string& csv, const char* idLabel);

// Defined in EditorInterface_Constraints.cpp (physx_constraints_editor_plan.md).
namespace anax { class Entity; }

// "Constraints" section under a physics body's components: every constraint
// entity naming it, with its type, the other end and [Sel].
void drawConstraintsOnBody(anax::Entity& body);

// Top-level constraint windows: the Constraint Tool panel, Tools > Check
// Constraints, the rename-references prompt. Called once per frame.
void drawConstraintWindows();

// Tools > Check Constraints. 'openWindow' false = the on-save pass: log and a
// status line only, never blocking.
void runConstraintCheck(bool openWindow);

// The Descriptor inspector renamed an entity: offer to update every
// constraint end, logic receiver, trigger zone and brush receiver that used
// the old name (plan 6.8).
void offerRenameReferences(const std::string& oldName, const std::string& newName);

// The status-bar line left by the last on-save check, or null once it has
// been up for a while.
const char* constraintCheckNotice();

// Tools > Chain bodies: N selected bodies (in selection order) -> N-1
// constraints of this type between neighbours (plan 6.9).
void chainSelectedBodies(int type);
