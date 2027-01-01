#pragma once
// 面板纯 ImGui 基础控件与底部输入法候选栏（零 Win32、零 D3D11、零 game/platform 头）。

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

#include "imgui.h"

#include "core/item.h"
#include "core/text.h"
#include "ui/panel_host.h"
#include "ui/panel_style.h"

namespace gdia {
namespace overlay {

inline bool isCrossModItem(const ItemRecord& item, const PanelWorldView& world) {
    return world.activeModKnown && !sameModName(item.mod, world.activeMod);
}

inline std::string modDisplayLabel(std::string_view raw) {
    const std::string norm = normalizeModName(raw);
    return norm.empty() ? "原版" : norm;
}

inline void surfaceEdges(ImDrawList* draw, ImVec2 min, ImVec2 max) {
    if (max.x - min.x < 24 || max.y - min.y < 6) return;
    draw->AddLine(ImVec2(min.x + 10, min.y + 2.5f), ImVec2(max.x - 10, min.y + 2.5f),
                  ImGui::GetColorU32(IM_COL32(255, 255, 255, 27)));
    draw->AddLine(ImVec2(min.x + 10, max.y - 2.5f), ImVec2(max.x - 10, max.y - 2.5f),
                  ImGui::GetColorU32(IM_COL32(0, 0, 0, 85)));
}

inline bool beginSurface(const char* id, ImVec2 size, ImU32 background = panelStyle::pane,
                         ImU32 border = panelStyle::edge, ImGuiChildFlags childFlags = 0) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, panelStyle::color(background));
    ImGui::PushStyleColor(ImGuiCol_Border, panelStyle::color(border));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    const bool visible = ImGui::BeginChild(id, size, childFlags | ImGuiChildFlags_Border,
                                           ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    if (visible) {
        const ImVec2 min = ImGui::GetWindowPos();
        const ImVec2 sizeNow = ImGui::GetWindowSize();
        surfaceEdges(ImGui::GetWindowDrawList(), min, ImVec2(min.x + sizeNow.x, min.y + sizeNow.y));
    }
    return visible;
}

inline void paneHeader(const char* title, const std::string& summary = {}) {
    const float width = ImGui::GetContentRegionAvail().x;
    const float summaryWidth = ImGui::CalcTextSize(summary.c_str()).x;
    const float right = ImGui::GetCursorPosX() + width - summaryWidth;
    ImGui::TextUnformatted(title);
    if (summaryWidth > 0) {
        if (right > ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + 12.0f) ImGui::SameLine(right);
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "%s", summary.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::Separator();
}

inline bool primaryButton(const char* label) {
    ImGui::PushStyleColor(ImGuiCol_Button, panelStyle::color(panelStyle::ink));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, panelStyle::color(IM_COL32(251, 247, 239, 255)));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, panelStyle::color(IM_COL32(211, 206, 196, 255)));
    ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::window));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    const bool clicked = ImGui::Button(label);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    return clicked;
}

inline bool textButton(const char* label, ImU32 tint) {
    ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(tint));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    const bool clicked = ImGui::Button(label);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    return clicked;
}

inline ImVec4 spanColor(const text::Color* color, const ImVec4& base) {
    return color ? ImVec4(color->r, color->g, color->b, base.w) : base;
}

inline ImVec4 colorForClass(const IPanelHost& host, uint32_t cls) {
    const auto* color = host.textStyleColor(cls);
    return color ? ImVec4(color->r, color->g, color->b, color->a) : ImGui::GetStyleColorVec4(ImGuiCol_Text);
}

inline void drawGameText(const std::string& raw, const ImVec4& base, float wrapWidth = 0.0f) {
    if (raw.find_first_of("^&{}\r\n") == std::string::npos) {
        ImGui::PushStyleColor(ImGuiCol_Text, base);
        if (wrapWidth > 0.0f) ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrapWidth);
        ImGui::TextWrapped("%s", raw.c_str());
        if (wrapWidth > 0.0f) ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        return;
    }

    // 多段色码文本按可用宽度逐 UTF-8 字符自动折行，避免彩虹词条/长装备名在对比列或窄卡片右侧裁切
    const float maxWidth = wrapWidth > 0.0f ? wrapWidth : std::max(40.0f, ImGui::GetContentRegionAvail().x);
    text::GameText gameText(raw);
    float curX = 0.0f;
    bool startOfLine = true;
    auto utf8Step = [](const char* p, const char* end) -> size_t {
        const unsigned char c = static_cast<unsigned char>(*p);
        size_t n = 1;
        if ((c & 0xE0) == 0xC0) n = 2;
        else if ((c & 0xF0) == 0xE0) n = 3;
        else if ((c & 0xF8) == 0xF0) n = 4;
        return std::min(n, static_cast<size_t>(end - p));
    };
    while (const auto span = gameText.next()) {
        if (span.text == "\n") {
            if (startOfLine) ImGui::NewLine();
            startOfLine = true;
            curX = 0.0f;
            continue;
        }
        const ImVec4 col = spanColor(span.color, base);
        const char* p = span.text.data();
        const char* end = p + span.text.size();
        while (p < end) {
            const float avail = startOfLine ? maxWidth : std::max(0.0f, maxWidth - curX);
            const char* chunkEnd = p;
            float chunkW = 0.0f;
            while (chunkEnd < end) {
                const size_t step = utf8Step(chunkEnd, end);
                const float cw = ImGui::CalcTextSize(chunkEnd, chunkEnd + step).x;
                if (chunkEnd > p && chunkW + cw > avail) break;
                if (chunkEnd == p && !startOfLine && cw > avail) break;
                chunkEnd += step;
                chunkW += cw;
            }
            if (chunkEnd == p) {
                // 当前行放不下一个字符，折到下一行再画
                startOfLine = true;
                curX = 0.0f;
                continue;
            }
            if (!startOfLine) ImGui::SameLine(0.0f, 0.0f);
            ImGui::PushStyleColor(ImGuiCol_Text, col);
            ImGui::TextUnformatted(p, chunkEnd);
            ImGui::PopStyleColor();
            curX += chunkW;
            startOfLine = false;
            p = chunkEnd;
            if (p < end) {
                startOfLine = true;
                curX = 0.0f;
            }
        }
    }
    if (startOfLine) ImGui::NewLine();
}

// Selectable 保留整行点击和高亮，名称由绘制列表覆盖到原位置。
inline void drawListText(const std::string& raw, const ImVec4& base, ImVec2 pos) {
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const float startX = pos.x;
    text::GameText gameText(raw);
    while (const auto span = gameText.next()) {
        if (span.text == "\n") {
            pos.x = startX;
            pos.y += ImGui::GetTextLineHeight();
            continue;
        }
        const char* begin = span.text.data();
        const char* end = begin + span.text.size();
        drawList->AddText(pos, ImGui::GetColorU32(spanColor(span.color, base)), begin, end);
        pos.x += ImGui::CalcTextSize(begin, end).x;
    }
}

inline float twoDetailColumnsWidth() {
    return std::max(590.0f, ImGui::GetFontSize() * 24.0f);
}

inline float paneListWidth(float available, int split) {
    const float content = std::max(1.0f, available - 12.0f - ImGui::GetStyle().ItemSpacing.x * 2);
    const float lower = std::min(220.0f, content * 0.40f);
    const float upper = content - std::min(280.0f, content * 0.45f);
    return std::clamp(content * split / 1000.0f, lower, upper);
}

inline void drawPaneSplitter(const char* id, float available, float height, int initial, int& split) {
    ImGui::SameLine();
    ImGui::InvisibleButton(id, ImVec2(12.0f, std::max(1.0f, height)));
    if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
        const auto a = ImGui::GetItemRectMin();
        const auto b = ImGui::GetItemRectMax();
        const float x = (a.x + b.x) * 0.5f;
        const float mid = (a.y + b.y) * 0.5f;
        const float half = std::min(25.0f, (b.y - a.y) * 0.4f);
        ImGui::GetWindowDrawList()->AddLine(ImVec2(x, mid - half), ImVec2(x, mid + half),
                                            ImGui::GetColorU32(ImGuiCol_SeparatorHovered), 2.0f);
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
        split = initial;
    } else if (ImGui::IsItemActive() && available > 0) {
        const float content = std::max(1.0f, available - 12.0f - ImGui::GetStyle().ItemSpacing.x * 2);
        const int current = static_cast<int>(1000.0f * paneListWidth(available, split) / content);
        split = std::clamp(current + static_cast<int>(ImGui::GetIO().MouseDelta.x * 1000.0f / content), 150, 800);
    }
    ImGui::SameLine();
}

inline void drawReturnButton(IPanelHost& host, const PanelWorldView& world, const ItemRecord& item,
                             bool blocked, bool afterPin = false, bool refreshing = false) {
    const bool queued = item.returnState == ReturnState::Queued;
    const bool returned = item.returnState == ReturnState::Returned;
    const bool requested = queued || returned;
    const bool stacked = item.stackSize > 1;
    const bool crossMod = isCrossModItem(item, world);
    const char* label = queued ? "待入仓" : returned ? "已取回" : stacked ? "无法取回" : crossMod ? "跨 Mod" : "取回";
    if (afterPin) {
        const float width = ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f;
        const float availRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        if (ImGui::GetItemRectMax().x + 12.0f + width <= availRight) ImGui::SameLine(0.0f, 12.0f);
    }
    ImGui::BeginDisabled(blocked || refreshing || requested || stacked || crossMod);
    if (primaryButton(label)) host.requestInsert(item.id);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (queued)
            ImGui::SetTooltip("已排队等待入仓：关闭盒子后打开共享仓库，装备将自动放入倒数第二页（仅一页时放入该页）。");
        else if (returned)
            ImGui::SetTooltip("已完成取回。");
        else if (stacked)
            ImGui::SetTooltip("旧记录包含多件堆叠装备，暂不支持整叠取回，已保留原记录。");
        else if (crossMod)
            ImGui::SetTooltip("该装备来自「%s」，当前世界为「%s」，请切换回对应世界后再取回。",
                              modDisplayLabel(item.mod).c_str(), modDisplayLabel(world.activeMod).c_str());
        else if (refreshing)
            ImGui::SetTooltip("正在刷新装备属性缓存，请等待完成后再取回。");
        else if (blocked)
            ImGui::SetTooltip("存档当前处于只读保护状态，请先查看顶部提示处理后再取回。");
    }
}

inline bool drawGridTile(IPanelHost& host, const ItemRecord& item, const DescQueryRow& row, bool selected,
                         ImVec2 size, size_t groupSize = 1) {
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0, 0, 0, 0));
    const bool click = ImGui::Selectable("##tile", selected, 0, size);
    ImGui::PopStyleColor(3);
    if (!ImGui::IsItemVisible() || size.x < 16.0f) return click;
    const bool hovered = ImGui::IsItemHovered();
    const float lift = hovered && !selected ? 1.0f : 0.0f;
    const ImVec2 min(origin.x, origin.y - lift);
    const ImVec2 max(min.x + size.x, min.y + size.y);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(min, max, ImGui::GetColorU32(panelStyle::card), 8.0f);
    surfaceEdges(draw, min, max);
    draw->AddRect(min, max, ImGui::GetColorU32(colorForClass(host, row.rarityClass)), 8.0f, 0,
                  selected ? 3.0f : hovered || ImGui::IsItemFocused() ? 2.0f : 1.0f);
    draw->PushClipRect(ImVec2(min.x + 3, min.y + 3), ImVec2(max.x - 3, max.y - 3), true);
    uint32_t width = 0, height = 0;
    if (const uintptr_t image = host.itemIconTexture(item, &width, &height); image && width && height) {
        const float scale = std::min((max.x - min.x - 14.0f) / width, (max.y - min.y - 14.0f) / height);
        const ImVec2 iconSize(width * scale, height * scale);
        const ImVec2 a((min.x + max.x - iconSize.x) / 2, (min.y + max.y - iconSize.y) / 2);
        draw->AddImage(reinterpret_cast<ImTextureID>(image), a, ImVec2(a.x + iconSize.x, a.y + iconSize.y));
    } else {
        char level[24];
        std::snprintf(level, sizeof(level), "Lv%u", row.level);
        draw->AddText(ImVec2(min.x + 8.0f, max.y - ImGui::GetTextLineHeight() - 8.0f),
                      ImGui::GetColorU32(ImGuiCol_Text), level);
    }
    if (groupSize > 1) {
        char count[24];
        std::snprintf(count, sizeof(count), "x%zu", groupSize);
        const ImVec2 badgeSz = ImGui::CalcTextSize(count);
        const float left = max.x - badgeSz.x - 8.0f;
        draw->AddRectFilled(ImVec2(left - 4, min.y + 2), ImVec2(max.x - 4, min.y + badgeSz.y + 6),
                            ImGui::GetColorU32(panelStyle::card), 4.0f);
        draw->AddText(ImVec2(left, min.y + 3.0f), ImGui::GetColorU32(panelStyle::ink), count);
    }
    draw->PopClipRect();
    if (hovered && ImGui::BeginTooltip()) {
        // 提示框按内容自动定宽，首帧可用宽度接近零。普通和彩色名称都按屏幕和字号限制换行。
        const auto& style = ImGui::GetStyle();
        const float margin = style.WindowPadding.x + style.DisplaySafeAreaPadding.x;
        const float available = ImGui::GetMainViewport()->WorkSize.x - 2.0f * margin;
        const float wrapWidth = std::clamp(available, 1.0f, ImGui::GetFontSize() * 22.0f);
        drawGameText(row.name, colorForClass(host, row.rarityClass), wrapWidth);
        ImGui::EndTooltip();
    }
    return click;
}

enum class ToolbarIcon { Sort, List, Grid, Settings, Close };

inline bool toolbarIcon(ToolbarIcon icon, const char* id, const char* hint, bool active = false, ImU32 dot = 0) {
    const float size = ImGui::GetFrameHeight();
    ImGui::PushStyleColor(ImGuiCol_Border, panelStyle::color(active ? panelStyle::goldHot : panelStyle::edge));
    const bool clicked = ImGui::Button(id, ImVec2(size, size));
    ImGui::PopStyleColor();
    if (!ImGui::IsItemVisible()) return clicked;
    const ImVec2 rect = ImGui::GetItemRectMin();
    const ImVec2 center(rect.x + size * 0.5f, rect.y + size * 0.5f);
    const float scale = size / 32.0f;
    const auto point = [&](float x, float y) { return ImVec2(center.x + x * scale, center.y + y * scale); };
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImU32 tint = ImGui::GetColorU32(active ? panelStyle::goldHot : panelStyle::ink);
    const auto line = [&](float x, float y, float endX, float endY) {
        draw->AddLine(point(x, y), point(endX, endY), tint, 1.4f * scale);
    };
    switch (icon) {
    case ToolbarIcon::Sort:
    case ToolbarIcon::List:
        for (int i = 0; i < 3; ++i)
            line(-7, -5 + 5 * i, icon == ToolbarIcon::Sort ? 7 - 4 * i : 7, -5 + 5 * i);
        break;
    case ToolbarIcon::Grid:
        for (float x : {-7.0f, 1.0f})
            for (float y : {-7.0f, 1.0f}) draw->AddRectFilled(point(x, y), point(x + 6, y + 6), tint, 1.0f);
        break;
    case ToolbarIcon::Settings:
        draw->AddCircle(center, 4.6f * scale, tint, 0, 1.3f * scale);
        draw->AddCircle(center, 1.4f * scale, tint, 0, 1.0f * scale);
        for (int i = 0; i < 6; ++i) {
            const float angle = i * 1.04719755f;
            const float x = std::cos(angle), y = std::sin(angle);
            line(5 * x, 5 * y, 7 * x, 7 * y);
        }
        break;
    case ToolbarIcon::Close:
        line(-6, -6, 6, 6);
        line(6, -6, -6, 6);
        break;
    }
    if (dot) draw->AddCircleFilled(point(11, 11), 2.0f * scale, ImGui::GetColorU32(dot));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) ImGui::SetTooltip("%s", hint);
    return clicked;
}

inline float imeBarHeight() {
    const ImGuiStyle& style = ImGui::GetStyle();
    return ImGui::GetTextLineHeight() + style.WindowPadding.y * 2.0f + 4.0f;
}

// 底部输入法候选/状态栏（纯 ImGui 视图，零 Win32/IMM32 依赖）
inline void drawImeBar(float height, const ImeBarView& view, const char* buildCommit) {
    const char* commit = (buildCommit && buildCommit[0]) ? buildCommit : "unknown";
    char commitBuf[48] = {};
    std::snprintf(commitBuf, sizeof(commitBuf), "版本 %s", commit);
    const float commitW = ImGui::CalcTextSize(commitBuf).x;

    // 组合串/候选词自绘条：在独占全屏和窗口化下都由面板统一绘制（文案中性，适配拼音/五笔/仓颉等）
    if (!view.composition.empty() || !view.candidates.empty()) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, panelStyle::color(panelStyle::card));
        ImGui::BeginChild("ime", ImVec2(0.0f, height), true,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        const ImVec2 winPos = ImGui::GetWindowPos();
        const float leftStartX = ImGui::GetCursorPosX();
        const float contentRightX = leftStartX + ImGui::GetContentRegionAvail().x;
        const float commitX = std::max(leftStartX, contentRightX - commitW);
        const float textY = ImGui::GetCursorPosY();
        const float clipRight = winPos.x + std::max(leftStartX, commitX - 12.0f);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(ImVec2(winPos.x, winPos.y), ImVec2(clipRight, winPos.y + height), true);
        if (!view.composition.empty()) {
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "输入中：%s", view.composition.c_str());
            if (!view.candidates.empty()) ImGui::SameLine(0.0f, 16.0f);
        }
        for (size_t i = 0; i < view.candidates.size(); ++i) {
            if (i) ImGui::SameLine(0.0f, 16.0f);
            if (static_cast<int>(i) == view.selectedCandidate) {
                ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.5f, 1.0f), "%d.%s", static_cast<int>(i) + 1,
                                   view.candidates[i].c_str());
            } else {
                ImGui::Text("%d.%s", static_cast<int>(i) + 1, view.candidates[i].c_str());
            }
        }
        dl->PopClipRect();
        if (contentRightX - leftStartX >= commitW) {
            ImGui::SetCursorPos(ImVec2(commitX, textY));
            ImGui::TextDisabled("%s", commitBuf);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("当前编译版本（Git Commit）：%s", commit);
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }

    ImGui::BeginChild("ime_idle", ImVec2(0.0f, height), false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const float padY = std::max(0.0f, (height - ImGui::GetTextLineHeight()) * 0.5f);
    const ImVec2 winPos = ImGui::GetWindowPos();
    const float leftStartX = ImGui::GetCursorPosX();
    const float contentRightX = leftStartX + ImGui::GetContentRegionAvail().x;
    const float commitX = std::max(leftStartX, contentRightX - commitW);
    const float clipRight = winPos.x + std::max(leftStartX, commitX - 12.0f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(ImVec2(winPos.x, winPos.y), ImVec2(clipRight, winPos.y + height), true);
    ImGui::SetCursorPosY(padY);
    const int st = view.inputMode;
    if (st > 0) {
        ImGui::TextColored(st == 3 ? ImVec4(0.4f, 1.0f, 0.5f, 1.0f) : ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                           "输入法：%s", st == 3 ? "中文" : st == 2 ? "英文（按 Shift 切中文）" : "关闭");
        ImGui::SameLine(0.0f, 24.0f);
    }
    ImGui::TextDisabled("点列表选择 · 搜索支持名称/拼音(仅名称)/词缀/属性/路径 · F8 / ESC 关闭");
    dl->PopClipRect();
    if (contentRightX - leftStartX >= commitW) {
        ImGui::SetCursorPos(ImVec2(commitX, padY));
        ImGui::TextDisabled("%s", commitBuf);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("当前编译版本（Git Commit）：%s", commit);
        }
    }
    ImGui::EndChild();
}

}  // namespace overlay
}  // namespace gdia
