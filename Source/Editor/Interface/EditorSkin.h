#pragma once

#include <IMGUI/imgui.h>

// The editor's own look: brass markings on graphite, cut corners, recessed
// fields. Everything here is paint - sizes and spacing match what the panels
// were laid out with.
//
// It belongs to editor mode only. setActive() swaps the whole ImGui style, the
// default font and the shape hooks (Include/imgui/imgui_skin.h), and puts the
// game's own back, so the main menu, HUD and play-in-editor never see it.
namespace EditorSkin
{
    // Call between ImGui frames, never inside one. Cheap when nothing changes.
    void setActive(bool active, float scale);

    // Palette, for panels that paint something themselves
    extern const ImVec4 kAccent;        // brass: lit keys, markings, selection
    extern const ImVec4 kAccentHover;
    extern const ImVec4 kAccentHeld;
    extern const ImVec4 kOnAccent;      // text and icons on top of kAccent
    extern const ImVec4 kText;
    extern const ImVec4 kTextMuted;
    extern const ImVec4 kPanel;         // window background
    extern const ImVec4 kBar;           // menu bar, toolbar, status bar
    extern const ImVec4 kField;         // recessed input background
    extern const ImVec4 kRaised;        // button face
    extern const ImVec4 kRaisedHover;
    extern const ImVec4 kLine;

    // A button that is switched on: brass face, dark label
    void pushLit();
    void popLit();

    // Vertical rule between toolbar / status bar groups, for use after SameLine()
    void divider();
}
