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
bool isCrossModItem(const ItemRecord& item, const PanelWorldView& world);
std::string modDisplayLabel(std::string_view raw);
void surfaceEdges(ImDrawList* draw, ImVec2 min, ImVec2 max);
bool beginSurface(const char* id, ImVec2 size, ImU32 background = panelStyle::pane,
                         ImU32 border = panelStyle::edge, ImGuiChildFlags childFlags = 0);
void paneHeader(const char* title, const std::string& summary = {});
bool primaryButton(const char* label);
bool textButton(const char* label, ImU32 tint);
ImVec4 spanColor(const text::Color* color, const ImVec4& base);
ImVec4 colorForClass(const IPanelHost& host, uint32_t cls);
void drawGameText(const std::string& raw, const ImVec4& base, float wrapWidth = 0.0f);

// Selectable 保留整行点击和高亮，名称由绘制列表覆盖到原位置。
void drawListText(const std::string& raw, const ImVec4& base, ImVec2 pos);
float twoDetailColumnsWidth();
float paneListWidth(float available, int split);
void drawPaneSplitter(const char* id, float available, float height, int initial, int& split);
void drawReturnButton(IPanelHost& host, const PanelWorldView& world, const ItemRecord& item,
                             bool blocked, bool afterPin = false, bool refreshing = false);
bool drawGridTile(IPanelHost& host, const ItemRecord& item, const DescQueryRow& row, bool selected,
                         ImVec2 size, size_t groupSize = 1, size_t queuedCount = 0);

enum class ToolbarIcon { Sort, List, Grid, Settings, Close };
bool toolbarIcon(ToolbarIcon icon, const char* id, const char* hint, bool active = false, ImU32 dot = 0);
float imeBarHeight();

// 底部输入法候选/状态栏（纯 ImGui 视图，零 Win32/IMM32 依赖）
void drawImeBar(float height, const ImeBarView& view, const char* buildCommit);

}  // namespace overlay
}  // namespace gdia
