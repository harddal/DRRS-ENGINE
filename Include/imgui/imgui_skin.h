// ENGINE PATCH (not part of upstream Dear ImGui): optional widget drawing hooks.
//
// Colours and sizes alone cannot change the shapes ImGui draws, so the few places
// that paint a recognisable shape ask this table first. A null GImGuiSkin, or a
// null entry, draws the stock widget. Hooks only paint: layout, hit-testing and
// input stay upstream code.
//
// Search for "GImGuiSkin" in imgui.cpp, imgui_draw.cpp and imgui_widgets.cpp to
// find every patched site when updating ImGui.
#pragma once

#include "imgui.h"

struct ImGuiSkinHooks
{
    // Rounded rects (fills, borders, popups, images) get a straight cut on their
    // top-left and bottom-right corners instead of four arcs.
    bool CutCorners = false;

    // Push buttons
    void (*Button)(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float rounding) = nullptr;
    // Every other framed widget with rounding: inputs, checkboxes, drags, sliders
    void (*Field)(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float rounding) = nullptr;
    // Outline of a combo box, over both its parts
    void (*FieldOutline)(ImDrawList* dl, ImVec2 min, ImVec2 max, float rounding) = nullptr;
    // Framed tree nodes and collapsing headers
    void (*Header)(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float rounding, bool open) = nullptr;
    // Drawn over a selected Selectable's background
    void (*Selected)(ImDrawList* dl, ImVec2 min, ImVec2 max) = nullptr;
    void (*Arrow)(ImDrawList* dl, ImVec2 center, float radius, ImU32 col, ImGuiDir dir) = nullptr;
    void (*CheckMark)(ImDrawList* dl, ImVec2 pos, float size, ImU32 col) = nullptr;
    void (*Radio)(ImDrawList* dl, ImVec2 center, float radius, ImU32 frame_col, bool active) = nullptr;
    // Horizontal sliders
    void (*SliderGrab)(ImDrawList* dl, ImVec2 frame_min, ImVec2 frame_max, ImVec2 grab_min, ImVec2 grab_max, ImU32 col, float rounding) = nullptr;
    void (*Tab)(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float rounding) = nullptr;
    // When set, every tab bar marks its selected tab, not only docked windows
    void (*TabOverline)(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float rounding) = nullptr;
    // Drawn over a title bar's background, docked or floating
    void (*TitleBar)(ImDrawList* dl, ImVec2 min, ImVec2 max, bool focused) = nullptr;
    void (*DockMenu)(ImDrawList* dl, ImVec2 pos, float size, ImU32 col) = nullptr;
};

extern const ImGuiSkinHooks* GImGuiSkin;
