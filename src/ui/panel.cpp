// 面板：纯绘制 + 本地视图状态（筛选条件、选中、固定）。
// 业务规则（筛选/排序/标签）在 core/panel_model；这里只把 PanelView 画出来。
#include "ui/panel.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <limits>
#include <numeric>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "imgui.h"

#include "core/compare.h"
#include "core/library.h"
#include "core/panel_model.h"
#include "core/store_port.h"
#include "core/text.h"
#include "gdia.h"
#include "platform/arz.h"
#include "platform/icons.h"
#include "platform/panel_prefs.h"
#include "platform/store_control.h"
#include "ui/ime.h"
#include "ui/input_gate.h"
#include "ui/panel_style.h"

namespace gdia {
namespace overlay {

static void surfaceEdges(ImDrawList* draw, ImVec2 min, ImVec2 max) {
    if (max.x - min.x < 24 || max.y - min.y < 6) return;
    draw->AddLine(ImVec2(min.x + 10, min.y + 2.5f), ImVec2(max.x - 10, min.y + 2.5f),
                  ImGui::GetColorU32(IM_COL32(255, 255, 255, 27)));
    draw->AddLine(ImVec2(min.x + 10, max.y - 2.5f), ImVec2(max.x - 10, max.y - 2.5f),
                  ImGui::GetColorU32(IM_COL32(0, 0, 0, 85)));
}

static bool beginSurface(const char* id, ImVec2 size, ImU32 background = panelStyle::pane,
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

static void paneHeader(const char* title, const std::string& summary = {}) {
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

static bool primaryButton(const char* label) {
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

static bool textButton(const char* label, ImU32 tint) {
    ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(tint));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    const bool clicked = ImGui::Button(label);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    return clicked;
}

// 面板自己的视图状态：选中/固定（只影响显示，不影响库存）
static uint32_t g_selected = 0;   // 当前选中的物品 id
static uint32_t g_pinned = 0;      // 被固定的物品 id；0 表示没有
static int g_pinnedSide = -1; // 固定件所在栏：0=左 1=右

static void clearPinnedItem() {
    g_pinned = 0;
    g_pinnedSide = -1;
}

static ImVec4 spanColor(const text::Color* color, const ImVec4& base) {
    return color ? ImVec4(color->r, color->g, color->b, base.w) : base;
}

static void drawGameText(const std::string& raw, const ImVec4& base, float wrapWidth = 0.0f) {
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
static void drawListText(const std::string& raw, const ImVec4& base, ImVec2 pos) {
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

// GAME::GameTextClass 对应游戏 DBR 的基础字体颜色。
static ImVec4 colorForClass(uint32_t cls) {
    const auto* color = arz::textStyleColor(cls);
    return color ? ImVec4(color->r, color->g, color->b, color->a) : ImGui::GetStyleColorVec4(ImGuiCol_Text);
}

// ---------------------------------------------------------------- 搜索

// ---- 搜索状态（对齐 iagd ItemSearchRequest 里我们能支撑的部分）
static char g_search[160] = "";
static char g_statName[80] = "";
using panel::kStatMaxDefault;
using panel::kStatMinDefault;
static int g_statMin = kStatMinDefault;
static int g_statMax = kStatMaxDefault;

static int parseStatLimit(const char* input, int fallback) {
    char* end = nullptr;
    const long value = std::strtol(input, &end, 10);
    if (end == input || *end) return fallback;
    return static_cast<int>(std::clamp(value, static_cast<long>((std::numeric_limits<int>::min)()),
                                             static_cast<long>((std::numeric_limits<int>::max)())));
}
// 界面显示用：空 = 用默认值（不启用该侧边界）
static char g_statMinText[16] = "";
static char g_statMaxText[16] = "";
static std::string g_typeFilter;  // 保存类型本身，类型表增删时不漂移
static bool g_rar[5] = {true, true, true, true, true};  // 普通/魔法/稀有/史诗/传奇
static bool g_socketedOnly = false;
static bool g_ascendedOnly = false;
static int g_levelMin = 0;
static int g_levelMax = 100;
static int g_sort = 0;  // 0=等级降序 1=等级升序 2=名称 3=最近入库 4=数量降序
static bool g_grid = false;
static bool g_fullscreen = true;
static int g_split = 300;
static bool g_modalOpen = false;
static uint64_t g_panelSession = 0;
static ImVec2 g_windowPos(-1, -1);
static ImVec2 g_windowSize(0, 0);
static std::array<int, 8> g_savedPrefs{};
static bool g_upgradePanelPrefs = false;
static std::string g_panelPrefsPath;

static void clearGroupComparison();

static void setGridView(bool grid) {
    if (grid) clearPinnedItem();
    else clearGroupComparison();
    g_grid = grid;
}

static std::array<int, 8> panelPrefs() {
    return {g_fullscreen, g_grid, g_sort, g_split,
            static_cast<int>(g_windowPos.x), static_cast<int>(g_windowPos.y),
            static_cast<int>(g_windowSize.x), static_cast<int>(g_windowSize.y)};
}

static void loadPanelPrefs() {
    if (!g_panelPrefsPath.empty() || storeDir().empty()) return;
    g_panelPrefsPath = platform::panelPrefsPath(storeDir());
    char data[160] = {};
    GetPrivateProfileStringA("Panel", "Layout", "", data, sizeof(data), g_panelPrefsPath.c_str());
    std::array<int, 9> prefs{};
    char extra = 0;
    const bool versioned = sscanf(data, "v2 %d %d %d %d %d %d %d %d %c",
                                  &prefs[0], &prefs[1], &prefs[2], &prefs[3],
                                  &prefs[4], &prefs[5], &prefs[6], &prefs[7], &extra) == 8;
    const int fields = versioned ? 8 : sscanf(data, "%d %d %d %d %d %d %d %d %d %c",
                    &prefs[0], &prefs[1], &prefs[2], &prefs[3], &prefs[4],
                    &prefs[5], &prefs[6], &prefs[7], &prefs[8], &extra);
    if (fields == 8 || fields == 9) {
        g_fullscreen = prefs[0] != 0;
        setGridView(prefs[1] != 0);
        g_sort = std::clamp(prefs[2], 0, 4);
        g_split = std::clamp(prefs[3], 150, 800);
        // 九字段旧版在分栏后还有回收站分栏。无版本八字段可能已把错位后的窗口尺寸写回。
        if (versioned || fields == 9) {
            const size_t pos = versioned ? 4 : 5;
            g_windowPos = ImVec2(static_cast<float>(prefs[pos]), static_cast<float>(prefs[pos + 1]));
            g_windowSize = ImVec2(static_cast<float>(prefs[pos + 2]), static_cast<float>(prefs[pos + 3]));
        }
        g_upgradePanelPrefs = !versioned;
    }
    g_savedPrefs = panelPrefs();
}

static void savePanelPrefs() {
    if (g_panelPrefsPath.empty() || ImGui::IsMouseDown(ImGuiMouseButton_Left)) return;
    const auto prefs = panelPrefs();
    if (prefs == g_savedPrefs && !g_upgradePanelPrefs) return;
    char data[160];
    snprintf(data, sizeof(data), "v2 %d %d %d %d %d %d %d %d", prefs[0], prefs[1], prefs[2],
             prefs[3], prefs[4], prefs[5], prefs[6], prefs[7]);
    if (WritePrivateProfileStringA("Panel", "Layout", data, g_panelPrefsPath.c_str())) {
        g_savedPrefs = prefs;
        g_upgradePanelPrefs = false;
    }
}

static void beginPanelWindow(bool* visible, ImVec2 screen) {
    const ImGuiWindowFlags sharedFlags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    if (g_fullscreen) {
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(screen, ImGuiCond_Always);
        ImGui::Begin("恐怖黎明装备盒子###fullscreenBox", visible, sharedFlags | ImGuiWindowFlags_NoTitleBar |
                        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize);
        return;
    }

    const ImVec2 minSize(std::min(980.0f, screen.x), std::min(620.0f, screen.y));
    const ImVec2 size(std::clamp(g_windowSize.x > 0 ? g_windowSize.x : screen.x * 0.88f, minSize.x, screen.x),
                      std::clamp(g_windowSize.y > 0 ? g_windowSize.y : screen.y * 0.88f, minSize.y, screen.y));
    const ImVec2 pos(std::clamp(g_windowPos.x < 0 ? (screen.x - size.x) * 0.5f : g_windowPos.x, 0.0f, screen.x - size.x),
                     std::clamp(g_windowPos.y < 0 ? (screen.y - size.y) * 0.5f : g_windowPos.y, 0.0f, screen.y - size.y));
    static ImVec2 lastScreen(0, 0);
    const auto condition = (lastScreen.x != screen.x || lastScreen.y != screen.y) ? ImGuiCond_Always : ImGuiCond_Appearing;
    lastScreen = screen;
    ImGui::SetNextWindowSizeConstraints(minSize, screen);
    ImGui::SetNextWindowPos(pos, condition);
    ImGui::SetNextWindowSize(size, condition);
    ImGui::Begin("恐怖黎明装备盒子###windowBox", nullptr, sharedFlags);
    g_windowPos = ImGui::GetWindowPos();
    g_windowSize = ImGui::GetWindowSize();
}

static float twoDetailColumnsWidth() {
    return std::max(590.0f, ImGui::GetFontSize() * 24.0f);
}

static float paneListWidth(float available, int split) {
    const float content = std::max(1.0f, available - 12.0f - ImGui::GetStyle().ItemSpacing.x * 2);
    const float lower = std::min(220.0f, content * 0.40f);
    const float upper = content - std::min(280.0f, content * 0.45f);
    return std::clamp(content * split / 1000.0f, lower, upper);
}

static void drawPaneSplitter(const char* id, float available, float height, int initial, int& split) {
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
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) split = initial;
    else if (ImGui::IsItemActive() && available > 0) {
        const float content = std::max(1.0f, available - 12.0f - ImGui::GetStyle().ItemSpacing.x * 2);
        const int current = static_cast<int>(1000.0f * paneListWidth(available, split) / content);
        split = std::clamp(current + static_cast<int>(ImGui::GetIO().MouseDelta.x * 1000.0f / content), 150, 800);
    }
    ImGui::SameLine();
}

// ---------------------------------------------------------------- 面板
static constexpr uint64_t kDeleteDebounceMs = 200;
static uint64_t g_deleteEnabledAt = 0;  // 所有详情栏共用，切换装备时仍然生效
static uint32_t g_confirmDelete = 0;
static std::string g_confirmName;

static bool g_openUnifiedConflictPopup = false;
static bool g_conflictPopupWasOpen = false;
static std::string g_requestedHistory;
static bool g_openHistoryPopup = false;
static bool g_confirmMergeStep = false;

static bool isCrossModItem(const ItemRecord& item) {
    return activeWorldModKnown() && !sameModName(item.mod, activeWorldMod());
}

static std::string modDisplayLabel(std::string_view raw) {
    const std::string norm = normalizeModName(raw);
    return norm.empty() ? "原版" : norm;
}

void onPanelHidden() {
    g_confirmDelete = 0;
    g_confirmName.clear();
    clearGroupComparison();
    g_openUnifiedConflictPopup = false;
    g_openHistoryPopup = false;
    g_requestedHistory.clear();
    g_confirmMergeStep = false;
    if (g_conflictPopupWasOpen) {
        g_conflictPopupWasOpen = false;
        const auto ui = unifiedConflictUiState();
        if (!ui.pending && !ui.activeHistoryId.empty()) clearHistoryCompare();
    }
    ++g_panelSession;
}

static void drawReturnButton(const ItemRecord& item, bool blocked, bool afterPin = false, bool refreshing = false) {
    const bool queued = item.returnState == ReturnState::Queued;
    const bool returned = item.returnState == ReturnState::Returned;
    const bool requested = queued || returned;
    const bool stacked = item.stackSize > 1;
    const bool crossMod = isCrossModItem(item);
    const char* label = queued ? "待入仓" : returned ? "已取回" : stacked ? "无法取回" : crossMod ? "跨 Mod" : "取回";
    if (afterPin) {
        const float width = ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f;
        const float availRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        if (ImGui::GetItemRectMax().x + 12.0f + width <= availRight) ImGui::SameLine(0.0f, 12.0f);
    }
    ImGui::BeginDisabled(blocked || refreshing || requested || stacked || crossMod);
    if (primaryButton(label)) requestInsert(item.id);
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
                              modDisplayLabel(item.mod).c_str(), modDisplayLabel(activeWorldMod()).c_str());
        else if (refreshing)
            ImGui::SetTooltip("正在刷新装备属性缓存，请等待完成后再取回。");
        else if (blocked)
            ImGui::SetTooltip("存档当前处于只读保护状态，请先查看顶部提示处理后再取回。");
    }
}

// 一栏装备详情：固定、取回、删除 + 图标 + 逐行文本
static void drawDetailPane(const ItemRecord* it, int side, bool returnBlocked, bool deleteBlocked, bool refreshing) {
    if (!it) {
        ImGui::TextDisabled("选择一件装备查看属性。");
        return;
    }

    if (!g_grid) {
        // 列表全局只固定一件，勾选会替换上次的固定件。
        bool pinnedHere = (g_pinned == it->id) && (g_pinnedSide == side);
        if (ImGui::Checkbox("固定", &pinnedHere)) {
            if (pinnedHere) {
                g_pinned = it->id;
                g_pinnedSide = side;
            } else {
                clearPinnedItem();
                g_selected = it->id;   // 取消固定后仍匹配的装备继续显示
            }
        }
    }
    const bool queued = it->returnState == ReturnState::Queued;
    const bool requested = it->returnState != ReturnState::Available;
    drawReturnButton(*it, returnBlocked, !g_grid, refreshing);
    const float returnRight = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;

    const char* deleteLabel = "删除";
    const ImGuiStyle& style = ImGui::GetStyle();
    const float deleteWidth = ImGui::CalcTextSize(deleteLabel).x + 2.0f * style.FramePadding.x;
    const float deleteX = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - deleteWidth;
    if (deleteX >= returnRight + style.ItemSpacing.x)
        ImGui::SameLine(deleteX);
    else
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), deleteX));
    ImGui::PushID((int)it->id);
    const uint64_t now = GetTickCount64();
    ImGui::BeginDisabled(deleteBlocked || refreshing || requested || now < g_deleteEnabledAt);
    if (textButton(deleteLabel, panelStyle::danger)) {
        g_deleteEnabledAt = now + kDeleteDebounceMs;
        g_confirmDelete = it->id;
        g_confirmName = text::stripColorCodes(it->name);
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (queued) ImGui::SetTooltip("装备已排队等待入仓，取消排队后才可删除。");
        else if (requested) ImGui::SetTooltip("该装备已取回。");
        else if (refreshing) ImGui::SetTooltip("正在刷新装备属性缓存，请等待完成后再删除。");
        else if (deleteBlocked)
            ImGui::SetTooltip(deleteStatus() == DeleteStatus::Pending ? "正在执行上一次删除，请稍候。"
                                                                      : "存档当前处于只读保护状态，暂不可删除。");
        else ImGui::SetTooltip("永久从盒子删除这件装备。");
    }
    ImGui::PopID();
    ImGui::Separator();

    const bool crossMod = isCrossModItem(*it);
    if (crossMod) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "所属 Mod：%s（需切回对应世界取回）",
                           modDisplayLabel(it->mod).c_str());
        ImGui::PopTextWrapPos();
    }

    uint32_t iw = 0, ih = 0, ow = 0, oh = 0;
    ID3D11ShaderResourceView* iconSrv = icons::srvOf(*it, &iw, &ih);
    ID3D11ShaderResourceView* ovlSrv = icons::srvOverlayOf(*it, &ow, &oh);
    const ImVec2 imgPos = ImGui::GetCursorScreenPos();
    float drawW = 56.0f, drawH = 56.0f;
    if (iconSrv) {
        const float maxW = 72.0f, maxH = 96.0f;
        const float w = (float)iw;
        const float h = (float)ih;
        float scale = 1.0f;
        if (w > 0 && h > 0) scale = std::min(maxW / w, maxH / h);
        drawW = w * scale;
        drawH = h * scale;
        ImGui::Image((ImTextureID)(intptr_t)iconSrv, ImVec2(drawW, drawH));
    } else {
        ImVec2 q(imgPos.x + drawW, imgPos.y + drawH);
        ImU32 col = ImGui::GetColorU32(colorForClass(text::rarityOf(*it)));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(imgPos, q, ImGui::GetColorU32(panelStyle::pane), 8.0f);
        dl->AddRect(imgPos, q, col, 8.0f);
        ImGui::Dummy(ImVec2(drawW, drawH));
    }
    if (ovlSrv) {
        // 游戏里镶嵌物画在物品格右下角，约占格子 30%（64px 格子实测约 19px）
        const float cell = std::max(drawW, drawH);
        const float side = cell * 0.30f;
        float oW = side, oH = side;
        if (ow && oh) {   // 保持贴图长宽比
            if (ow >= oh)
                oH = side * (float)oh / (float)ow;
            else
                oW = side * (float)ow / (float)oh;
        }
        const float pad = std::max(1.0f, cell * 0.02f);
        ImVec2 a(imgPos.x + drawW - oW - pad, imgPos.y + drawH - oH - pad);
        ImGui::GetWindowDrawList()->AddImage((ImTextureID)(intptr_t)ovlSrv, a,
                                             ImVec2(a.x + oW, a.y + oH));
    }
    if (ImGui::GetContentRegionAvail().x >= drawW + ImGui::GetFontSize() * 6.0f) ImGui::SameLine();
    ImGui::BeginGroup();
    if (std::none_of(it->lines.begin(), it->lines.end(), [](const auto& line) { return text::isNameClass(line.cls); }))
        drawGameText(text::displayName(*it), colorForClass(text::rarityOf(*it)));
    if (it->lines.empty()) {
        ImGui::TextDisabled(crossMod ? "缺少属性文本（切回对应 Mod 后可刷新缓存）。"
                                     : "缺少属性文本，可在设置中刷新缓存。");
    }
    for (const auto& l : it->lines) {
        if (text::stripColorCodes(l.text).empty()) {
            ImGui::Spacing();
            continue;
        }
        drawGameText(l.text, colorForClass(l.cls));   // 按 ^X 逐段上色
    }
    ImGui::EndGroup();
}

static void drawItemCard(const ItemRecord* item, int side, bool returnBlocked, bool deleteBlocked, bool refreshing) {
    if (!item) {
        drawDetailPane(nullptr, side, returnBlocked, deleteBlocked, refreshing);
        return;
    }
    ImGui::PushID(static_cast<int>(item->id));
    const ImU32 quality = ImGui::ColorConvertFloat4ToU32(colorForClass(text::rarityOf(*item)));
    if (beginSurface("itemCard", ImVec2(0, 0), panelStyle::card, quality, ImGuiChildFlags_AutoResizeY))
        drawDetailPane(item, side, returnBlocked, deleteBlocked, refreshing);
    ImGui::EndChild();
    ImGui::PopID();
}
// ---------------------------------------------------------------- 面板 SQLite 异步查询与分页缓存
// 装备列表筛选/排序全部由后台只读 SQLite 线程执行（不常驻 1500 万行文本、渲染线程 0 阻塞）：
//   条件/版本变化 → 通知后台线程（必要时 sqlite3_interrupt 打断旧查）→ 返回有序匹配 id 列表
//   可视区列表 → ImGuiListClipper + 256 行滑动窗口页缓存（每帧只画可见 ~25 行）
//   右侧详情栏 → 选中 + 固定最多 2 槽按 id 点查 item_detail（< 0.1ms）

static std::vector<std::string> g_types;        // 当前模式下的中文装备类型
static int g_typesMode = -1;                    // 类型表对应的模式（0=普通 1=专家）
static size_t g_modeCount = 0;                  // 当前模式的件数
static uint64_t g_lastDataVersion = 0;
static bool g_nonAvailLoaded = false;
static std::unordered_set<uint32_t> g_queuedIds;     // 本次会话 Queued（待入仓）的装备 id
static std::unordered_set<uint32_t> g_returnedIds;   // 本次会话 Returned（已取回）的装备 id

struct FilterKey {
    char search[160];
    char stat[80];
    int lmin, lmax, smin, smax, sort;
    std::string type;
    bool rar[5];
    bool socketedOnly, ascendedOnly;
    bool grouped;
    uint32_t pinnedId;
    int hc;   // 0=普通 1=专家
    bool operator==(const FilterKey& o) const {
        return lmin == o.lmin && lmax == o.lmax && smin == o.smin && smax == o.smax &&
               type == o.type && sort == o.sort && hc == o.hc &&
               socketedOnly == o.socketedOnly && ascendedOnly == o.ascendedOnly && grouped == o.grouped &&
               pinnedId == o.pinnedId &&
               memcmp(search, o.search, sizeof(search)) == 0 &&
               memcmp(stat, o.stat, sizeof(stat)) == 0 && memcmp(rar, o.rar, sizeof(rar)) == 0;
    }
    bool textOnlyChanged(const FilterKey& o) const {
        return lmin == o.lmin && lmax == o.lmax && type == o.type && sort == o.sort && hc == o.hc &&
               socketedOnly == o.socketedOnly && ascendedOnly == o.ascendedOnly && grouped == o.grouped &&
               pinnedId == o.pinnedId &&
               memcmp(rar, o.rar, sizeof(rar)) == 0 &&
               (smin != o.smin || smax != o.smax || memcmp(search, o.search, sizeof(search)) != 0 ||
                memcmp(stat, o.stat, sizeof(stat)) != 0);
    }
};

struct QueryWorkerState {
    std::mutex mu;
    std::condition_variable cv;
    bool started = false;
    uint64_t reqSeq = 0;
    uint64_t reqVer = 0;
    bool reqNeedTypes = false;
    bool reqGrouped = false;
    DescQueryParams reqParams;

    uint64_t doneSeq = 0;
    uint64_t doneVer = 0;
    bool hasDone = false;
    bool doneOk = true;
    DescQueryError doneError = DescQueryError::None;
    int doneSqliteRc = 0;
    bool doneHasTypes = false;
    bool doneGrouped = false;
    int doneMode = -1;
    size_t doneModeCount = 0;
    double doneMs = 0.0;
    std::vector<std::string> doneTypes;
    size_t doneMatchedCount = 0;
    panel::GroupedRows doneGroups;
};
static QueryWorkerState g_qWorker;

static bool collectMatches(DescQueryIdsResult& res, const DescQueryParams& params, bool grouped,
                           uint64_t ver, panel::GroupedRows& groups, size_t& matchedCount) {
    matchedCount = res.ids.size();
    if (grouped) {
        uint64_t snapshotVer = 0;
        const auto items = lib::snapshot(&snapshotVer);
        if (snapshotVer != ver) return false;
        groups = panel::groupMatches(*items, res.ids, params.pinnedId, params.sort == 4);
    } else if (params.sort == 4) {
        uint64_t snapshotVer = 0;
        const auto items = lib::snapshot(&snapshotVer);
        if (snapshotVer != ver) return false;
        groups = panel::ungroupedMatches(*items, res.ids, true);
    } else {
        groups.ids = std::move(res.ids);
    }
    return true;
}

static void ensureQueryWorkerStarted() {
    std::lock_guard<std::mutex> lk(g_qWorker.mu);
    if (g_qWorker.started) return;
    g_qWorker.started = true;
    std::thread([]() {
        uint64_t lastRunSeq = 0;
        for (;;) {
            uint64_t seq = 0;
            uint64_t ver = 0;
            bool needTypes = false;
            bool grouped = false;
            DescQueryParams params;
            {
                std::unique_lock<std::mutex> ul(g_qWorker.mu);
                g_qWorker.cv.wait(ul, [&]() { return g_qWorker.reqSeq != lastRunSeq; });
                seq = g_qWorker.reqSeq;
                ver = g_qWorker.reqVer;
                needTypes = g_qWorker.reqNeedTypes;
                grouped = g_qWorker.reqGrouped;
                params = g_qWorker.reqParams;
            }
            lastRunSeq = seq;
            const auto started = PerfClock::now();
            std::vector<std::string> types;
            size_t typesModeCount = 0;
            bool gotTypes = false;
            if (needTypes) gotTypes = descListTypes(params.hardcore, types, &typesModeCount);

            DescQueryIdsResult res;
            const bool ok = descQueryIds(params, res);
            if (!ok && res.interrupted) {
                // 热切库或重建缓存也可打断查询。若尚无更新请求，重试本次序号。
                std::lock_guard<std::mutex> lk(g_qWorker.mu);
                if (seq == g_qWorker.reqSeq) lastRunSeq = 0;
                continue;
            }
            size_t matchedCount = 0;
            panel::GroupedRows groups;
            if (ok && !collectMatches(res, params, grouped, ver, groups, matchedCount)) continue;

            const double ms = perfMs(PerfClock::now() - started);
            std::lock_guard<std::mutex> lk(g_qWorker.mu);
            if (seq != g_qWorker.reqSeq) continue;  // 已有更新请求排队，丢弃过时结果
            g_qWorker.doneSeq = seq;
            g_qWorker.doneVer = ver;
            g_qWorker.hasDone = true;
            g_qWorker.doneOk = ok;
            g_qWorker.doneError = ok ? DescQueryError::None : res.error;
            g_qWorker.doneSqliteRc = ok ? 0 : res.sqliteRc;
            g_qWorker.doneHasTypes = gotTypes;
            g_qWorker.doneGrouped = grouped;
            g_qWorker.doneMode = params.hardcore ? 1 : 0;
            g_qWorker.doneModeCount = ok ? res.modeCount : typesModeCount;
            g_qWorker.doneMs = ms;
            if (gotTypes) g_qWorker.doneTypes = std::move(types);
            if (ok) {
                g_qWorker.doneMatchedCount = matchedCount;
                g_qWorker.doneGroups = std::move(groups);
            }
        }
    }).detach();
}

static void submitSqlQuery(const DescQueryParams& params, uint64_t ver, bool needTypes, bool grouped, uint64_t& outSeq) {
    ensureQueryWorkerStarted();
    {
        std::lock_guard<std::mutex> lk(g_qWorker.mu);
        outSeq = ++g_qWorker.reqSeq;
        g_qWorker.reqVer = ver;
        g_qWorker.reqNeedTypes = needTypes;
        g_qWorker.reqGrouped = grouped;
        g_qWorker.reqParams = params;
        descInterruptQuery();   // 发布请求和中断旧查询互斥，新查询不会吃到旧中断
    }
    g_qWorker.cv.notify_one();
}

// 面板侧查询与渲染缓存
static FilterKey g_lastFilter = {};
static bool g_hasLastFilter = false;
static bool g_queryFailed = false;
static DescQueryError g_queryError = DescQueryError::None;
static int g_querySqliteRc = 0;
static bool g_debouncePending = false;
static uint64_t g_debounceDueMs = 0;
static uint64_t g_submittedSeq = 0;
static uint64_t g_submittedVer = 0;
static uint64_t g_appliedSeq = 0;
static uint64_t g_appliedVer = 0;
static bool g_appliedGrouped = false;
static panel::GroupedRows g_groups;
static auto& g_matchedIds = g_groups.ids;
static size_t g_matchedCount = 0;
static bool g_selectedInMatches = false;

// 列表滑动窗口页缓存（256 行）
struct ListPageCache {
    uint64_t seq = 0;
    uint64_t ver = 0;
    size_t startIdx = 0;
    std::vector<DescQueryRow> rows;
};
static ListPageCache g_pageCache;

static void invalidatePageCache() {
    g_pageCache.seq = 0;
    g_pageCache.ver = 0;
    g_pageCache.startIdx = 0;
    g_pageCache.rows.clear();
}

static const DescQueryRow* getListRow(size_t index, uint64_t seq, uint64_t ver, bool allowDbFetch) {
    if (index >= g_matchedIds.size()) return nullptr;
    if (g_pageCache.seq != seq || g_pageCache.ver != ver ||
        index < g_pageCache.startIdx || index >= g_pageCache.startIdx + g_pageCache.rows.size()) {
        if (!allowDbFetch) return nullptr;
        constexpr size_t kWindowSize = 256;
        const size_t start = (index > 64) ? (index - 64) : 0;
        const size_t end = std::min(g_matchedIds.size(), start + kWindowSize);
        std::vector<uint32_t> slice(g_matchedIds.begin() + start, g_matchedIds.begin() + end);
        std::vector<DescQueryRow> fetched;
        descFetchRows(slice, fetched);
        g_pageCache.rows.assign(slice.size(), {});
        auto entry = fetched.begin();
        for (size_t i = 0; i < slice.size() && entry != fetched.end(); ++i) {
            if (entry->id == slice[i]) g_pageCache.rows[i] = std::move(*entry++);
        }
        g_pageCache.seq = seq;
        g_pageCache.ver = ver;
        g_pageCache.startIdx = start;
    }
    const size_t offset = index - g_pageCache.startIdx;
    return (offset < g_pageCache.rows.size() && g_pageCache.rows[offset].id == g_matchedIds[index])
               ? &g_pageCache.rows[offset] : nullptr;
}

// 详情栏 2 槽缓存（0=选中，1=固定）
struct DetailSlot {
    uint32_t id = 0;
    uint64_t ver = 0;
    bool valid = false;
    ItemRecord record;
};
static DetailSlot g_detailSlots[2];

static void invalidateDetailSlots() {
    g_detailSlots[0].valid = false;
    g_detailSlots[1].valid = false;
}

static const ItemRecord* loadDetailSlot(int slotIdx, uint32_t id, uint64_t ver, bool hardcore) {
    if (id == 0) return nullptr;
    DetailSlot& slot = g_detailSlots[slotIdx];
    if (slot.valid && slot.id == id && slot.ver == ver) {
        return (slot.record.hardcore == hardcore) ? &slot.record : nullptr;
    }
    ItemRecord rec;
    if (!lib::read(id, rec) || rec.hardcore != hardcore) {
        slot.valid = false;
        return nullptr;
    }
    if (rec.lines.empty()) descLoadLines(id, rec.lines);
    slot.id = id;
    slot.ver = ver;
    slot.record = std::move(rec);
    slot.valid = true;
    return &slot.record;
}

static std::string buildRowLabel(const DescQueryRow& row, bool pinned, bool queued, bool returned) {
    std::string label;
    label.reserve(row.name.size() + 36);
    if (pinned) label += "[已固定] ";
    if (queued) label += "[待入仓] ";
    else if (returned) label += "[已取回] ";
    char levelBuf[24];
    snprintf(levelBuf, sizeof(levelBuf), "Lv%-3u ", row.level);
    label += levelBuf;
    label += row.name;
    return label;
}

static bool drawGridTile(const ItemRecord& item, const DescQueryRow& row, bool selected, ImVec2 size,
                         size_t groupSize = 1) {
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
    draw->AddRect(min, max, ImGui::GetColorU32(colorForClass(row.rarityClass)), 8.0f, 0,
                  selected ? 3.0f : hovered || ImGui::IsItemFocused() ? 2.0f : 1.0f);
    draw->PushClipRect(ImVec2(min.x + 3, min.y + 3), ImVec2(max.x - 3, max.y - 3), true);
    uint32_t width = 0, height = 0;
    if (auto* image = icons::srvOf(item, &width, &height); image && width && height) {
        const float scale = std::min((max.x - min.x - 14.0f) / width, (max.y - min.y - 14.0f) / height);
        const ImVec2 iconSize(width * scale, height * scale);
        const ImVec2 a((min.x + max.x - iconSize.x) / 2, (min.y + max.y - iconSize.y) / 2);
        draw->AddImage(reinterpret_cast<ImTextureID>(image), a, ImVec2(a.x + iconSize.x, a.y + iconSize.y));
    } else {
        char level[24];
        snprintf(level, sizeof(level), "Lv%u", row.level);
        draw->AddText(ImVec2(min.x + 8.0f, max.y - ImGui::GetTextLineHeight() - 8.0f),
                      ImGui::GetColorU32(ImGuiCol_Text), level);
    }
    if (groupSize > 1) {
        char count[24];
        snprintf(count, sizeof(count), "x%zu", groupSize);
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
        drawGameText(row.name, colorForClass(row.rarityClass), wrapWidth);
        ImGui::EndTooltip();
    }
    return click;
}

static void drawItemGrid(bool busy, bool hardcore) {
    constexpr float gap = 16.0f;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
    const float avail = ImGui::GetContentRegionAvail().x;
    const float tileH = std::max(76.0f, ImGui::GetTextLineHeight() * 2.6f);
    const int columns = std::max(1, static_cast<int>((avail + gap) / (tileH + 8.0f + gap)));
    const float width = std::floor((avail - gap * (columns - 1)) / columns);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>((g_matchedIds.size() + columns - 1) / columns));
    while (clipper.Step()) {
        for (int line = clipper.DisplayStart; line < clipper.DisplayEnd; ++line) {
            for (int column = 0; column < columns; ++column) {
                const size_t index = static_cast<size_t>(line) * columns + column;
                if (index >= g_matchedIds.size()) break;
                if (column) ImGui::SameLine();
                const uint32_t id = g_matchedIds[index];
                const auto* row = getListRow(index, g_appliedSeq, g_appliedVer, !busy);
                ImGui::PushID(static_cast<int>(id));
                ItemRecord item;
                if (!row || !lib::read(id, item, false) || item.hardcore != hardcore) {
                    ImGui::Dummy(ImVec2(width, tileH));
                } else {
                    const auto group = g_appliedGrouped ? g_groups.members.find(id) : g_groups.members.end();
                    const size_t count = group == g_groups.members.end() ? 1 : group->second.size();
                    if (drawGridTile(item, *row, g_selected == id, ImVec2(width, tileH), count)) {
                        g_selected = id;
                        g_selectedInMatches = true;
                    }
                }
                ImGui::PopID();
            }
        }
    }
    ImGui::PopStyleVar();
}

struct ComparisonColumn {
    uint32_t id;
    uint32_t level;
    uint32_t rarityClass;
    std::string name;
};

static constexpr size_t kComparisonPageSize = 12;
enum class ComparisonDrag { Idle, Pressed, Panning };

struct GroupComparison {
    std::string title;
    std::vector<ComparisonColumn> columns;
    std::vector<compare::Row> rows;
    compare::Summary summary;
    std::vector<int> order;
    size_t firstNumber = 1;
    size_t sortRow = 0;
    int direction = 0;
    uint64_t session = 0;
    bool hardcore = false;
    bool onlyDifferences = true;
    ComparisonDrag drag = ComparisonDrag::Idle;
};
static GroupComparison g_groupComparison;
static void clearGroupComparison() { g_groupComparison = {}; }

static bool panComparisonTable(ComparisonDrag& drag) {
    constexpr ImGuiMouseButton button = ImGuiMouseButton_Left;
    // 可滚动表格的当前窗口是表格自己的子窗口，滚动条在 BeginTable 中已处理。
    if (ImGui::IsMouseClicked(button))
        drag = ImGui::IsWindowHovered() && !ImGui::IsAnyItemActive() ? ComparisonDrag::Pressed : ComparisonDrag::Idle;
    if (drag == ComparisonDrag::Idle) return false;

    const ImVec2 delta = drag == ComparisonDrag::Panning ? ImGui::GetIO().MouseDelta
                                                       : ImGui::GetMouseDragDelta(button);
    if (delta.x != 0.0f || delta.y != 0.0f) {
        // 纵向拖动也要取消点击，纵向滚动由滚轮处理。
        drag = ComparisonDrag::Panning;
        if (delta.x != 0.0f && ImGui::GetScrollMaxX() > 0.0f)
            ImGui::SetScrollX(std::clamp(ImGui::GetScrollX() - delta.x, 0.0f, ImGui::GetScrollMaxX()));
    }
    const bool panning = drag == ComparisonDrag::Panning;
    if (!ImGui::IsMouseDown(button)) drag = ComparisonDrag::Idle;
    return panning;
}

static void drawGroupComparison(bool hardcore, bool blocked, bool refreshing) {
    auto& comparison = g_groupComparison;
    if (comparison.title.empty()) return;
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    const float fs = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(screen.x * 0.86f, screen.y * 0.78f), ImGuiCond_Appearing);
    bool open = true;
    if (!ImGui::BeginPopupModal(comparison.title.c_str(), &open,
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove)) {
        comparison = {};
        return;
    }

    g_modalOpen = true;
    if (!open || ImGui::IsKeyPressed(ImGuiKey_Escape) ||
        comparison.session != g_panelSession || comparison.hardcore != hardcore) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        comparison = {};
        return;
    }

    const auto clearSort = [&] {
        comparison.direction = 0;
        std::iota(comparison.order.begin(), comparison.order.end(), 0);
    };
    const float headerRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::Checkbox("仅看差异", &comparison.onlyDifferences) && comparison.onlyDifferences &&
        comparison.direction && comparison.rows[comparison.sortRow].consistent)
        clearSort();

    ImGui::SameLine(0.0f, 14.0f);
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::dim));
    const auto& summary = comparison.summary;
    if (comparison.rows.empty())
        ImGui::TextUnformatted("这一页没有可显示的属性。");
    else if (summary.differences == 0)
        ImGui::TextUnformatted("这一页的装备属性相同。");
    else
        ImGui::TextWrapped("%zu 项差异 · %zu 项可比较数值 · %zu 项单件独有",
                           summary.differences, summary.ranked, summary.exclusive);
    ImGui::PopStyleColor();

    if (comparison.direction) {
        const auto& style = ImGui::GetStyle();
        const float width = ImGui::CalcTextSize("恢复原顺序").x + style.FramePadding.x * 2.0f;
        if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= headerRight) ImGui::SameLine();
        if (textButton("恢复原顺序", panelStyle::dim)) clearSort();
    }

    const ImGuiTableFlags flags = ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_SizingFixedFit;
    if (ImGui::IsWindowAppearing()) ImGui::SetNextWindowScroll(ImVec2(0.0f, 0.0f));
    if (ImGui::BeginTable("rolls", static_cast<int>(comparison.order.size()) + 1, flags, ImVec2(0, 0))) {
        const bool panning = panComparisonTable(comparison.drag);
        ImGui::TableSetupScrollFreeze(1, 1);
        ImGui::TableSetupColumn("属性", ImGuiTableColumnFlags_WidthFixed, std::max(210.0f, fs * 9.5f));
        for (size_t i = 0; i < comparison.order.size(); ++i)
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, std::max(230.0f, fs * 10.5f));
        ImGui::TableNextRow(ImGuiTableRowFlags_Headers);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted("属性");
        for (int index : comparison.order) {
            if (!ImGui::TableNextColumn()) continue;
            const auto& column = comparison.columns[index];
            const size_t number = comparison.firstNumber + index;
            if (summary.candidate == index)
                ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "#%zu 最优候选", number);
            else
                ImGui::Text("#%zu", number);
            drawGameText(column.name, colorForClass(column.rarityClass));
            ImGui::TextDisabled("Lv %u", column.level);
            ItemRecord current;
            if (!lib::read(column.id, current, false) || current.hardcore != hardcore) {
                ImGui::TextDisabled("已离库");
                continue;
            }
            ImGui::PushID(static_cast<int>(column.id));
            drawReturnButton(current, blocked || panning, false, refreshing);
            ImGui::PopID();
        }

        size_t clicked = comparison.rows.size();
        for (size_t r = 0; r < comparison.rows.size(); ++r) {
            const auto& row = comparison.rows[r];
            if (comparison.onlyDifferences && row.consistent) {
                // 保留其下存在差异项的分段标题（如技能/镶嵌物/附魔），让玩家明确差异归属
                bool showSectionHeader = false;
                if (row.isHeader) {
                    for (size_t k = r + 1; k < comparison.rows.size() && !comparison.rows[k].isHeader; ++k) {
                        if (!comparison.rows[k].consistent) {
                            showSectionHeader = true;
                            break;
                        }
                    }
                }
                if (!showSectionHeader) continue;
            }
            ImGui::TableNextRow();
            const bool dim = row.consistent || row.onlyIdx >= 0;
            if (ImGui::TableNextColumn()) {
                const bool sorted = comparison.direction && comparison.sortRow == r;
                std::string label = row.label;
                if (row.onlyIdx >= 0) label += "  仅 #" + std::to_string(comparison.firstNumber + row.onlyIdx);
                if (sorted) label += comparison.direction == 1 ? " [降序]" : " [升序]";
                const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
                const float height = ImGui::CalcTextSize(label.c_str(), nullptr, false, width).y;
                const ImVec2 origin = ImGui::GetCursorScreenPos();
                ImGui::PushID(static_cast<int>(r));
                if (ImGui::Selectable("##attribute", sorted, 0, ImVec2(0.0f, height)) && !panning) clicked = r;
                ImGui::PopID();
                ImGui::GetWindowDrawList()->AddText(ImGui::GetFont(), ImGui::GetFontSize(), origin,
                    ImGui::GetColorU32(dim ? ImGuiCol_TextDisabled : ImGuiCol_Text), label.c_str(), nullptr, width);
            }
            for (int index : comparison.order) {
                if (!ImGui::TableNextColumn()) continue;
                const std::string& cell = row.cells[index];
                if (cell.empty()) {
                    ImGui::TextDisabled("—");
                    continue;
                }
                const bool best = row.best[index] != 0;
                if (best) ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, IM_COL32(40, 100, 55, 165));
                const float width = ImGui::GetContentRegionAvail().x;
                if (dim) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s", cell.c_str());
                if (dim) ImGui::PopStyleColor();
                if (best) {
                    const float gap = ImGui::GetStyle().ItemSpacing.x;
                    if (ImGui::CalcTextSize(cell.c_str()).x + gap + ImGui::CalcTextSize("最优").x <= width)
                        ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.58f, 0.88f, 0.64f, 1.0f), "最优");
                }
            }
        }
        ImGui::EndTable();
        if (clicked < comparison.rows.size()) {
            comparison.direction = clicked == comparison.sortRow ? (comparison.direction + 1) % 3 : 1;
            comparison.sortRow = clicked;
            if (comparison.direction)
                comparison.order = compare::sortColumns(comparison.rows, clicked, comparison.direction == 1);
            else
                clearSort();
        }
    }
    ImGui::EndPopup();
}

static bool drawGroupPane(uint32_t id, const std::vector<uint32_t>& members, uint64_t ver,
                          bool hardcore, bool returnBlocked, bool deleteBlocked, bool refreshing) {
    static uint32_t previousId = 0;
    static uint64_t previousVer = 0;
    static uint64_t previousSeq = 0;
    static int previousMode = -1;
    static size_t page = 0;
    static std::vector<ItemRecord> records;
    const int modeKey = hardcore ? 1 : 0;
    const bool groupSwitched = (previousId != id || previousMode != modeKey);
    const bool listUpdated = (previousSeq != g_appliedSeq || previousVer != ver);
    if (groupSwitched) page = 0;
    const size_t pages = std::max<size_t>(1, (members.size() + kComparisonPageSize - 1) / kComparisonPageSize);
    if (page >= pages) page = pages - 1;
    const float headerWidth = ImGui::GetContentRegionAvail().x;
    const float twoColW = twoDetailColumnsWidth();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "同款 %zu 件", members.size());
    bool pageChanged = false;
    if (pages > 1) {
        if (headerWidth >= twoColW) ImGui::SameLine();
        ImGui::BeginDisabled(page == 0);
        if (ImGui::Button("上一页")) { --page; pageChanged = true; }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::Text("%zu / %zu", page + 1, pages);
        ImGui::SameLine();
        ImGui::BeginDisabled(page + 1 >= pages);
        if (ImGui::Button("下一页")) { ++page; pageChanged = true; }
        ImGui::EndDisabled();
    }
    if (groupSwitched || listUpdated || pageChanged) {
        records.clear();
        previousId = id;
        previousMode = modeKey;
        previousSeq = g_appliedSeq;
        previousVer = ver;
        const size_t first = page * kComparisonPageSize;
        for (size_t i = first; i < std::min(members.size(), first + kComparisonPageSize); ++i) {
            ItemRecord item;
            if (!lib::read(members[i], item) || item.hardcore != hardcore) continue;
            if (item.lines.empty()) descLoadLines(item.id, item.lines);
            records.push_back(std::move(item));
        }
    }
    if (pages == 1 || headerWidth >= twoColW) ImGui::SameLine();
    const bool hasDetails = std::none_of(records.begin(), records.end(), [](const auto& item) {
        return item.lines.empty();
    });
    ImGui::BeginDisabled(records.size() < 2 || !hasDetails);
    const bool openComparison = ImGui::Button("属性对比");
    if (openComparison) {
        // 取回会改变分组。弹窗保留打开时的列顺序与属性，按钮每帧按编号读取库存状态。
        auto& comparison = g_groupComparison;
        comparison = {};
        comparison.title = "同款属性对比";
        if (members.size() > kComparisonPageSize)
            comparison.title += "（最多对比" + std::to_string(kComparisonPageSize) + "件装备）";
        comparison.title += "###groupComparison";
        comparison.firstNumber = page * kComparisonPageSize + 1;
        comparison.session = g_panelSession;
        comparison.hardcore = hardcore;
        std::vector<const ItemRecord*> items;
        for (const auto& item : records) {
            comparison.columns.push_back({item.id, item.level, text::rarityOf(item), text::displayName(item)});
            items.push_back(&item);
        }
        comparison.rows = compare::buildRows(items);
        comparison.summary = compare::summarize(comparison.rows);
        comparison.onlyDifferences = comparison.summary.differences != 0;
        comparison.order.resize(items.size());
        std::iota(comparison.order.begin(), comparison.order.end(), 0);
    }
    ImGui::EndDisabled();
    if (!hasDetails && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("刷新缓存后可对比完整属性。");
    // 仅在切换分组或手动翻页时回顶；同组取回保留当前页与滚动位置
    if (groupSwitched || pageChanged) ImGui::SetNextWindowScroll(ImVec2(0.0f, 0.0f));
    ImGui::BeginChild("detailBody", ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8, 8));
    const int columns = records.size() > 1 && ImGui::GetContentRegionAvail().x >= twoColW ? 2 : 1;
    if (ImGui::BeginTable("group", columns,
                          ImGuiTableFlags_SizingStretchSame)) {
        for (const auto& item : records) {
            ImGui::TableNextColumn();
            drawItemCard(&item, 0, returnBlocked, deleteBlocked, refreshing);
        }
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    ImGui::EndChild();
    return openComparison;
}

static void handleDeleteShortcut(const ItemRecord* sel, bool blocked) {
    // 同款组没有单件焦点，翻页后代表件甚至不可见。只能用具体卡片的删除按钮。
    if (blocked || !sel || (g_grid && (!g_appliedGrouped || g_groups.members.count(sel->id)))) return;
    if (!g_modalOpen && !g_confirmDelete &&
        sel->returnState == ReturnState::Available &&
        !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Delete)) {
        const uint64_t nowDel = GetTickCount64();
        if (nowDel >= g_deleteEnabledAt) {
            g_deleteEnabledAt = nowDel + kDeleteDebounceMs;
            g_confirmDelete = sel->id;
            g_confirmName = text::stripColorCodes(sel->name);
        }
    }
}

static void drawDeleteConfirmation(bool blocked) {
    if (g_confirmDelete) ImGui::OpenPopup("确认删除装备");
    const float fs = ImGui::GetFontSize();
    if (ImGui::IsPopupOpen("确认删除装备")) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(std::max(360.0f, fs * 21.0f), 0.0f),
                                            ImVec2(std::max(520.0f, fs * 30.0f), FLT_MAX));
        if (const auto* vp = ImGui::GetMainViewport()) {
            ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        }
    }
    if (ImGui::BeginPopupModal("确认删除装备", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        g_modalOpen = true;
        if (!g_confirmDelete || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            g_confirmDelete = 0;
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(320.0f, fs * 19.0f));
        ImGui::TextWrapped("永久删除「%s」(#%u)？此操作无法恢复。", g_confirmName.c_str(), g_confirmDelete);
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        ImGui::BeginDisabled(blocked);
        if (ImGui::Button("确认删除")) {
            requestDelete(g_confirmDelete);
            g_confirmDelete = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("取消")) {
            g_confirmDelete = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SetItemDefaultFocus();  // 键盘导航默认取消，仅由当前焦点按钮处理确认键
        ImGui::EndPopup();
    }
}

static void drawImportNotice() {
    // 每次启动只检查一批。关闭只影响当前提示，不取消导入也不干预存档保护；热切换库或消息更新时重新展示。
    static std::string dismissedMessage;
    static uint64_t dismissedGen = 0;
    if (!storeInitialized()) return;
    const auto& message = storeImportMessage();
    if (message.empty()) return;
    const uint64_t gen = lib::generation();
    if (dismissedGen == gen && dismissedMessage == message) return;

    const bool isFailure = message.rfind("导入失败", 0) == 0;
    const bool hasWarnCode = message.find("[E6") != std::string::npos;
    const ImVec4 msgColor = isFailure ? panelStyle::color(panelStyle::danger)
                                      : hasWarnCode ? panelStyle::color(panelStyle::goldHot)
                                                    : ImVec4(0.42f, 0.82f, 0.56f, 1.0f);

    if (ImGui::BeginTable("##importNotice", 2, ImGuiTableFlags_NoSavedSettings)) {
        const float width = ImGui::CalcTextSize("关闭").x + 2 * ImGui::GetStyle().FramePadding.x;
        ImGui::TableSetupColumn("##message", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("##dismiss", ImGuiTableColumnFlags_WidthFixed, width);
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, msgColor);
        ImGui::TextWrapped("%s", message.c_str());
        ImGui::PopStyleColor();
        ImGui::TableNextColumn();
        if (textButton("关闭##dismissImport", panelStyle::goldHot)) {
            dismissedGen = gen;
            dismissedMessage = message;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("仅隐藏此提示，不会影响导入结果。");
        ImGui::EndTable();
    }
}

static std::string formatUnixMsLocal(uint64_t unixMs, bool isFileFallback = false) {
    if (unixMs < 1577836800000ULL) return "未知";
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
    const uint64_t ticks = unixMs * 10000ULL + kEpochDiff100ns;
    FILETIME utc{}, loc{};
    utc.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFu);
    utc.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    SYSTEMTIME st{};
    if (!FileTimeToLocalFileTime(&utc, &loc) || !FileTimeToSystemTime(&loc, &st)) return "未知";
    char buf[64] = {};
    snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u%s",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
             isFileFallback ? "（文件时间）" : "");
    return buf;
}

static void drawVaultSummaryCard(const char* childId, const StoreVaultSummary& v, float width) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.11f, 0.11f, 0.13f, 0.92f));
    ImGui::BeginChild(childId, ImVec2(width, ImGui::GetFontSize() * 11.8f), true);
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "%s", v.label.c_str());
    if (!v.valid) {
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "状态：%s", v.status.c_str());
        if (v.fileTimeMs >= 1577836800000ULL)
            ImGui::TextDisabled("文件时间：%s", formatUnixMsLocal(v.fileTimeMs, true).c_str());
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }
    ImGui::TextWrapped("状态：%s", v.status.c_str());
    ImGui::Text("装备数：%zu 件（普通 %zu / 专家 %zu）", v.totalCount, v.normalCount, v.hardcoreCount);
    const bool hasItemTime = v.lastItemTimeMs >= 1577836800000ULL;
    const uint64_t showTime = hasItemTime ? v.lastItemTimeMs : v.fileTimeMs;
    ImGui::Text("最后存入：%s", formatUnixMsLocal(showTime, !hasItemTime).c_str());
    ImGui::Separator();
    if (v.lastItems.empty()) {
        ImGui::TextDisabled("暂无装备记录");
    } else {
        ImGui::TextDisabled("最后存入的装备：");
        for (size_t i = 0; i < v.lastItems.size(); ++i) {
            const auto& item = v.lastItems[i];
            const char* modeTag = item.hardcore ? "[专家]" : "[普通]";
            if (item.timeMs >= 1577836800000ULL) {
                ImGui::TextWrapped("%zu. %s %s (#%u · %s)", i + 1, modeTag, item.displayName.c_str(),
                                   item.id, formatUnixMsLocal(item.timeMs).c_str());
            } else {
                ImGui::TextWrapped("%zu. %s %s (#%u)", i + 1, modeTag, item.displayName.c_str(), item.id);
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

static void drawDiffPreviewList(const char* title, const std::vector<StoreItemPreview>& items, size_t total) {
    if (total == 0) return;
    char hdr[96] = {};
    snprintf(hdr, sizeof(hdr), "%s（共 %zu 件%s）", title, total,
             total > items.size() ? "，仅显示前 50 件" : "");
    if (ImGui::TreeNode(hdr)) {
        for (const auto& item : items) {
            const char* modeTag = item.hardcore ? "[专家]" : "[普通]";
            if (item.timeMs >= 1577836800000ULL) {
                ImGui::BulletText("%s %s (#%u · %s)", modeTag, item.displayName.c_str(),
                                  item.id, formatUnixMsLocal(item.timeMs).c_str());
            } else {
                ImGui::BulletText("%s %s (#%u)", modeTag, item.displayName.c_str(), item.id);
            }
        }
        ImGui::TreePop();
    }
}

static void drawUnifiedStoreConflict(bool busy) {
    const UnifiedConflictUiState ui = unifiedConflictUiState();
    const StoreConflictReport& rep = ui.report;

    if (rep.active && rep.blocking) {
        ImGui::BeginDisabled(busy || ui.pending);
        if (ImGui::Button(ui.pending ? "正在处理..." : "处理存档冲突")) {
            g_confirmMergeStep = false;
            g_openUnifiedConflictPopup = true;
        }
        ImGui::EndDisabled();
        if (ui.failed && !ui.failReason.empty() && !g_conflictPopupWasOpen) {
            ImGui::SameLine();
            ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", ui.failReason.c_str());
        }
    } else if (rep.active && !rep.blocking && ui.activeHistoryId.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "已按 Steam 当前存档加载（%zu 件），本机上次备份（%zu 件）已自动留存。",
                           rep.sideA.totalCount, rep.sideB.totalCount);
        ImGui::SameLine();
        ImGui::BeginDisabled(busy || ui.pending);
        if (ImGui::Button("对比 / 切换存档")) {
            g_confirmMergeStep = false;
            g_openUnifiedConflictPopup = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("知道了##verSwitch")) dismissVersionSwitchNotice();
        ImGui::EndDisabled();
    }

    if (g_openUnifiedConflictPopup && !g_requestedHistory.empty() && !ui.pending) {
        g_openUnifiedConflictPopup = (ui.activeHistoryId == g_requestedHistory && rep.active);
        g_requestedHistory.clear();
    }
    if (ui.failed && !rep.active && !ui.failReason.empty()) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", ui.failReason.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::SmallButton("知道了##histErr")) clearHistoryCompare();
    }
    if (g_openUnifiedConflictPopup && g_requestedHistory.empty() && rep.active) {
        g_openUnifiedConflictPopup = false;
        g_confirmMergeStep = false;
        ImGui::OpenPopup("存档冲突与版本对比");
    }

    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    if (ImGui::IsPopupOpen("存档冲突与版本对比")) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(screen.x * 0.88f, ImGui::GetFontSize() * 34.0f), 0),
                                            ImVec2(std::min(screen.x * 0.92f, ImGui::GetFontSize() * 48.0f), screen.y * 0.84f));
        if (const auto* vp = ImGui::GetMainViewport()) {
            ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        }
    }
    const bool popupOpen = ImGui::BeginPopupModal("存档冲突与版本对比", nullptr,
                                                  ImGuiWindowFlags_AlwaysAutoResize |
                                                  ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove);
    if (!popupOpen) {
        if (g_conflictPopupWasOpen) {
            g_conflictPopupWasOpen = false;
            g_confirmMergeStep = false;
            if (!ui.pending && !ui.activeHistoryId.empty()) clearHistoryCompare();
        }
        return;
    }
    g_conflictPopupWasOpen = true;
    g_modalOpen = true;

    // 冲突已解决或对比目标已清除且无进行中操作 → 自动关闭弹窗，避免残留空窗
    if (!rep.active && !ui.pending) {
        g_conflictPopupWasOpen = false;
        g_confirmMergeStep = false;
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    // 非处理中按 ESC 关闭弹窗，同时还原被历史对比临时覆盖的冲突状态
    if (!ui.pending && ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        g_conflictPopupWasOpen = false;
        g_confirmMergeStep = false;
        if (!ui.activeHistoryId.empty()) clearHistoryCompare();
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    ImGui::TextColored(panelStyle::color(rep.blocking ? panelStyle::danger : panelStyle::goldHot),
                       "%s", rep.title.empty() ? "存档冲突与版本对比" : rep.title.c_str());
    if (!rep.summary.empty()) ImGui::TextWrapped("%s", rep.summary.c_str());
    if (!rep.riskHint.empty()) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.32f, 1.0f), "%s", rep.riskHint.c_str());
        ImGui::PopTextWrapPos();
    }
    if (!rep.historyArchiveId.empty()) {
        ImGui::TextDisabled("关联历史备份：%s（可在「设置 → 存档历史备份」随时查看或恢复）",
                            rep.historyArchiveId.c_str());
    }
    ImGui::Separator();

    // 存档 A / 存档 B 并排卡片
    const float availW = ImGui::GetContentRegionAvail().x;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    if (rep.sideB.valid) {
        const float halfW = std::max(180.0f, (availW - gap) * 0.5f);
        drawVaultSummaryCard("##vaultA", rep.sideA, halfW);
        ImGui::SameLine();
        drawVaultSummaryCard("##vaultB", rep.sideB, halfW);
    } else {
        drawVaultSummaryCard("##vaultAOnly", rep.sideA, availW);
    }

    // 差异摘要与可展开清单
    if (rep.sideA.valid && rep.sideB.valid) {
        ImGui::Spacing();
        if (rep.diff.sameIdDiffCount > 0) {
            ImGui::TextWrapped("版本差异：仅存档 A 有 %zu 件 · 仅存档 B 有 %zu 件 · 同一位置但内容不同 %zu 件",
                               rep.diff.onlyInACount, rep.diff.onlyInBCount, rep.diff.sameIdDiffCount);
        } else {
            ImGui::TextWrapped("版本差异：仅存档 A 有 %zu 件 · 仅存档 B 有 %zu 件",
                               rep.diff.onlyInACount, rep.diff.onlyInBCount);
        }
        if (rep.canMergeUniqueAdds) {
            if (rep.diff.skippedLimitCount > 0) {
                ImGui::TextWrapped("合并说明：可从存档 B 追加 %zu 件新装备（其余 %zu 件为此前已在存档 A 取回或删除的旧装备，不会恢复；因数量上限跳过 %zu 件）。",
                                   rep.diff.mergeableCount, rep.diff.skippedOldCount, rep.diff.skippedLimitCount);
            } else {
                ImGui::TextWrapped("合并说明：可从存档 B 追加 %zu 件新装备（其余 %zu 件为此前已在存档 A 取回或删除的旧装备，不会恢复）。",
                                   rep.diff.mergeableCount, rep.diff.skippedOldCount);
            }
        }
        if (rep.diff.removedInACount > 0 || rep.diff.removedInBCount > 0) {
            ImGui::TextDisabled("差异说明：存档 A 少了 %zu 件较早的装备，存档 B 少了 %zu 件较早的装备（可能已在某台电脑取回或删除）。",
                                rep.diff.removedInACount, rep.diff.removedInBCount);
        }
        if (rep.diff.onlyInACount > 0 || rep.diff.onlyInBCount > 0 || rep.diff.sameIdDiffCount > 0) {
            if (ImGui::CollapsingHeader("展开查看差异装备清单")) {
                ImGui::BeginChild("##diffList", ImVec2(0, ImGui::GetFontSize() * 8.5f), true);
                drawDiffPreviewList("仅存档 A 有的装备", rep.diff.onlyInAPreview, rep.diff.onlyInACount);
                drawDiffPreviewList("仅存档 B 有的装备", rep.diff.onlyInBPreview, rep.diff.onlyInBCount);
                drawDiffPreviewList("同一位置但内容不同（存档 B 内容）", rep.diff.sameIdDiffPreview, rep.diff.sameIdDiffCount);
                ImGui::EndChild();
            }
        }
    }

    if (ui.pending) {
        ImGui::Spacing();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "正在处理存档，请稍候...");
    }
    if (ui.failed && !ui.failReason.empty()) {
        ImGui::Spacing();
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", ui.failReason.c_str());
        ImGui::PopTextWrapPos();
    }

    ImGui::Separator();
    const bool lockActions = busy || ui.pending;
    if (rep.canWaitForSync) {
        ImGui::BeginDisabled(lockActions);
        if (ImGui::Button("暂不处理（退出游戏等待 Steam 同步，推荐）")) {
            g_confirmMergeStep = false;
            g_conflictPopupWasOpen = false;
            if (!ui.activeHistoryId.empty()) clearHistoryCompare();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    if (rep.canAdoptA) {
        const bool nonBlockingKeepA = !rep.blocking && (rep.kind == StoreConflictKind::VersionSwitched || !ui.activeHistoryId.empty());
        const char* labelA = nonBlockingKeepA ? "继续使用存档 A" : "采用存档 A";
        ImGui::BeginDisabled(lockActions);
        if (ImGui::Button(labelA)) {
            g_confirmMergeStep = false;
            if (nonBlockingKeepA) {
                g_conflictPopupWasOpen = false;
                if (!ui.activeHistoryId.empty()) clearHistoryCompare();
                else dismissVersionSwitchNotice();
                ImGui::CloseCurrentPopup();
            } else {
                requestUnifiedConflictAction(StoreConflictAction::AdoptA);
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
    }
    ImGui::BeginDisabled(lockActions);
    if (rep.canAdoptB) {
        const char* labelB = (rep.kind == StoreConflictKind::CloudWalMissing ||
                              rep.kind == StoreConflictKind::CloudMainMissing)
                                 ? "用存档 B 恢复（补回备份）"
                                 : "切换为存档 B";
        if (ImGui::Button(labelB)) {
            g_confirmMergeStep = false;
            requestUnifiedConflictAction(StoreConflictAction::AdoptB);
        }
        ImGui::SameLine();
    }
    if (rep.canMergeUniqueAdds) {
        if (!g_confirmMergeStep) {
            if (ImGui::Button("合并 B 中独有新增...")) g_confirmMergeStep = true;
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.32f, 0.10f, 1.0f));
            if (ImGui::Button("确认合并独有新增（已核对清单）")) {
                g_confirmMergeStep = false;
                requestUnifiedConflictAction(StoreConflictAction::MergeUniqueAdds);
            }
            ImGui::PopStyleColor();
        }
        ImGui::SameLine();
    }
    ImGui::EndDisabled();
    ImGui::BeginDisabled(ui.pending);
    if (ImGui::Button("关闭")) {
        g_confirmMergeStep = false;
        g_conflictPopupWasOpen = false;
        if (!ui.activeHistoryId.empty()) clearHistoryCompare();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    if (g_confirmMergeStep) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.32f, 1.0f),
                           "合并会以存档 A 为基础，只把存档 B 独有的新增装备追加进来（不会恢复存档 A 已取回或删除的旧装备）；"
                           "如果其中有装备已在另一台电脑取回游戏，可能产生重复，请先展开核对清单。");
        ImGui::PopTextWrapPos();
    }
    ImGui::EndPopup();
}

static void drawHistoryRestorePopup(bool busy) {
    if (g_openHistoryPopup) {
        g_openHistoryPopup = false;
        ImGui::OpenPopup("存档历史备份");
    }
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(screen.x * 0.78f, ImGui::GetFontSize() * 28.0f), 0),
                                        ImVec2(std::min(screen.x * 0.85f, ImGui::GetFontSize() * 40.0f), screen.y * 0.72f));
    if (!ImGui::BeginPopup("存档历史备份")) return;
    g_modalOpen = true;
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "本机滚动历史备份（最多保留最近 10 份）");
    ImGui::TextDisabled("当前存储：%s", storeModeLabel().c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton("刷新列表")) requestHistoryRefresh();
    ImGui::Separator();

    const auto entries = cachedHistoryEntries();
    if (entries.empty()) {
        ImGui::TextDisabled("暂无历史备份。每次 Steam 版本切换或冲突处理前都会自动在此留存完整备份。");
    } else {
        ImGui::BeginChild("##historyList", ImVec2(0, ImGui::GetFontSize() * 14.0f), true);
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto& e = entries[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "%s  |  %s",
                               formatUnixMsLocal(e.archivedTimeMs, true).c_str(), e.reason.c_str());
            ImGui::Text("装备数：%zu 件（普通 %zu / 专家 %zu）",
                        e.summary.totalCount, e.summary.normalCount, e.summary.hardcoreCount);
            if (!e.summary.lastItems.empty()) {
                const auto& top = e.summary.lastItems.front();
                ImGui::TextDisabled("最后存入：%s %s (#%u)",
                                    top.hardcore ? "[专家]" : "[普通]",
                                    top.displayName.c_str(), top.id);
            }
            ImGui::BeginDisabled(busy);
            if (ImGui::SmallButton("对比 / 恢复此备份")) {
                requestHistoryCompare(e.id);
                g_requestedHistory = e.id;
                g_confirmMergeStep = false;
                g_openUnifiedConflictPopup = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            if (i + 1 < entries.size()) ImGui::Separator();
            ImGui::PopID();
        }
        ImGui::EndChild();
    }
    ImGui::Separator();
    if (ImGui::Button("关闭")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

static void drawStoreLegacyGuard(bool busy) {
    const StoreLegacyGuardView guard = storeLegacyGuardView();
    if (!guard.active) return;

    const char* title =
        guard.kind == LegacyGuardKind::TombstoneMissing
            ? "旧版盒子云存档保护标记缺失（当前盒子装备库完好）[E724]"
            : guard.kind == LegacyGuardKind::UnknownSource
                  ? "暂时无法读取旧版盒子云存档，请检查 Steam 同步状态（当前盒子装备库完好）[E728]"
                  : "检测到旧版盒子云存档发生变更（当前盒子装备库完好）[E725]";
    const bool relockBlocked = busy || guard.pending || !storeWritable() || storeIssue() != nullptr;
    ImGui::PushTextWrapPos();
    ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.35f, 1.0f), "%s", title);
    ImGui::PopTextWrapPos();
    ImGui::BeginDisabled(relockBlocked);
    if (ImGui::Button(guard.pending ? "正在重锁旧云档..." : "核对并重锁旧云档"))
        ImGui::OpenPopup("旧版盒子云档核对");
    ImGui::EndDisabled();
    if (relockBlocked && !busy && !guard.pending && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("当前装备库处于只读保护状态，请先处理顶部提示后再执行。");
    }
    if (guard.failed) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.40f, 1.0f),
                           "恢复旧版云档保护失败，请检查 Steam 同步状态后重试 [E726]");
        ImGui::PopTextWrapPos();
    }

    ImGui::SetNextWindowSizeConstraints(ImVec2(ImGui::GetFontSize() * 18.0f, 0),
                                        ImVec2(ImGui::GetFontSize() * 28.0f, ImGui::GetIO().DisplaySize.y * 0.7f));
    if (ImGui::BeginPopup("旧版盒子云档核对")) {
        g_modalOpen = true;
        if (guard.kind == LegacyGuardKind::UnknownSource) {
            ImGui::TextWrapped("当前盒子的装备库未受影响，但暂时未能读取旧版盒子云存档内容。");
            ImGui::TextWrapped("建议先确认 Steam 云同步已完成后再执行重锁。");
        } else {
            ImGui::TextWrapped("当前盒子的装备库未受影响。旧版云存档缺少保护标记，或已被其他电脑上的旧版盒子改写。");
            ImGui::TextWrapped("请先退出其他电脑上的旧版盒子并将其升级到新版，再执行重锁。");
        }
        if (guard.kind == LegacyGuardKind::LegacyChanged) {
            ImGui::TextWrapped("与当前盒子库对比：旧档多出 %zu 件，缺少 %zu 件。", guard.addedCount, guard.missingCount);
        }
        if (!guard.backupPath.empty()) {
            ImGui::TextWrapped("旧版存档副本已自动留存在本机备份目录，未改动当前盒子装备。");
        }
        ImGui::Separator();
        ImGui::BeginDisabled(relockBlocked);
        if (ImGui::Button("确认已核对，恢复旧云档保护")) {
            requestStoreLegacyRelock();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(busy || guard.pending);
        if (ImGui::Button("稍后处理")) ImGui::CloseCurrentPopup();
        ImGui::EndDisabled();
        ImGui::EndPopup();
    }
}

static void drawGroundPickupOption(bool busy, bool resetFailed) {
    static bool saveFailed = false;
    if (resetFailed) saveFailed = false;
    const bool available = groundPickupAvailable();
    const bool writable = storeInitialized() && !storeIssue();
    bool enabled = groundPickupEnabled();
    ImGui::BeginDisabled(!available || !writable || busy);
    if (ImGui::Checkbox("捡起装备时自动存入盒子", &enabled)) saveFailed = !setGroundPickupEnabled(enabled);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(available ? "单人模式下捡起地面未绑定装备时直接存入盒子（不占用背包）。"
                                    : "当前游戏的地面拾取接口不可用 [W111]。");
    }
    if (saveFailed) {
        ImGui::TextColored(panelStyle::color(panelStyle::danger),
                           "自动入库设置保存失败，本次仍生效；下次启动时请检查开关 [E508]");
    }
}

static void drawExclusiveFsImeOption(bool resetFailed) {
    static bool saveFailed = false;
    if (resetFailed) saveFailed = false;
    bool enabled = overlay::ime::exclusiveFsSuppressEnabled();
    if (ImGui::Checkbox("全屏独占下防输入法切出", &enabled)) {
        saveFailed = !overlay::ime::setExclusiveFsSuppressEnabled(enabled);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("仅在游戏处于全屏独占模式且盒子面板关闭时生效：\n"
                          "进世界后临时禁用窗口输入法，防止按键弹出中文候选窗把游戏顶出全屏。\n"
                          "按 F8 打开盒子时自动恢复中文搜索；窗口模式、无边框与主菜单不受影响。");
    }
    if (saveFailed) {
        ImGui::TextColored(panelStyle::color(panelStyle::danger),
                           "输入法保护设置保存失败，本次仍生效；下次启动时请检查开关 [E509]");
    }
}

static void drawLootFilterOption(bool busy, bool resetFailed) {
    static bool saveFailed = false;
    if (resetFailed) saveFailed = false;
    const bool available = lootFilterAvailable();
    const bool usable = available && storeInitialized() && !storeIssue();
    loot_filter::Config cfg = lootFilterConfig();
    bool changed = false;

    ImGui::BeginDisabled(!usable || busy);
    if (ImGui::Checkbox("启用地面装备过滤", &cfg.enabled)) changed = true;
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(available
                              ? "按当前模式与当前 Mod 的仓库件数及特殊词缀，放行满足条件的地面装备显示。"
                              : "当前游戏的地面过滤接口不可用 [W112]。");
    }

    ImGui::BeginDisabled(!usable || busy || !cfg.enabled);
    ImGui::Indent(12.0f);

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("仓库少于");
    ImGui::SameLine();
    char thresholdPreview[16];
    snprintf(thresholdPreview, sizeof(thresholdPreview), "%d", cfg.maxOwnedToShow);
    ImGui::SetNextItemWidth(84.0f);
    if (ImGui::BeginCombo("##loot_filter_max", thresholdPreview)) {
        g_modalOpen = true;
        for (int n = loot_filter::kMinOwnedThreshold; n <= loot_filter::kMaxOwnedThreshold; ++n) {
            char label[16];
            snprintf(label, sizeof(label), "%d", n);
            const bool selected = (cfg.maxOwnedToShow == n);
            if (ImGui::Selectable(label, selected)) {
                cfg.maxOwnedToShow = n;
                changed = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::TextUnformatted("件时显示");

    std::string rarityPreview;
    auto appendName = [&](const char* name) {
        if (!rarityPreview.empty()) rarityPreview += "、";
        rarityPreview += name;
    };
    if (cfg.showMonsterInfrequent) appendName("特绿");
    if (cfg.showEpic) appendName("史诗");
    if (cfg.showLegendary) appendName("传奇");
    if (rarityPreview.empty()) rarityPreview = "未选择品质";

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("生效品质");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(176.0f);
    if (ImGui::BeginCombo("##loot_filter_rarities", rarityPreview.c_str())) {
        g_modalOpen = true;
        ImGui::PushStyleColor(ImGuiCol_CheckMark, colorForClass(5));
        if (ImGui::Checkbox("特绿", &cfg.showMonsterInfrequent)) changed = true;
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::BeginDisabled(!cfg.showMonsterInfrequent);
        int miMode = (cfg.miAffixMode == loot_filter::AffixMatchMode::BaseOnly) ? 0 : 1;
        if (ImGui::RadioButton("仅底材", &miMode, 0)) {
            cfg.miAffixMode = loot_filter::AffixMatchMode::BaseOnly;
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("底材+词缀", &miMode, 1)) {
            cfg.miAffixMode = loot_filter::AffixMatchMode::BaseAndAffixes;
            changed = true;
        }
        ImGui::EndDisabled();

        ImGui::PushStyleColor(ImGuiCol_CheckMark, colorForClass(6));
        if (ImGui::Checkbox("史诗", &cfg.showEpic)) changed = true;
        ImGui::PopStyleColor();

        ImGui::PushStyleColor(ImGuiCol_CheckMark, colorForClass(7));
        if (ImGui::Checkbox("传奇", &cfg.showLegendary)) changed = true;
        ImGui::PopStyleColor();

        ImGui::EndCombo();
    }

    if (ImGui::Checkbox("蓝/紫专属词缀强制显示", &cfg.forceShowUniqueAffix)) changed = true;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("统治之眼、装饰护肩、旋涡石等带隐藏随机词缀的蓝/紫装强制显示（与「少于 X 件」为或关系）。");
    }

    if (ImGui::Checkbox("飞升词缀强制显示", &cfg.forceShowAscendant)) changed = true;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("带 FoA 飞升词缀的装备强制显示（与「少于 X 件」为或关系）。");
    }

    ImGui::Unindent(12.0f);
    ImGui::EndDisabled();

    ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 280.0f);
    ImGui::TextDisabled("提示：命中过滤规则强制显示，否则由游戏内过滤器判断");
    ImGui::PopTextWrapPos();
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("若要隐藏仓库已满 X 件的装备，请在游戏内过滤器取消勾选对应品质。\n"
                          "注意：游戏内勾选「稀有」会连带放行特绿，勾选「总是显示独特/双绿」也会放行对应装备。");
    }

    if (changed) saveFailed = !setLootFilterConfig(cfg);
    if (saveFailed) {
        ImGui::TextColored(panelStyle::color(panelStyle::danger),
                           "地面过滤设置保存失败，本次仍生效；下次启动时请检查开关 [E510]");
    }
}

enum class ToolbarIcon { Sort, List, Grid, Settings, Close };

static bool toolbarIcon(ToolbarIcon icon, const char* id, const char* hint, bool active = false, ImU32 dot = 0) {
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

static void clearFilters() {
    g_search[0] = g_statName[0] = g_statMinText[0] = g_statMaxText[0] = 0;
    g_statMin = kStatMinDefault;
    g_statMax = kStatMaxDefault;
    g_levelMin = 0;
    g_levelMax = 100;
    g_typeFilter.clear();
    g_socketedOnly = g_ascendedOnly = false;
    for (bool& rarity : g_rar) rarity = true;
}

static void drawLevelFields(float fieldWidth) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Lv");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fieldWidth);
    ImGui::InputInt("##lmin", &g_levelMin, 0, 0);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("下限为 0 时包含尚未刷新等级的装备。");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fieldWidth);
    ImGui::InputInt("##lmax", &g_levelMax, 0, 0);
}

static void drawStatFields() {
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::InputTextWithHint("##stat", "属性关键词", g_statName, sizeof(g_statName));
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##statPresets", "常用属性")) {
        g_modalOpen = true;
        for (const char* preset : {"物理伤害", "穿刺伤害", "火焰伤害", "冰冷伤害", "闪电伤害", "流血伤害",
                                   "火焰抗性", "冰冷抗性", "闪电抗性", "毒酸抗性", "元素抗性",
                                   "攻击能力", "防御能力", "攻击速度", "移动速度", "生命值"}) {
            if (ImGui::Selectable(preset, strcmp(preset, g_statName) == 0))
                snprintf(g_statName, sizeof(g_statName), "%s", preset);
        }
        ImGui::EndCombo();
    }
    const float width = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    ImGui::SetNextItemWidth(width);
    if (ImGui::InputTextWithHint("##statmin", "数值下限", g_statMinText, sizeof(g_statMinText),
                                 ImGuiInputTextFlags_CharsDecimal))
        g_statMin = parseStatLimit(g_statMinText, kStatMinDefault);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(width);
    if (ImGui::InputTextWithHint("##statmax", "数值上限", g_statMaxText, sizeof(g_statMaxText),
                                 ImGuiInputTextFlags_CharsDecimal))
        g_statMax = parseStatLimit(g_statMaxText, kStatMaxDefault);
    if (g_statMinText[0] && g_statMaxText[0] && g_statMin > g_statMax) {
        std::swap(g_statMin, g_statMax);
        std::swap(g_statMinText, g_statMaxText);
    }
}

static void drawQualityFilter(float width, int count) {
    char selected[40];
    snprintf(selected, sizeof(selected), "%d 档品质", count);
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo("##quality", count == 5 ? "全部品质" : selected)) {
        g_modalOpen = true;
        const char* names[] = {"普通", "魔法", "稀有", "史诗", "传奇"};
        for (int i = 0; i < 5; ++i) {
            ImGui::PushStyleColor(ImGuiCol_CheckMark, colorForClass(static_cast<uint32_t>(3 + i)));
            ImGui::Checkbox(names[i], &g_rar[i]);
            ImGui::PopStyleColor();
        }
        ImGui::EndCombo();
    }
}

static void drawTypeFilter(float width) {
    if (!g_typeFilter.empty() && std::find(g_types.begin(), g_types.end(), g_typeFilter) == g_types.end())
        g_typeFilter.clear();
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo("##type", !g_typeFilter.empty() ? g_typeFilter.c_str() : "全部类型")) {
        g_modalOpen = true;
        if (ImGui::Selectable("全部类型", g_typeFilter.empty())) g_typeFilter.clear();
        for (const auto& type : g_types)
            if (ImGui::Selectable(type.c_str(), g_typeFilter == type)) g_typeFilter = type;
        ImGui::EndCombo();
    }
}

static void drawSettings(bool busy, size_t total, size_t limit) {
    if (!ImGui::BeginPopup("设置##toolbar")) return;
    g_modalOpen = true;
    const bool appearing = ImGui::IsWindowAppearing();
    ImGui::Text("总库存 %zu / %zu 件", total, limit);
    ImGui::TextDisabled("存储模式：%s", storeModeLabel().c_str());
    if (g_returned > 0) ImGui::TextDisabled("本次取回 %ld 件", g_returned);
    ImGui::Separator();
    drawGroundPickupOption(busy, appearing);
    drawExclusiveFsImeOption(appearing);
    ImGui::Separator();
    drawLootFilterOption(busy, appearing);
    ImGui::Separator();
    const bool refreshAllowed = canRefreshCache();
    ImGui::BeginDisabled(busy || !refreshAllowed);
    if (ImGui::Button("刷新缓存")) {
        requestRefresh();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (busy) ImGui::SetTooltip("正在刷新装备属性缓存，请稍候。");
        else if (total == 0) ImGui::SetTooltip("当前装备库为空，暂无需要刷新的装备。");
        else if (storeIssue() != nullptr) ImGui::SetTooltip("当前处于只读保护状态，暂不可刷新缓存。");
        else if (!refreshAllowed) ImGui::SetTooltip("当前世界或当前 Mod 暂无可刷新的装备，请进入对应角色世界后再试。");
        else ImGui::SetTooltip("重新从游戏读取当前 Mod 装备的最新名称与属性文本。");
    }
    ImGui::BeginDisabled(busy);
    if (ImGui::Button("存档历史备份...")) {
        requestHistoryRefresh();
        g_openHistoryPopup = true;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    if (ImGui::Button(g_fullscreen ? "窗口模式" : "全屏模式")) {
        g_fullscreen = !g_fullscreen;
        ImGui::CloseCurrentPopup();
    }
    ImGui::Separator();
    ImGui::TextDisabled("官方QQ群 992769284");
    ImGui::EndPopup();
}

static void drawToolbar(bool hardcore, bool busy, size_t total, size_t limit) {
    if (!beginSurface("toolbar", ImVec2(0, ImGui::GetFrameHeight() + 22.0f))) {
        ImGui::EndChild();
        return;
    }
    const char* mode = hardcore ? "专家" : "普通";
    const float start = ImGui::GetCursorPosX();
    const float width = ImGui::GetContentRegionAvail().x;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float padding = ImGui::GetStyle().FramePadding.x * 2.0f;
    const float icon = ImGui::GetFrameHeight();
    const float iconsWidth = 4 * icon + 3 * gap;
    const float modeWidth = ImGui::CalcTextSize(mode).x + 14.0f;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(mode);
    const ImVec2 statusMin = ImGui::GetItemRectMin(), statusMax = ImGui::GetItemRectMax();
    ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(statusMax.x + 8, (statusMin.y + statusMax.y) * 0.5f),
        2.8f, ImGui::GetColorU32(g_engine ? IM_COL32(104, 201, 138, 255) : panelStyle::dim));

    float rightWidth = iconsWidth;
    const int qualityCount = static_cast<int>(std::count(std::begin(g_rar), std::end(g_rar), true));
    const bool levelActive = g_levelMin != 0 || g_levelMax != 100;
    const bool statActive = g_statName[0] || g_statMinText[0] || g_statMaxText[0];
    const int filterCount = levelActive + (qualityCount != 5) + (!g_typeFilter.empty()) +
                            g_socketedOnly + g_ascendedOnly + statActive;
    const bool anyFilter = g_search[0] || filterCount;
    char filters[40];
    snprintf(filters, sizeof(filters), filterCount ? "筛选 %d" : "筛选", filterCount);
    const float compactWidth = ImGui::CalcTextSize(filters).x + padding;
    const float levelField = ImGui::CalcTextSize("100").x + padding + 4.0f;
    const float levelWidth = ImGui::CalcTextSize("Lv").x + ImGui::CalcTextSize("~").x + levelField * 2.0f + gap * 3.0f;
    const float qualityWidth = ImGui::CalcTextSize("全部品质").x + padding + icon;
    const float typeWidth = ImGui::CalcTextSize("全部类型").x + padding + icon;
    const float attrWidth = ImGui::CalcTextSize("属性").x + padding;
    const float flagsWidth = ImGui::CalcTextSize("镶嵌").x + ImGui::CalcTextSize("飞升").x +
                             (icon + ImGui::GetStyle().ItemInnerSpacing.x) * 2.0f;
    const float advancedWidth = qualityWidth + typeWidth + flagsWidth + attrWidth + gap * 4.0f;
    const float clearWidth = ImGui::CalcTextSize("清除条件").x + padding;
    const float minSearch = std::max(132.0f, ImGui::CalcTextSize("关键词 / 拼音").x + padding);
    const float base = modeWidth + minSearch + compactWidth + iconsWidth + 3.0f * gap;
    const bool showClear = width >= base + clearWidth + gap;
    if (showClear) rightWidth += clearWidth + gap;
    const float withLevel = base + (showClear ? clearWidth + gap : 0.0f) + levelWidth + gap;
    const bool showLevels = width >= withLevel;
    const bool inlineFilters = showLevels && width >= withLevel - compactWidth + advancedWidth;
    const float searchWidth = width - modeWidth - rightWidth - (inlineFilters ? advancedWidth : compactWidth) -
                              (showLevels ? levelWidth + gap : 0.0f) - 3.0f * gap;

    ImGui::BeginDisabled(busy);
    ImGui::SameLine(0, 14.0f + gap);
    ImGui::SetNextItemWidth(std::max(80.0f, searchWidth));
    ImGui::InputTextWithHint("##search", "关键词 / 拼音", g_search, sizeof(g_search));
    if (showLevels) {
        ImGui::SameLine();
        drawLevelFields(levelField);
    }
    ImGui::SameLine();
    if (inlineFilters) {
        drawQualityFilter(qualityWidth, qualityCount);
        ImGui::SameLine();
        drawTypeFilter(typeWidth);
        ImGui::SameLine();
        ImGui::Checkbox("镶嵌", &g_socketedOnly);
        ImGui::SameLine();
        ImGui::Checkbox("飞升", &g_ascendedOnly);
        ImGui::SameLine();
        if (ImGui::Button("属性")) ImGui::OpenPopup("属性筛选");
        ImGui::SetNextWindowSizeConstraints(ImVec2(270, 0), ImVec2(420, 600));
        if (ImGui::BeginPopup("属性筛选")) {
            g_modalOpen = true;
            drawStatFields();
            ImGui::EndPopup();
        }
    } else {
        const std::string button = std::string(filters) + "###filters";
        if (ImGui::Button(button.c_str())) ImGui::OpenPopup("筛选条件");
        ImGui::SetNextWindowSizeConstraints(ImVec2(285, 0), ImVec2(420, 620));
        if (ImGui::BeginPopup("筛选条件")) {
            g_modalOpen = true;
            if (!showLevels) drawLevelFields(levelField);
            drawQualityFilter(-1.0f, qualityCount);
            drawTypeFilter(-1.0f);
            ImGui::Checkbox("镶嵌", &g_socketedOnly);
            ImGui::SameLine();
            ImGui::Checkbox("飞升", &g_ascendedOnly);
            ImGui::Separator();
            drawStatFields();
            if (!showClear && anyFilter && textButton("清除条件", panelStyle::dim)) clearFilters();
            ImGui::EndPopup();
        }
    }

    const float rightX = start + width - rightWidth;
    if (ImGui::GetCursorPosX() <= rightX) ImGui::SameLine(rightX);
    else ImGui::SameLine();
    if (showClear) {
        if (anyFilter) {
            if (textButton("清除条件", panelStyle::dim)) clearFilters();
        } else {
            ImGui::Dummy(ImVec2(clearWidth, icon));
        }
        ImGui::SameLine();
    }
    if (toolbarIcon(ToolbarIcon::Sort, "##sort", "排序", g_sort != 0)) ImGui::OpenPopup("排序选项");
    if (ImGui::BeginPopup("排序选项")) {
        g_modalOpen = true;
        const char* sorts[] = {"等级降序", "等级升序", "名称", "最近入库", "数量降序"};
        for (int i = 0; i < IM_ARRAYSIZE(sorts); ++i) {
            if (ImGui::Selectable(sorts[i], g_sort == i)) {
                g_sort = i;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (toolbarIcon(g_grid ? ToolbarIcon::Grid : ToolbarIcon::List, "##view",
                    g_grid ? "切换为列表" : "切换为缩略图")) setGridView(!g_grid);
    ImGui::EndDisabled();
    ImGui::SameLine();
    const ImU32 settingsDot =
        (groundPickupEnabled() || lootFilterConfig().enabled) ? IM_COL32(104, 201, 138, 255)
        : (dataChanged() && canRefreshCache())                ? panelStyle::goldHot
                                                              : 0;
    if (toolbarIcon(ToolbarIcon::Settings, "##settings", "设置", false, settingsDot)) ImGui::OpenPopup("设置##toolbar");
    drawSettings(busy, total, limit);
    ImGui::SameLine();
    ImGui::BeginDisabled(busy);
    if (toolbarIcon(ToolbarIcon::Close, "##close", "关闭（ESC / F8）")) {
        inputGate().requestClosePanel();
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
}

static void syncPanelIdentity(int modeKey) {
    static int visibleMode = -1;
    static uint64_t visibleGeneration = 0;
    const uint64_t generation = lib::generation();
    if (visibleMode != modeKey || visibleGeneration != generation) {
        const bool generationChanged = visibleGeneration != generation;
        visibleGeneration = generation;
        visibleMode = modeKey;
        clearGroupComparison();
        g_groups = {};
        g_matchedCount = 0;
        g_selected = 0;
        g_selectedInMatches = false;
        clearPinnedItem();
        invalidateDetailSlots();
        g_confirmDelete = 0;
        g_confirmName.clear();
        clearDeleteFailed();
        if (generationChanged) clearRefreshFailed();
    }
}

void drawPanel(bool* visible) {
    loadPanelPrefs();
    g_modalOpen = false;
    const uint64_t curVer = dataVersion();
    const bool hc = g_hardcore != 0;   // 普通 / 专家（HC）库存互不可见
    const int modeKey = hc ? 1 : 0;
    syncPanelIdentity(modeKey);
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    if (screen.x <= 0 || screen.y <= 0) return;
    beginPanelWindow(visible, screen);
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    g_panelRect = {static_cast<LONG>(wp.x), static_cast<LONG>(wp.y),
                   static_cast<LONG>(wp.x + ws.x), static_cast<LONG>(wp.y + ws.y)};
    const float imeBarH = ime::barHeight();
    const bool busy = refreshBusy();   // 重建中：功能区整体禁用，只留进度条
    const char* issue = storeIssue();
    const bool returnBlocked = (issue != nullptr);
    const DeleteStatus deletion = deleteStatus();
    const bool deleteBlocked = issue || deletion == DeleteStatus::Pending;

    const bool versionChanged = !g_nonAvailLoaded || curVer != g_lastDataVersion;
    if (versionChanged) {
        g_lastDataVersion = curVer;
        g_nonAvailLoaded = true;
        g_queuedIds.clear();
        g_returnedIds.clear();
        for (uint32_t id : lib::queuedIds()) g_queuedIds.insert(id);
        for (uint32_t id : lib::nonAvailableIds()) {
            if (g_queuedIds.find(id) == g_queuedIds.end()) g_returnedIds.insert(id);
        }
        invalidatePageCache();
        invalidateDetailSlots();
        // 首次打开或版本变更时，立刻先用 O(N) 轻量计数更新模式件数，避免首帧闪 0
        size_t nNorm = 0, nHard = 0;
        lib::countByMode(nNorm, nHard);
        g_modeCount = hc ? nHard : nNorm;
    }

    // 拉取后台 SQLite 查询线程的最新完成结果（仅交换指针，耗时 < 0.05ms）
    {
        std::lock_guard<std::mutex> lk(g_qWorker.mu);
        if (g_qWorker.hasDone && (g_qWorker.doneMode != modeKey || g_qWorker.doneVer != curVer))
            g_qWorker.hasDone = false;
        if (g_qWorker.hasDone && g_qWorker.doneSeq != g_appliedSeq) {
            g_appliedSeq = g_qWorker.doneSeq;
            g_appliedVer = g_qWorker.doneVer;
            if (!g_qWorker.doneOk) {
                // C05：查询失败时不以空分组覆盖上一次同模式有效列表，明确标示查询异常供重试
                g_queryFailed = true;
                g_queryError = g_qWorker.doneError;
                g_querySqliteRc = g_qWorker.doneSqliteRc;
                g_qWorker.hasDone = false;
            } else {
                g_queryFailed = false;
                g_queryError = DescQueryError::None;
                g_querySqliteRc = 0;
                g_appliedGrouped = g_qWorker.doneGrouped;
                if (g_qWorker.doneHasTypes) {
                    g_types = std::move(g_qWorker.doneTypes);
                    g_typesMode = g_qWorker.doneMode;
                }
                g_modeCount = g_qWorker.doneModeCount;
                g_matchedCount = g_qWorker.doneMatchedCount;
                g_groups = std::move(g_qWorker.doneGroups);
                g_qWorker.hasDone = false;
                invalidatePageCache();

                g_selectedInMatches = false;
                if (g_selected > 0) {
                    const uint32_t target = g_selected;
                    for (uint32_t id : g_matchedIds) {
                        if (id == target) {
                            g_selectedInMatches = true;
                            break;
                        }
                    }
                    if (!g_selectedInMatches && g_appliedGrouped) {
                        for (const auto& [repId, members] : g_groups.members) {
                            if (std::find(members.begin(), members.end(), target) != members.end()) {
                                g_selected = repId;
                                g_selectedInMatches = true;
                                break;
                            }
                        }
                    }
                }
                if (!g_selectedInMatches && !g_matchedIds.empty()) {
                    g_selected = g_matchedIds.front();
                    g_selectedInMatches = true;
                }
                if (g_qWorker.doneMs >= 8.0 || versionChanged) {
                    logf("PERF UI SQLite查询 v=%llu seq=%llu 匹配=%zu/%zu 用时=%.3fms",
                         (unsigned long long)g_appliedVer, (unsigned long long)g_appliedSeq,
                         g_matchedIds.size(), g_modeCount, g_qWorker.doneMs);
                }
            }
        }
    }

    const size_t totalCount = lib::count();
    const size_t maxCount = libraryMaxItems();
    const bool libraryFull = totalCount >= maxCount;
    const DescRepairStatus repairSt = descRepairStatus();
    const bool repairingIndex = (repairSt == DescRepairStatus::Running);
    if (totalCount == 0) {
        // 空库（含全新用户首次安装启动）直接显示干净空列表，绝不向用户弹出「缓存损坏」告警。
        g_queryFailed = false;
        g_queryError = DescQueryError::None;
        g_querySqliteRc = 0;
        g_groups = {};
        g_matchedCount = 0;
        g_modeCount = 0;
        g_selected = 0;
        g_selectedInMatches = false;
        g_types.clear();
        g_typesMode = modeKey;
        g_debouncePending = false;
        g_appliedSeq = g_submittedSeq;
        g_appliedVer = curVer;
    }
    drawToolbar(hc, busy, totalCount, maxCount);

    const bool refreshAllowed = canRefreshCache();
    if (libraryFull) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::danger),
                           "装备库已满（已达 %zu 件上限），请先取回或删除部分装备后再继续存入 [W108]", maxCount);
        ImGui::PopTextWrapPos();
    }
    if (issue) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", issue);
        ImGui::PopTextWrapPos();
    }
    if (storeInitialized() && g_worldAlive != 0 && !gameDataLoaded()) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "未能读取当前游戏或 Mod 的装备数据库，自动入库、地面过滤与刷新缓存暂不可用 [E225]");
        ImGui::PopTextWrapPos();
    }
    drawUnifiedStoreConflict(busy);
    drawHistoryRestorePopup(busy);
    {
        const std::string sw = storeSwitchNotice();
        if (!sw.empty()) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ImVec4(0.42f, 0.82f, 0.56f, 1.0f), "%s", sw.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("知道了##switch")) dismissStoreSwitchNotice();
        }
    }
    drawStoreLegacyGuard(busy);
    drawImportNotice();
    const char* repairFailMsg = descRepairFailMessage();
    if (g_queryFailed && totalCount > 0) {
        ImGui::PushTextWrapPos();
        const char* reasonText =
            (g_queryError == DescQueryError::BusyOrLocked)
                ? "本地检索缓存正被其他程序占用（装备本体完好，未丢失）。请关闭占用程序后重试，或点击修复检索索引 [E401]"
                : (g_queryError == DescQueryError::Missing)
                      ? "本地检索缓存文件缺失（装备本体完好，未丢失），点击「修复检索索引」即可恢复列表 [E402]"
                      : (g_queryError == DescQueryError::IdentityBlocked)
                            ? "本地检索缓存同步与自动重建未完成（装备本体完好，未丢失），请关闭占用程序后点击「修复检索索引」[E416]"
                            : (g_queryError == DescQueryError::IoOrOther)
                                  ? "本地检索缓存读写异常（装备本体完好，未丢失），请检查文件权限或磁盘状态后点击「修复检索索引」[E418]"
                                  : "本地检索缓存已损坏或版本不兼容（装备本体完好，未丢失），点击「修复检索索引」即可恢复列表 [E403]";
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", reasonText);
        ImGui::PopTextWrapPos();
        if (repairingIndex) {
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "正在修复本地检索索引，请稍候…");
        } else {
            if (!busy) {
                if (ImGui::SmallButton("修复检索索引##sqlrepair")) {
                    g_hasLastFilter = false;
                    requestRepairDescIndex();
                }
                ImGui::SameLine();
            }
            if (ImGui::SmallButton("重试连接##sqlretry")) {
                descCloseQueryConn();
                g_queryFailed = false;
                g_hasLastFilter = false;
            }
            if (!busy && g_queryError != DescQueryError::BusyOrLocked && refreshAllowed) {
                ImGui::SameLine();
                if (ImGui::SmallButton("重新生成属性##sqlrefresh")) requestRefresh();
            }
            if (repairSt == DescRepairStatus::Failed && repairFailMsg) {
                ImGui::PushTextWrapPos();
                ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", repairFailMsg);
                ImGui::PopTextWrapPos();
            }
        }
    }
    const size_t failedIdx = lib::descIndexFailedCount();
    if (!g_queryFailed && failedIdx > 0) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "有 %zu 件新装备的检索索引写入失败（装备本体已保存），修复索引即可补齐显示 [E405]", failedIdx);
        ImGui::PopTextWrapPos();
        if (repairingIndex) {
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "正在修复本地检索索引，请稍候…");
        } else if (!busy) {
            if (ImGui::SmallButton("修复检索索引##idxrepair")) requestRepairDescIndex();
            if (refreshAllowed) {
                ImGui::SameLine();
                if (ImGui::SmallButton("刷新缓存##idxretry")) requestRefresh();
            }
            if (repairSt == DescRepairStatus::Failed && repairFailMsg) {
                ImGui::PushTextWrapPos();
                ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", repairFailMsg);
                ImGui::PopTextWrapPos();
            }
        }
    }
    if (deletion == DeleteStatus::Failed) {
        if (const char* delMsg = deleteFailMessage()) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", delMsg);
            ImGui::SameLine();
            if (ImGui::SmallButton("知道了##delFail")) clearDeleteFailed();
        }
    }
    if (const char* refMsg = refreshFailMessage()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", refMsg);
        ImGui::SameLine();
        if (ImGui::SmallButton("知道了##refFail")) clearRefreshFailed();
    }
    if (!busy && !g_queryFailed && dataChanged() && refreshAllowed) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "游戏数据或 Mod 已变化，装备描述缓存需要更新 [W109]");
        ImGui::SameLine();
        if (ImGui::Button("刷新缓存")) requestRefresh();
    }
    if (busy) {
        const long total = refreshTotal();
        const long done = refreshDone();
        char label[64];
        if (refreshWriting()) snprintf(label, sizeof(label), "正在写入缓存数据库");
        else snprintf(label, sizeof(label), "重建缓存 %ld / %ld", done, total);
        const float progress = refreshWriting() ? 1.0f : (total > 0 ? static_cast<float>(done) / total : 0.0f);
        ImGui::ProgressBar(progress, ImVec2(-1.0f, 0.0f), label);
    }

    // 筛选条件：任何一项或数据版本变化时交由后台 SQLite 只读线程执行
    if (g_typesMode != modeKey) g_typeFilter.clear();
    FilterKey cur = {};
    memcpy(cur.search, g_search, sizeof(cur.search));
    memcpy(cur.stat, g_statName, sizeof(cur.stat));
    cur.lmin = g_levelMin;
    cur.lmax = g_levelMax;
    cur.smin = g_statMin;
    cur.smax = g_statMax;
    cur.type = g_typeFilter;
    cur.sort = g_sort;
    cur.hc = modeKey;
    cur.socketedOnly = g_socketedOnly;
    cur.ascendedOnly = g_ascendedOnly;
    cur.grouped = g_grid;
    cur.pinnedId = g_pinned;
    for (int i = 0; i < 5; ++i) cur.rar[i] = g_rar[i];

    const uint64_t nowMs = GetTickCount64();
    const bool filterChanged = !g_hasLastFilter || !(cur == g_lastFilter);
    auto dispatchSqlQuery = [&](bool needTypes) {
        DescQueryParams params;
        params.search = g_search;
        params.statName = g_statName;
        params.statMin = g_statMin;
        params.statMax = g_statMax;
        params.typeLabel = cur.type;
        for (int i = 0; i < 5; ++i) params.rar[i] = g_rar[i];
        params.socketedOnly = cur.socketedOnly;
        params.ascendedOnly = cur.ascendedOnly;
        params.pinnedId = cur.pinnedId;
        params.levelMin = g_levelMin;
        params.levelMax = g_levelMax;
        params.hardcore = hc;
        params.sort = g_sort;
        submitSqlQuery(params, curVer, needTypes, cur.grouped, g_submittedSeq);
        g_submittedVer = curVer;
    };
    if (totalCount > 0 && !busy && !repairingIndex && (g_submittedVer != curVer || filterChanged)) {
        const bool textOnly = g_submittedVer == curVer && g_hasLastFilter && cur.textOnlyChanged(g_lastFilter);
        g_lastFilter = cur;
        g_hasLastFilter = true;
        if (textOnly) {
            g_debouncePending = true;
            g_debounceDueMs = nowMs + 120;   // 防抖结束、提交新请求时再中断旧查询
        } else {
            g_debouncePending = false;
            dispatchSqlQuery(versionChanged || (g_typesMode != modeKey));
        }
    } else if (totalCount > 0 && !busy && !repairingIndex && g_debouncePending && nowMs >= g_debounceDueMs) {
        g_debouncePending = false;
        dispatchSqlQuery(g_typesMode != modeKey);
    }

    const bool querying = (totalCount > 0) && !busy && !repairingIndex &&
                          (g_debouncePending || g_submittedSeq != g_appliedSeq);

    // 结果列表 + 详情：重建期间同样锁定
    if (busy) ImGui::BeginDisabled();

    // 选中件与固定件：各自只按 id 点查一次 item_detail（< 0.1ms），内存无需常驻全部属性行
    const uint32_t selId = g_selectedInMatches ? g_selected : 0;
    const ItemRecord* sel = (!busy && selId) ? loadDetailSlot(0, selId, curVer, hc) : nullptr;
    if (busy && g_detailSlots[0].valid && g_detailSlots[0].id == selId && g_detailSlots[0].record.hardcore == hc)
        sel = &g_detailSlots[0].record;

    const ItemRecord* pinned = nullptr;
    if (g_pinned > 0) {
        const uint32_t targetId = g_pinned;
        pinned = busy ? ((g_detailSlots[1].valid && g_detailSlots[1].id == targetId &&
                          g_detailSlots[1].record.hardcore == hc)
                             ? &g_detailSlots[1].record
                             : nullptr)
                      : loadDetailSlot(1, targetId, curVer, hc);
        if (!busy && !pinned) {   // 条目已删除或不在当前模式 → 清掉固定状态
            clearPinnedItem();
        }
    }
    if (pinned && g_pinnedSide < 0) g_pinnedSide = 0;

    handleDeleteShortcut(sel, busy || deleteBlocked || querying);

    // 左：结果列表（ImGuiListClipper 虚拟滚动 + 256 行页缓存，50 万件每帧也只画 ~25 行）
    const ImVec2 panes = ImGui::GetContentRegionAvail();
    const float childH = std::max(1.0f, panes.y - imeBarH - ImGui::GetStyle().ItemSpacing.y);
    const float listWidth = paneListWidth(panes.x, g_split);
    beginSurface("list", ImVec2(listWidth, childH));
    char matchLabel[80];
    if (g_grid) {
        snprintf(matchLabel, sizeof(matchLabel), "%zu 项 · %zu / %zu 件%s", g_matchedIds.size(), g_matchedCount,
                 g_modeCount, querying ? " · 查询中" : "");
    } else {
        snprintf(matchLabel, sizeof(matchLabel), "%zu / %zu 件%s", g_matchedCount, g_modeCount,
                 querying ? " · 查询中" : "");
    }
    paneHeader("装备列表", matchLabel);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("收货页 = 共享仓库末页 · 取回后打开共享仓库放入倒数第二页");
    ImGui::PopStyleColor();
    const size_t pendingCnt = pendingInsertCount();
    if (pendingCnt > 0) {
        ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::goldHot));
        ImGui::TextWrapped("当前有 %zu 件装备待入仓，关闭盒子并打开共享仓库即可自动放入。", pendingCnt);
        ImGui::PopStyleColor();
        if (ImGui::SmallButton("取消排队##cancelPending")) {
            cancelPendingInserts();
        }
        ImGui::Separator();
    }
    ImGui::BeginChild("inventoryRows", ImVec2(0, 0));
    if (g_matchedIds.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::dim));
        ImGui::TextWrapped(g_modeCount == 0 ? "把装备放进共享仓库最后一页即可入库。" : "没有匹配的装备。");
        ImGui::PopStyleColor();
    } else if (g_grid) {
        drawItemGrid(busy, hc);
    } else {
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(g_matchedIds.size()));
        while (clipper.Step()) {
            for (int rowIdx = clipper.DisplayStart; rowIdx < clipper.DisplayEnd; ++rowIdx) {
                const uint32_t id = g_matchedIds[static_cast<size_t>(rowIdx)];
                const DescQueryRow* row = getListRow(static_cast<size_t>(rowIdx), g_appliedSeq, g_appliedVer, !busy);
                ImGui::PushID(static_cast<int>(id));
                const bool isPinned = g_pinned == id;
                const ImVec2 lineStart = ImGui::GetCursorScreenPos();
                const float lineEnd = lineStart.x + ImGui::GetContentRegionAvail().x;
                const float labelHeight = ImGui::GetTextLineHeight() + 6.0f;
                if (ImGui::Selectable("##equipment", g_selected == id, 0, ImVec2(0.0f, labelHeight))) {
                    // 点中的是固定件 → 忽略（不会取消固定、也不切换另一栏）
                    if (!isPinned) {
                        g_selected = id;
                        g_selectedInMatches = true;
                    }
                }
                if (row && ImGui::IsItemVisible()) {
                    const bool isQueued = g_queuedIds.find(id) != g_queuedIds.end();
                    const bool isReturned = !isQueued && g_returnedIds.find(id) != g_returnedIds.end();
                    const std::string label = buildRowLabel(*row, isPinned, isQueued, isReturned);
                    const ImVec4 base = colorForClass(row->rarityClass);
                    ImDrawList* draw = ImGui::GetWindowDrawList();
                    if (g_selected == id || isPinned)
                        draw->AddRectFilled(ImVec2(lineStart.x, lineStart.y + 3.0f),
                            ImVec2(lineStart.x + 2.0f, lineStart.y + labelHeight - 3.0f),
                            ImGui::GetColorU32(panelStyle::goldHot), 1.0f);
                    draw->PushClipRect(lineStart, ImVec2(lineEnd, lineStart.y + labelHeight), true);
                    drawListText(label, base, ImVec2(lineStart.x + 8.0f, lineStart.y + 3.0f));
                    draw->PopClipRect();
                }
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
    ImGui::EndChild();
    drawPaneSplitter("inventorySplitter", panes.x, childH, 300, g_split);

    // 右：详情。只有"固定件与当前选中不是同一件"时才分两栏——
    // 否则同一件装备会被显示两遍（且两个勾选框都像是"已固定"）。
    const ItemRecord* single = sel ? sel : pinned;
    const bool compare = pinned && single && (pinned->id != single->id);
    const auto group = (g_grid && g_appliedGrouped) ? g_groups.members.find(selId) : g_groups.members.end();
    bool openComparison = false;
    beginSurface("detail", ImVec2(0, childH));
    paneHeader(compare ? "装备对比" : "装备详情");
    if (!compare && sel && group != g_groups.members.end()) {
        openComparison = drawGroupPane(selId, group->second, curVer, hc, returnBlocked, deleteBlocked, busy);
    } else {
        ImGui::BeginChild("detailBody", ImVec2(0, 0));
        if (!compare) {
            // 单栏使用固定件原先所在侧以保留复选框状态。
            drawItemCard(single, (pinned && g_pinnedSide >= 0) ? g_pinnedSide : 0, returnBlocked, deleteBlocked, busy);
        } else {
            const ItemRecord* leftIt = (g_pinnedSide == 0) ? pinned : sel;
            const ItemRecord* rightIt = (g_pinnedSide == 0) ? sel : pinned;
            const int columns = ImGui::GetContentRegionAvail().x >= twoDetailColumnsWidth() ? 2 : 1;
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8, 8));
            if (ImGui::BeginTable("pinnedComparison", columns, ImGuiTableFlags_SizingStretchSame)) {
                ImGui::TableNextColumn();
                drawItemCard(leftIt, 0, returnBlocked, deleteBlocked, busy);
                ImGui::TableNextColumn();
                drawItemCard(rightIt, 1, returnBlocked, deleteBlocked, busy);
                ImGui::EndTable();
            }
            ImGui::PopStyleVar();
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();
    if (busy) ImGui::EndDisabled();
    if (openComparison) ImGui::OpenPopup(g_groupComparison.title.c_str());
    drawGroupComparison(hc, returnBlocked, busy);
    drawDeleteConfirmation(busy || deleteBlocked);
    if (g_modalOpen) g_panelRect = {0, 0, static_cast<LONG>(screen.x), static_cast<LONG>(screen.y)};
    ime::drawBar(imeBarH);
    ImGui::End();
    savePanelPrefs();
}


}  // namespace overlay
}  // namespace gdia
