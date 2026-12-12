#pragma once

#include "imgui.h"

namespace gdia::overlay::panelStyle {

inline constexpr ImU32 window = IM_COL32(14, 16, 18, 248);
inline constexpr ImU32 pane = IM_COL32(19, 22, 27, 255);
inline constexpr ImU32 card = IM_COL32(27, 31, 38, 255);
inline constexpr ImU32 ink = IM_COL32(232, 228, 220, 255);
inline constexpr ImU32 dim = IM_COL32(156, 157, 162, 255);
inline constexpr ImU32 gold = IM_COL32(158, 135, 77, 255);
inline constexpr ImU32 goldHot = IM_COL32(202, 174, 109, 255);
inline constexpr ImU32 danger = IM_COL32(224, 149, 130, 255);
inline constexpr ImU32 edge = IM_COL32(255, 255, 255, 17);

inline ImVec4 color(ImU32 rgba) { return ImGui::ColorConvertU32ToFloat4(rgba); }

inline void apply() {
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    auto* colors = style.Colors;
    colors[ImGuiCol_Text] = color(ink);
    colors[ImGuiCol_TextDisabled] = color(dim);
    colors[ImGuiCol_WindowBg] = color(window);
    colors[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_PopupBg] = color(IM_COL32(18, 20, 23, 253));
    colors[ImGuiCol_Border] = color(gold);
    colors[ImGuiCol_FrameBg] = color(IM_COL32(22, 24, 28, 255));
    colors[ImGuiCol_FrameBgHovered] = color(IM_COL32(28, 31, 36, 255));
    colors[ImGuiCol_FrameBgActive] = color(IM_COL32(34, 37, 42, 255));
    colors[ImGuiCol_TitleBg] = color(window);
    colors[ImGuiCol_TitleBgActive] = color(IM_COL32(18, 20, 23, 253));
    colors[ImGuiCol_TitleBgCollapsed] = color(window);
    colors[ImGuiCol_Button] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_ButtonHovered] = color(IM_COL32(255, 255, 255, 26));
    colors[ImGuiCol_ButtonActive] = color(IM_COL32(255, 255, 255, 36));
    colors[ImGuiCol_Header] = color(IM_COL32(255, 255, 255, 14));
    colors[ImGuiCol_HeaderHovered] = colors[ImGuiCol_ButtonHovered];
    colors[ImGuiCol_HeaderActive] = colors[ImGuiCol_ButtonActive];
    colors[ImGuiCol_CheckMark] = color(ink);
    colors[ImGuiCol_SliderGrab] = color(gold);
    colors[ImGuiCol_SliderGrabActive] = color(goldHot);
    colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_ScrollbarGrab] = color(IM_COL32(255, 255, 255, 33));
    colors[ImGuiCol_ScrollbarGrabHovered] = color(IM_COL32(255, 255, 255, 56));
    colors[ImGuiCol_ScrollbarGrabActive] = color(IM_COL32(255, 255, 255, 77));
    colors[ImGuiCol_Separator] = color(IM_COL32(255, 255, 255, 26));
    colors[ImGuiCol_SeparatorHovered] = color(gold);
    colors[ImGuiCol_SeparatorActive] = color(goldHot);
    colors[ImGuiCol_ResizeGrip] = color(IM_COL32(158, 135, 77, 90));
    colors[ImGuiCol_ResizeGripHovered] = color(gold);
    colors[ImGuiCol_ResizeGripActive] = color(goldHot);
    colors[ImGuiCol_NavHighlight] = color(goldHot);
    colors[ImGuiCol_PlotHistogram] = color(gold);
    colors[ImGuiCol_TableRowBgAlt] = color(IM_COL32(255, 255, 255, 6));
    colors[ImGuiCol_TableHeaderBg] = color(card);
    colors[ImGuiCol_TableBorderStrong] = color(IM_COL32(255, 255, 255, 36));
    colors[ImGuiCol_TableBorderLight] = color(edge);
    style.WindowRounding = 10.0f;
    style.ChildRounding = 10.0f;
    style.FrameRounding = 7.0f;
    style.PopupRounding = 8.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding = 6.0f;
    style.WindowPadding = ImVec2(14, 12);
    style.FramePadding = ImVec2(9, 5);
    style.ItemSpacing = ImVec2(8, 6);
    style.ItemInnerSpacing = ImVec2(6, 4);
    style.WindowBorderSize = 1.0f;
    style.ChildBorderSize = 1.0f;
    style.FrameBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.ScrollbarSize = 10.0f;
}

}  // namespace gdia::overlay::panelStyle
