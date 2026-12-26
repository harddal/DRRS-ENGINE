#pragma once

#include <string>

#include <IMGUI/imgui.h>
#include <irrTypes.h>

namespace irr { namespace video { class ITexture; } }

// The look shared by the in-game screens: palette, faces and the few controls
// drawn by hand on an ImDrawList instead of with ImGui's stock widgets.
//
// Sizes are in 1080p pixels, multiplied by the screen's layoutScale() before
// they get here. Restyle the game's UI in this file, not in a screen.
namespace GameUI
{
	// --- Palette ---------------------------------------------------------------
	// Dark slate with the HUD kit's teal, so a screen reads as the same UI as the
	// health bar rather than as a tool window.
	const ImU32 kColDim         = IM_COL32(  4,   8,  10, 150); // over the game, behind a panel
	const ImU32 kColPanel       = IM_COL32( 14,  20,  23, 240);
	const ImU32 kColEdge        = IM_COL32( 61, 165, 129, 110);
	const ImU32 kColLine        = IM_COL32(255, 255, 255,  26);
	const ImU32 kColAccent      = IM_COL32( 77, 196, 154, 255);
	const ImU32 kColText        = IM_COL32(236, 241, 240, 255);
	const ImU32 kColTextDim     = IM_COL32(143, 160, 160, 255);
	const ImU32 kColTextFaint   = IM_COL32( 96, 112, 112, 255);
	const ImU32 kColSlot        = IM_COL32(255, 255, 255,  14);
	const ImU32 kColSlotEmpty   = IM_COL32(255, 255, 255,   6);
	const ImU32 kColSlotHover   = IM_COL32(255, 255, 255,  30);
	const ImU32 kColSlotSel     = IM_COL32( 61, 165, 129,  56);
	const ImU32 kColBadge       = IM_COL32(  8,  12,  14, 215); // behind a stack count
	const ImU32 kColPrimary     = IM_COL32( 61, 165, 129, 255); // filled button
	const ImU32 kColPrimaryHeld = IM_COL32( 48, 138, 107, 255);
	const ImU32 kColPrimaryText = IM_COL32(  8,  20,  16, 255);

	// --- Fonts -----------------------------------------------------------------
	// Call from a screen's init(), not while it draws. Only the first call does
	// anything. Without it bold() and body() are ImGui's current font.
	void loadFonts();

	ImFont* bold();
	ImFont* body();

	// --- Layout ----------------------------------------------------------------
	// Screen pixels per 1080p pixel. Give the width a panel needs, margins
	// included, to shrink it further on a window too narrow for it.
	float layoutScale(float designWidth = 0.0f);

	// --- Text ------------------------------------------------------------------
	// wrap is a width in screen pixels, 0 for a single line.
	ImVec2 textSize(ImFont* font, float size, const std::string& str, float wrap = 0.0f);

	void text(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 color,
	          const std::string& str, float wrap = 0.0f);

	std::string upper(std::string str);

	// Cut with "..." to fit one line of the given width.
	std::string elide(ImFont* font, float size, const std::string& str, float width);

	// What the player calls a bound key, empty if it is out of range.
	std::string keyName(irr::u32 key);

	// --- Controls --------------------------------------------------------------
	// An Irrlicht texture as ImGui's OpenGL backend wants it. Never cast the
	// ITexture pointer itself: GL reads that as a meaningless id and draws nothing.
	ImTextureID textureId(irr::video::ITexture* texture);

	// A square icon. With no texture it draws the first letter of name instead.
	void icon(ImDrawList* dl, irr::video::ITexture* texture, const std::string& name,
	          ImVec2 centre, float size, ImU32 tint = IM_COL32_WHITE);

	// True on the frame it is clicked. Primary buttons are filled, secondary ones
	// outlined. key is the shortcut shown after the label, or empty. pos and size
	// are already scaled; s scales the text and the corners.
	bool button(ImDrawList* dl, const char* id, const std::string& label, const std::string& key,
	            ImVec2 pos, ImVec2 size, float s, bool primary, bool enabled = true);

	// --- Panel -----------------------------------------------------------------
	// The frame of a full screen like the inventory: the game dimmed behind a
	// centred panel, with a title, the key that closes it and a row for tabs.
	struct Panel
	{
		ImDrawList* dl = nullptr;
		float       s  = 1.0f;          // layoutScale() of this panel
		ImVec2      min, max;           // the panel itself, in screen pixels

		float left    = 0.0f;           // content edges, inside the padding
		float right   = 0.0f;
		float tabTop  = 0.0f;
		float bodyTop = 0.0f;           // first free row under the tabs
	};

	// Always pair with endPanel(). The window covers the whole screen, so a click
	// beside the panel is ImGui's and never reaches the weapon
	// (InputManager::isMouseButtonPressed reads WantCaptureMouse).
	Panel beginPanel(const char* id, const std::string& title, const std::string& closeKey);
	void  endPanel();

	// One tab, true on the frame it is clicked. x starts at panel.left and is
	// moved on to where the next tab goes. A count of 0 is not shown.
	bool tab(const Panel& panel, float& x, const std::string& label, size_t count, bool active);
}
