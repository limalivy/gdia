// 面板：纯绘制 + 显式状态结构体 PanelViewState（零 Win32、零 D3D11、零 game/platform 头、零函数内 static）。
// 所有业务状态通过 IPanelHost 的只读快照和命令接口解耦，支持脱离游戏宿主进行离线 UI 模拟测试。
#include "ui/panel.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

#include "imgui.h"

#include "core/panel_model.h"
#include "core/text.h"
#include "ui/panel_style.h"
#include "ui/panel_widgets.h"

namespace gdia {
namespace overlay {
namespace {

enum class IntParseResult : uint8_t { Empty, Valid, Invalid };

IntParseResult parseStatLimitStrict(const char* input, int& outValue) {
    if (!input) return IntParseResult::Empty;
    const char* p = input;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\0') return IntParseResult::Empty;
    char* end = nullptr;
    errno = 0;
    const long long value = std::strtoll(p, &end, 10);
    if (end == p) return IntParseResult::Invalid;
    while (*end == ' ' || *end == '\t') ++end;
    if (*end != '\0') return IntParseResult::Invalid;
    if (errno == ERANGE ||
        value < static_cast<long long>((std::numeric_limits<int>::min)()) ||
        value > static_cast<long long>((std::numeric_limits<int>::max)())) {
        return IntParseResult::Invalid;
    }
    outValue = static_cast<int>(value);
    return IntParseResult::Valid;
}

void normalizeStatRangeIfIdle(PanelViewState& state) {
    if (!state.statRangeEditing && !state.statMinInvalid && !state.statMaxInvalid &&
        state.statMinText[0] && state.statMaxText[0] && state.statMin > state.statMax) {
        std::swap(state.statMin, state.statMax);
        std::swap(state.statMinText, state.statMaxText);
    }
}

PanelLayoutPrefs currentLayoutPrefs(const PanelViewState& state) {
    PanelLayoutPrefs p;
    p.fullscreen = state.fullscreen;
    p.grid = state.grid;
    p.sort = state.sort;
    p.split = state.split;
    p.winX = static_cast<int>(state.windowPosX);
    p.winY = static_cast<int>(state.windowPosY);
    p.winW = static_cast<int>(state.windowSizeX);
    p.winH = static_cast<int>(state.windowSizeY);
    return sanitizePanelLayout(p);
}

void loadPanelPrefs(const PanelHostSnapshot& snap, PanelViewState& state) {
    if (state.layoutPrefsLoaded || !snap.settings.prefsInitialized) return;
    const PanelLayoutPrefs p = sanitizePanelLayout(snap.settings.panelLayout);
    state.fullscreen = p.fullscreen;
    state.setGridView(p.grid);
    state.sort = p.sort;
    state.split = p.split;
    state.windowPosX = static_cast<float>(p.winX);
    state.windowPosY = static_cast<float>(p.winY);
    state.windowSizeX = static_cast<float>(p.winW);
    state.windowSizeY = static_cast<float>(p.winH);
    state.savedLayoutPrefs = currentLayoutPrefs(state);
    state.layoutPrefsLoaded = true;
}

void savePanelPrefs(IPanelHost& host, const PanelHostSnapshot& snap, PanelViewState& state) {
    if (!state.layoutPrefsLoaded || ImGui::IsMouseDown(ImGuiMouseButton_Left)) return;
    const PanelLayoutPrefs cur = currentLayoutPrefs(state);
    if (cur == state.savedLayoutPrefs && !snap.settings.layoutNeedsUpgrade) return;
    if (host.savePanelLayout(cur)) {
        state.savedLayoutPrefs = cur;
    }
}

void beginPanelWindow(PanelViewState& state, bool* visible, ImVec2 screen) {
    const ImGuiWindowFlags sharedFlags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    if (state.fullscreen) {
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(screen, ImGuiCond_Always);
        ImGui::Begin("恐怖黎明装备盒子###fullscreenBox", visible,
                     sharedFlags | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize);
        return;
    }

    const ImVec2 minSize(std::min(980.0f, screen.x), std::min(620.0f, screen.y));
    const ImVec2 size(std::clamp(state.windowSizeX > 0 ? state.windowSizeX : screen.x * 0.88f, minSize.x, screen.x),
                      std::clamp(state.windowSizeY > 0 ? state.windowSizeY : screen.y * 0.88f, minSize.y, screen.y));
    const ImVec2 pos(
        std::clamp(state.windowPosX < 0 ? (screen.x - size.x) * 0.5f : state.windowPosX, 0.0f, screen.x - size.x),
        std::clamp(state.windowPosY < 0 ? (screen.y - size.y) * 0.5f : state.windowPosY, 0.0f, screen.y - size.y));
    const auto condition =
        (state.lastScreenX != screen.x || state.lastScreenY != screen.y) ? ImGuiCond_Always : ImGuiCond_Appearing;
    state.lastScreenX = screen.x;
    state.lastScreenY = screen.y;
    ImGui::SetNextWindowSizeConstraints(minSize, screen);
    ImGui::SetNextWindowPos(pos, condition);
    ImGui::SetNextWindowSize(size, condition);
    ImGui::Begin("恐怖黎明装备盒子###windowBox", nullptr, sharedFlags);
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    state.windowPosX = wp.x;
    state.windowPosY = wp.y;
    state.windowSizeX = ws.x;
    state.windowSizeY = ws.y;
}

std::string buildRowLabel(const DescQueryRow& row, bool pinned, bool queued, bool returned) {
    std::string label;
    label.reserve(row.name.size() + 36);
    if (pinned) label += "[已固定] ";
    if (queued) label += "[待入仓] ";
    else if (returned) label += "[已取回] ";
    char levelBuf[24];
    std::snprintf(levelBuf, sizeof(levelBuf), "Lv%-3u ", row.level);
    label += levelBuf;
    label += row.name;
    return label;
}

void drawItemGrid(IPanelHost& host, PanelViewState& state, bool busy, bool hardcore, uint64_t nowMs) {
    constexpr float gap = 16.0f;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
    const float avail = ImGui::GetContentRegionAvail().x;
    const float tileH = std::max(76.0f, ImGui::GetTextLineHeight() * 2.6f);
    const int columns = std::max(1, static_cast<int>((avail + gap) / (tileH + 8.0f + gap)));
    const float width = std::floor((avail - gap * (columns - 1)) / columns);
    const auto& matchedIds = state.query.matchedIds();
    const auto& membersMap = state.query.groups().members;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>((matchedIds.size() + columns - 1) / columns));
    while (clipper.Step()) {
        for (int line = clipper.DisplayStart; line < clipper.DisplayEnd; ++line) {
            for (int column = 0; column < columns; ++column) {
                const size_t index = static_cast<size_t>(line) * columns + column;
                if (index >= matchedIds.size()) break;
                if (column) ImGui::SameLine();
                const uint32_t id = matchedIds[index];
                const auto* row = state.query.listRow(host, index, !busy, nowMs);
                ImGui::PushID(static_cast<int>(id));
                ItemRecord item;
                if (!row || !host.readItem(id, item, false) || item.hardcore != hardcore) {
                    ImGui::Dummy(ImVec2(width, tileH));
                } else {
                    const auto group = state.query.appliedGrouped() ? membersMap.find(id) : membersMap.end();
                    const size_t count = group == membersMap.end() ? 1 : group->second.size();
                    if (drawGridTile(host, item, *row, state.selected == id, ImVec2(width, tileH), count)) {
                        state.selected = id;
                        state.selectedInMatches = true;
                    }
                }
                ImGui::PopID();
            }
        }
    }
    ImGui::PopStyleVar();
}

void drawLevelFields(PanelViewState& state, float fieldWidth) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Lv");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fieldWidth);
    ImGui::InputInt("##lmin", &state.levelMin, 0, 0);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("下限为 0 时包含尚未刷新等级的装备。");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fieldWidth);
    ImGui::InputInt("##lmax", &state.levelMax, 0, 0);
}

void drawStatFields(PanelViewState& state) {
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::InputTextWithHint("##stat", "属性关键词", state.statName, sizeof(state.statName));
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##statPresets", "常用属性")) {
        state.popups.modalOpen = true;
        for (const char* preset : {"物理伤害", "穿刺伤害", "火焰伤害", "冰冷伤害", "闪电伤害", "流血伤害",
                                   "火焰抗性", "冰冷抗性", "闪电抗性", "毒酸抗性", "元素抗性",
                                   "攻击能力", "防御能力", "攻击速度", "移动速度", "生命值"}) {
            if (ImGui::Selectable(preset, std::strcmp(preset, state.statName) == 0))
                std::snprintf(state.statName, sizeof(state.statName), "%s", preset);
        }
        ImGui::EndCombo();
    }
    const float width = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    ImGui::SetNextItemWidth(width);
    const bool minEdited = ImGui::InputTextWithHint("##statmin", "整数下限", state.statMinText,
                                                    sizeof(state.statMinText), ImGuiInputTextFlags_CharsDecimal);
    const bool minActive = ImGui::IsItemActive();
    if (minEdited) {
        int parsed = 0;
        const auto res = parseStatLimitStrict(state.statMinText, parsed);
        if (res == IntParseResult::Empty) {
            state.statMin = panel::kStatMinDefault;
            state.statMinInvalid = false;
        } else if (res == IntParseResult::Valid) {
            state.statMin = parsed;
            state.statMinInvalid = false;
        } else {
            state.statMinInvalid = true;
        }
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(width);
    const bool maxEdited = ImGui::InputTextWithHint("##statmax", "整数上限", state.statMaxText,
                                                    sizeof(state.statMaxText), ImGuiInputTextFlags_CharsDecimal);
    const bool maxActive = ImGui::IsItemActive();
    if (maxEdited) {
        int parsed = 0;
        const auto res = parseStatLimitStrict(state.statMaxText, parsed);
        if (res == IntParseResult::Empty) {
            state.statMax = panel::kStatMaxDefault;
            state.statMaxInvalid = false;
        } else if (res == IntParseResult::Valid) {
            state.statMax = parsed;
            state.statMaxInvalid = false;
        } else {
            state.statMaxInvalid = true;
        }
    }
    state.statRangeEditing = minActive || maxActive;
    normalizeStatRangeIfIdle(state);
    if (state.statMinInvalid || state.statMaxInvalid) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "数值区间仅支持整数，当前保留上次有效条件");
        ImGui::PopTextWrapPos();
    }
}

void drawQualityFilter(const IPanelHost& host, PanelViewState& state, float width, int count) {
    char selected[40];
    std::snprintf(selected, sizeof(selected), "%d 档品质", count);
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo("##quality", count == 5 ? "全部品质" : selected)) {
        state.popups.modalOpen = true;
        const char* names[] = {"普通", "魔法", "稀有", "史诗", "传奇"};
        for (int i = 0; i < 5; ++i) {
            ImGui::PushStyleColor(ImGuiCol_CheckMark, colorForClass(host, static_cast<uint32_t>(3 + i)));
            ImGui::Checkbox(names[i], &state.rar[i]);
            ImGui::PopStyleColor();
        }
        ImGui::EndCombo();
    }
}

}  // namespace

namespace panel_detail {

void drawTypeFilter(PanelViewState& state, float width) {
    const auto& types = state.query.types();
    if (!state.typeFilter.empty() && std::find(types.begin(), types.end(), state.typeFilter) == types.end())
        state.typeFilter.clear();
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo("##type", !state.typeFilter.empty() ? state.typeFilter.c_str() : "全部类型")) {
        state.popups.modalOpen = true;
        if (ImGui::Selectable("全部类型", state.typeFilter.empty())) state.typeFilter.clear();
        for (const auto& type : types)
            if (ImGui::Selectable(type.c_str(), state.typeFilter == type)) state.typeFilter = type;
        ImGui::EndCombo();
    }
}

void drawToolbar(IPanelHost& host, const PanelHostSnapshot& snap, PanelViewState& state, bool storeBlocked) {
    if (!beginSurface("toolbar", ImVec2(0, ImGui::GetFrameHeight() + 22.0f))) {
        ImGui::EndChild();
        return;
    }
    const bool busy = snap.refresh.busy;
    const char* mode = snap.world.hardcore ? "专家" : "普通";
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
    ImGui::GetWindowDrawList()->AddCircleFilled(
        ImVec2(statusMax.x + 8, (statusMin.y + statusMax.y) * 0.5f), 2.8f,
        ImGui::GetColorU32(snap.world.gameConnected ? IM_COL32(104, 201, 138, 255) : panelStyle::dim));

    float rightWidth = iconsWidth;
    const int qualityCount = static_cast<int>(std::count(std::begin(state.rar), std::end(state.rar), true));
    const bool levelActive = state.levelMin != 0 || state.levelMax != 100;
    const bool statActive = state.statName[0] || state.statMinText[0] || state.statMaxText[0];
    const int filterCount = levelActive + (qualityCount != 5) + (!state.typeFilter.empty()) +
                            state.socketedOnly + state.ascendedOnly + statActive;
    const bool anyFilter = state.search[0] || filterCount;
    char filters[40];
    std::snprintf(filters, sizeof(filters), filterCount ? "筛选 %d" : "筛选", filterCount);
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
    ImGui::InputTextWithHint("##search", "关键词 / 拼音", state.search, sizeof(state.search));
    if (showLevels) {
        ImGui::SameLine();
        drawLevelFields(state, levelField);
    }
    ImGui::SameLine();
    if (inlineFilters) {
        drawQualityFilter(host, state, qualityWidth, qualityCount);
        ImGui::SameLine();
        drawTypeFilter(state, typeWidth);
        ImGui::SameLine();
        ImGui::Checkbox("镶嵌", &state.socketedOnly);
        ImGui::SameLine();
        ImGui::Checkbox("飞升", &state.ascendedOnly);
        ImGui::SameLine();
        if (ImGui::Button("属性")) ImGui::OpenPopup("属性筛选");
        ImGui::SetNextWindowSizeConstraints(ImVec2(270, 0), ImVec2(420, 600));
        if (ImGui::BeginPopup("属性筛选")) {
            state.popups.modalOpen = true;
            drawStatFields(state);
            ImGui::EndPopup();
        }
    } else {
        const std::string button = std::string(filters) + "###filters";
        if (ImGui::Button(button.c_str())) ImGui::OpenPopup("筛选条件");
        ImGui::SetNextWindowSizeConstraints(ImVec2(285, 0), ImVec2(420, 620));
        if (ImGui::BeginPopup("筛选条件")) {
            state.popups.modalOpen = true;
            if (!showLevels) drawLevelFields(state, levelField);
            drawQualityFilter(host, state, -1.0f, qualityCount);
            drawTypeFilter(state, -1.0f);
            ImGui::Checkbox("镶嵌", &state.socketedOnly);
            ImGui::SameLine();
            ImGui::Checkbox("飞升", &state.ascendedOnly);
            ImGui::Separator();
            drawStatFields(state);
            if (!showClear && anyFilter && textButton("清除条件", panelStyle::dim)) state.clearFilters();
            ImGui::EndPopup();
        }
    }

    const float rightX = start + width - rightWidth;
    if (ImGui::GetCursorPosX() <= rightX) ImGui::SameLine(rightX);
    else ImGui::SameLine();
    if (showClear) {
        if (anyFilter) {
            if (textButton("清除条件", panelStyle::dim)) state.clearFilters();
        } else {
            ImGui::Dummy(ImVec2(clearWidth, icon));
        }
        ImGui::SameLine();
    }
    if (toolbarIcon(ToolbarIcon::Sort, "##sort", "排序", state.sort != 0)) ImGui::OpenPopup("排序选项");
    if (ImGui::BeginPopup("排序选项")) {
        state.popups.modalOpen = true;
        const char* sorts[] = {"等级降序", "等级升序", "名称", "最近入库", "数量降序"};
        for (int i = 0; i < IM_ARRAYSIZE(sorts); ++i) {
            if (ImGui::Selectable(sorts[i], state.sort == i)) {
                state.sort = i;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (toolbarIcon(state.grid ? ToolbarIcon::Grid : ToolbarIcon::List, "##view",
                    state.grid ? "切换为列表" : "切换为缩略图"))
        state.setGridView(!state.grid);
    ImGui::EndDisabled();
    ImGui::SameLine();
    const ImU32 settingsDot =
        (snap.settings.groundPickupEnabled || snap.settings.lootFilterConfig.enabled)
            ? IM_COL32(104, 201, 138, 255)
            : (snap.refresh.dataChanged && snap.refresh.canRefreshCache) ? panelStyle::goldHot : 0;
    if (toolbarIcon(ToolbarIcon::Settings, "##settings", "设置", false, settingsDot))
        ImGui::OpenPopup("设置##toolbar");
    drawSettingsPopup(host, snap, state.popups, storeBlocked, state.fullscreen);
    ImGui::SameLine();
    ImGui::BeginDisabled(busy);
    if (toolbarIcon(ToolbarIcon::Close, "##close", "关闭（ESC / F8）")) {
        host.requestClosePanel();
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
}

void syncPanelIdentity(IPanelHost& host, const PanelHostSnapshot& snap, PanelViewState& state) {
    const int modeKey = snap.world.hardcore ? 1 : 0;
    const uint64_t generation = snap.vault.generation;
    if (state.visibleMode != modeKey || state.visibleGeneration != generation) {
        const bool generationChanged = state.visibleGeneration != generation;
        state.visibleGeneration = generation;
        state.visibleMode = modeKey;
        state.popups.onIdentityChanged();
        state.query.resetForIdentityChange();
        state.selected = 0;
        state.selectedInMatches = false;
        state.clearPinnedItem();
        host.clearDeleteFailed();
        if (generationChanged) host.clearRefreshFailed();
    }
}

}  // namespace panel_detail

PanelViewState& defaultPanelState() {
    static PanelViewState s_state(QueryExecMode::AsyncWorkerDetached);
    return s_state;
}

void onPanelHidden(PanelViewState& state) {
    state.popups.onHide();
    ++state.panelSession;
}

void onPanelHidden() {
    onPanelHidden(defaultPanelState());
}

void drawPanel(IPanelHost& host, bool* visible) {
    drawPanel(host, defaultPanelState(), visible);
}

void drawPanel(IPanelHost& host, PanelViewState& state, bool* visible) {
    const PanelHostSnapshot snap = host.snapshot();
    loadPanelPrefs(snap, state);
    state.popups.modalOpen = false;
    state.statRangeEditing = false;
    const uint64_t curVer = snap.vault.dataVersion;
    const bool hc = snap.world.hardcore;
    const int modeKey = hc ? 1 : 0;
    panel_detail::syncPanelIdentity(host, snap, state);

    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    if (screen.x <= 0 || screen.y <= 0) return;
    beginPanelWindow(state, visible, screen);
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    host.setPanelRect(static_cast<int32_t>(wp.x), static_cast<int32_t>(wp.y),
                      static_cast<int32_t>(wp.x + ws.x), static_cast<int32_t>(wp.y + ws.y));
    const float imeBarH = imeBarHeight();
    const bool busy = snap.refresh.busy;
    const StoreRecoveryUiState& storeUi = snap.vault.storeUi;
    const bool storeBlocked = !storeUi.issueText.empty();
    const bool returnBlocked = storeBlocked;
    const bool deleteBlocked = storeBlocked || snap.deletion.status == DeleteStatus::Pending;

    const bool versionChanged = state.query.syncDataVersion(host, curVer, snap.vault.modeCount);
    state.query.pollCompleted(host, modeKey, curVer, versionChanged, state.selected, state.selectedInMatches);

    const size_t totalCount = snap.vault.totalCount;
    const size_t maxCount = snap.vault.maxItems;
    const bool libraryFull = totalCount >= maxCount;
    const DescRepairStatus repairSt = snap.refresh.repairStatus;
    const bool repairingIndex = (repairSt == DescRepairStatus::Running);
    if (totalCount == 0) {
        state.query.resetForEmptyVault(modeKey, curVer, state.selected, state.selectedInMatches);
    }

    panel_detail::drawToolbar(host, snap, state, storeBlocked);

    const bool refreshAllowed = snap.refresh.canRefreshCache;
    if (libraryFull) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::danger),
                           "装备库已满（已达 %zu 件上限），请先取回或删除部分装备后再继续存入 [W108]", maxCount);
        ImGui::PopTextWrapPos();
    }
    if (storeBlocked) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", storeUi.issueText.c_str());
        ImGui::PopTextWrapPos();
    }
    if (snap.vault.storeInitialized && snap.world.worldAlive && !snap.world.gameDataLoaded) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "未能读取当前游戏或 Mod 的装备数据库，自动入库、地面过滤与刷新缓存暂不可用 [E225]");
        ImGui::PopTextWrapPos();
    }
    drawStoreRecoveryBanner(host, state.popups, busy, storeUi);
    if (!snap.vault.storeSwitchNotice.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(0.42f, 0.82f, 0.56f, 1.0f), "%s", snap.vault.storeSwitchNotice.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("知道了##switch")) host.dismissStoreSwitchNotice();
    }
    drawImportNotice(snap.vault, state.popups);

    if (state.query.queryFailed() && totalCount > 0) {
        ImGui::PushTextWrapPos();
        const DescQueryError qErr = state.query.queryError();
        const char* reasonText =
            (qErr == DescQueryError::BusyOrLocked)
                ? "本地检索缓存正被其他程序占用（装备本体完好，未丢失）。请关闭占用程序后重试，或点击修复检索索引 [E401]"
                : (qErr == DescQueryError::Missing)
                      ? "本地检索缓存文件缺失（装备本体完好，未丢失），点击「修复检索索引」即可恢复列表 [E402]"
                      : (qErr == DescQueryError::IdentityBlocked)
                            ? "本地检索缓存同步与自动重建未完成（装备本体完好，未丢失），请关闭占用程序后点击「修复检索索引」[E416]"
                            : (qErr == DescQueryError::IoOrOther)
                                  ? "本地检索缓存读写异常（装备本体完好，未丢失），请检查文件权限或磁盘状态后点击「修复检索索引」[E418]"
                                  : "本地检索缓存已损坏或版本不兼容（装备本体完好，未丢失），点击「修复检索索引」即可恢复列表 [E403]";
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", reasonText);
        ImGui::PopTextWrapPos();
        if (repairingIndex) {
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "正在修复本地检索索引，请稍候…");
        } else {
            if (!busy) {
                if (ImGui::SmallButton("修复检索索引##sqlrepair")) {
                    state.query.invalidateFilterCache();
                    host.requestRepairDescIndex();
                }
                ImGui::SameLine();
            }
            if (ImGui::SmallButton("重试连接##sqlretry")) {
                state.query.requestReconnect(host);
                state.query.clearQueryFailureAndFilterCache();
            }
            if (!busy && qErr != DescQueryError::BusyOrLocked && refreshAllowed) {
                ImGui::SameLine();
                if (ImGui::SmallButton("重新生成属性##sqlrefresh")) host.requestRefresh();
            }
            if (repairSt == DescRepairStatus::Failed && !snap.refresh.repairFailMessage.empty()) {
                ImGui::PushTextWrapPos();
                ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", snap.refresh.repairFailMessage.c_str());
                ImGui::PopTextWrapPos();
            }
        }
    }
    const size_t failedIdx = snap.vault.descIndexFailedCount;
    if (!state.query.queryFailed() && failedIdx > 0) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "有 %zu 件装备的检索索引未能同步（装备本体已安全保存），修复索引即可同步显示 [E405]",
                           failedIdx);
        ImGui::PopTextWrapPos();
        if (repairingIndex) {
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "正在修复本地检索索引，请稍候…");
        } else if (!busy) {
            if (ImGui::SmallButton("修复检索索引##idxrepair")) host.requestRepairDescIndex();
            if (refreshAllowed) {
                ImGui::SameLine();
                if (ImGui::SmallButton("刷新缓存##idxretry")) host.requestRefresh();
            }
            if (repairSt == DescRepairStatus::Failed && !snap.refresh.repairFailMessage.empty()) {
                ImGui::PushTextWrapPos();
                ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", snap.refresh.repairFailMessage.c_str());
                ImGui::PopTextWrapPos();
            }
        }
    }
    if (snap.deletion.status == DeleteStatus::Failed && !snap.deletion.failMessage.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", snap.deletion.failMessage.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("知道了##delFail")) host.clearDeleteFailed();
    }
    if (!snap.refresh.failMessage.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", snap.refresh.failMessage.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("知道了##refFail")) host.clearRefreshFailed();
    }
    if (!busy && !state.query.queryFailed() && snap.refresh.dataChanged && refreshAllowed) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "游戏数据或 Mod 已变化，装备描述缓存需要更新 [W109]");
        ImGui::SameLine();
        if (ImGui::Button("刷新缓存")) host.requestRefresh();
    }
    if (busy) {
        char label[64];
        if (snap.refresh.writing) std::snprintf(label, sizeof(label), "正在写入缓存数据库");
        else std::snprintf(label, sizeof(label), "重建缓存 %ld / %ld", snap.refresh.done, snap.refresh.total);
        const float progress = snap.refresh.writing
                                   ? 1.0f
                                   : (snap.refresh.total > 0 ? static_cast<float>(snap.refresh.done) / snap.refresh.total : 0.0f);
        ImGui::ProgressBar(progress, ImVec2(-1.0f, 0.0f), label);
    }

    // 筛选条件：任何一项或数据版本变化时交由 PanelQueryStore 派发
    normalizeStatRangeIfIdle(state);
    if (state.query.typesMode() != modeKey) state.typeFilter.clear();
    FilterKey cur;
    std::memcpy(cur.search, state.search, sizeof(cur.search));
    std::memcpy(cur.stat, state.statName, sizeof(cur.stat));
    cur.lmin = state.levelMin;
    cur.lmax = state.levelMax;
    cur.smin = state.statMin;
    cur.smax = state.statMax;
    cur.type = state.typeFilter;
    cur.sort = state.sort;
    cur.hc = modeKey;
    cur.socketedOnly = state.socketedOnly;
    cur.ascendedOnly = state.ascendedOnly;
    cur.grouped = state.grid;
    cur.restrictToSnapshot = !storeUi.status.writable;
    cur.pinnedId = state.pinned;
    for (int i = 0; i < 5; ++i) cur.rar[i] = state.rar[i];

    state.query.updateAndDispatch(host, cur, curVer, snap.nowMs, totalCount, busy, repairingIndex,
                                  versionChanged, state.selected, state.selectedInMatches);

    const bool querying = state.query.isQuerying(totalCount, busy, repairingIndex);

    // 结果列表 + 详情：重建期间同样锁定
    if (busy) ImGui::BeginDisabled();

    const uint32_t selId = state.selectedInMatches ? state.selected : 0;
    const ItemRecord* sel = state.query.loadDetailSlot(host, 0, selId, curVer, hc, busy, snap.nowMs);
    const ItemRecord* pinned = nullptr;
    if (state.pinned > 0) {
        pinned = state.query.loadDetailSlot(host, 1, state.pinned, curVer, hc, busy, snap.nowMs);
        if (!busy && !pinned) state.clearPinnedItem();
    }
    if (pinned && state.pinnedSide < 0) state.pinnedSide = 0;

    const bool inGridGroupedItem =
        sel != nullptr && state.grid && (!state.query.appliedGrouped() || state.query.groups().members.count(sel->id) > 0);
    handleDeleteShortcut(state.popups, sel, busy || deleteBlocked || querying, inGridGroupedItem, snap.nowMs);

    // 左：结果列表（ImGuiListClipper 虚拟滚动 + 256 行页缓存）
    const ImVec2 panes = ImGui::GetContentRegionAvail();
    const float childH = std::max(1.0f, panes.y - imeBarH - ImGui::GetStyle().ItemSpacing.y);
    const float listWidth = paneListWidth(panes.x, state.split);
    const auto& matchedIds = state.query.matchedIds();
    beginSurface("list", ImVec2(listWidth, childH));
    char matchLabel[80];
    const size_t modeDenominator = snap.vault.modeCount;
    if (state.grid) {
        std::snprintf(matchLabel, sizeof(matchLabel), "%zu 项 · %zu / %zu 件%s", matchedIds.size(),
                      state.query.matchedCount(), modeDenominator, querying ? " · 查询中" : "");
    } else {
        std::snprintf(matchLabel, sizeof(matchLabel), "%zu / %zu 件%s", state.query.matchedCount(),
                      modeDenominator, querying ? " · 查询中" : "");
    }
    paneHeader("装备列表", matchLabel);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("收货页 = 共享仓库末页 · 取回后打开共享仓库放入倒数第二页");
    ImGui::PopStyleColor();
    const size_t pendingCnt = snap.vault.pendingInsertCount;
    if (pendingCnt > 0) {
        ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::goldHot));
        ImGui::TextWrapped("当前有 %zu 件装备待入仓，关闭盒子并打开共享仓库即可自动放入。", pendingCnt);
        ImGui::PopStyleColor();
        if (ImGui::SmallButton("取消排队##cancelPending")) {
            host.cancelPendingInserts();
        }
        ImGui::Separator();
    }
    ImGui::BeginChild("inventoryRows", ImVec2(0, 0));
    if (matchedIds.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::dim));
        ImGui::TextWrapped(modeDenominator == 0 ? "把装备放进共享仓库最后一页即可入库。" : "没有匹配的装备。");
        ImGui::PopStyleColor();
    } else if (state.grid) {
        drawItemGrid(host, state, busy, hc, snap.nowMs);
    } else {
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(matchedIds.size()));
        while (clipper.Step()) {
            for (int rowIdx = clipper.DisplayStart; rowIdx < clipper.DisplayEnd; ++rowIdx) {
                const uint32_t id = matchedIds[static_cast<size_t>(rowIdx)];
                const DescQueryRow* row = state.query.listRow(host, static_cast<size_t>(rowIdx), !busy, snap.nowMs);
                ImGui::PushID(static_cast<int>(id));
                const bool isPinned = state.pinned == id;
                const ImVec2 lineStart = ImGui::GetCursorScreenPos();
                const float lineEnd = lineStart.x + ImGui::GetContentRegionAvail().x;
                const float labelHeight = ImGui::GetTextLineHeight() + 6.0f;
                if (ImGui::Selectable("##equipment", state.selected == id, 0, ImVec2(0.0f, labelHeight))) {
                    // 点中的是固定件 → 忽略（不会取消固定、也不切换另一栏）
                    if (!isPinned) {
                        state.selected = id;
                        state.selectedInMatches = true;
                    }
                }
                if (row && ImGui::IsItemVisible()) {
                    const bool isQueued = state.query.isQueued(id);
                    const bool isReturned = state.query.isReturned(id);
                    const std::string label = buildRowLabel(*row, isPinned, isQueued, isReturned);
                    const ImVec4 base = colorForClass(host, row->rarityClass);
                    ImDrawList* draw = ImGui::GetWindowDrawList();
                    if (state.selected == id || isPinned)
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
    drawPaneSplitter("inventorySplitter", panes.x, childH, 300, state.split);

    // 右：详情。只有“固定件与当前选中不是同一件”时才分两栏。
    const DetailPaneBinding detailBinding{state.grid, &state.selected, &state.pinned, &state.pinnedSide};
    const ItemRecord* single = sel ? sel : pinned;
    const bool compare = pinned && single && (pinned->id != single->id);
    const auto& membersMap = state.query.groups().members;
    const auto group = (state.grid && state.query.appliedGrouped()) ? membersMap.find(selId) : membersMap.end();
    bool openComparison = false;
    beginSurface("detail", ImVec2(0, childH));
    paneHeader(compare ? "装备对比" : "装备详情");
    if (!compare && sel && group != membersMap.end()) {
        openComparison = drawGroupPane(host, snap, state.popups, detailBinding, selId, group->second,
                                       state.query.appliedSeq(), state.panelSession, returnBlocked,
                                       deleteBlocked, busy);
    } else {
        ImGui::BeginChild("detailBody", ImVec2(0, 0));
        if (!compare) {
            drawItemCard(host, snap, state.popups, detailBinding, single,
                         (pinned && state.pinnedSide >= 0) ? state.pinnedSide : 0,
                         returnBlocked, deleteBlocked, busy);
        } else {
            const ItemRecord* leftIt = (state.pinnedSide == 0) ? pinned : sel;
            const ItemRecord* rightIt = (state.pinnedSide == 0) ? sel : pinned;
            const int columns = ImGui::GetContentRegionAvail().x >= twoDetailColumnsWidth() ? 2 : 1;
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(8, 8));
            if (ImGui::BeginTable("pinnedComparison", columns, ImGuiTableFlags_SizingStretchSame)) {
                ImGui::TableNextColumn();
                drawItemCard(host, snap, state.popups, detailBinding, leftIt, 0, returnBlocked, deleteBlocked, busy);
                ImGui::TableNextColumn();
                drawItemCard(host, snap, state.popups, detailBinding, rightIt, 1, returnBlocked, deleteBlocked, busy);
                ImGui::EndTable();
            }
            ImGui::PopStyleVar();
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();
    if (busy) ImGui::EndDisabled();
    if (openComparison) ImGui::OpenPopup(state.popups.groupComparison.title.c_str());
    drawGroupComparison(host, snap, state.popups, state.panelSession, returnBlocked, busy);
    drawDeleteConfirmation(host, state.popups, busy || deleteBlocked);
    if (state.popups.modalOpen)
        host.setPanelRect(0, 0, static_cast<int32_t>(screen.x), static_cast<int32_t>(screen.y));
    drawImeBar(imeBarH, snap.ime, snap.buildCommit);
    ImGui::End();
    savePanelPrefs(host, snap, state);
}

}  // namespace overlay
}  // namespace gdia
