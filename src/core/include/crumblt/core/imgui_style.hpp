#pragma once

// Shared Crumblt ImGui theme ("V1 revival" look, matching web/public/styles/global.css).
// Flat near-black panels, thin seams, one red accent. Deliberately NO blue:
// the stock StyleColorsDark blue title bars/checks are what made Studio look
// like generic ImGui. Applied right after ImGui::StyleColorsDark() in both
// the client and Studio; the header must be included after imgui.h.
#include "imgui.h"

#include <cstdint>

namespace crumblt::ui_theme {
namespace detail {
inline ImVec4 rgb(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a);
}
} // namespace detail

inline void apply_v1_dark_style() {
    using namespace detail;
    ImGuiStyle& s = ImGui::GetStyle();

    // Palette (kept in sync with the website CSS custom properties).
    const ImVec4 bg_deep    = rgb(12, 12, 14);     // --bg-deep
    const ImVec4 bg         = rgb(20, 20, 22);     // --bg (window bg)
    const ImVec4 panel      = rgb(30, 30, 34);     // --panel (title/header)
    const ImVec4 panel_2    = rgb(38, 38, 43);     // --panel-2 (hover)
    const ImVec4 raise      = rgb(46, 46, 52);     // inputs / buttons hover-ish
    const ImVec4 border     = rgb(51, 51, 58);     // --border (seams)
    const ImVec4 text       = rgb(242, 242, 244);  // --text
    const ImVec4 text_dim   = rgb(185, 185, 194);  // --text-dim
    const ImVec4 text_faint = rgb(138, 138, 148);  // --text-faint
    const ImVec4 red        = rgb(230, 57, 70);    // --red
    const ImVec4 red_dark   = rgb(193, 18, 31);    // --red-dark
    const ImVec4 red_soft   = rgb(230, 57, 70, 0.16f);

    s.WindowPadding        = ImVec2(8.0f, 8.0f);
    s.FramePadding         = ImVec2(6.0f, 3.0f);
    s.CellPadding          = ImVec2(6.0f, 2.0f);
    s.ItemSpacing          = ImVec2(8.0f, 4.0f);
    s.ItemInnerSpacing     = ImVec2(4.0f, 4.0f);
    s.TouchExtraPadding    = ImVec2(0.0f, 0.0f);
    s.IndentSpacing        = 18.0f;
    s.ScrollbarSize        = 12.0f;
    s.GrabMinSize          = 10.0f;

    s.WindowRounding     = 2.0f;
    s.ChildRounding      = 2.0f;
    s.FrameRounding      = 2.0f;
    s.PopupRounding      = 2.0f;
    s.ScrollbarRounding  = 2.0f;
    s.GrabRounding       = 2.0f;
    s.TabRounding        = 2.0f;

    s.WindowBorderSize   = 1.0f;
    s.ChildBorderSize    = 1.0f;
    s.PopupBorderSize    = 1.0f;
    s.FrameBorderSize    = 0.0f;
    s.TabBorderSize      = 0.0f;
    s.DockingSeparatorSize = 1.0f; // thin seams: panels mesh into one surface

    ImVec4* c = s.Colors;
    c[ImGuiCol_Text]                 = text;
    c[ImGuiCol_TextDisabled]         = text_faint;
    c[ImGuiCol_WindowBg]             = bg;
    c[ImGuiCol_ChildBg]              = bg_deep;
    c[ImGuiCol_PopupBg]              = panel;
    c[ImGuiCol_Border]               = border;
    c[ImGuiCol_BorderShadow]         = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_FrameBg]              = bg_deep;
    c[ImGuiCol_FrameBgHovered]       = panel_2;
    c[ImGuiCol_FrameBgActive]        = panel_2;
    c[ImGuiCol_TitleBg]              = panel;
    c[ImGuiCol_TitleBgActive]        = panel;
    c[ImGuiCol_TitleBgCollapsed]     = bg_deep;
    c[ImGuiCol_MenuBarBg]            = bg_deep;
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_ScrollbarGrab]        = panel_2;
    c[ImGuiCol_ScrollbarGrabHovered] = raise;
    c[ImGuiCol_ScrollbarGrabActive]  = raise;
    c[ImGuiCol_CheckMark]            = red;
    c[ImGuiCol_SliderGrab]           = panel_2;
    c[ImGuiCol_SliderGrabActive]     = red;
    c[ImGuiCol_Button]               = panel_2;
    c[ImGuiCol_ButtonHovered]        = raise;
    c[ImGuiCol_ButtonActive]         = red_dark;
    c[ImGuiCol_Header]               = panel;
    c[ImGuiCol_HeaderHovered]        = panel_2;
    c[ImGuiCol_HeaderActive]         = raise;
    c[ImGuiCol_Separator]            = border;
    c[ImGuiCol_SeparatorHovered]     = text_faint;
    c[ImGuiCol_SeparatorActive]      = red;
    c[ImGuiCol_ResizeGrip]           = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_ResizeGripHovered]    = panel_2;
    c[ImGuiCol_ResizeGripActive]     = raise;
    c[ImGuiCol_Tab]                  = panel;
    c[ImGuiCol_TabHovered]           = panel_2;
    c[ImGuiCol_TabSelected]          = panel_2;
    c[ImGuiCol_TabSelectedOverline]  = red;
    c[ImGuiCol_TabDimmed]            = bg_deep;
    c[ImGuiCol_TabDimmedSelected]    = panel;
    c[ImGuiCol_TabDimmedSelectedOverline] = border;
    c[ImGuiCol_DockingPreview]       = red_soft;
    c[ImGuiCol_DockingEmptyBg]       = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_PlotLines]            = text_dim;
    c[ImGuiCol_PlotLinesHovered]     = red;
    c[ImGuiCol_PlotHistogram]        = text_dim;
    c[ImGuiCol_PlotHistogramHovered] = red;
    c[ImGuiCol_TableHeaderBg]        = panel;
    c[ImGuiCol_TableBorderStrong]    = border;
    c[ImGuiCol_TableBorderLight]     = bg_deep;
    c[ImGuiCol_TableRowBg]           = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    c[ImGuiCol_TableRowBgAlt]        = ImVec4(1.0f, 1.0f, 1.0f, 0.03f);
    c[ImGuiCol_TextSelectedBg]       = red_soft;
    c[ImGuiCol_DragDropTarget]       = red;
    c[ImGuiCol_NavWindowingHighlight] = text;
    c[ImGuiCol_NavWindowingDimBg]    = ImVec4(0.0f, 0.0f, 0.0f, 0.35f);
    c[ImGuiCol_ModalWindowDimBg]     = ImVec4(0.0f, 0.0f, 0.0f, 0.35f);
}
} // namespace crumblt::ui_theme
