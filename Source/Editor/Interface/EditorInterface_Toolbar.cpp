#include "EditorInterface.h"
#include "EditorInterface_Internal.h"

#include "Editor/EditorState.h"

#include <IMGUI/imgui.h>
#include "Engine/Interface/ImGuiExtensions.h"

#include "Engine/Engine.h"
#include "Game/Components.h"

#include "Engine/Brush/BrushManager.h"
#include "Engine/Navigation/NavigationManager.h"
#include "Engine/Renderer/Lightmapper/LightmapBaker.h"

#include <cstdio>
#include <string>
#include <cmath>
#include <algorithm>

// Lightmap bake presets offered by the toolbar's three combo boxes. Free entry
// was replaced by these because every one of the three has a handful of useful
// values and a wide range of values that only waste memory or look wrong. A map
// that stores something off-list keeps it until the field is picked from.
// 4096 used to be refused because the OLD packer gave EVERY target a
// cap-sized atlas, so a 4096 cap meant ~16.7 M texels x 63 targets x 44 bytes
// = tens of GB and a bad_alloc. Now the cap only binds on a target whose
// density-driven size exceeds it, so it is a ceiling for the few largest
// surfaces rather than a size everything is inflated to.
static const float s_bakeResPresets[]     = { 512.0f, 1024.0f, 2048.0f, 4096.0f };
static const float s_bakeDensityPresets[] = { 2.0f, 4.0f, 8.0f, 16.0f, 32.0f, 64.0f };
// Bias is in metres. 0.050 is the long-standing default and sits comfortably
// under one texel at every density above 2.
static const float s_bakeBiasPresets[]    = { 0.010f, 0.025f, 0.050f, 0.100f, 0.250f };

void EditorInterface::draw_toolbar()
{
	if (!m_windowData.draw_toolbar) return;

	ImGuiIO& io   = ImGui::GetIO();
	ImGuiStyle& s = ImGui::GetStyle();

	const float menubar_h = ImGui::GetFrameHeight();
	const float toolbar_h = ImGui::GetFrameHeight() + s.ItemSpacing.y * 2.0f;

	// Relative to the main viewport, not the primary monitor — see the note in
	// EditorInterface::draw(). Pinning the viewport as well stops this strip from
	// ever being promoted to its own OS window.
	const ImGuiViewport* mainViewport = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(ImVec2(mainViewport->Pos.x, mainViewport->Pos.y + menubar_h));
	ImGui::SetNextWindowSize(ImVec2(mainViewport->Size.x, toolbar_h));
	ImGui::SetNextWindowViewport(mainViewport->ID);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s.ItemSpacing.x, s.ItemSpacing.y));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.094f, 0.098f, 0.122f, 1.0f));

	ImGui::Begin("##editor_toolbar", nullptr,
		ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
		ImGuiWindowFlags_NoDocking   | ImGuiWindowFlags_NoSavedSettings   |
		ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);

	ImGui::PopStyleVar(3);
	ImGui::PopStyleColor();

	const ImVec4 active_btn = ImVec4(0.102f, 0.314f, 0.565f, 1.0f);
	const ImVec4 play_color = ImVec4(0.10f, 0.42f, 0.18f, 1.0f);
	const float  gap        = s.ItemSpacing.x * 2.0f;
	const float  sp         = s.ItemSpacing.x;
	const float  sep_w      = ImGui::CalcTextSize("|").x;

	auto mode  = g_sceneInteractor.getWidgetToolMode();
	auto coord = g_sceneInteractor.getWidgetCoordMode();
	bool snap  = g_sceneInteractor.isSnap();

	// Pre-compute button widths for centering
	auto btnW = [&](const char* label) {
		return ImGui::CalcTextSize(label).x + s.FramePadding.x * 2.0f;
	};
	// The snap stepper is context-sensitive: it edits the rotation angle (degrees)
	// while the Rotate tool is active, and the position grid unit otherwise.
	const bool rotateSnap = (mode == ImTransformControl::ROTATE);
	char snap_val_str[16];
	if (rotateSnap)
		snprintf(snap_val_str, sizeof(snap_val_str), "%.4g\xC2\xB0", g_sceneInteractor.getSnapAngle()); // \xC2\xB0 = ° (UTF-8)
	else
		snprintf(snap_val_str, sizeof(snap_val_str), "%.4g", g_sceneInteractor.getSnapUnit());
	float snap_text_w = ImGui::CalcTextSize(snap_val_str).x;
	const float lm_res_w   = 86.0f;   // combo: value + arrow
	const float lm_den_w   = 76.0f;
	const float lm_bias_w  = 92.0f;
	const float lm_prog_w  = 100.0f;
	auto textW = [](const char* text) { return ImGui::CalcTextSize(text).x; };

	// "Only Affect Locations" shows with the Rotate gizmo only.
	static constexpr const char* k_only_loc_label = "Only Affect Locations";
	const bool  showOnlyLoc = rotateSnap;
	const float only_loc_w  = sp + btnW(k_only_loc_label);

	// First-frame estimate only; must mirror the widgets drawn below.
	// Excludes the Only Affect Locations button, added below when shown.
	float total_w =
		btnW("Translate") + sp + btnW("Rotate") + sp + btnW("Scale") +
		gap + sep_w + gap +
		btnW("Local") + sp + btnW("World") +
		gap + sep_w + gap +
		btnW(snap ? "Snap  ON" : "Snap OFF") + sp + btnW("-") + sp + snap_text_w + sp + btnW("+") +
		gap + sep_w + gap +
		btnW("Entity") + sp + btnW("Brush") + sp + btnW("Constraint") +
		gap + sep_w + gap +
		textW("Res:") + sp + lm_res_w + gap + textW("Density:") + sp + lm_den_w + gap + textW("Bias:") + sp + lm_bias_w + gap + btnW("GI...") + sp + btnW("Bake Shadows") + sp + btnW("Clear") +
		gap + sep_w + gap +
		textW("NavMesh:") + sp + textW("Not baked") + sp + btnW("Bake NavMesh") +
		gap + sep_w + gap +
		btnW("Play");

	// Centre on the row's real width from the last frame: the NavMesh status
	// text and the bake progress bar change it, and no estimate stays exact.
	// Stored without the Only Affect Locations button, which comes and goes
	// with the gizmo mode, so switching modes never draws an off-centre frame.
	static float s_row_w = 0.0f;
	const float row_w = ((s_row_w > 0.0f) ? s_row_w : total_w) + (showOnlyLoc ? only_loc_w : 0.0f);

	float center_x = (ImGui::GetContentRegionAvail().x - row_w) * 0.5f;
	if (center_x > 0.0f)
		ImGui::SetCursorPosX(ImGui::GetCursorPosX() + center_x);
	const float row_start_x = ImGui::GetCursorScreenPos().x;

	// -- Operation buttons --
	bool tActive = (mode == ImTransformControl::TRANSLATE);
	if (tActive) ImGui::PushStyleColor(ImGuiCol_Button, active_btn);
	if (ImGui::Button("Translate")) g_sceneInteractor.setTransformWidgetMode(TRANSFORM_WIDGET_MODE::TRANSLATE);
	if (tActive) ImGui::PopStyleColor();
	ImGui::SetItemTooltip("Gizmo moves the selection.");

	ImGui::SameLine();
	bool rActive = (mode == ImTransformControl::ROTATE);
	if (rActive) ImGui::PushStyleColor(ImGuiCol_Button, active_btn);
	if (ImGui::Button("Rotate")) g_sceneInteractor.setTransformWidgetMode(TRANSFORM_WIDGET_MODE::ROTATE);
	if (rActive) ImGui::PopStyleColor();
	ImGui::SetItemTooltip("Gizmo rotates the selection. The snap stepper switches to degrees.");

	ImGui::SameLine();
	bool scActive = (mode == ImTransformControl::SCALE);
	if (scActive) ImGui::PushStyleColor(ImGuiCol_Button, active_btn);
	if (ImGui::Button("Scale")) g_sceneInteractor.setTransformWidgetMode(TRANSFORM_WIDGET_MODE::SCALE);
	if (scActive) ImGui::PopStyleColor();
	ImGui::SetItemTooltip("Gizmo scales the selection.");

	// -- Separator --
	ImGui::SameLine(0.0f, gap); ImGui::TextDisabled("|");

	// -- Coordinate space buttons --
	ImGui::SameLine(0.0f, gap);
	bool lActive = (coord == ImTransformControl::LOCAL);
	if (lActive) ImGui::PushStyleColor(ImGuiCol_Button, active_btn);
	if (ImGui::Button("Local")) g_sceneInteractor.setTransformWidgetMode(TRANSFORM_WIDGET_MODE::LOCAL);
	if (lActive) ImGui::PopStyleColor();
	ImGui::SetItemTooltip("Gizmo axes follow the object's own rotation.");

	ImGui::SameLine();
	bool wActive = (coord == ImTransformControl::WORLD);
	if (wActive) ImGui::PushStyleColor(ImGuiCol_Button, active_btn);
	if (ImGui::Button("World")) g_sceneInteractor.setTransformWidgetMode(TRANSFORM_WIDGET_MODE::WORLD);
	if (wActive) ImGui::PopStyleColor();
	ImGui::SetItemTooltip("Gizmo axes stay aligned to the world grid.");

	// It only changes how a multi-object ROTATE drag behaves, so it shows with
	// the Rotate gizmo only. The setting keeps its value while hidden.
	if (showOnlyLoc)
	{
		ImGui::SameLine();
		const bool onlyLoc = g_sceneInteractor.getAffectOnlyLocations();
		if (onlyLoc) ImGui::PushStyleColor(ImGuiCol_Button, active_btn);
		if (ImGui::Button(k_only_loc_label)) g_sceneInteractor.setAffectOnlyLocations(!onlyLoc);
		if (onlyLoc) ImGui::PopStyleColor();
		ImGui::SetItemTooltip("Rotating several objects moves them around the centre\nbut keeps each one facing the way it was.\nOff: the group turns as one rigid piece.");
	}

	// -- Separator --
	ImGui::SameLine(0.0f, gap); ImGui::TextDisabled("|");

	// -- Snap toggle --
	ImGui::SameLine(0.0f, gap);
	if (snap) ImGui::PushStyleColor(ImGuiCol_Button, active_btn);
	if (ImGui::Button(snap ? "Snap  ON" : "Snap OFF")) g_sceneInteractor.useSnap(!snap);
	if (snap) ImGui::PopStyleColor();
	ImGui::SetItemTooltip("Snap gizmo movement to the grid step shown at right\n(degrees while Rotate is active, world units otherwise).");

	// -- Snap value controls (context-sensitive: degrees in Rotate mode, units otherwise) --
	{
		static constexpr float k_pos_presets[]   = { 0.1f, 0.25f, 0.5f, 1.0f, 2.0f, 5.0f, 10.0f };
		static constexpr float k_angle_presets[] = { 1.0f, 5.0f, 10.0f, 15.0f, 30.0f, 45.0f, 90.0f };

		const float* presets = rotateSnap ? k_angle_presets : k_pos_presets;
		const int    count   = 7; // both preset arrays have the same length
		const float  curr    = rotateSnap ? g_sceneInteractor.getSnapAngle() : g_sceneInteractor.getSnapUnit();
		const float  eps     = rotateSnap ? 0.01f : 0.001f;

		int snap_idx = 0;
		for (int i = 0; i < count; ++i)
			if (std::abs(presets[i] - curr) < eps) { snap_idx = i; break; }

		auto applySnap = [&](int idx) {
			if (rotateSnap) g_sceneInteractor.setSnapAngle(presets[idx]);
			else            g_sceneInteractor.setSnap(presets[idx]);
		};

		ImGui::SameLine();
		if (ImGui::Button("-"))
			applySnap(std::max(0, snap_idx - 1));
		ImGui::SetItemTooltip("Smaller snap step.");
		ImGui::SameLine();
		ImGui::TextUnformatted(snap_val_str);
		ImGui::SameLine();
		if (ImGui::Button("+"))
			applySnap(std::min(count - 1, snap_idx + 1));
		ImGui::SetItemTooltip("Larger snap step.");
	}

	// -- Separator --
	ImGui::SameLine(0.0f, gap); ImGui::TextDisabled("|");

	// -- Entity / Brush / Constraint toggles --
	// Exactly one of the three is on; clicking the lit one does nothing (see showExclusivePanel).

	// -- Entity properties toggle --
	ImGui::SameLine(0.0f, gap);
	{
		const bool on = isExclusivePanelOpen(ExclusivePanel::ENTITY);
		if (on) ImGui::PushStyleColor(ImGuiCol_Button, active_btn);
		if (ImGui::Button("Entity"))
			showExclusivePanel(ExclusivePanel::ENTITY);
		if (on) ImGui::PopStyleColor();
		ImGui::SetItemTooltip("Show the Entity Properties window (Ctrl+P).");
	}

	// -- Brush editor toggle --
	ImGui::SameLine();
	{
		const bool brushOn = isExclusivePanelOpen(ExclusivePanel::BRUSH) ||
		                     g_sceneInteractor.getBrushTool().isActive();
		if (brushOn) ImGui::PushStyleColor(ImGuiCol_Button, active_btn);
		if (ImGui::Button("Brush"))
			showExclusivePanel(ExclusivePanel::BRUSH);
		if (brushOn) ImGui::PopStyleColor();
		ImGui::SetItemTooltip("Open the CSG brush editor - block out level geometry\nwith boxes, wedges and cylinders.");
	}

	// -- Constraint tool toggle --
	ImGui::SameLine();
	{
		const bool on = isExclusivePanelOpen(ExclusivePanel::CONSTRAINT);
		if (on) ImGui::PushStyleColor(ImGuiCol_Button, active_btn);
		if (ImGui::Button("Constraint"))
			showExclusivePanel(ExclusivePanel::CONSTRAINT);
		if (on) ImGui::PopStyleColor();
		ImGui::SetItemTooltip("Constraint Tool (Shift+C): Shift+Click two surfaces to rope, weld or hinge them,\nlike the tool gun. The result is an editable constraint entity.");
	}

	// -- Separator --
	ImGui::SameLine(0.0f, gap); ImGui::TextDisabled("|");

	// -- Lightmaps --
	// Density, not Res, is what sets baked quality: the packer sizes each
	// atlas from it, and Res only caps the result. See LightmapBaker.h.
	//
	// Both live on the SCENE, not in a static here: the baked UVs ship inside
	// the map's pak, so re-baking at a density the map was not tuned at
	// silently rewrites its lighting. Read from the descriptor every frame
	// (const ref, no copy) and write back only on an edit.
	LightmapBaker::BakeSettings bakeSettings =
		LightmapBaker::BakeSettings::fromScene(WorldManager::Get()->currentSceneDescriptor());
	auto storeBakeSettings = [](const LightmapBaker::BakeSettings& b)
	{
		SceneDescriptor desc    = WorldManager::Get()->getCurrentSceneDescriptor();
		desc.lightmapDensity    = b.texelDensity;
		desc.lightmapResolution = b.resolution;
		desc.lightmapShadowBias = b.shadowBias;
		desc.lightmapRays            = b.indirectRays;
		desc.lightmapBounces         = b.bounces;
		desc.lightmapAORadius        = b.aoRadius;
		desc.lightmapBounceIntensity = b.bounceIntensity;
		desc.lightmapSkyIntensity    = b.skyIntensity;
		WorldManager::Get()->setCurrentSceneDescriptor(desc);
	};
	// The three bake fields are preset pickers rather than free entry: every
	// one of them has a handful of values worth using and a wide range of
	// values that waste memory or look wrong, and they are read far more often
	// than they are changed. A value loaded from an older map that matches no
	// preset is still shown as it is - the preview is formatted from the live
	// value, not from the list - so nothing is silently rounded; picking an
	// entry is what changes it.
	auto presetCombo = [&](const char* id, const char* preview, const char* fmt,
	                       const float* values, int count, float current,
	                       float& out) -> bool
	{
		bool changed = false;
		if (ImGui::BeginCombo(id, preview, ImGuiComboFlags_HeightLargest))
		{
			for (int i = 0; i < count; ++i)
			{
				char label[32];
				snprintf(label, sizeof(label), fmt, values[i]);
				const bool selected = std::fabs(current - values[i]) < 1e-4f;
				if (ImGui::Selectable(label, selected))
				{
					out     = values[i];
					changed = true;
				}
				if (selected)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		return changed;
	};

	char preview[32];

	// -- Res: the atlas-size cap --
	ImGui::SameLine(0.0f, gap);
	ImGui::TextUnformatted("Res:");
	ImGui::SameLine();
	ImGui::SetNextItemWidth(lm_res_w);
	snprintf(preview, sizeof(preview), "%u", bakeSettings.resolution);
	{
		float picked = static_cast<float>(bakeSettings.resolution);
		if (presetCombo("##res", preview, "%g", s_bakeResPresets,
		                (int)(sizeof(s_bakeResPresets) / sizeof(float)),
		                picked, picked))
		{
			bakeSettings.resolution = static_cast<uint32_t>(picked);
			storeBakeSettings(bakeSettings);
		}
	}
	ImGui::SetItemTooltip("Upper limit on lightmap texture size per mesh.\n"
	                      "A CAP, not a target: Density decides the real size. A mesh\n"
	                      "too large for the cap is packed at a lower density to fit,\n"
	                      "which is what keeps big brushes cheap while small props\n"
	                      "still get the full Density.\n"
	                      "Saved with the map.");

	// -- Density: texels per metre, the real quality control --
	ImGui::SameLine(0.0f, gap);
	ImGui::TextUnformatted("Density:");
	ImGui::SameLine();
	ImGui::SetNextItemWidth(lm_den_w);
	snprintf(preview, sizeof(preview), "%g", bakeSettings.texelDensity);
	if (presetCombo("##density", preview, "%g", s_bakeDensityPresets,
	                (int)(sizeof(s_bakeDensityPresets) / sizeof(float)),
	                bakeSettings.texelDensity, bakeSettings.texelDensity))
		storeBakeSettings(bakeSettings);
	ImGui::SetItemTooltip("Lightmap texels per metre - this is the quality control.\n"
	                      "One texel covers 1/Density metres: 8 = 12.5 cm, 32 = 3 cm.\n"
	                      "Lightmap memory rises with its SQUARE: 16 costs 4x what 8 does.\n"
	                      "8 suits room-scale geometry; raise it for sharp shadow\n"
	                      "edges on small props, and raise Res with it or the cap\n"
	                      "will coarsen your largest surfaces instead.\n"
	                      "Saved with the map, so a re-bake reuses it.");

	// -- Bias: shadow-ray offset along the normal --
	ImGui::SameLine(0.0f, gap);
	ImGui::TextUnformatted("Bias:");
	ImGui::SameLine();
	ImGui::SetNextItemWidth(lm_bias_w);
	snprintf(preview, sizeof(preview), "%.3f", bakeSettings.shadowBias);
	if (presetCombo("##bias", preview, "%.3f", s_bakeBiasPresets,
	                (int)(sizeof(s_bakeBiasPresets) / sizeof(float)),
	                bakeSettings.shadowBias, bakeSettings.shadowBias))
		storeBakeSettings(bakeSettings);
	ImGui::SetItemTooltip("How far a shadow ray starts off the surface, in metres.\n"
	                      "Raise if surfaces show speckled self-shadowing (acne);\n"
	                      "lower if shadows visibly detach from what casts them.\n"
	                      "Keep it well under one texel: at Density 8 a texel is\n"
	                      "12.5 cm, so 0.050 is the safe middle.\n"
	                      "Saved with the map, like Res and Density.");

	// -- GI: indirect light, behind a button because it is set once per map --
	ImGui::SameLine(0.0f, gap);
	if (ImGui::Button("GI..."))
		ImGui::OpenPopup("##bake_gi");
	ImGui::SetItemTooltip("Bounced light, sky light and ambient occlusion in the bake.");
	if (ImGui::BeginPopup("##bake_gi"))
	{
		static const struct { const char* name; uint32_t rays; } kQuality[] = {
			{ "Off (direct light only)", 0 }, { "Preview (16 rays)", 16 },
			{ "Normal (64 rays)", 64 }, { "Final (256 rays)", 256 } };
		char rays[48];
		snprintf(rays, sizeof(rays), "%u rays", bakeSettings.indirectRays);
		const char* current = rays;
		for (const auto& q : kQuality)
			if (q.rays == bakeSettings.indirectRays)
				current = q.name;

		bool changed = false;
		ImGui::PushItemWidth(190.0f);
		if (ImGui::BeginCombo("Quality", current))
		{
			for (const auto& q : kQuality)
				if (ImGui::Selectable(q.name, q.rays == bakeSettings.indirectRays))
				{
					bakeSettings.indirectRays = q.rays;
					changed = true;
				}
			ImGui::EndCombo();
		}
		ImGui::SetItemTooltip("Rays per sample. More = less blotchiness, and bake time rises in step.\n"
		                      "Preview while placing lights, Normal or Final before saving.");

		int bounces = static_cast<int>(bakeSettings.bounces);
		if (ImGui::SliderInt("Bounces", &bounces, 0, 4))
		{
			bakeSettings.bounces = static_cast<uint32_t>(bounces);
			changed = true;
		}
		ImGui::SetItemTooltip("How many times light carries on from surface to surface.\n"
		                      "Bright rooms gain from 3; past that the change is hard to see.");
		changed |= ImGui::SliderFloat("Bounce strength", &bakeSettings.bounceIntensity, 0.0f, 4.0f, "%.2f");
		ImGui::SetItemTooltip("1 = physically plausible. Raise to fill shadows without adding lights.");
		changed |= ImGui::SliderFloat("Sky strength", &bakeSettings.skyIntensity, 0.0f, 8.0f, "%.2f");
		ImGui::SetItemTooltip("Light coming from the skydome picture through every opening.\n"
		                      "A black or starry sky gives next to none.");
		changed |= ImGui::SliderFloat("AO distance", &bakeSettings.aoRadius, 0.0f, 10.0f, "%.1f m");
		ImGui::SetItemTooltip("How near other geometry must be to darken the scene's ambient light.\n"
		                      "Ambient itself stays live: its colour can change without a re-bake.");
		ImGui::PopItemWidth();
		ImGui::TextDisabled("Saved with the map. Applies on the next bake.");
		if (changed)
			storeBakeSettings(bakeSettings);
		ImGui::EndPopup();
	}

	// Flush any completed CPU bakes to the GPU every frame
	if (LightmapBaker::isBaking() || LightmapBaker::hasPendingUploads())
		LightmapBaker::flushPendingUploads(RenderManager::Get()->driver());

	const bool bakeRunning = LightmapBaker::isBaking() || LightmapBaker::hasPendingUploads();
	ImGui::SameLine();
	if (bakeRunning)
	{
		const float progress = LightmapBaker::getBakeProgress();
		char label[32];
		snprintf(label, sizeof(label), "%.0f%%", progress * 100.0f);
		ImGui::ProgressBar(progress, ImVec2(lm_prog_w, 0.0f), label);

		ImGui::BeginDisabled();
		ImGui::SameLine();
		ImGui::Button("Bake Shadows");
		ImGui::SameLine();
		ImGui::Button("Clear");
		ImGui::EndDisabled();
	}
	else
	{
		if (ImGui::Button("Bake Shadows"))
		{
			spdlog::info("EditorInterface: starting lightmap bake...");
			LightmapBaker::bakeSceneAsync(bakeSettings);
		}
		ImGui::SetItemTooltip("Bake static lighting into lightmap textures.\nUses STATIC entities and STATIC lights only; replaces any previous bake.\nAlso bakes bounced light (see GI) and any reflection probes.");

		ImGui::SameLine();
		if (ImGui::Button("Clear"))
			ImGui::OpenPopup("Clear Lightmaps?");
		ImGui::SetItemTooltip("Remove every baked lightmap in the scene\n(entities, props and brushes), and the reflection probes\' captures.");

		if (ImGui::BeginPopupModal("Clear Lightmaps?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
		{
			ImGui::TextUnformatted("Remove every baked lightmap in the scene?");
			ImGui::TextDisabled("The map file keeps them until you save.");
			if (ImGui::Button("Clear"))
			{
				LightmapBaker::clearAllLightmaps(RenderManager::Get()->driver());
				ImGui::CloseCurrentPopup();
			}
			ImGui::SameLine();
			if (ImGui::Button("Cancel"))
				ImGui::CloseCurrentPopup();
			ImGui::EndPopup();
		}
	}

	// -- Separator --
	ImGui::SameLine(0.0f, gap); ImGui::TextDisabled("|");

	// -- NavMesh --
	ImGui::SameLine(0.0f, gap);
	ImGui::TextUnformatted("NavMesh:");
	ImGui::SameLine();
	// Stale is checked first — a stale navmesh is also a built one
	if (NavigationManager::Get() && NavigationManager::Get()->isNavMeshStale())
	{
		ImGui::TextColored(ImVec4(1.0f, 0.9f, 0.2f, 1.0f), "Invalidated");
		ImGui::SetItemTooltip("Brush geometry changed since the last bake.\nNPCs will path against the old mesh until you rebake.");
	}
	else if (NavigationManager::Get() && NavigationManager::Get()->isNavMeshBuilt())
		ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "Baked");
	else
		ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Not baked");

	ImGui::SameLine();
	bool bakeNavClicked = ImGui::Button("Bake NavMesh");
	ImGui::SetItemTooltip("Rebuild the NPC navigation mesh from meshes flagged 'Cook Navigation'\nand from brush geometry (monster clip counts as an obstruction).");
	if (bakeNavClicked)
	{
		if (NavigationManager::Get())
		{
			NavigationManager::Get()->clearGeometry();

			int cookCount = 0;
			for (auto& entity : WorldManager::Get()->world()->getEntities())
			{
				if (!entity.hasComponent<MeshComponent>())
					continue;

				auto& mesh = entity.getComponent<MeshComponent>();
				if (!mesh.navCookable || !mesh.trimesh)
					continue;

				irr::core::matrix4 worldTransform;
				if (entity.hasComponent<TransformComponent>() && entity.getComponent<TransformComponent>().node)
					worldTransform = entity.getComponent<TransformComponent>().node->getAbsoluteTransformation();

				NavigationManager::Get()->addMeshGeometry(mesh.trimesh, worldTransform);
				++cookCount;
			}

			// Brush world geometry — chunk verts are world-space, so no
			// transform.  Includes monsterclip volumes as obstructions.
			if (BrushManager::Get())
			{
				if (irr::scene::SMesh* brushNav = BrushManager::Get()->buildNavGeometry())
				{
					NavigationManager::Get()->addMeshGeometry(brushNav);
					brushNav->drop();
					++cookCount;
				}
			}

			if (cookCount > 0)
			{
				spdlog::info("EditorInterface: baking navmesh from {} mesh(es)...", cookCount);
				NavigationManager::Get()->buildNavMesh();
			}
			else
			{
				spdlog::warn("EditorInterface: no navCookable meshes or brushes");
			}
		}
	}

	// -- Separator --
	ImGui::SameLine(0.0f, gap); ImGui::TextDisabled("|");

	// -- Play button --
	ImGui::SameLine(0.0f, gap);
	ImGui::PushStyleColor(ImGuiCol_Button, play_color);
	if (ImGui::Button("Play")) function_play_scene();
	ImGui::PopStyleColor();
	ImGui::SetItemTooltip("Play the scene in-editor from the player start marker.");

	s_row_w = ImGui::GetItemRectMax().x - row_start_x - (showOnlyLoc ? only_loc_w : 0.0f);

	ImGui::End();
}

void EditorInterface::draw_statusbar()
{
	if (!m_windowData.draw_statusbar) return;

	ImGuiIO& io   = ImGui::GetIO();
	ImGuiStyle& s = ImGui::GetStyle();

	const float statusbar_h = ImGui::GetFrameHeight() + s.ItemSpacing.y;

	const ImGuiViewport* mainViewport = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(ImVec2(mainViewport->Pos.x,
	                               mainViewport->Pos.y + mainViewport->Size.y - statusbar_h));
	ImGui::SetNextWindowSize(ImVec2(mainViewport->Size.x, statusbar_h));
	ImGui::SetNextWindowViewport(mainViewport->ID);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s.ItemSpacing.x, s.ItemSpacing.y * 0.5f));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
	ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.094f, 0.098f, 0.122f, 1.0f));

	ImGui::Begin("##editor_statusbar", nullptr,
		ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
		ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
		ImGuiWindowFlags_NoDocking   | ImGuiWindowFlags_NoSavedSettings   |
		ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);

	ImGui::PopStyleVar(2);
	ImGui::PopStyleColor();

	const float gap = 16.0f;

	// -- Selected entity --
	std::string entity_label = "Selected Entity: ", selected_label = "None";
	if (g_sceneInteractor.isEntitySelected())
	{
		for (auto& ent : WorldManager::Get()->world()->getEntities())
		{
			if (ent.getComponent<DescriptorComponent>().id == g_currentEntity)
			{
				selected_label = ent.getComponent<DescriptorComponent>().name;
				break;
			}
		}
	}
	entity_label += selected_label;
	ImGui::TextUnformatted(entity_label.c_str());

	// -- Transform mode --
	ImGui::SameLine(0.0f, gap); ImGui::TextDisabled("|");
	ImGui::SameLine(0.0f, gap);
	ImGui::TextUnformatted(g_sceneInteractor.getWidgetToolModeStr().c_str());
	ImGui::SameLine();
	ImGui::TextUnformatted(g_sceneInteractor.getWidgetCoordModeStr().c_str());

	// -- Snap --
	ImGui::SameLine(0.0f, gap); ImGui::TextDisabled("|");
	ImGui::SameLine(0.0f, gap);
	if (g_sceneInteractor.isSnap())
		ImGui::TextColored(ImVec4(0.200f, 0.540f, 0.900f, 1.0f), "Snap ON");
	else
		ImGui::TextDisabled("Snap OFF");

	// -- Constraint check after a save (never blocks the save) --
	if (const char* notice = constraintCheckNotice())
	{
		ImGui::SameLine(0.0f, gap); ImGui::TextDisabled("|");
		ImGui::SameLine(0.0f, gap);
		ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.25f, 1.0f), "%s", notice);
		ImGui::SetItemTooltip("Tools > Check Constraints lists them.");
	}

	// -- Stats (right-aligned) --
	char stats[128];
	snprintf(stats, sizeof(stats), "FPS: %d   Triangles: %d   Scene Nodes: %d   Entities: %d   PhysX: %d",
		RenderManager::Get()->driver()->getFPS(),
		RenderManager::Get()->driver()->getPrimitiveCountDrawn(),
		RenderManager::Get()->sceneManager()->getRootSceneNode()->getChildren().size(),
		WorldManager::Get()->world()->getEntityCount(),
		PhysicsManager::Get()->scene()->getNbActors(physx::PxActorTypeFlags(physx::PxActorTypeFlag::eRIGID_DYNAMIC)));
	float stats_w  = ImGui::CalcTextSize(stats).x;
	float right_x  = io.DisplaySize.x - stats_w - s.WindowPadding.x * 2.0f;
	ImGui::SameLine(right_x > ImGui::GetCursorPosX() ? right_x : 0.0f);
	ImGui::TextDisabled("%s", stats);

	ImGui::End();
}
