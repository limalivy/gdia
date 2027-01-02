// 面板：纯绘制 + 显式状态结构体 PanelViewState（零 Win32、零 D3D11、零 game/platform 头、零函数内 static）。
// 所有业务状态通过 IPanelHost 的只读快照和命令接口解耦，支持脱离游戏宿主进行离线 UI 模拟测试。
#include "ui/panel.h"
#include "ui/panel_banners.h"
#include "ui/panel_filters.h"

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

void beginPanelWindow(PanelViewState& state, ImVec2 screen) {
    const ImGuiWindowFlags sharedFlags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    if (state.fullscreen) {
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(screen, ImGuiCond_Always);
        ImGui::Begin("恐怖黎明装备盒子###fullscreenBox", nullptr,
                     sharedFlags | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize);
        return;
    }

    const ImVec2 minSize(std::min(980.0f, screen.x), std::min(620.0f, screen.y));
    const ImVec2 size(std::clamp(state.windowSizeX > 0 ? state.windowSizeX : screen.x * 0.88f, minSize.x, screen.x),
                      std::clamp(state.windowSizeY > 0 ? state.windowSizeY : screen.y * 0.88f, minSize.y, screen.y));
    const ImVec2 pos(
        std::clamp(state.windowPosX < 0 ? (screen.x - size.x) * 0.5f : state.windowPosX, 0.0f, screen.x - size.x),
        std::clamp(state.windowPosY < 0 ? (screen.y - size.y) * 0.5f : state.windowPosY, 0.0f, screen.y - size.y));
    const bool screenChanged = (state.lastScreenX != screen.x || state.lastScreenY != screen.y);
    const auto condition = screenChanged ? ImGuiCond_Always : ImGuiCond_Appearing;
    state.lastScreenX = screen.x;
    state.lastScreenY = screen.y;
    ImGui::SetNextWindowSizeConstraints(minSize, screen);
    ImGui::SetNextWindowPos(pos, condition);
    ImGui::SetNextWindowSize(size, condition);
    ImGui::Begin("恐怖黎明装备盒子###windowBox", nullptr, sharedFlags);
    const ImVec2 wp = ImGui::GetWindowPos();
    const ImVec2 ws = ImGui::GetWindowSize();
    const bool clampedByScreen =
        (state.windowSizeX > screen.x + 0.5f || state.windowSizeY > screen.y + 0.5f);
    const bool movedOrResized =
        std::fabs(wp.x - state.appliedWinPosX) > 0.5f || std::fabs(wp.y - state.appliedWinPosY) > 0.5f ||
        std::fabs(ws.x - state.appliedWinSizeX) > 0.5f || std::fabs(ws.y - state.appliedWinSizeY) > 0.5f;
    // 仅在非切屏夹紧帧、且用户实际拖动/缩放（或首次初始化未设置尺寸）时更新持久化几何，避免小分辨率临时压小反写配置。
    if (!screenChanged && (movedOrResized || state.windowSizeX <= 0.0f || state.windowSizeY <= 0.0f)) {
        if (!clampedByScreen || movedOrResized) {
            state.windowPosX = wp.x;
            state.windowPosY = wp.y;
            state.windowSizeX = ws.x;
            state.windowSizeY = ws.y;
        }
    } else if (state.windowSizeX <= 0.0f || state.windowSizeY <= 0.0f) {
        state.windowPosX = wp.x;
        state.windowPosY = wp.y;
        state.windowSizeX = ws.x;
        state.windowSizeY = ws.y;
    }
    state.appliedWinPosX = wp.x;
    state.appliedWinPosY = wp.y;
    state.appliedWinSizeX = ws.x;
    state.appliedWinSizeY = ws.y;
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

size_t countQueuedInGroup(const PanelQueryStore& query, uint32_t repId, const std::vector<uint32_t>* members) {
    if (!query.hasQueued()) return 0;
    if (!members) return query.isQueued(repId) ? 1 : 0;
    size_t queued = 0;
    for (uint32_t mid : *members) {
        if (query.isQueued(mid)) ++queued;
    }
    return queued;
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
    const auto items = host.reader().readSnapshot();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>((matchedIds.size() + columns - 1) / columns), tileH + gap);
    while (clipper.Step()) {
        for (int line = clipper.DisplayStart; line < clipper.DisplayEnd; ++line) {
            for (int column = 0; column < columns; ++column) {
                const size_t index = static_cast<size_t>(line) * columns + column;
                if (index >= matchedIds.size()) break;
                if (column) ImGui::SameLine();
                const uint32_t id = matchedIds[index];
                const auto* row = state.query.listRow(host, index, !busy, nowMs);
                ImGui::PushID(static_cast<int>(id));
                const auto* item = findPanelItem(items, id);
                if (!row || !item || item->hardcore != hardcore) {
                    ImGui::Dummy(ImVec2(width, tileH));
                } else {
                    const auto group = state.query.appliedGrouped() ? membersMap.find(id) : membersMap.end();
                    const std::vector<uint32_t>* members = (group == membersMap.end()) ? nullptr : &group->second;
                    const size_t count = members ? members->size() : 1;
                    const size_t queuedCount = countQueuedInGroup(state.query, id, members);
                    if (drawGridTile(host, *item, *row, state.selected == id, ImVec2(width, tileH), count,
                                     queuedCount)) {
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

}  // namespace

namespace panel_detail {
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

void drawPanel(IPanelHost& host) {
    drawPanel(host, defaultPanelState());
}

void drawPanel(IPanelHost& host, PanelViewState& state) {
    const PanelHostSnapshot snap = host.snapshot();
    loadPanelPrefs(snap, state);
    state.statRangeEditing = false;
    const uint64_t curVer = snap.vault.dataVersion;
    const bool hc = snap.world.hardcore;
    const int modeKey = hc ? 1 : 0;
    panel_detail::syncPanelIdentity(host, snap, state);

    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    if (screen.x <= 0 || screen.y <= 0) return;
    beginPanelWindow(state, screen);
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
    const DescRepairStatus repairSt = snap.refresh.repairStatus;
    const bool repairingIndex = (repairSt == DescRepairStatus::Running);
    if (totalCount == 0) {
        state.query.resetForEmptyVault(modeKey, curVer, state.selected, state.selectedInMatches);
    }

    panel_detail::drawToolbar(host, snap, state, storeBlocked);

    drawPanelBanners(host, snap, state);

    // 筛选条件：任何一项或数据版本变化时交由 PanelQueryStore 派发
    const auto cur = panel_detail::currentFilters(state, modeKey, !storeUi.status.writable);

    state.query.updateAndDispatch(host, cur, curVer, snap.nowMs, totalCount, false, repairingIndex,
                                  versionChanged, state.selected, state.selectedInMatches);

    const bool querying = state.query.isQuerying(totalCount, false, repairingIndex);

    // P3 缓存刷新期间不锁定列表、搜索与取回操作（存取优先，自动中止刷新让路）
    const uint32_t selId = state.selectedInMatches ? state.selected : 0;
    const ItemRecord* sel = state.query.loadDetailSlot(host, 0, selId, curVer, hc, false, snap.nowMs);
    const ItemRecord* pinned = nullptr;
    if (state.pinned > 0) {
        pinned = state.query.loadDetailSlot(host, 1, state.pinned, curVer, hc, false, snap.nowMs);
        if (!pinned) state.clearPinnedItem();
    }
    if (pinned && state.pinnedSide < 0) state.pinnedSide = 0;

    const bool inGridGroupedItem =
        sel != nullptr && state.grid && (!state.query.appliedGrouped() || state.query.groups().members.count(sel->id) > 0);
    handleDeleteShortcut(state.popups, sel, deleteBlocked || querying, inGridGroupedItem, snap.nowMs);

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
        drawItemGrid(host, state, false, hc, snap.nowMs);
    } else {
        const float labelHeight = ImGui::GetTextLineHeight() + 6.0f;
        const float rowStep = labelHeight + ImGui::GetStyle().ItemSpacing.y;
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(matchedIds.size()), rowStep);
        while (clipper.Step()) {
            for (int rowIdx = clipper.DisplayStart; rowIdx < clipper.DisplayEnd; ++rowIdx) {
                const uint32_t id = matchedIds[static_cast<size_t>(rowIdx)];
                const DescQueryRow* row = state.query.listRow(host, static_cast<size_t>(rowIdx), true, snap.nowMs);
                ImGui::PushID(static_cast<int>(id));
                const bool isPinned = state.pinned == id;
                const ImVec2 lineStart = ImGui::GetCursorScreenPos();
                const float lineEnd = lineStart.x + ImGui::GetContentRegionAvail().x;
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
        const size_t groupQueuedCount = countQueuedInGroup(state.query, selId, &group->second);
        openComparison = drawGroupPane(host, snap, state.popups, detailBinding, selId, group->second,
                                       state.query.appliedSeq(), state.panelSession, returnBlocked,
                                       deleteBlocked, busy, groupQueuedCount);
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
    if (openComparison) ImGui::OpenPopup(state.popups.groupComparison.title.c_str());
    drawGroupComparison(host, snap, state.popups, state.panelSession, returnBlocked, false);
    drawDeleteConfirmation(host, state.popups, deleteBlocked);
    if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup))
        host.setPanelRect(0, 0, static_cast<int32_t>(screen.x), static_cast<int32_t>(screen.y));
    drawImeBar(imeBarH, snap.ime, snap.buildCommit);
    ImGui::End();
    savePanelPrefs(host, snap, state);
}

}  // namespace overlay
}  // namespace gdia
