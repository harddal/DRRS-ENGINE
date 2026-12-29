#include "EditorInterface.h"
#include "EditorInterface_Internal.h"
#include "EditorSkin.h"

#include "Editor/EditorState.h"

#include <IMGUI/imgui.h>

#include "Engine/Engine.h"
#include "Engine/Brush/BrushGeometry.h"
#include "Engine/Brush/BrushManager.h"
#include "Engine/Renderer/RenderManager.h"
#include "Engine/Resource/FilePaths.h"
#include "Engine/Resource/MaterialLibrary.h"
#include "Editor/BrushTool.h"
#include "Utility/Utility.h"
#include "Game/Components.h"
#include "Engine/Sound/ReverbPresets.h"

#include <irrlicht/source/Irrlicht/COpenGLTexture.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <initializer_list>
#include <string>
#include <unordered_map>

namespace
{
    // -----------------------------------------------------------------------
    // Panel widgets
    //
    // Small helpers that give the panel one look: icon tiles, label/value rows,
    // sections, cards and key hints.  Icons are drawn as vector strokes so they
    // stay sharp at any dpi_scale and need no icon font.
    // -----------------------------------------------------------------------

    using EditorSkin::kAccentHover;
    using EditorSkin::kTextMuted;
    const ImVec4 kTextBright (1.000f, 1.000f, 1.000f, 1.0f);
    const ImVec4 kTextLabel  (0.740f, 0.732f, 0.710f, 1.0f);
    const ImVec4 kTextWarn   (1.000f, 0.780f, 0.300f, 1.0f);
    const ImVec4 kTextError  (1.000f, 0.480f, 0.400f, 1.0f);
    const ImVec4 kCardBg     (0.094f, 0.095f, 0.098f, 1.0f);
    const ImVec4 kErrorBg    (0.290f, 0.120f, 0.120f, 1.0f);

    // Logical pixels -> pixels at the configured UI scale
    float px(float v)
    {
        return v * static_cast<float>(RenderManager::Get()->getConfiguration().dpi_scale);
    }

    // Drag fields in this panel also turn into a text box on a plain click, so a
    // value can be scrubbed or typed.  Scoped: the rest of the editor keeps the
    // ImGui default.
    struct ScopedClickToType
    {
        bool previous;
        ScopedClickToType() : previous(ImGui::GetIO().ConfigDragClickToInputText)
        {
            ImGui::GetIO().ConfigDragClickToInputText = true;
        }
        ~ScopedClickToType() { ImGui::GetIO().ConfigDragClickToInputText = previous; }
    };

    // Wrapped secondary text
    void note(const char* text, const ImVec4& color = kTextMuted)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }

    // Collapsible section header, with an optional right-aligned badge
    bool section(const char* label, const char* badge = nullptr, bool defaultOpen = true)
    {
        ImGui::Dummy(ImVec2(0.0f, px(2.0f)));
        const bool open = ImGui::CollapsingHeader(label,
            defaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None);

        if (badge)
        {
            const ImVec2 hi = ImGui::GetItemRectMax();
            const ImVec2 lo = ImGui::GetItemRectMin();
            const ImVec2 size = ImGui::CalcTextSize(badge);
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(hi.x - size.x - px(10.0f), lo.y + (hi.y - lo.y - size.y) * 0.5f),
                ImGui::GetColorU32(kTextMuted), badge);
        }
        return open;
    }

    // Rounded inset box that grows with its content
    void beginCard(const char* id, const ImVec4& background = kCardBg)
    {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, background);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, px(6.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(8.0f), px(7.0f)));
        ImGui::BeginChild(id, ImVec2(0.0f, 0.0f),
            ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }

    void endCard()
    {
        ImGui::EndChild();
    }

    // Left half of a label/value row; the next widget fills the rest of the line
    void rowLabel(const char* label, const char* tooltip = nullptr)
    {
        const float x = ImGui::GetCursorPosX();
        float width = ImGui::GetContentRegionAvail().x * 0.34f;
        if (width < px(84.0f))  width = px(84.0f);
        if (width > px(140.0f)) width = px(140.0f);

        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, kTextLabel);
        ImGui::TextUnformatted(label);
        ImGui::PopStyleColor();
        if (tooltip)
            ImGui::SetItemTooltip("%s", tooltip);
        ImGui::SameLine(x + width);
        ImGui::SetNextItemWidth(-FLT_MIN);
    }

    void rowFloat(const char* label, const char* id, float* value, float speed,
                  float lo, float hi, const char* format, const char* tooltip)
    {
        rowLabel(label, tooltip);
        ImGui::DragFloat(id, value, speed, lo, hi, format);
        if (tooltip)
            ImGui::SetItemTooltip("%s", tooltip);
    }

    void rowSlider(const char* label, const char* id, float* value,
                   float lo, float hi, const char* tooltip = nullptr)
    {
        rowLabel(label, tooltip);
        ImGui::SliderFloat(id, value, lo, hi, "%.2f");
        if (tooltip)
            ImGui::SetItemTooltip("%s", tooltip);
    }

    void rowCount(const char* label, const char* id, int* value, int lo, int hi,
                  const char* tooltip = nullptr)
    {
        rowLabel(label, tooltip);
        ImGui::SliderInt(id, value, lo, hi, "%d", ImGuiSliderFlags_AlwaysClamp);
        if (tooltip)
            ImGui::SetItemTooltip("%s", tooltip);
    }

    void pushActiveButton()
    {
        EditorSkin::pushLit();
    }

    void popActiveButton()
    {
        EditorSkin::popLit();
    }

    // The one button that finishes the current step
    bool primaryButton(const char* label, bool enabled = true)
    {
        ImGui::BeginDisabled(!enabled);
        pushActiveButton();
        const bool pressed = ImGui::Button(label, ImVec2(-FLT_MIN, px(30.0f)));
        popActiveButton();
        ImGui::EndDisabled();
        return pressed;
    }

    // Row of joined buttons, one of them lit.  True when the pick changed.
    bool segmented(const char* id, const char* const* names, int count, int* current,
                   const char* tooltip = nullptr)
    {
        const float gap = px(2.0f);
        const float width = (ImGui::GetContentRegionAvail().x - gap * (count - 1)) / count;
        bool changed = false;

        ImGui::PushID(id);
        ImGui::BeginGroup();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                            ImVec2(px(2.0f), ImGui::GetStyle().FramePadding.y));
        for (int i = 0; i < count; i++)
        {
            if (i > 0)
                ImGui::SameLine(0.0f, gap);
            const bool on = (*current == i);
            if (on) pushActiveButton();
            if (ImGui::Button(names[i], ImVec2(width, 0.0f)) && !on)
            {
                *current = i;
                changed = true;
            }
            if (on) popActiveButton();
        }
        ImGui::PopStyleVar();
        ImGui::EndGroup();
        ImGui::PopID();
        if (tooltip)
            ImGui::SetItemTooltip("%s", tooltip);
        return changed;
    }

    // Lays out equal-width cells, wrapping after `columns`
    struct Grid
    {
        int   columns;
        int   index = 0;
        float gap;
        float cellWidth;

        Grid(int cols) : columns(cols), gap(px(4.0f))
        {
            cellWidth = (ImGui::GetContentRegionAvail().x - gap * (columns - 1)) / columns;
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
        }
        ~Grid() { ImGui::PopStyleVar(); }

        void next()
        {
            if (index % columns != 0)
                ImGui::SameLine(0.0f, gap);
            index++;
        }
    };

    // Button with a vector icon above its label.  drawIcon(drawList, centre,
    // halfSize, colour) paints the icon.
    template <typename F>
    bool iconTile(const char* id, const char* label, bool active, float width,
                  const char* tooltip, F&& drawIcon)
    {
        const float height = px(54.0f);

        if (active) pushActiveButton();
        const bool pressed = ImGui::Button(id, ImVec2(width, height));
        if (active) popActiveButton();

        const ImVec2 lo = ImGui::GetItemRectMin();
        const ImVec2 hi = ImGui::GetItemRectMax();
        if (tooltip)
            ImGui::SetItemTooltip("%s", tooltip);

        const ImU32 color = ImGui::GetColorU32(active ? EditorSkin::kOnAccent
                                               : ImGui::IsItemHovered() ? kTextBright : kTextLabel);
        const float middle = (lo.x + hi.x) * 0.5f;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(lo, hi, true);
        drawIcon(dl, ImVec2(middle, lo.y + px(19.0f)), px(11.0f), color);
        const ImVec2 size = ImGui::CalcTextSize(label);
        dl->AddText(ImVec2(std::floor(middle - size.x * 0.5f), hi.y - size.y - px(4.0f)), color, label);
        dl->PopClipRect();
        return pressed;
    }

    // "[key] what it does" pairs, flowing onto as many lines as needed
    struct Hint
    {
        const char* key;
        const char* action;
    };

    void hintCard(const char* id, std::initializer_list<Hint> hints)
    {
        beginCard(id);
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        const float gap   = px(12.0f);
        const float padX  = px(5.0f);
        const float height = ImGui::GetFontSize() + px(4.0f);
        ImDrawList* dl = ImGui::GetWindowDrawList();

        float lastRight = 0.0f;
        bool  first = true;
        for (const Hint& hint : hints)
        {
            const float keyWidth = ImGui::CalcTextSize(hint.key).x + padX * 2.0f;
            const float width = keyWidth + padX + ImGui::CalcTextSize(hint.action).x;
            if (!first && lastRight + gap + width <= right)
                ImGui::SameLine(0.0f, gap);
            first = false;

            const ImVec2 at = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(width, height));
            lastRight = at.x + width;

            const ImVec2 keyMax(at.x + keyWidth, at.y + height);
            dl->AddRectFilled(at, keyMax, ImGui::GetColorU32(EditorSkin::kRaised), px(3.0f));
            dl->AddRect(at, keyMax, ImGui::GetColorU32(EditorSkin::kLine), px(3.0f));
            dl->AddText(ImVec2(at.x + padX, at.y + px(2.0f)), ImGui::GetColorU32(kTextBright), hint.key);
            dl->AddText(ImVec2(keyMax.x + padX, at.y + px(2.0f)), ImGui::GetColorU32(kTextLabel), hint.action);
        }
        endCard();
    }

    // Filled/empty dots for "n of total points placed"
    void progressDots(int count, int total)
    {
        const float radius = px(4.5f);
        const float step = px(15.0f);
        const float height = ImGui::GetFrameHeight();   // centres on the row's label
        const ImVec2 at = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(step * total, height));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        for (int i = 0; i < total; i++)
        {
            const ImVec2 c(at.x + radius + step * i, at.y + height * 0.5f);
            if (i < count)
                dl->AddCircleFilled(c, radius, ImGui::GetColorU32(kAccentHover));
            else
                dl->AddCircle(c, radius, ImGui::GetColorU32(kTextMuted), 0, px(1.2f));
        }
    }

    // ---- Icons ----
    // Drawn in a -1..1 square around `c`, y down.
    struct IconPen
    {
        ImDrawList* dl;
        ImVec2      c;
        float       s;
        ImU32       col;
        float       thick;

        IconPen(ImDrawList* list, ImVec2 centre, float half, ImU32 color)
            : dl(list), c(centre), s(half), col(color), thick(px(1.4f)) {}

        ImVec2 at(float x, float y) const { return ImVec2(c.x + x * s, c.y + y * s); }
        ImU32  faded() const { return (col & ~IM_COL32_A_MASK) | (IM_COL32(0, 0, 0, 90) & IM_COL32_A_MASK); }

        void line(float x0, float y0, float x1, float y1) const
        {
            dl->AddLine(at(x0, y0), at(x1, y1), col, thick);
        }
        void poly(std::initializer_list<ImVec2> points, bool closed) const
        {
            for (const ImVec2& p : points)
                dl->PathLineTo(at(p.x, p.y));
            dl->PathStroke(col, closed ? ImDrawFlags_Closed : ImDrawFlags_None, thick);
        }
        void fill(std::initializer_list<ImVec2> points, ImU32 color) const
        {
            for (const ImVec2& p : points)
                dl->PathLineTo(at(p.x, p.y));
            dl->PathFillConvex(color);
        }
        void cube(float ox, float oy, float k) const
        {
            auto p = [&](float x, float y) { return ImVec2(ox + x * k, oy + y * k); };
            poly({ p(0, -0.95f), p(0.85f, -0.5f), p(0.85f, 0.5f), p(0, 0.95f), p(-0.85f, 0.5f), p(-0.85f, -0.5f) }, true);
            poly({ p(-0.85f, -0.5f), p(0, -0.05f), p(0.85f, -0.5f) }, false);
            poly({ p(0, -0.05f), p(0, 0.95f) }, false);
        }
        // Lower half of a flattened ring, for the base of round shapes
        void baseRim(float y, float rx, float ry) const
        {
            dl->PathEllipticalArcTo(at(0, y), ImVec2(rx * s, ry * s), 0.0f, 0.0f, 3.14159265f);
            dl->PathStroke(col, ImDrawFlags_None, thick);
        }
    };

    void drawToolIcon(const IconPen& pen, BrushToolMode mode)
    {
        switch (mode)
        {
        case BrushToolMode::OFF:        // arrow cursor
            pen.poly({ {-0.55f,-0.95f}, {-0.55f,0.65f}, {-0.17f,0.3f}, {0.1f,0.92f},
                       {0.4f,0.78f}, {0.14f,0.2f}, {0.65f,0.16f} }, true);
            break;
        case BrushToolMode::CREATE:     // cube and a plus
            pen.cube(-0.25f, 0.2f, 0.78f);
            pen.line(0.45f, -0.7f, 1.0f, -0.7f);
            pen.line(0.725f, -0.975f, 0.725f, -0.425f);
            break;
        case BrushToolMode::FACE:       // cube with its top face lit
            pen.fill({ {0,-0.95f}, {0.85f,-0.5f}, {0,-0.05f}, {-0.85f,-0.5f} }, pen.col);
            pen.cube(0.0f, 0.0f, 1.0f);
            break;
        case BrushToolMode::VERTEX:     // outline with corner handles
        {
            const ImVec2 corners[4] = { {-0.7f,-0.55f}, {0.7f,-0.75f}, {0.6f,0.7f}, {-0.7f,0.7f} };
            pen.poly({ corners[0], corners[1], corners[2], corners[3] }, true);
            for (const ImVec2& corner : corners)
                pen.dl->AddCircleFilled(pen.at(corner.x, corner.y), pen.s * 0.24f, pen.col);
            break;
        }
        case BrushToolMode::CLIP:       // box sliced along a diagonal
            pen.fill({ {-0.75f,-0.75f}, {0.75f,-0.75f}, {-0.75f,0.75f} }, pen.faded());
            pen.poly({ {-0.75f,-0.75f}, {0.75f,-0.75f}, {0.75f,0.75f}, {-0.75f,0.75f} }, true);
            pen.line(1.0f, -1.0f, -1.0f, 1.0f);
            break;
        case BrushToolMode::PAINT:      // checker swatch
            pen.fill({ {-0.8f,-0.8f}, {0,-0.8f}, {0,0}, {-0.8f,0} }, pen.col);
            pen.fill({ {0,0}, {0.8f,0}, {0.8f,0.8f}, {0,0.8f} }, pen.col);
            pen.poly({ {-0.8f,-0.8f}, {0.8f,-0.8f}, {0.8f,0.8f}, {-0.8f,0.8f} }, true);
            break;
        case BrushToolMode::STAMP:      // block with a shaped hole
            pen.poly({ {-0.85f,-0.85f}, {0.85f,-0.85f}, {0.85f,0.85f}, {-0.85f,0.85f} }, true);
            pen.dl->AddNgonFilled(pen.at(0, 0), pen.s * 0.45f, pen.faded(), 6);
            pen.dl->AddNgon(pen.at(0, 0), pen.s * 0.45f, pen.col, 6, pen.thick);
            break;
        case BrushToolMode::SCULPT:     // terrain bumps
            pen.dl->PathLineTo(pen.at(-0.95f, 0.35f));
            pen.dl->PathBezierCubicCurveTo(pen.at(-0.5f, 0.3f), pen.at(-0.5f, -0.8f), pen.at(-0.1f, -0.75f));
            pen.dl->PathBezierCubicCurveTo(pen.at(0.3f, -0.7f), pen.at(0.3f, 0.3f), pen.at(0.95f, 0.1f));
            pen.dl->PathStroke(pen.col, ImDrawFlags_None, pen.thick);
            pen.dl->PathLineTo(pen.at(-0.95f, 0.8f));
            pen.dl->PathBezierCubicCurveTo(pen.at(-0.4f, 0.75f), pen.at(-0.3f, 0.1f), pen.at(0.0f, 0.15f));
            pen.dl->PathBezierCubicCurveTo(pen.at(0.35f, 0.2f), pen.at(0.4f, 0.8f), pen.at(0.95f, 0.65f));
            pen.dl->PathStroke(pen.col, ImDrawFlags_None, pen.thick);
            break;
        }
    }

    void drawPrimitiveIcon(const IconPen& pen, BrushPrimitive primitive)
    {
        const float pi = 3.14159265f;
        switch (primitive)
        {
        case BrushPrimitive::BOX:
            pen.cube(0.0f, 0.0f, 0.95f);
            break;
        case BrushPrimitive::WEDGE:
            pen.poly({ {-0.9f,0.45f}, {0.2f,0.85f}, {0.2f,-0.4f} }, true);
            pen.poly({ {0.2f,-0.4f}, {0.85f,-0.75f}, {0.85f,0.5f}, {0.2f,0.85f} }, false);
            pen.poly({ {-0.9f,0.45f}, {-0.25f,0.1f}, {0.85f,-0.75f} }, false);
            break;
        case BrushPrimitive::CYLINDER:
            pen.dl->AddEllipse(pen.at(0, -0.62f), ImVec2(pen.s * 0.68f, pen.s * 0.27f), pen.col, 0.0f, 0, pen.thick);
            pen.line(-0.68f, -0.62f, -0.68f, 0.62f);
            pen.line( 0.68f, -0.62f,  0.68f, 0.62f);
            pen.baseRim(0.62f, 0.68f, 0.27f);
            break;
        case BrushPrimitive::CONE:
            pen.poly({ {-0.75f,0.58f}, {0,-0.95f}, {0.75f,0.58f} }, false);
            pen.baseRim(0.58f, 0.75f, 0.3f);
            break;
        case BrushPrimitive::STAIRS:
            pen.poly({ {-0.85f,0.8f}, {-0.85f,0.27f}, {-0.28f,0.27f}, {-0.28f,-0.27f}, {0.28f,-0.27f},
                       {0.28f,-0.8f}, {0.85f,-0.8f}, {0.85f,0.8f} }, true);
            break;
        case BrushPrimitive::ARCH:
            pen.dl->PathLineTo(pen.at(-0.85f, 0.8f));
            pen.dl->PathArcTo(pen.at(0, 0.05f), pen.s * 0.85f, pi, pi * 2.0f);
            pen.dl->PathLineTo(pen.at(0.85f, 0.8f));
            pen.dl->PathLineTo(pen.at(0.42f, 0.8f));
            pen.dl->PathArcTo(pen.at(0, 0.05f), pen.s * 0.42f, pi * 2.0f, pi);
            pen.dl->PathLineTo(pen.at(-0.42f, 0.8f));
            pen.dl->PathStroke(pen.col, ImDrawFlags_Closed, pen.thick);
            break;
        case BrushPrimitive::GOTHIC_ARCH:
            pen.dl->PathLineTo(pen.at(-0.8f, 0.85f));
            pen.dl->PathLineTo(pen.at(-0.8f, 0.2f));
            pen.dl->PathBezierQuadraticCurveTo(pen.at(-0.75f, -0.5f), pen.at(0.0f, -0.95f));
            pen.dl->PathBezierQuadraticCurveTo(pen.at(0.75f, -0.5f), pen.at(0.8f, 0.2f));
            pen.dl->PathLineTo(pen.at(0.8f, 0.85f));
            pen.dl->PathLineTo(pen.at(0.4f, 0.85f));
            pen.dl->PathLineTo(pen.at(0.4f, 0.25f));
            pen.dl->PathBezierQuadraticCurveTo(pen.at(0.38f, -0.1f), pen.at(0.0f, -0.4f));
            pen.dl->PathBezierQuadraticCurveTo(pen.at(-0.38f, -0.1f), pen.at(-0.4f, 0.25f));
            pen.dl->PathLineTo(pen.at(-0.4f, 0.85f));
            pen.dl->PathStroke(pen.col, ImDrawFlags_Closed, pen.thick);
            break;
        }
    }

    // How many tiles of at least minWidth fit on a line, from 4 downwards
    int tileColumns(int count, float minWidth)
    {
        const float avail = ImGui::GetContentRegionAvail().x + px(4.0f);
        if (avail >= count * (px(minWidth) + px(4.0f)))
            return count;
        for (int columns = 4; columns > 1; columns--)
            if (avail >= columns * (px(minWidth) + px(4.0f)))
                return columns;
        return 1;
    }

    // -----------------------------------------------------------------------
    // Tool palette
    // -----------------------------------------------------------------------

    // Mode tile that lights up when active and enforces painter exclusivity.
    void modeTile(const char* id, const char* label, BrushToolMode mode, BrushTool& tool,
                  Grid& grid, const char* tooltip)
    {
        const bool active = (tool.mode() == mode);
        grid.next();
        const bool pressed = iconTile(id, label, active, grid.cellWidth, tooltip,
            [mode](ImDrawList* dl, ImVec2 centre, float half, ImU32 color)
            {
                drawToolIcon(IconPen(dl, centre, half, color), mode);
            });
        if (pressed)
        {
            // Clicking the lit tool drops back to Select
            tool.setMode(active ? BrushToolMode::OFF : mode);
            if (tool.isActive())
            {
                // Modal brush tools take the viewport — painters go dormant
                g_sceneInteractor.getPainter().m_active = false;
                g_sceneInteractor.getTexturePainter().active = false;
            }
        }
    }

    // Tool-brush type presets: one click sets contentFlags AND applies the
    // matching label texture to every face.  The texture is only visual —
    // the flags are the behavior (the two stay independent otherwise).
    // swatch repeats the texture's colour, so the panel matches the overlay
    // the brush gets in the viewport.
    struct ToolPreset
    {
        const char* label;
        irr::u32    flags;
        const char* texture;
        ImU32       swatch;
        const char* tooltip;
    };
    const ToolPreset kWorldPresets[] = {
        { "Solid",        0,                    nullptr,                               IM_COL32(170, 176, 190, 255),
          "Normal visible world geometry." },
        { "Sky",          CONTENT_SKY,          "content/texture/tool/sky.png",         IM_COL32(0, 216, 255, 255),
          "Marks sky: stripped from the game's render mesh so the skybox shows through." },
    };
    const ToolPreset kClipPresets[] = {
        { "Player Clip",  CONTENT_CLIP_PLAYER,  TOOL_TEXTURE_PLAYER_CLIP,               IM_COL32(0, 255, 182, 255),
          "Invisible in-game; blocks only the player.\nSmooths stairs/edges, fences off out-of-bounds areas." },
        { "Monster Clip", CONTENT_CLIP_MONSTER, "content/texture/tool/monsterclip.png", IM_COL32(255, 60, 60, 255),
          "Invisible in-game; blocks only NPCs.\nKeeps AI out of places players can go." },
        { "Weapon Clip",  CONTENT_CLIP_WEAPON,  "content/texture/tool/weaponclip.png",  IM_COL32(255, 204, 0, 255),
          "Invisible in-game; blocks only weapon fire and projectiles." },
    };
    const ToolPreset kVolumePresets[] = {
        { "Trigger",      CONTENT_TRIGGER,      "content/texture/tool/trigger.png",     IM_COL32(0, 255, 6, 255),
          "Invisible volume that signals its target entities when entered.\nSet targets in the Trigger section below." },
        { "Ladder",       CONTENT_LADDER,       "content/texture/tool/ladder.png",      IM_COL32(228, 0, 255, 255),
          "Invisible climbable volume: W climbs up, S climbs down, jump detaches.\nPlace it flush against the wall/ladder mesh the player climbs." },
        { "Fog",          CONTENT_FOG,          "content/texture/tool/fog.png",         IM_COL32(125, 125, 125, 255),
          "Invisible volume that overrides the scene fog while the player is inside,\ncross-fading back to the scene defaults on exit.\nSet the fog values in the Fog Zone section below." },
        { "Hurt",         CONTENT_HURT,         "content/texture/tool/damage.png",      IM_COL32(255, 60, 60, 255),
          "Invisible volume that damages the player while they stand in it.\nSet the rate in the Hurt Volume section below." },
        { "No Air",       CONTENT_NOAIR,        "content/texture/tool/noair.png",       IM_COL32(255, 60, 60, 255),
          "Invisible volume with no breathable air (gas, vacuum).\nThe player's air drains while their EYE is inside, then they start to drown.\nToggle the whole system with the 'breath' console command." },
        { "Reverb",       CONTENT_REVERB,       "content/texture/tool/audiozone.png",   IM_COL32(163, 163, 163, 255),
          "Invisible volume that gives the space its acoustics (wood room, cave...)\nwhile the camera is inside. Pick the preset in the Reverb Zone section below." },
        { "Radiation",    CONTENT_RADIATION,    "content/texture/tool/radiation.png",   IM_COL32(255, 210, 0, 255),
          "Invisible radioactive volume: the same screen effect, Geiger counter and damage\nas a radiation_source entity, ramping up as the player goes deeper.\nSet the strength in the Radiation Zone section below." },
    };

    // One undo entry snapshotting every selected brush (whole-brush snapshots,
    // same pattern as BrushTool's edit paths).
    void pushSelectedBrushUndo(const std::vector<uint32_t>& sel)
    {
        UndoEntry entry;
        for (uint32_t id : sel)
        {
            if (Brush* b = BrushManager::Get()->getBrush(id))
            {
                BrushSnapshot snap;
                snap.id = id;
                snap.existed = true;
                snap.data = *b;
                entry.brushes.push_back(std::move(snap));
            }
        }
        if (!entry.empty())
            g_sceneInteractor.pushUndoEntry(std::move(entry));
    }

    void applyToolPreset(const std::vector<uint32_t>& sel, irr::u32 flags, const char* texture)
    {
        pushSelectedBrushUndo(sel);
        for (uint32_t id : sel)
        {
            Brush* b = BrushManager::Get()->getBrush(id);
            if (!b)
                continue;
            b->contentFlags = flags;
            if (texture)
            {
                for (auto& face : b->faces)
                    face.materialName = texture;
            }
            BrushManager::Get()->markBrushDirty(id);
        }
    }

    void setContentFlag(const std::vector<uint32_t>& sel, irr::u32 flag, bool on)
    {
        pushSelectedBrushUndo(sel);
        for (uint32_t id : sel)
        {
            Brush* b = BrushManager::Get()->getBrush(id);
            if (!b)
                continue;
            b->contentFlags = on ? (b->contentFlags | flag) : (b->contentFlags & ~flag);
            // TRIGGER_ONCE never changes what the compile emits — skip the
            // recompile (and the chunk lightmap invalidation it brings)
            if (flag != CONTENT_TRIGGER_ONCE)
                BrushManager::Get()->markBrushDirty(id);
        }
    }

    // Resolve a brush material name to its albedo texture, using the same
    // convention as BrushCompiler (full path first, then the bare
    // extensionless texture-browser fallback).  Null when unresolved.
    irr::video::ITexture* materialPreviewTexture(const std::string& materialName)
    {
        if (materialName.empty())
            return nullptr;

        // The driver does not remember failures: asking for a missing file
        // every frame would hit the disk and log a warning every frame.
        static std::unordered_map<std::string, double> s_retryAt;
        const auto failed = s_retryAt.find(materialName);
        if (failed != s_retryAt.end() && ImGui::GetTime() < failed->second)
            return nullptr;

        auto* driver = RenderManager::Get()->driver();
        irr::video::ITexture* tex = MaterialLibrary::isMaterialFile(materialName)
            ? MaterialLibrary::Get().previewTexture(materialName)
            : driver->getTexture(materialName.c_str());
        if (!tex && materialName.find('/') == std::string::npos &&
                    materialName.find('\\') == std::string::npos)
        {
            const std::string resolved = "content/texture/" + materialName + ".png";
            tex = driver->getTexture(resolved.c_str());
        }
        if (tex)
            s_retryAt.erase(materialName);
        else
            s_retryAt[materialName] = ImGui::GetTime() + 5.0;
        return tex;
    }

    // Same, as an ImGui-drawable texture id.  0 when unresolved.
    ImTextureID materialPreviewTexId(const std::string& materialName)
    {
        irr::video::ITexture* tex = materialPreviewTexture(materialName);
        if (!tex)
            return 0;

        const GLuint glTex =
            static_cast<irr::video::COpenGLTexture*>(tex)->getOpenGLTextureName();
        return (ImTextureID)(uintptr_t)glTex;
    }

    // Square thumbnail of a material, clickable.  Keeps the image's proportions.
    bool materialThumbnail(const char* id, const std::string& materialName, float box)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, EditorSkin::kField);
        const bool pressed = ImGui::Button(id, ImVec2(box, box));
        ImGui::PopStyleColor();

        const ImVec2 lo = ImGui::GetItemRectMin();
        const ImVec2 hi = ImGui::GetItemRectMax();
        const bool   hovered = ImGui::IsItemHovered();
        ImDrawList* dl = ImGui::GetWindowDrawList();

        irr::video::ITexture* tex = materialPreviewTexture(materialName);
        const ImTextureID texId = materialPreviewTexId(materialName);
        if (tex && texId)
        {
            const auto& size = tex->getOriginalSize();
            const float w = static_cast<float>(size.Width  > 0 ? size.Width  : 1);
            const float h = static_cast<float>(size.Height > 0 ? size.Height : 1);
            const float fit = (box - px(4.0f)) / (w > h ? w : h);
            const ImVec2 c((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
            dl->AddImage(ImTextureRef(texId),
                         ImVec2(c.x - w * fit * 0.5f, c.y - h * fit * 0.5f),
                         ImVec2(c.x + w * fit * 0.5f, c.y + h * fit * 0.5f));
            ImGui::SetItemTooltip("%s\n%u x %u\nClick to browse.", materialName.c_str(), size.Width, size.Height);
        }
        else
        {
            const char* text = materialName.empty() ? "None" : "Missing";
            const ImVec2 size = ImGui::CalcTextSize(text);
            dl->AddText(ImVec2((lo.x + hi.x - size.x) * 0.5f, (lo.y + hi.y - size.y) * 0.5f),
                        ImGui::GetColorU32(materialName.empty() ? kTextMuted : kTextError), text);
            ImGui::SetItemTooltip("%s", materialName.empty() ? "Click to browse."
                                                             : (materialName + "\nClick to browse.").c_str());
        }
        dl->AddRect(lo, hi, ImGui::GetColorU32(hovered ? kAccentHover : ImGui::GetStyleColorVec4(ImGuiCol_Border)),
                    ImGui::GetStyle().FrameRounding);
        return pressed;
    }

    // File name on one line, its folder dimmed below.  Folders too long for the
    // line lose their start, not their end.  The full path is in the tooltip.
    void materialNameLines(const std::string& materialName)
    {
        const size_t slash = materialName.find_last_of("/\\");
        const std::string file = (slash == std::string::npos) ? materialName : materialName.substr(slash + 1);
        std::string folder = (slash == std::string::npos) ? std::string() : materialName.substr(0, slash);

        const float avail = ImGui::GetContentRegionAvail().x;
        if (ImGui::CalcTextSize(folder.c_str()).x > avail)
        {
            while (!folder.empty() && ImGui::CalcTextSize(("..." + folder).c_str()).x > avail)
            {
                folder.erase(0, 1);
                while (!folder.empty() && (static_cast<unsigned char>(folder[0]) & 0xC0) == 0x80)
                    folder.erase(0, 1);     // never split a UTF-8 character
            }
            folder = "..." + folder;
        }

        ImGui::TextUnformatted(file.c_str());
        ImGui::SetItemTooltip("%s", materialName.c_str());
        if (!folder.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, kTextMuted);
            ImGui::TextUnformatted(folder.c_str());
            ImGui::PopStyleColor();
            ImGui::SetItemTooltip("%s", materialName.c_str());
        }
    }

    // The material new brushes get and the Texture tool paints with
    void drawCurrentMaterial(BrushTool& tool)
    {
        if (materialThumbnail("##brush_mat_thumb", tool.defaultMaterial, px(72.0f)))
            EditorInterface::show_window_texture_browser("brush_default_material");
        ImGui::SameLine();
        ImGui::BeginGroup();
        if (tool.defaultMaterial.empty())
            note("No material picked");
        else
            materialNameLines(tool.defaultMaterial);

        if (ImGui::Button("Browse...##brush_mat"))
            EditorInterface::show_window_texture_browser("brush_default_material");
        if (!tool.defaultMaterial.empty())
        {
            ImGui::SameLine(0.0f, px(4.0f));
            if (ImGui::Button("Edit##brush_mat"))
                openMaterialEditor(tool.defaultMaterial);
            ImGui::SetItemTooltip("Open this material in the Material Editor.");
            ImGui::SameLine(0.0f, px(4.0f));
            if (ImGui::Button("Clear##brush_mat"))
                tool.defaultMaterial.clear();
        }
        ImGui::EndGroup();
    }

    // What the primary selected face is wearing.  A .mat gets a button into the
    // material editor; a plain image is just shown.
    void drawFaceTexture(const std::vector<BrushTool::FaceRef>& faces,
                         const std::string& materialName)
    {
        if (materialThumbnail("##face_mat_thumb", materialName, px(96.0f)))
            EditorInterface::show_window_texture_browser("brush_face_material");
        ImGui::SameLine();
        ImGui::BeginGroup();
        if (materialName.empty())
            note("No texture");
        else
            materialNameLines(materialName);

        if (ImGui::Button("Apply Texture...##face"))
            EditorInterface::show_window_texture_browser("brush_face_material");
        ImGui::SetItemTooltip("Pick a texture for every selected face.");
        if (MaterialLibrary::isMaterialFile(materialName))
        {
            if (ImGui::Button("Material Editor##face"))
                openMaterialEditor(materialName);
            ImGui::SetItemTooltip("PBR maps (normal, roughness, metallic, AO, emission),\n"
                                  "surface type and shader for this face's material.");
        }
        ImGui::EndGroup();

        // The section shows one face; say so when the others differ
        for (const auto& ref : faces)
        {
            const Brush* b = BrushManager::Get()->getBrush(ref.brushId);
            if (b && ref.faceIndex >= 0 && ref.faceIndex < static_cast<int>(b->faces.size()) &&
                b->faces[ref.faceIndex].materialName != materialName)
            {
                note("Selected faces use different textures; showing the first one selected.", kTextWarn);
                break;
            }
        }
    }

    // Undo for face-level edits: dedupe the owning brushes of the selected
    // faces and snapshot them through the brush-undo path.
    void pushSelectedFaceUndo(const std::vector<BrushTool::FaceRef>& faces)
    {
        std::vector<uint32_t> ids;
        for (const auto& ref : faces)
            if (std::find(ids.begin(), ids.end(), ref.brushId) == ids.end())
                ids.push_back(ref.brushId);
        pushSelectedBrushUndo(ids);
    }

    // Apply fn to every valid selected face, then recompile each owning brush
    // once (a face selection can span multiple brushes).
    template <typename F>
    void forEachSelectedFace(const std::vector<BrushTool::FaceRef>& faces, F&& fn)
    {
        std::vector<uint32_t> dirty;
        for (const auto& ref : faces)
        {
            Brush* b = BrushManager::Get()->getBrush(ref.brushId);
            if (!b || ref.faceIndex < 0 ||
                ref.faceIndex >= static_cast<int>(b->faces.size()))
                continue;
            fn(b->faces[ref.faceIndex]);
            if (std::find(dirty.begin(), dirty.end(), ref.brushId) == dirty.end())
                dirty.push_back(ref.brushId);
        }
        for (uint32_t id : dirty)
            BrushManager::Get()->markBrushDirty(id);
    }

    // Name for a new brush entity (mover or water): unique across live
    // entities AND the existing SOLID_ENTITY brush groups.
    std::string uniqueBrushEntityName(const char* prefix)
    {
        for (int n = 1;; n++)
        {
            std::string name = prefix + std::to_string(n);
            bool taken = WorldManager::Get()->managerSystem()->doesEntityExist(name);
            if (!taken)
            {
                for (auto& g : BrushManager::Get()->getMoverGroups())
                    if (g.first == name) { taken = true; break; }
            }
            if (!taken)
                return name;
        }
    }

    // A brush group is water when its owner entity carries a WaterComponent;
    // movers and water share the SOLID_ENTITY pipeline and are otherwise alike.
    bool isWaterGroup(const std::string& owner)
    {
        for (auto* e : WorldManager::Get()->managerSystem()->getEntitiesByName(owner))
            if (e && e->isValid() && e->hasComponent<WaterComponent>())
                return true;
        return false;
    }

    // Water settings of reverted water brushes, keyed by brush id (ids are
    // stable and never reused), so a designer can Revert, reshape the pool and
    // Convert again without losing tuned colours and fog.  Editor-session only:
    // it does not survive an editor restart.
    std::unordered_map<uint32_t, WaterComponent> s_waterStash;

    // Why the last "Convert to Water" was refused; empty when it was not.
    std::string s_waterConvertError;

    // Turn the selected brushes into one door/elevator entity
    void convertToMover(const std::vector<uint32_t>& sel)
    {
        const std::string moverName = uniqueBrushEntityName("mover_");

        const std::vector<uint32_t> ids = sel;  // copy — selection cleared below
        const irr::core::vector3df pivot = BrushManager::Get()->markAsMover(ids, moverName);

        // Same component set as the slidingdoor.ent prefab; the mesh comes
        // from the cache-registered brush compile instead of a file.
        auto entity = WorldManager::Get()->world()->createEntity();

        entity.addComponent<DescriptorComponent>();
        auto& desc = entity.getComponent<DescriptorComponent>();
        desc.id             = WorldManager::Get()->getNewID();
        desc.name           = moverName;
        desc.type           = ET_DYNAMIC;
        desc.isSerializable = true;
        desc.isDebug        = false;
        desc.isAlive        = true;

        entity.addComponent<TransformComponent>();
        entity.getComponent<TransformComponent>().setPosition(pivot);

        entity.addComponent<RenderComponent>();

        entity.addComponent<MeshComponent>();
        auto& mc = entity.getComponent<MeshComponent>();
        mc.mesh        = BrushManager::moverMeshName(moverName);
        mc.navCookable = false;

        entity.addComponent<PhysicsComponent>();
        auto& pc = entity.getComponent<PhysicsComponent>();
        pc.type      = PCT_BOX;
        pc.kinematic = true;
        pc.active    = true;

        entity.addComponent<LogicComponent>();

        entity.addComponent<ScriptComponent>();
        entity.getComponent<ScriptComponent>().scripts.emplace_back("content/script/object/sliding_door.asc");

        entity.addComponent<SoundComponent>();
        auto& snd = entity.getComponent<SoundComponent>();
        snd.add(sSoundData("content/sound/effect/switch7.wav", "open",  true, false, 100.0f, 5.0f, 100.0f));
        snd.add(sSoundData("content/sound/effect/switch7.wav", "close", true, false, 100.0f, 5.0f, 100.0f));

        entity.activate();
        WorldManager::Get()->world()->refresh();

        g_sceneInteractor.clearSelectedBrushes();
        g_sceneInteractor.setSelectedEntity(desc.id);
    }

    // Turn each selected brush into its own water entity
    void convertToWater(const std::vector<uint32_t>& sel)
    {
        // Every water consumer (swimming, buoyancy, the underwater pass,
        // ballistics) treats a water body as its AABB, so each water entity
        // is exactly ONE axis-aligned box brush.  Validate the whole
        // selection first: refuse all of it rather than convert some.
        s_waterConvertError.clear();
        for (uint32_t id : sel)
        {
            const Brush* b = BrushManager::Get()->getBrush(id);
            if (!b)
                continue;
            std::string why;
            if (b->isMoverBrush())
                why = "it already belongs to a mover or water entity";
            else
                BrushGeometry::isAxisAlignedBox(*b, &why);
            if (!why.empty())
            {
                const std::string label = b->name.empty() ? "Brush " + std::to_string(b->id) : b->name;
                s_waterConvertError = "Can't convert '" + label + "' to water: " + why + ".";
                break;
            }
        }

        if (s_waterConvertError.empty())
        {
            const std::vector<uint32_t> ids = sel;  // copy — selection cleared below
            uint32_t lastEntityId = 0;
            for (uint32_t id : ids)
            {
                const std::string waterName = uniqueBrushEntityName("water_");
                const irr::core::vector3df pivot = BrushManager::Get()->markAsMover({ id }, waterName);

                // Same components as the waterzone.ent prefab; only the
                // mesh differs (the cache-registered brush compile instead
                // of _primitive_cube).  No PhysicsComponent: a kinematic
                // box would let the player stand ON the water.
                auto entity = WorldManager::Get()->world()->createEntity();

                entity.addComponent<DescriptorComponent>();
                auto& desc = entity.getComponent<DescriptorComponent>();
                desc.id             = WorldManager::Get()->getNewID();
                desc.name           = waterName;
                desc.type           = ET_MARKER;
                desc.isSerializable = true;
                desc.isDebug        = false;
                desc.isAlive        = true;
                lastEntityId = desc.id;

                entity.addComponent<TransformComponent>();
                entity.getComponent<TransformComponent>().setPosition(pivot);

                entity.addComponent<RenderComponent>();

                entity.addComponent<MeshComponent>();
                auto& mc = entity.getComponent<MeshComponent>();
                mc.mesh           = BrushManager::moverMeshName(waterName);
                mc.castShadows    = true;
                mc.receiveShadows = true;
                mc.transparent    = true;
                mc.navCookable    = false;

                // Settings stashed by a Revert of this brush come back
                auto stashed = s_waterStash.find(id);
                if (stashed != s_waterStash.end())
                {
                    entity.addComponent<WaterComponent>(stashed->second);
                    s_waterStash.erase(stashed);
                }
                else
                {
                    entity.addComponent<WaterComponent>();
                }

                entity.activate();
            }
            WorldManager::Get()->world()->refresh();

            g_sceneInteractor.clearSelectedBrushes();
            if (lastEntityId)
                g_sceneInteractor.setSelectedEntity(lastEntityId);
        }
    }

    // Delete the mover/water entity and hand its brushes back to the world
    void revertBrushEntity(const std::string& owner)
    {
        for (auto* e : WorldManager::Get()->managerSystem()->getEntitiesByName(owner))
        {
            if (!e || !e->isValid())
                continue;
            // Keep the tuned water look for the next Convert to Water
            // of the same brush (a water group is one brush, but stash
            // under every owned id rather than assume it).
            if (e->hasComponent<WaterComponent>())
            {
                const WaterComponent settings = e->getComponent<WaterComponent>();
                for (const auto& b : BrushManager::Get()->getAllBrushes())
                    if (b.isMoverBrush() && b.owner == owner)
                        s_waterStash[b.id] = settings;
            }
            WorldManager::Get()->killEntityByID(e->getComponent<DescriptorComponent>().id);
        }
        BrushManager::Get()->revertMover(owner);
    }

    // -----------------------------------------------------------------------
    // Panel sections
    // -----------------------------------------------------------------------

    void drawToolPalette(BrushTool& tool)
    {
        Grid grid(tileColumns(8, 58.0f));
        modeTile("##tool_select", "Select", BrushToolMode::OFF, tool, grid,
            "Pick whole brushes and move them with the gizmo.\nSelected brushes can be carved, hollowed, converted and given a type.");
        modeTile("##tool_create", "Create", BrushToolMode::CREATE, tool, grid,
            "Draw new brush geometry: drag a footprint in the viewport,\nrelease to extrude it to the Height below.");
        modeTile("##tool_face", "Face", BrushToolMode::FACE, tool, grid,
            "Select individual faces and push/pull them along their normal.\nAlso edits per-face texture and UVs below.");
        modeTile("##tool_vertex", "Vertex", BrushToolMode::VERTEX, tool, grid,
            "Drag corner vertices to reshape a brush.\nEdits that would make an invalid shape revert.");
        modeTile("##tool_clip", "Clip", BrushToolMode::CLIP, tool, grid,
            "Slice brushes along a plane defined by 2-3 clicked points.\nTab flips which side is kept, Enter commits.");
        modeTile("##tool_texture", "Texture", BrushToolMode::PAINT, tool, grid,
            "Paint the Material below onto faces by clicking/dragging.\nCtrl+click samples a face's existing material.");
        modeTile("##tool_cutout", "Cutout", BrushToolMode::STAMP, tool, grid,
            "Outline a shape on a brush face by clicking points\n(auto convex hull), then Enter carves it through the brush.");
        modeTile("##tool_sculpt", "Sculpt", BrushToolMode::SCULPT, tool, grid,
            "Turn a quad face into a displacement grid and sculpt it\ninto organic, low-poly cave/cliff/terrain surfaces.");
    }

    void drawToolHints(BrushToolMode mode)
    {
        switch (mode)
        {
        case BrushToolMode::OFF:
            hintCard("##hints", { { "Shift+Click", "select" }, { "Ctrl+Shift+Click", "add / remove" },
                                  { "Gizmo", "move" } });
            break;
        case BrushToolMode::CREATE:
            hintCard("##hints", { { "Drag", "footprint" }, { "Release", "build upward" }, { "Esc", "done" } });
            break;
        case BrushToolMode::FACE:
            hintCard("##hints", { { "Click", "select face" }, { "Ctrl+Click", "add / remove" },
                                  { "Gizmo", "push / pull" }, { "Esc", "done" } });
            break;
        case BrushToolMode::VERTEX:
            hintCard("##hints", { { "Click", "pick brush" }, { "Drag", "corner handle" }, { "Esc", "done" } });
            break;
        case BrushToolMode::CLIP:
            hintCard("##hints", { { "Click", "2-3 points" }, { "Tab", "flip side" }, { "Enter", "commit" },
                                  { "Esc", "clear / done" } });
            break;
        case BrushToolMode::PAINT:
            hintCard("##hints", { { "Click / Drag", "apply material" }, { "Ctrl+Click", "sample" }, { "Esc", "done" } });
            break;
        case BrushToolMode::STAMP:
            hintCard("##hints", { { "Click", "outline points" }, { "Enter", "cut out" }, { "Esc", "clear / done" } });
            break;
        case BrushToolMode::SCULPT:
            hintCard("##hints", { { "Click", "pick a quad face" }, { "Hold + Drag", "sculpt" }, { "Esc", "done" } });
            break;
        }
    }

    // Brush counts on the left, the overlay toggle on the right
    void drawStatusRow()
    {
        const int total    = static_cast<int>(BrushManager::Get()->getAllBrushes().size());
        const int selected = static_cast<int>(g_sceneInteractor.getSelectedBrushes().size());
        std::string counts = std::to_string(total) + (total == 1 ? " brush" : " brushes");
        if (selected > 0)
            counts += ", " + std::to_string(selected) + " selected";

        const float x = ImGui::GetCursorPosX();
        const float avail = ImGui::GetContentRegionAvail().x;
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, kTextMuted);
        ImGui::TextUnformatted(counts.c_str());
        ImGui::PopStyleColor();

        const char* label = "Show tool brushes";
        const float toggleWidth = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x +
                                  ImGui::CalcTextSize(label).x;
        if (ImGui::CalcTextSize(counts.c_str()).x + px(12.0f) + toggleWidth <= avail)
            ImGui::SameLine(x + avail - toggleWidth);

        bool showToolOverlay = BrushManager::Get()->isToolOverlayVisible();
        if (ImGui::Checkbox(label, &showToolOverlay))
            BrushManager::Get()->setToolOverlayVisible(showToolOverlay);
        ImGui::SetItemTooltip("Semi-transparent overlay for clip/trigger/sky brushes (editor only)");
    }

    // ---- CREATE: which primitive, and its parameters ----
    void drawShapeSection(BrushTool& tool)
    {
        if (!section("Shape"))
            return;

        struct ShapeTile { const char* id; const char* label; BrushPrimitive value; const char* tooltip; };
        static const ShapeTile shapes[] = {
            { "##shape_box",      "Box",      BrushPrimitive::BOX,         "Box" },
            { "##shape_wedge",    "Wedge",    BrushPrimitive::WEDGE,       "Wedge (ramp)" },
            { "##shape_cylinder", "Cylinder", BrushPrimitive::CYLINDER,    "Cylinder" },
            { "##shape_cone",     "Cone",     BrushPrimitive::CONE,        "Cone, pyramid or tapered box" },
            { "##shape_stairs",   "Stairs",   BrushPrimitive::STAIRS,      "Stairs, one brush per step" },
            { "##shape_arch",     "Arch",     BrushPrimitive::ARCH,        "Round arch, ring or tunnel" },
            { "##shape_gothic",   "Gothic",   BrushPrimitive::GOTHIC_ARCH, "Gothic (pointed) arch" },
        };
        {
            Grid grid(tileColumns(IM_ARRAYSIZE(shapes), 58.0f));
            for (const ShapeTile& shape : shapes)
            {
                grid.next();
                const BrushPrimitive value = shape.value;
                if (iconTile(shape.id, shape.label, tool.primitive == value, grid.cellWidth, shape.tooltip,
                        [value](ImDrawList* dl, ImVec2 centre, float half, ImU32 color)
                        {
                            drawPrimitiveIcon(IconPen(dl, centre, half, color), value);
                        }))
                    tool.primitive = value;
            }
        }
        ImGui::Spacing();

        // Both lists map onto their enum by index: BrushAxisChoice / BrushRevolveChoice
        static const char* const axisNames[]    = { "Auto", "+X", "-X", "+Z", "-Z" };
        static const char* const revolveNames[] = { "+X", "-X", "+Y", "-Y", "+Z", "-Z" };

        auto axisRow = [&](const char* label, const char* id, BrushAxisChoice& axis, const char* tooltip)
        {
            rowLabel(label, tooltip);
            int index = static_cast<int>(axis);
            if (segmented(id, axisNames, IM_ARRAYSIZE(axisNames), &index, tooltip))
                axis = static_cast<BrushAxisChoice>(index);
        };
        auto revolveRow = [&](const char* id, BrushRevolveChoice& axis, const char* tooltip)
        {
            rowLabel("Axis", tooltip);
            int index = static_cast<int>(axis);
            if (segmented(id, revolveNames, IM_ARRAYSIZE(revolveNames), &index, tooltip))
                axis = static_cast<BrushRevolveChoice>(index);
        };

        rowFloat("Height", "##brush_height", &tool.defaultHeight, 0.05f, 0.1f, 10000.0f, "%.2f",
            "Extrusion height (world units) given to newly created brushes.");
        if (tool.defaultHeight < 0.1f) tool.defaultHeight = 0.1f;

        switch (tool.primitive)
        {
        case BrushPrimitive::CYLINDER:
            rowCount("Sides", "##cyl_sides", &tool.cylinderSides, 3, 32);
            revolveRow("cyl_axis", tool.cylinderAxis,
                "Axis of revolution.  Lay a tube on its side with +X or +Z,\n"
                "then Hollow it to get a tunnel.");
            break;

        case BrushPrimitive::CONE:
            rowCount("Sides", "##cone_sides", &tool.cylinderSides, 3, 32,
                "4 sides gives a pyramid or a tapered box.");
            rowFloat("Top scale", "##cone_top", &tool.coneTopScale, 0.005f, 0.0f, 1.0f, "%.3f",
                "0 = a point (spires, pyramids)\n"
                "between = a frustum (battered wall bases, plinths, capitals)\n"
                "1 = a plain prism\n"
                "A top ring too fine for the grid snaps to a true point.");
            if (tool.coneTopScale < 0.0f) tool.coneTopScale = 0.0f;
            if (tool.coneTopScale > 1.0f) tool.coneTopScale = 1.0f;
            revolveRow("cone_axis", tool.coneAxis,
                "Axis of revolution.  The sign picks which end tapers,\n"
                "so -Y flares upward from the same drag.");
            break;

        case BrushPrimitive::STAIRS:
            rowCount("Steps", "##stair_steps", &tool.stairSteps, 2, 64,
                "Number of step brushes.  Each step is one solid box\n"
                "rising from the staircase floor to that step's top.");
            axisRow("Ascend", "stair_axis", tool.stairAxis,
                "Direction the staircase climbs.\n"
                "Auto follows the dominant drag direction.");
            rowLabel("Options");
            ImGui::Checkbox("Player clip ramp", &tool.stairClipRamp);
            ImGui::SetItemTooltip("Also emit one PLAYER CLIP brush sloped just above the step\n"
                                  "tops, so the player glides up instead of bumping each riser.\n"
                                  "It does not render.");
            break;

        case BrushPrimitive::ARCH:
            rowCount("Segments", "##arch_segments", &tool.archSegments, 3, 32,
                "Voussoirs around the arc — one brush each.");
            rowFloat("Arc", "##arch_arc", &tool.archArcDeg, 1.0f, 10.0f, 360.0f, "%.0f deg",
                "180 = doorway (upper half of the footprint)\n"
                "360 = closed ring / tunnel");
            if (tool.archArcDeg < 10.0f)  tool.archArcDeg = 10.0f;
            if (tool.archArcDeg > 360.0f) tool.archArcDeg = 360.0f;
            rowFloat("Start angle", "##arch_start", &tool.archStartDeg, 1.0f, 0.0f, 0.0f, "%.0f deg",
                "Where the sweep begins, counter-clockwise from the span axis.");
            rowFloat("Wall", "##arch_wall", &tool.archWallDepth, 0.01f, 0.01f, 10000.0f, "%.2f",
                "Radial thickness of the arch band (world units).\n"
                "Clamped at build time so the opening never closes.");
            if (tool.archWallDepth < 0.01f) tool.archWallDepth = 0.01f;
            axisRow("Span", "arch_axis", tool.archAxis,
                "Horizontal axis the arch spans; the other becomes its depth.\n"
                "Auto uses the longer footprint side.  A negative axis mirrors\n"
                "the sweep direction.");
            break;

        case BrushPrimitive::GOTHIC_ARCH:
            rowCount("Segments", "##gothic_segments", &tool.gothicSegments, 2, 16,
                "Voussoirs PER SIDE — the arch is twice this many brushes.");
            rowSlider("Pointiness", "##gothic_point", &tool.gothicPointiness, 0.0f, 1.0f,
                "0 = a plain semicircular arch\n"
                "1 = the equilateral gothic arch\n"
                "The apex always lands on the top of the box, so this only\n"
                "changes the shape, never the size.");
            rowFloat("Wall", "##gothic_wall", &tool.gothicWallDepth, 0.01f, 0.01f, 10000.0f, "%.2f",
                "Radial thickness of the arch band (world units).\n"
                "Clamped at build time so the opening never closes.");
            if (tool.gothicWallDepth < 0.01f) tool.gothicWallDepth = 0.01f;
            axisRow("Span", "gothic_axis", tool.gothicAxis,
                "Horizontal axis the arch spans; the other becomes its depth.\n"
                "Auto uses the longer footprint side.");
            break;

        case BrushPrimitive::BOX:
        case BrushPrimitive::WEDGE:
        default:
            break;
        }
    }

    // ---- CLIP ----
    void drawClipSection(BrushTool& tool)
    {
        if (!section("Clip"))
            return;

        const bool haveBrush = !g_sceneInteractor.getSelectedBrushes().empty();
        if (!haveBrush)
            note("No brush selected. Clip only cuts selected brushes: pick them with the Select tool first.", kTextWarn);

        rowLabel("Points");
        progressDots(tool.clipPointCount(), 3);

        static const char* const keepNames[] = { "Front side", "Back side", "Both sides" };
        rowLabel("Keep", "Press Tab in the viewport to change which side is kept.");
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(keepNames[tool.clipKeepMode()]);
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, kTextMuted);
        ImGui::TextUnformatted("(Tab)");
        ImGui::PopStyleColor();

        if (primaryButton("Commit Clip (Enter)", haveBrush && tool.clipPointCount() >= 2))
            tool.commitClip();
    }

    // ---- STAMP ----
    void drawCutoutSection(BrushTool& tool)
    {
        if (!section("Cutout"))
            return;

        const int points = tool.stampPointCount();
        rowLabel("Points");
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%d", points);
        if (points < 3)
        {
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, kTextMuted);
            ImGui::TextUnformatted("(3 or more)");
            ImGui::PopStyleColor();
        }

        if (primaryButton("Commit Cutout (Enter)", points >= 3))
            tool.commitStamp();
        ImGui::SetItemTooltip("Carve the outlined shape through the brush.\nThe red wireframe shows the removed volume; Esc clears the points.");
    }

    // ---- SCULPT ----
    void drawSculptSection(BrushTool& tool)
    {
        if (!section("Displacement"))
            return;

        const bool haveFace = !tool.selectedFaces().empty();
        const BrushTool::FaceRef selFace = haveFace ? tool.selectedFaces().front()
                                                    : BrushTool::FaceRef();

        if (!haveFace)
        {
            note("Click a quad face in the viewport to select it.");
        }
        else if (!tool.faceIsDisplaced(selFace))
        {
            // Grid resolution for the new displacement.
            static const char* const powerNames[] = { "5 x 5", "9 x 9", "17 x 17" };
            int powIdx = std::max(0, std::min(2, tool.dispPower - 2));
            rowLabel("Grid");
            if (segmented("disp_power", powerNames, IM_ARRAYSIZE(powerNames), &powIdx))
                tool.dispPower = powIdx + 2;
            if (primaryButton("Make Displacement"))
                tool.makeDisplacement(selFace, tool.dispPower);
            ImGui::SetItemTooltip("Subdivide the selected quad face into a sculptable grid.\nOnly 4-sided faces can become displacements.");
        }
        else
        {
            // Must stay in SculptTool order — the row maps onto the enum by index.
            static const char* const sculptNames[] = { "Raise", "Lower", "Smooth", "Noise", "Flatten" };
            int sculpt = static_cast<int>(tool.sculptTool);
            if (segmented("sculpt_tool", sculptNames, IM_ARRAYSIZE(sculptNames), &sculpt))
                tool.sculptTool = static_cast<SculptTool>(sculpt);
            ImGui::Spacing();

            rowSlider("Radius",   "##sculpt_radius",   &tool.sculptRadius,   0.25f, 20.0f);
            rowSlider("Strength", "##sculpt_strength", &tool.sculptStrength, 0.1f,  20.0f);
            rowSlider("Falloff",  "##sculpt_falloff",  &tool.sculptFalloff,  0.0f,  1.0f);
            if (tool.sculptTool == SculptTool::NOISE)
                rowSlider("Amount", "##sculpt_noise", &tool.sculptNoise, 0.1f, 10.0f);

            ImGui::Spacing();
            if (ImGui::Button("Remove Displacement", ImVec2(-FLT_MIN, 0.0f)))
                tool.removeDisplacement(selFace);
            ImGui::SetItemTooltip("Flatten the face back to a plain, undisplaced quad.");
        }
    }

    // ---- SELECT: what is selected ----
    void drawSelectionTitle()
    {
        const auto& sel = g_sceneInteractor.getSelectedBrushes();
        const Brush* primary = sel.empty() ? nullptr : BrushManager::Get()->getBrush(sel[0]);

        ImGui::Dummy(ImVec2(0.0f, px(2.0f)));
        if (!primary)
        {
            note(BrushManager::Get()->getAllBrushes().empty()
                ? "This scene has no brushes yet. Pick Create to draw the first one."
                : "No brush selected. Select one to set its type, carve, hollow or convert it.");
            return;
        }

        const std::string name = primary->name.empty() ? "Brush " + std::to_string(primary->id) : primary->name;
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.2f);
        ImGui::TextUnformatted(name.c_str());
        ImGui::PopFont();
        if (sel.size() > 1)
            note(("and " + std::to_string(sel.size() - 1) + " more. The type shown is this brush's.").c_str());
    }

    // ---- SELECT: carve, hollow, convert ----
    void drawModifySection(BrushTool& tool)
    {
        const auto& sel = g_sceneInteractor.getSelectedBrushes();
        if (!section("Modify"))
            return;

        // Hollow.  No magnitude clamp beyond a sanity bound: the kernel owns the
        // two-quantum floor, and duplicating that rule here would let them drift.
        const char* hollowTip =
            "Replace each selected brush with a shell of wall brushes.\n"
            "Positive thickness hollows inward (the brush becomes the room);\n"
            "negative wraps a shell around it.  Works on any convex brush —\n"
            "a cylinder becomes a tube.  Brushes too small to carry the\n"
            "wall are left alone.";
        const float hollowWidth = px(84.0f);
        rowLabel("Hollow wall", hollowTip);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - hollowWidth - px(4.0f));
        ImGui::DragFloat("##hollow_thick", &tool.hollowThickness, 0.01f, -64.0f, 64.0f, "%.3f");
        if (tool.hollowThickness >  64.0f) tool.hollowThickness =  64.0f;
        if (tool.hollowThickness < -64.0f) tool.hollowThickness = -64.0f;
        ImGui::SetItemTooltip("%s", hollowTip);
        ImGui::SameLine(0.0f, px(4.0f));
        if (ImGui::Button("Hollow", ImVec2(-FLT_MIN, 0.0f)))
            tool.hollowSelected();
        ImGui::SetItemTooltip("%s", hollowTip);

        rowLabel("Subtract");
        if (ImGui::Button("Carve With Selected", ImVec2(-FLT_MIN, 0.0f)))
            tool.carveWithSelected();
        ImGui::SetItemTooltip("Subtract the selected brush from every brush it overlaps.\nThe carver itself is kept — delete it afterwards if unwanted.");

        rowLabel("Convert to");
        const float half = (ImGui::GetContentRegionAvail().x - px(4.0f)) * 0.5f;
        if (ImGui::Button("Mover", ImVec2(half, 0.0f)))
            convertToMover(sel);
        ImGui::SetItemTooltip("Turn the selected brushes into a door/elevator entity.\nDefaults to sliding_door.asc — swap the script for elevator.asc in the property panel.\nUse the Brush Entities list below to revert.");
        ImGui::SameLine(0.0f, px(4.0f));
        if (ImGui::Button("Water", ImVec2(-FLT_MIN, 0.0f)))
            convertToWater(sel);
        ImGui::SetItemTooltip("Turn each selected brush into its own water entity (one pool per brush).\n"
                              "Each brush must be an axis-aligned box: water is judged by its bounding box,\n"
                              "so a wedge or rotated box would swim as the box around it.\n"
                              "NODRAW the sides and bottom of a pool that sits against walls.\n"
                              "Don't move or scale the water entity — Revert, edit the brush, Convert again.\n"
                              "Not undoable with Ctrl+Z; use the Brush Entities list below to revert.");

        if (!s_waterConvertError.empty())
        {
            beginCard("##water_err", kErrorBg);
            note(s_waterConvertError.c_str(), kTextBright);
            const bool dismiss = ImGui::SmallButton("Dismiss##water_err");
            endCard();
            if (dismiss)
                s_waterConvertError.clear();
        }
    }

    // ---- SELECT: brush type ----
    void drawTypeSection(const std::vector<uint32_t>& sel, Brush* primary)
    {
        if (!section("Brush Type"))
            return;

        // Preset tiles: flags + matching tool texture in one undoable click.
        // Active preset highlights (TRIGGER_ONCE modifier ignored for the match).
        const irr::u32 matchFlags = primary->contentFlags & ~CONTENT_TRIGGER_ONCE;
        auto presetGroup = [&](const char* caption, const ToolPreset* presets, int count)
        {
            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Text, kTextMuted);
            ImGui::TextUnformatted(caption);
            ImGui::PopStyleColor();

            const float avail = ImGui::GetContentRegionAvail().x;
            Grid grid(avail >= px(330.0f) ? 3 : (avail >= px(210.0f) ? 2 : 1));
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.0f, 0.5f));
            for (int i = 0; i < count; i++)
            {
                const ToolPreset& preset = presets[i];
                const bool active = (matchFlags == preset.flags);
                grid.next();
                if (active) pushActiveButton();
                // Leading spaces leave room for the colour swatch
                const std::string label = std::string("      ") + preset.label;
                if (ImGui::Button(label.c_str(), ImVec2(grid.cellWidth, 0.0f)) && !active)
                    applyToolPreset(sel, preset.flags, preset.texture);
                if (active) popActiveButton();
                const ImVec2 lo = ImGui::GetItemRectMin();
                const ImVec2 hi = ImGui::GetItemRectMax();
                ImGui::SetItemTooltip("%s", preset.tooltip);
                ImGui::GetWindowDrawList()->AddCircleFilled(
                    ImVec2(lo.x + px(13.0f), (lo.y + hi.y) * 0.5f), px(4.5f), preset.swatch);
            }
            ImGui::PopStyleVar();
        };
        presetGroup("World",    kWorldPresets,  IM_ARRAYSIZE(kWorldPresets));
        presetGroup("Blockers", kClipPresets,   IM_ARRAYSIZE(kClipPresets));
        presetGroup("Volumes",  kVolumePresets, IM_ARRAYSIZE(kVolumePresets));

        if (primary->isToolBrush())
            note("Tool brush: stripped from the game's render mesh");

        // Individual bits for combinations the presets don't cover.
        // These touch flags only — textures stay as they are.
        const bool flagsOpen = ImGui::TreeNode("Combine flags##brush_content");
        ImGui::SetItemTooltip("Raw content flags for combinations the presets don't cover.\nUnlike the presets these leave face textures untouched.");
        if (flagsOpen)
        {
            if (ImGui::BeginTable("##flag_table", 2, ImGuiTableFlags_SizingStretchSame))
            {
                auto flagCheckbox = [&](const char* label, irr::u32 flag)
                {
                    ImGui::TableNextColumn();
                    bool on = (primary->contentFlags & flag) != 0;
                    if (ImGui::Checkbox(label, &on))
                        setContentFlag(sel, flag, on);
                };
                flagCheckbox("Player clip",  CONTENT_CLIP_PLAYER);
                flagCheckbox("Monster clip", CONTENT_CLIP_MONSTER);
                flagCheckbox("Weapon clip",  CONTENT_CLIP_WEAPON);
                flagCheckbox("Trigger",      CONTENT_TRIGGER);
                flagCheckbox("Sky",          CONTENT_SKY);
                flagCheckbox("Ladder",       CONTENT_LADDER);
                flagCheckbox("Fog",          CONTENT_FOG);
                flagCheckbox("Hurt",         CONTENT_HURT);
                flagCheckbox("No air",       CONTENT_NOAIR);
                flagCheckbox("Reverb",       CONTENT_REVERB);
                flagCheckbox("Radiation",    CONTENT_RADIATION);
                ImGui::EndTable();
            }
            ImGui::TreePop();
        }
    }

    // ---- SELECT: settings of the volume types ----
    // Fog, hurt, reverb and radiation values are pure runtime data (the game
    // reads them each frame), so unlike face/geometry edits they never
    // markBrushDirty.
    void drawVolumeSections(const std::vector<uint32_t>& sel, Brush* primary)
    {
        auto primaryOnly = [&](const char* text)
        {
            if (sel.size() > 1)
                note(text, kTextWarn);
        };
        // A runtime value of the primary brush; undo snapshots on drag-grab
        auto value = [&](const char* label, const char* id, float* v, float speed,
                         float lo, float hi, const char* format, const char* tooltip)
        {
            rowLabel(label, tooltip);
            ImGui::DragFloat(id, v, speed, lo, hi, format);
            if (ImGui::IsItemActivated())
                pushSelectedBrushUndo({ primary->id });
            ImGui::SetItemTooltip("%s", tooltip);
        };

        if ((primary->contentFlags & CONTENT_TRIGGER) && section("Trigger"))
        {
            rowLabel("Repeat");
            bool once = (primary->contentFlags & CONTENT_TRIGGER_ONCE) != 0;
            if (ImGui::Checkbox("Fire once", &once))
                setContentFlag(sel, CONTENT_TRIGGER_ONCE, once);
            ImGui::SetItemTooltip("Fire a single time per play session instead of re-arming on exit");

            primaryOnly("Targets edit the primary brush only");

            rowLabel("Signal", "Entities signalled when the player enters the volume.");
            const bool pickingThis = g_sceneInteractor.isLinkPicking()
                && g_sceneInteractor.linkPickField() == LinkPickField::BRUSH_RECEIVER
                && g_sceneInteractor.linkPickBrushId() == primary->id;
            if (pickingThis)
            {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.85f, 0.55f, 0.10f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.95f, 0.65f, 0.15f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.75f, 0.45f, 0.05f, 1.0f));
                if (ImGui::Button("Picking... (Esc)##brush_receiver", ImVec2(-FLT_MIN, 0.0f)))
                    g_sceneInteractor.cancelLinkPick();
                ImGui::PopStyleColor(3);
            }
            else
            {
                if (ImGui::Button("Link...##brush_receiver", ImVec2(-FLT_MIN, 0.0f)))
                    g_sceneInteractor.beginBrushLinkPick(primary->id);
            }
            ImGui::SetItemTooltip("Shift+Click an entity in the viewport (or click it in the hierarchy)\nto add it to this trigger's targets");

            if (primary->receiver.empty() || primary->receiver == "null")
                note("No targets linked yet.");

            // Chip removal is undoable: snapshot the pre-edit state on change
            const std::string receiverBefore = primary->receiver;
            s_drawNameListChips(primary->receiver, "brush_receiver_chips");
            if (primary->receiver != receiverBefore)
            {
                UndoEntry entry;
                BrushSnapshot snap;
                snap.id = primary->id;
                snap.existed = true;
                snap.data = *primary;
                snap.data.receiver = receiverBefore;
                entry.brushes.push_back(std::move(snap));
                g_sceneInteractor.pushUndoEntry(std::move(entry));
            }
        }

        if ((primary->contentFlags & CONTENT_FOG) && section("Fog Zone"))
        {
            primaryOnly("Values edit the primary brush only");

            value("Density", "##fog_density", &primary->fogDensity, 0.001f, 0.0f, 1.0f, "%.3f",
                "Fog thickness while inside the volume (0 = clear).\nSame scale as the scene's fog density.");
            value("Start", "##fog_start", &primary->fogStart, 0.5f, 0.0f, 10000.0f, "%.1f",
                "View distance before fog begins, in world units.");
            rowLabel("Color");
            ImGui::ColorEdit3("##fog_color", &primary->fogColor.r);
            if (ImGui::IsItemActivated())
                pushSelectedBrushUndo({ primary->id });

            if (ImGui::Button("Seed from scene##fog", ImVec2(-FLT_MIN, 0.0f)))
            {
                pushSelectedBrushUndo({ primary->id });
                const SceneDescriptor sd = WorldManager::Get()->getCurrentSceneDescriptor();
                primary->fogDensity = sd.fogDensity;
                primary->fogStart   = sd.fogStart;
                primary->fogColor   = sd.fogColor;
            }
            ImGui::SetItemTooltip("Copy the scene's current fog values into this volume as a starting point.");
        }

        if ((primary->contentFlags & CONTENT_HURT) && section("Hurt Volume"))
        {
            primaryOnly("Values edit the primary brush only");

            value("Damage / sec", "##hurt_dps", &primary->hurtDamagePerSecond, 0.5f, 0.0f, 10000.0f, "%.1f",
                "Health drained per second while the player overlaps this volume.\n"
                "Applied in whole points, so fractional rates tick irregularly.\n"
                "0 disables the volume; overlapping hurt volumes stack.");

            // Default player health is 100 (DamageReceiverComponent::threshold)
            if (primary->hurtDamagePerSecond > 0.0f)
            {
                char text[64];
                snprintf(text, sizeof(text), "~%.1fs to drain 100 health", 100.0f / primary->hurtDamagePerSecond);
                note(text);
            }
        }

        if ((primary->contentFlags & CONTENT_REVERB) && section("Reverb Zone"))
        {
            primaryOnly("Values edit the primary brush only");

            // Presets come from content/sound/reverb/*.rvb. A preset the brush
            // names but that no longer exists is shown flagged rather than
            // silently rewritten; at runtime it plays dry.
            const std::vector<std::string> presets = ReverbPresets::names();
            const bool known = std::find(presets.begin(), presets.end(), primary->reverbPreset) != presets.end();
            const std::string label = known ? primary->reverbPreset : primary->reverbPreset + " (missing)";

            rowLabel("Preset");
            if (ImGui::BeginCombo("##reverb_preset", label.c_str()))
            {
                for (const auto& name : presets)
                {
                    const bool selected = (name == primary->reverbPreset);
                    if (ImGui::Selectable(name.c_str(), selected) && !selected)
                    {
                        pushSelectedBrushUndo({ primary->id });
                        primary->reverbPreset = name;
                    }
                    if (selected)
                        ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("Acoustics while the camera is inside this volume.\n"
                "Presets: content/sound/reverb/*.rvb ('snd_reverb_reload' after editing a file).");

            value("Fade (s)", "##reverb_fade", &primary->reverbFade, 0.05f, 0.0f, 10.0f, "%.2f",
                "Seconds to morph into this preset on entering.\n"
                "Leaving uses the same fade, so the room fades out as gently as it came in.");

            const char* priorityTip =
                "Where reverb volumes overlap, the highest priority wins.\n"
                "On a tie the SMALLER volume wins, so a room nested in a cave needs no priority.";
            rowLabel("Priority", priorityTip);
            ImGui::DragInt("##reverb_priority", &primary->reverbPriority, 0.1f, -100, 100);
            if (ImGui::IsItemActivated())
                pushSelectedBrushUndo({ primary->id });
            ImGui::SetItemTooltip("%s", priorityTip);

            if (ImGui::Button("Reload presets##reverb", ImVec2(-FLT_MIN, 0.0f)))
                ReverbPresets::reload();
        }

        if ((primary->contentFlags & CONTENT_RADIATION) && section("Radiation Zone"))
        {
            primaryOnly("Values edit the primary brush only");

            value("Intensity", "##rad_intensity", &primary->radiationIntensity, 0.01f, 0.0f, 2.0f, "%.2f",
                "Peak strength of the screen effect and Geiger (1 = a radiation_source at point blank).\n"
                "Damage only happens above 0.5, so below that the zone is a warning only.\n"
                "Overlapping radiation volumes take the strongest, they do not stack.");
            value("Falloff depth", "##rad_falloff", &primary->radiationFalloff, 0.05f, 0.0f, 1000.0f, "%.2f",
                "World units inside the surface over which the effect ramps from 0 up to Intensity.\n"
                "0 = hard edge, full strength the moment the player steps in.");
            value("Falloff power", "##rad_power", &primary->radiationFalloffPower, 0.05f, 0.1f, 8.0f, "%.2f",
                "Shape of the ramp: 1 = linear, 2+ = stays faint near the edge and spikes deep inside.");
            value("Damage / sec", "##rad_dps", &primary->radiationDamagePerSecond, 0.5f, 0.0f, 10000.0f, "%.1f",
                "Health drained per second at intensity 1, scaled by the current intensity.\n"
                "0 = a harmless, effect-only zone.");

            if (primary->radiationIntensity <= 0.5f)
                note("Intensity 0.5 or less: Geiger and screen effect only, no damage");
        }
    }

    // ---- FACE ----
    void drawFaceSections(BrushTool& tool)
    {
        const auto& faces = tool.selectedFaces();
        if (faces.empty())
        {
            ImGui::Dummy(ImVec2(0.0f, px(2.0f)));
            note("No face selected. Click one in the viewport to edit its texture and UVs.");
            return;
        }

        Brush* brush = BrushManager::Get()->getBrush(faces[0].brushId);
        if (!brush || faces[0].faceIndex < 0 ||
            faces[0].faceIndex >= static_cast<int>(brush->faces.size()))
            return;
        BrushFace& face = brush->faces[faces[0].faceIndex];

        const std::string badge = std::to_string(faces.size()) + (faces.size() == 1 ? " face" : " faces");
        if (section("Face Texture", badge.c_str()))
            drawFaceTexture(faces, face.materialName);

        // Outside the section: a pick must land even with the section folded up
        if (g_textureBrowserRequestID == "brush_face_material" && g_currentSelectedTexture != "null")
        {
            tool.applyMaterialToSelectedFaces(g_currentSelectedTexture);
            g_currentSelectedTexture = "null";
            g_textureBrowserRequestID.clear();
        }

        // ---- Face UVs ----
        // The primary face's values are the live edit buffer; any change
        // is copied to every selected face (absolute values, matching
        // "Apply Texture..." semantics).  Undo snapshots on drag-grab.
        if (section("Face UVs"))
        {
            bool changed = false;

            const char* offsetTip = "Slide the texture across the face (U/V, world units).\nApplies to every selected face.";
            rowLabel("Offset", offsetTip);
            changed |= ImGui::DragFloat2("##face_shift", &face.shiftU, 0.05f);
            if (ImGui::IsItemActivated())
                pushSelectedFaceUndo(faces);
            ImGui::SetItemTooltip("%s", offsetTip);

            const char* tileTip = "World units per texture repeat - larger values stretch the texture.\nApplies to every selected face.";
            rowLabel("Tile size", tileTip);
            changed |= ImGui::DragFloat2("##face_scale", &face.scaleU, 0.05f, 0.05f, 64.0f);
            if (ImGui::IsItemActivated())
                pushSelectedFaceUndo(faces);
            ImGui::SetItemTooltip("%s", tileTip);

            if (ImGui::Button("Reset UVs##face", ImVec2(-FLT_MIN, 0.0f)))
            {
                pushSelectedFaceUndo(faces);
                face.shiftU = 0.0f; face.shiftV = 0.0f;
                face.scaleU = 4.0f; face.scaleV = 4.0f;
                changed = true;
            }
            ImGui::SetItemTooltip("Back to the defaults (offset 0/0, tile size 4/4) on all selected faces.");

            if (face.scaleU < 0.05f) face.scaleU = 0.05f;
            if (face.scaleV < 0.05f) face.scaleV = 0.05f;

            if (changed)
            {
                const float shiftU = face.shiftU, shiftV = face.shiftV;
                const float scaleU = face.scaleU, scaleV = face.scaleV;
                forEachSelectedFace(faces, [&](BrushFace& f)
                {
                    f.shiftU = shiftU; f.shiftV = shiftV;
                    f.scaleU = scaleU; f.scaleV = scaleV;
                });
            }
        }

        if (section("Face Rendering"))
        {
            bool nodraw = (face.flags & FACE_NODRAW) != 0;
            if (ImGui::Checkbox("No draw (collision only)", &nodraw))
            {
                pushSelectedFaceUndo(faces);
                forEachSelectedFace(faces, [&](BrushFace& f)
                {
                    f.flags = static_cast<irr::u8>(nodraw ? (f.flags | FACE_NODRAW)
                                                          : (f.flags & ~FACE_NODRAW));
                });
            }
            ImGui::SetItemTooltip("Skip these faces in the render mesh; they still block movement.\nApplies to every selected face.");
        }
    }

    // ---- Brush entities (movers and water) ----
    void drawBrushEntitiesSection()
    {
        const auto moverGroups = BrushManager::Get()->getMoverGroups();
        if (moverGroups.empty())
            return;
        if (!section("Brush Entities", std::to_string(moverGroups.size()).c_str()))
            return;

        const float revertWidth = ImGui::CalcTextSize("Revert").x + ImGui::GetStyle().FramePadding.x * 2.0f;
        if (!ImGui::BeginTable("##brush_entities", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_PadOuterX))
            return;
        ImGui::TableSetupColumn("name",   ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("revert", ImGuiTableColumnFlags_WidthFixed, revertWidth);
        for (const auto& group : moverGroups)
        {
            const bool water = isWaterGroup(group.first);
            ImGui::PushID(group.first.c_str());
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(group.first.c_str());
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, kTextMuted);
            ImGui::Text("%s, %d brush%s", water ? "Water" : "Mover", group.second, group.second == 1 ? "" : "es");
            ImGui::PopStyleColor();

            ImGui::TableNextColumn();
            if (ImGui::Button("Revert"))
                revertBrushEntity(group.first);
            ImGui::SetItemTooltip("%s", water
                ? "Delete the water entity and return its brush to the world.\n"
                  "Its water settings come back on the next Convert to Water of that brush\n"
                  "(this editor session only)."
                : "Delete the mover entity and return its brushes to the world");
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    // ---- World chunk size: rarely touched, so folded up by default ----
    void drawChunkSection()
    {
        if (!section("World Chunks", nullptr, false))
            return;

        // Edit buffer for Apply; follows the manager when another scene loads
        static float s_cellSize  = 0.0f;
        static float s_knownSize = 0.0f;
        if (s_knownSize != BrushManager::Get()->cellSize())
            s_cellSize = s_knownSize = BrushManager::Get()->cellSize();

        const char* cellTip = "Edge length of the world cells brushes are batched into for rendering.\nSmaller cells = faster edits/finer rebuilds, larger cells = fewer draw calls.\nTakes effect on Apply (rebuilds all chunks).";
        const float applyWidth = px(84.0f);
        rowLabel("Cell size", cellTip);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - applyWidth - px(4.0f));
        ImGui::DragFloat("##brush_cell", &s_cellSize, 0.1f, 1.0f, 10000.0f, "%.1f");
        ImGui::SetItemTooltip("%s", cellTip);
        ImGui::SameLine(0.0f, px(4.0f));
        const bool pending = (s_cellSize != s_knownSize);
        if (pending) pushActiveButton();
        if (ImGui::Button("Apply##brush_cell", ImVec2(-FLT_MIN, 0.0f)))
        {
            if (s_cellSize < 1.0f) s_cellSize = 1.0f;
            BrushManager::Get()->setCellSize(s_cellSize);
        }
        if (pending) popActiveButton();
    }
}

void EditorInterface::draw_window_brush_editor()
{
    if (!m_windowData.draw_window_brush_editor)
        return;
    if (!BrushManager::Get())
        return;

    BrushTool& tool = g_sceneInteractor.getBrushTool();

    if (!ImGui::Begin("Brush Editor", &m_windowData.draw_window_brush_editor))
    {
        ImGui::End();
        return;
    }

    const ScopedClickToType clickToType;

    // Polled in every mode: the browser can stay open across a tool change
    if (g_textureBrowserRequestID == "brush_default_material" && g_currentSelectedTexture != "null")
    {
        tool.defaultMaterial = g_currentSelectedTexture;
        g_currentSelectedTexture = "null";
        g_textureBrowserRequestID.clear();
    }

    drawToolPalette(tool);
    drawToolHints(tool.mode());
    drawStatusRow();

    // Only what the active tool uses
    switch (tool.mode())
    {
    case BrushToolMode::OFF:
    {
        drawSelectionTitle();
        const auto& sel = g_sceneInteractor.getSelectedBrushes();
        if (!sel.empty())
            drawModifySection(tool);

        // Looked up after Modify: carve, hollow and the conversions change both
        // the selection and the brush storage
        Brush* primary = sel.empty() ? nullptr : BrushManager::Get()->getBrush(sel[0]);
        if (primary)
        {
            drawTypeSection(sel, primary);
            drawVolumeSections(sel, primary);
        }
        break;
    }
    case BrushToolMode::CREATE:
        drawShapeSection(tool);
        if (section("Material"))
            drawCurrentMaterial(tool);
        break;
    case BrushToolMode::FACE:
        drawFaceSections(tool);
        break;
    case BrushToolMode::VERTEX:
        ImGui::Dummy(ImVec2(0.0f, px(2.0f)));
        note("Drags that would make an invalid (non-convex) shape turn red and revert.");
        break;
    case BrushToolMode::CLIP:
        drawClipSection(tool);
        break;
    case BrushToolMode::PAINT:
        if (section("Material"))
        {
            drawCurrentMaterial(tool);
            if (tool.defaultMaterial.empty())
                note("Pick a material, or Ctrl+Click a face to sample one.", kTextWarn);
        }
        break;
    case BrushToolMode::STAMP:
        drawCutoutSection(tool);
        break;
    case BrushToolMode::SCULPT:
        drawSculptSection(tool);
        break;
    }

    drawBrushEntitiesSection();
    drawChunkSection();

    ImGui::End();
}
