#include "EditorSkin.h"

#include <IMGUI/imgui_internal.h>   // ShadeVertsLinearColorGradientKeepAlpha
#include <IMGUI/imgui_skin.h>

#include <cmath>

namespace EditorSkin
{
    const ImVec4 kAccent     (0.820f, 0.690f, 0.420f, 1.0f);
    const ImVec4 kAccentHover(0.900f, 0.780f, 0.520f, 1.0f);
    const ImVec4 kAccentHeld (0.690f, 0.570f, 0.330f, 1.0f);
    const ImVec4 kOnAccent   (0.090f, 0.080f, 0.060f, 1.0f);
    const ImVec4 kText       (0.865f, 0.855f, 0.830f, 1.0f);
    const ImVec4 kTextMuted  (0.560f, 0.555f, 0.540f, 1.0f);
    const ImVec4 kPanel      (0.126f, 0.124f, 0.121f, 1.0f);
    const ImVec4 kBar        (0.081f, 0.080f, 0.078f, 1.0f);
    const ImVec4 kField      (0.073f, 0.072f, 0.070f, 1.0f);
    const ImVec4 kRaised     (0.194f, 0.191f, 0.186f, 1.0f);
    const ImVec4 kRaisedHover(0.268f, 0.258f, 0.232f, 1.0f);
    const ImVec4 kLine       (0.240f, 0.236f, 0.229f, 1.0f);
}

namespace
{
    using namespace EditorSkin;

    ImVec4 alpha(const ImVec4& c, float a) { return ImVec4(c.x, c.y, c.z, a); }

    float lineWidth() { return ImMax(1.0f, ImFloor(ImGui::GetStyle()._MainScale)); }

    ImU32 scaled(ImU32 col, float k)
    {
        ImVec4 c = ImGui::ColorConvertU32ToFloat4(col);
        c.x = ImMin(c.x * k, 1.0f);
        c.y = ImMin(c.y * k, 1.0f);
        c.z = ImMin(c.z * k, 1.0f);
        return ImGui::ColorConvertFloat4ToU32(c);
    }

    // Key cap: lit from above, with a bright top edge
    void drawButton(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float rounding)
    {
        if ((col & IM_COL32_A_MASK) == 0)
            return;
        const int first = dl->VtxBuffer.Size;
        dl->AddRectFilled(min, max, col, rounding);
        ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, first, dl->VtxBuffer.Size,
            min, ImVec2(min.x, max.y), scaled(col, 1.12f), scaled(col, 0.88f));

        const float w = lineWidth();
        if (max.x - min.x > rounding * 2.0f)
            dl->AddRectFilled(ImVec2(min.x + rounding, min.y), ImVec2(max.x, min.y + w), scaled(col, 1.38f));
    }

    void drawFieldOutline(ImDrawList* dl, ImVec2 min, ImVec2 max, float rounding)
    {
        dl->AddRect(min, max, ImGui::GetColorU32(ImVec4(1.0f, 0.97f, 0.90f, 0.13f)), rounding, 0, lineWidth());
    }

    // Recessed well: darker than the panel around it, with a hairline rim
    void drawField(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float rounding)
    {
        dl->AddRectFilled(min, max, col, rounding);
        if ((col & IM_COL32_A_MASK) == 0)
            return;
        drawFieldOutline(dl, min, max, rounding);
    }

    // Section strip: flat band with a marker at its left end, brass while open
    void drawHeader(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float rounding, bool open)
    {
        dl->AddRectFilled(min, max, col, rounding, ImDrawFlags_RoundCornersBottomRight);
        const float w = lineWidth();
        dl->AddRectFilled(min, ImVec2(min.x + w * 2.0f, max.y),
                          ImGui::GetColorU32(open ? kAccent : ImVec4(0.36f, 0.355f, 0.34f, 1.0f)));
    }

    void drawSelected(ImDrawList* dl, ImVec2 min, ImVec2 max)
    {
        dl->AddRectFilled(min, max, ImGui::GetColorU32(alpha(kAccent, 0.12f)));
        dl->AddRectFilled(min, ImVec2(min.x + lineWidth() * 2.0f, max.y), ImGui::GetColorU32(kAccent));
    }

    // Open chevron
    void drawArrow(ImDrawList* dl, ImVec2 c, float r, ImU32 col, ImGuiDir dir)
    {
        const float a = std::fabs(r) * 0.72f;   // half width across the opening
        const float d = a * 0.5f;               // half depth
        ImVec2 p[3];
        switch (dir)
        {
        case ImGuiDir_Up:    p[0] = ImVec2(-a,  d); p[1] = ImVec2(0.0f, -d); p[2] = ImVec2( a,  d); break;
        case ImGuiDir_Left:  p[0] = ImVec2( d, -a); p[1] = ImVec2(-d, 0.0f); p[2] = ImVec2( d,  a); break;
        case ImGuiDir_Right: p[0] = ImVec2(-d, -a); p[1] = ImVec2( d, 0.0f); p[2] = ImVec2(-d,  a); break;
        default:             p[0] = ImVec2(-a, -d); p[1] = ImVec2(0.0f,  d); p[2] = ImVec2( a, -d); break;
        }
        for (const ImVec2& q : p)
            dl->PathLineTo(ImVec2(c.x + q.x, c.y + q.y));
        dl->PathStroke(col, ImDrawFlags_None, ImMax(1.0f, std::fabs(r) * 0.27f));
    }

    // Solid lamp in the same cut shape as the box around it
    void drawCheckMark(ImDrawList* dl, ImVec2 pos, float size, ImU32 /*col*/)
    {
        // Menus ask for text colour here; a mark that means "on" is always brass
        const ImU32 col = ImGui::GetColorU32(ImGuiCol_CheckMark);
        const float inset = ImFloor(size * 0.12f);
        dl->AddRectFilled(ImVec2(pos.x + inset, pos.y + inset),
                          ImVec2(pos.x + size - inset, pos.y + size - inset), col, size * 0.28f);
    }

    void diamond(ImDrawList* dl, ImVec2 c, float r, ImU32 col)
    {
        dl->AddQuadFilled(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y), col);
    }

    void drawRadio(ImDrawList* dl, ImVec2 c, float radius, ImU32 frameCol, bool active)
    {
        diamond(dl, c, radius, frameCol);
        dl->AddQuad(ImVec2(c.x, c.y - radius), ImVec2(c.x + radius, c.y), ImVec2(c.x, c.y + radius), ImVec2(c.x - radius, c.y),
                    ImGui::GetColorU32(active ? kAccent : ImVec4(0.36f, 0.355f, 0.34f, 1.0f)), lineWidth());
        if (active)
            diamond(dl, c, radius * 0.55f, ImGui::GetColorU32(kAccent));
    }

    // Level gauge: filled up to the value, with a thin needle
    void drawSliderGrab(ImDrawList* dl, ImVec2 frameMin, ImVec2 frameMax, ImVec2 grabMin, ImVec2 grabMax, ImU32 col, float rounding)
    {
        const float x = ImFloor((grabMin.x + grabMax.x) * 0.5f);
        const float w = lineWidth();
        dl->PushClipRect(frameMin, ImVec2(x, frameMax.y), true);
        dl->AddRectFilled(frameMin, frameMax, ImGui::GetColorU32(alpha(kAccent, 0.24f)), rounding);
        dl->PopClipRect();
        dl->AddRectFilled(ImVec2(x - w, frameMin.y + w), ImVec2(x + w, frameMax.y - w), col);
    }

    float tabCut(ImVec2 min, ImVec2 max, float rounding)
    {
        return ImMin(rounding * 1.75f, ImMin((max.x - min.x) * 0.5f, (max.y - min.y) * 0.5f));
    }

    // Folder tab: square on the left, one deep cut on the right
    void drawTab(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float rounding)
    {
        const float cut = tabCut(min, max, rounding);
        dl->PathLineTo(ImVec2(min.x, max.y));
        dl->PathLineTo(min);
        dl->PathLineTo(ImVec2(max.x - cut, min.y));
        dl->PathLineTo(ImVec2(max.x, min.y + cut));
        dl->PathLineTo(max);
        dl->PathFillConvex(col);
    }

    void drawTabOverline(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 col, float rounding)
    {
        const float cut = tabCut(min, max, rounding);
        const float w = lineWidth();
        dl->AddRectFilled(ImVec2(min.x, min.y + w), ImVec2(max.x - cut, min.y + w * 3.0f), col);
    }

    // Hairline under every title bar, so a panel's top edge reads at a glance
    void drawTitleBar(ImDrawList* dl, ImVec2 min, ImVec2 max, bool focused)
    {
        const float w = lineWidth();
        dl->AddRectFilled(ImVec2(min.x, max.y - w), max,
                          ImGui::GetColorU32(focused ? alpha(kAccent, 0.55f) : kLine));
    }

    // Grip dots: this button opens the dock menu and drags the panel out
    void drawDockMenu(ImDrawList* dl, ImVec2 pos, float size, ImU32 col)
    {
        const float s = ImMax(1.0f, ImFloor(size * 0.14f));
        const float step = ImFloor(size * 0.28f);
        const float x0 = ImFloor(pos.x + (size - step - s) * 0.5f);
        const float y0 = ImFloor(pos.y + (size - step * 2.0f - s) * 0.5f);
        for (int row = 0; row < 3; row++)
            for (int column = 0; column < 2; column++)
            {
                const ImVec2 p(x0 + column * step, y0 + row * step);
                dl->AddRectFilled(p, ImVec2(p.x + s, p.y + s), (col & 0x00FFFFFF) | (((col >> IM_COL32_A_SHIFT) * 6 / 10) << IM_COL32_A_SHIFT));
            }
    }

    ImGuiSkinHooks makeHooks()
    {
        ImGuiSkinHooks h;
        h.CutCorners  = true;
        h.Button      = drawButton;
        h.Field       = drawField;
        h.FieldOutline = drawFieldOutline;
        h.Header      = drawHeader;
        h.Selected    = drawSelected;
        h.Arrow       = drawArrow;
        h.CheckMark   = drawCheckMark;
        h.Radio       = drawRadio;
        h.SliderGrab  = drawSliderGrab;
        h.Tab         = drawTab;
        h.TabOverline = drawTabOverline;
        h.TitleBar    = drawTitleBar;
        h.DockMenu    = drawDockMenu;
        return h;
    }

    ImGuiStyle makeStyle(float scale)
    {
        ImGuiStyle s;   // starts from ImGui's dark defaults

        // Spacing: what the panels are laid out with - not part of the look
        s.FramePadding         = ImVec2(6.0f, 4.0f);
        s.ItemSpacing          = ImVec2(8.0f, 6.0f);
        s.IndentSpacing        = 16.0f;
        s.ScrollbarSize        = 12.0f;
        s.GrabMinSize          = 10.0f;
        s.WindowBorderSize     = 1.0f;
        s.FrameBorderSize      = 0.0f;
        s.DockingSeparatorSize = 0.0f;

        // Depth of the corner cuts. Windows stay square: a torn-off panel is a
        // plain OS window, and a cut corner would show as a black notch.
        s.WindowRounding    = 0.0f;
        s.ChildRounding     = 0.0f;
        s.FrameRounding     = 5.0f;
        s.GrabRounding      = 0.0f;
        s.ScrollbarRounding = 0.0f;
        s.ScrollbarPadding  = 3.0f;
        s.PopupRounding     = 0.0f;
        s.TabRounding       = 5.0f;

        s.TabBarOverlineSize      = 2.0f;
        s.SeparatorTextBorderSize = 1.0f;

        if (scale > 1.0f)
            s.ScaleAllSizes(scale);

        const ImVec4 none(0.0f, 0.0f, 0.0f, 0.0f);
        ImVec4* c = s.Colors;
        c[ImGuiCol_Text]                      = kText;
        c[ImGuiCol_TextDisabled]              = kTextMuted;
        c[ImGuiCol_WindowBg]                  = kPanel;
        c[ImGuiCol_ChildBg]                   = none;
        c[ImGuiCol_PopupBg]                   = ImVec4(0.094f, 0.095f, 0.098f, 0.985f);
        c[ImGuiCol_Border]                    = kLine;
        c[ImGuiCol_BorderShadow]              = none;
        c[ImGuiCol_FrameBg]                   = kField;
        c[ImGuiCol_FrameBgHovered]            = ImVec4(0.098f, 0.096f, 0.090f, 1.0f);
        c[ImGuiCol_FrameBgActive]             = ImVec4(0.130f, 0.120f, 0.096f, 1.0f);
        c[ImGuiCol_TitleBg]                   = kBar;
        c[ImGuiCol_TitleBgActive]             = ImVec4(0.098f, 0.097f, 0.094f, 1.0f);
        c[ImGuiCol_TitleBgCollapsed]          = kBar;
        c[ImGuiCol_MenuBarBg]                 = kBar;
        c[ImGuiCol_ScrollbarBg]               = ImVec4(0.0f, 0.0f, 0.0f, 0.22f);
        c[ImGuiCol_ScrollbarGrab]             = ImVec4(0.300f, 0.298f, 0.290f, 1.0f);
        c[ImGuiCol_ScrollbarGrabHovered]      = ImVec4(0.420f, 0.405f, 0.370f, 1.0f);
        c[ImGuiCol_ScrollbarGrabActive]       = kAccent;
        c[ImGuiCol_CheckMark]                 = kAccent;
        c[ImGuiCol_SliderGrab]                = kAccent;
        c[ImGuiCol_SliderGrabActive]          = kAccentHover;
        c[ImGuiCol_Button]                    = kRaised;
        c[ImGuiCol_ButtonHovered]             = kRaisedHover;
        c[ImGuiCol_ButtonActive]              = ImVec4(0.360f, 0.320f, 0.230f, 1.0f);
        c[ImGuiCol_Header]                    = ImVec4(0.176f, 0.173f, 0.168f, 1.0f);
        c[ImGuiCol_HeaderHovered]             = ImVec4(0.244f, 0.234f, 0.208f, 1.0f);
        c[ImGuiCol_HeaderActive]              = ImVec4(0.320f, 0.290f, 0.215f, 1.0f);
        c[ImGuiCol_Separator]                 = kLine;
        c[ImGuiCol_SeparatorHovered]          = kAccentHeld;
        c[ImGuiCol_SeparatorActive]           = kAccent;
        c[ImGuiCol_ResizeGrip]                = none;
        c[ImGuiCol_ResizeGripHovered]         = kAccentHeld;
        c[ImGuiCol_ResizeGripActive]          = kAccent;
        c[ImGuiCol_InputTextCursor]           = kAccentHover;
        c[ImGuiCol_Tab]                       = ImVec4(0.104f, 0.103f, 0.100f, 1.0f);
        c[ImGuiCol_TabHovered]                = kRaisedHover;
        c[ImGuiCol_TabSelected]               = kPanel;     // runs into the panel below it
        c[ImGuiCol_TabSelectedOverline]       = kAccent;
        c[ImGuiCol_TabDimmed]                 = ImVec4(0.104f, 0.103f, 0.100f, 1.0f);
        c[ImGuiCol_TabDimmedSelected]         = kPanel;
        c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.360f, 0.355f, 0.340f, 1.0f);
        c[ImGuiCol_DockingPreview]            = alpha(kAccent, 0.35f);
        c[ImGuiCol_DockingEmptyBg]            = kBar;
        c[ImGuiCol_PlotLines]                 = kAccent;
        c[ImGuiCol_PlotLinesHovered]          = kAccentHover;
        c[ImGuiCol_PlotHistogram]             = ImVec4(0.450f, 0.375f, 0.220f, 1.0f);
        c[ImGuiCol_PlotHistogramHovered]      = kAccentHeld;
        c[ImGuiCol_TableHeaderBg]             = kBar;
        c[ImGuiCol_TableBorderStrong]         = kLine;
        c[ImGuiCol_TableBorderLight]          = ImVec4(0.180f, 0.181f, 0.184f, 1.0f);
        c[ImGuiCol_TableRowBgAlt]             = ImVec4(1.0f, 1.0f, 1.0f, 0.025f);
        c[ImGuiCol_TextLink]                  = kAccentHover;
        c[ImGuiCol_TextSelectedBg]            = alpha(kAccent, 0.35f);
        c[ImGuiCol_TreeLines]                 = kLine;
        c[ImGuiCol_DragDropTarget]            = kAccentHover;
        c[ImGuiCol_DragDropTargetBg]          = alpha(kAccent, 0.10f);
        c[ImGuiCol_UnsavedMarker]             = kAccentHover;
        c[ImGuiCol_NavCursor]                 = kAccent;
        c[ImGuiCol_NavWindowingHighlight]     = alpha(kAccent, 0.70f);
        c[ImGuiCol_NavWindowingDimBg]         = ImVec4(0.0f, 0.0f, 0.0f, 0.45f);
        c[ImGuiCol_ModalWindowDimBg]          = ImVec4(0.0f, 0.0f, 0.0f, 0.55f);
        return s;
    }

    bool       s_active = false;
    ImGuiStyle s_gameStyle;
    ImFont*    s_gameFont = nullptr;
    ImFont*    s_editorFont = nullptr;
}

void EditorSkin::setActive(bool active, float scale)
{
    if (active == s_active)
        return;
    s_active = active;

    static const ImGuiSkinHooks hooks = makeHooks();
    ImGuiIO& io = ImGui::GetIO();

    if (!active)
    {
        ImGui::GetStyle() = s_gameStyle;
        io.FontDefault    = s_gameFont;
        GImGuiSkin        = nullptr;
        return;
    }

    s_gameStyle = ImGui::GetStyle();
    s_gameFont  = io.FontDefault;

    // Same line height as the game's UI font, so no row in any panel moves
    const float fontSize = std::round(15.0f * scale);
    if (!s_editorFont)
    {
        ImFontConfig config;
        config.PixelSnapH = true;
        s_editorFont = io.Fonts->AddFontFromFileTTF("content/font/B612-Regular.ttf", fontSize, &config);
    }

    ImGui::GetStyle() = makeStyle(scale);
    ImGui::GetStyle().FontSizeBase = fontSize;
    if (s_editorFont)
        io.FontDefault = s_editorFont;
    GImGuiSkin = &hooks;
}

void EditorSkin::pushLit()
{
    ImGui::PushStyleColor(ImGuiCol_Button,        kAccent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccentHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,  kAccentHeld);
    ImGui::PushStyleColor(ImGuiCol_Text,          kOnAccent);
}

void EditorSkin::popLit()
{
    ImGui::PopStyleColor(4);
}

void EditorSkin::divider()
{
    // Occupies exactly what the "|" glyph it stands in for would
    const ImVec2 size = ImGui::CalcTextSize("|");
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float x = ImFloor(at.x + size.x * 0.5f);
    const float y = at.y + ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset;
    ImGui::Dummy(size);
    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x, y), ImVec2(x + lineWidth(), y + size.y),
                                              ImGui::GetColorU32(ImVec4(0.36f, 0.355f, 0.34f, 1.0f)));
}
