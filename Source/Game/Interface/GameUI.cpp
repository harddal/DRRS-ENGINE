#include "GameUI.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>

#include <irrlicht/source/Irrlicht/COpenGLTexture.h>
#include <spdlog/spdlog.h>

#include "Engine/Input/InputManager.h"

namespace
{
	// Condensed faces, matching the HUD's ammo font. Loaded once per process and
	// owned by ImGui's atlas; ImGui 1.92 rasterises each size on demand, so one
	// face serves every size at any resolution.
	ImFont* s_fontBold = nullptr;
	ImFont* s_fontBody = nullptr;

	// In 1080p pixels.
	const float kPanelW    = 1120.0f;
	const float kPanelH    = 640.0f;
	const float kPanelPad  = 32.0f;
	const float kTabHeight = 38.0f;
}

namespace GameUI
{
	void loadFonts()
	{
		static bool tried = false;
		if (tried)
			return;
		tried = true;

		ImFontConfig config;
		config.PixelSnapH = true;
		config.Flags     |= ImFontFlags_NoLoadError; // a missing face falls back, it does not assert

		auto& fonts = *ImGui::GetIO().Fonts;
		s_fontBold = fonts.AddFontFromFileTTF("content/font/roboto/static/Roboto_Condensed-Bold.ttf",   18.0f, &config);
		s_fontBody = fonts.AddFontFromFileTTF("content/font/roboto/static/Roboto_Condensed-Medium.ttf", 18.0f, &config);

		if (!s_fontBold || !s_fontBody)
			spdlog::warn("GameUI: fonts missing, using the default face");
	}

	ImFont* bold() { return s_fontBold ? s_fontBold : ImGui::GetFont(); }
	ImFont* body() { return s_fontBody ? s_fontBody : ImGui::GetFont(); }

	float layoutScale(float designWidth)
	{
		// The viewport, not the render configuration: in the editor ImGui
		// coordinates are desktop coordinates.
		const ImVec2 screen = ImGui::GetMainViewport()->Size;
		const float  s      = screen.y / 1080.0f;

		return designWidth > 0.0f ? (std::min)(s, screen.x / designWidth) : s;
	}

	ImVec2 textSize(ImFont* font, float size, const std::string& str, float wrap)
	{
		return font->CalcTextSizeA(size, FLT_MAX, wrap, str.c_str());
	}

	void text(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 color,
	          const std::string& str, float wrap)
	{
		dl->AddText(font, size, ImVec2(std::floor(pos.x), std::floor(pos.y)), color, str.c_str(), nullptr, wrap);
	}

	std::string upper(std::string str)
	{
		for (auto& c : str)
			c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
		return str;
	}

	std::string elide(ImFont* font, float size, const std::string& str, float width)
	{
		if (textSize(font, size, str).x <= width)
			return str;

		std::string out = str;
		while (!out.empty() && textSize(font, size, out + "...").x > width)
			out.pop_back();
		return out + "...";
	}

	std::string keyName(irr::u32 key)
	{
		// The string table is offset by one: entry 0 is "NONE".
		return key < KEY_KEYCOUNT ? KEYBOARD_KEY_STRING[key + 1] : "";
	}

	ImTextureID textureId(irr::video::ITexture* texture)
	{
		return static_cast<ImTextureID>(
			static_cast<irr::video::COpenGLTexture*>(texture)->getOpenGLTextureName());
	}

	void icon(ImDrawList* dl, irr::video::ITexture* texture, const std::string& name,
	          ImVec2 centre, float size, ImU32 tint)
	{
		const ImVec2 from(std::floor(centre.x - size * 0.5f), std::floor(centre.y - size * 0.5f));
		const ImVec2 to(from.x + size, from.y + size);

		if (texture)
		{
			dl->AddImage(ImTextureRef(textureId(texture)), from, to, ImVec2(0, 0), ImVec2(1, 1), tint);
			return;
		}

		const std::string letter = upper(name.substr(0, 1));
		const ImVec2      extent = textSize(bold(), size * 0.7f, letter);
		text(dl, bold(), size * 0.7f, ImVec2(centre.x - extent.x * 0.5f, centre.y - extent.y * 0.5f), kColTextDim, letter);
	}

	bool button(ImDrawList* dl, const char* id, const std::string& label, const std::string& key,
	            ImVec2 pos, ImVec2 size, float s, bool primary, bool enabled)
	{
		ImGui::SetCursorScreenPos(pos);
		ImGui::BeginDisabled(!enabled);
		const bool clicked = ImGui::InvisibleButton(id, size);
		const bool hovered = ImGui::IsItemHovered();
		const bool held    = ImGui::IsItemActive();
		ImGui::EndDisabled();

		const ImVec2 to(pos.x + size.x, pos.y + size.y);

		if (primary && enabled)
			dl->AddRectFilled(pos, to, held ? kColPrimaryHeld : hovered ? kColAccent : kColPrimary, 3.0f * s);
		else
		{
			dl->AddRectFilled(pos, to, held ? kColSlotSel : hovered ? kColSlotHover : kColSlot, 3.0f * s);
			dl->AddRect(pos, to, kColLine, 3.0f * s);
		}

		const ImU32  color   = !enabled ? kColTextFaint : primary ? kColPrimaryText : kColText;
		const float  font    = 18.0f * s;
		const float  keyFont = 14.0f * s;
		const float  gap     = 8.0f * s;
		const ImVec2 extent  = textSize(bold(), font, label);
		const ImVec2 keyExt  = key.empty() ? ImVec2(0, 0) : textSize(bold(), keyFont, key);
		const float  total   = extent.x + (key.empty() ? 0.0f : gap + keyExt.x);
		const float  x       = pos.x + (size.x - total) * 0.5f;

		text(dl, bold(), font, ImVec2(x, pos.y + (size.y - extent.y) * 0.5f), color, label);
		if (!key.empty())
			text(dl, bold(), keyFont, ImVec2(x + extent.x + gap, pos.y + (size.y - keyExt.y) * 0.5f),
			     (color & ~IM_COL32_A_MASK) | IM_COL32(0, 0, 0, 160), key);

		return clicked && enabled;
	}

	Panel beginPanel(const char* id, const std::string& title, const std::string& closeKey)
	{
		const ImGuiViewport* viewport  = ImGui::GetMainViewport();
		const ImVec2         screenMin = viewport->Pos;
		const ImVec2         screenMax(screenMin.x + viewport->Size.x, screenMin.y + viewport->Size.y);

		const float s = layoutScale(kPanelW + 80.0f);

		Panel panel;
		panel.s       = s;
		panel.min     = ImVec2(std::floor(screenMin.x + (viewport->Size.x - kPanelW * s) * 0.5f),
		                       std::floor(screenMin.y + (viewport->Size.y - kPanelH * s) * 0.5f));
		panel.max     = ImVec2(panel.min.x + kPanelW * s, panel.min.y + kPanelH * s);
		panel.left    = panel.min.x + kPanelPad * s;
		panel.right   = panel.max.x - kPanelPad * s;
		panel.tabTop  = panel.min.y + 72.0f * s;
		panel.bodyTop = panel.tabTop + (kTabHeight + 20.0f) * s;

		ImGui::SetNextWindowPos(viewport->Pos);
		ImGui::SetNextWindowSize(viewport->Size);
		ImGui::SetNextWindowViewport(viewport->ID);

		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 8.0f * s);
		ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));

		ImGui::Begin(id, nullptr,
			ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove |
			ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoNav |
			ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);

		ImDrawList* dl = ImGui::GetWindowDrawList();
		panel.dl = dl;

		dl->AddRectFilled(screenMin, screenMax, kColDim);
		dl->AddRectFilled(panel.min, panel.max, kColPanel, 6.0f * s);
		dl->AddRect(panel.min, panel.max, kColEdge, 6.0f * s);

		text(dl, bold(), 34.0f * s, ImVec2(panel.left, panel.min.y + 20.0f * s), kColText, title);

		const std::string hint   = "CLOSE  [" + closeKey + "]";
		const ImVec2      extent = textSize(bold(), 16.0f * s, hint);
		text(dl, bold(), 16.0f * s, ImVec2(panel.right - extent.x, panel.min.y + 32.0f * s), kColTextDim, hint);

		const float rule = panel.tabTop + kTabHeight * s;
		dl->AddLine(ImVec2(panel.left, rule), ImVec2(panel.right, rule), kColLine);

		return panel;
	}

	void endPanel()
	{
		ImGui::End();
		ImGui::PopStyleColor();
		ImGui::PopStyleVar(4);
	}

	bool tab(const Panel& panel, float& x, const std::string& label, size_t count, bool active)
	{
		const float s      = panel.s;
		const float height = kTabHeight * s;

		const std::string number = count ? std::to_string(count) : std::string();
		const ImVec2      extent = textSize(bold(), 18.0f * s, label);
		const ImVec2      numExt = textSize(bold(), 14.0f * s, number);
		const float       width  = extent.x + (count ? 7.0f * s + numExt.x : 0.0f);

		ImGui::PushID(label.c_str());
		ImGui::SetCursorScreenPos(ImVec2(x, panel.tabTop));
		const bool clicked = ImGui::InvisibleButton("##tab", ImVec2(width, height));
		const bool hovered = ImGui::IsItemHovered();
		ImGui::PopID();

		const float textY = panel.tabTop + (height - extent.y) * 0.5f;

		text(panel.dl, bold(), 18.0f * s, ImVec2(x, textY), (active || hovered) ? kColText : kColTextDim, label);
		if (count)
			text(panel.dl, bold(), 14.0f * s, ImVec2(x + extent.x + 7.0f * s, textY + 3.0f * s),
			     active ? kColAccent : kColTextFaint, number);
		if (active)
			panel.dl->AddRectFilled(ImVec2(x, panel.tabTop + height - 3.0f * s),
			                        ImVec2(x + width, panel.tabTop + height), kColAccent);

		x += width + 30.0f * s;
		return clicked;
	}
}
