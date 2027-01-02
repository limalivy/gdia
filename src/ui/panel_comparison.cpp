// 同款装备组浏览页与多件属性对比大弹窗（由 panel_popups.cpp 拆出，零 Win32/D3D11 依赖）。
#include "ui/panel_popups.h"

#include <algorithm>
#include <numeric>
#include <string>
#include <vector>

#include "imgui.h"

#include "core/text.h"
#include "ui/panel_style.h"
#include "ui/panel_widgets.h"

namespace gdia {
namespace overlay {
namespace {

bool panComparisonTable(ComparisonDrag& drag) {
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

}  // namespace

void drawGroupComparison(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                         uint64_t panelSession, bool blocked, bool refreshing) {
    auto& comparison = popups.groupComparison;
    if (comparison.title.empty()) return;
    const bool hardcore = snap.world.hardcore;
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    const float fs = ImGui::GetFontSize();
    ImGui::SetNextWindowSize(ImVec2(screen.x * 0.86f, screen.y * 0.78f), ImGuiCond_Appearing);
    bool open = true;
    if (!ImGui::BeginPopupModal(comparison.title.c_str(), &open,
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove)) {
        comparison = {};
        return;
    }

    if (!open || ImGui::IsKeyPressed(ImGuiKey_Escape) ||
        comparison.session != panelSession || comparison.hardcore != hardcore) {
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
        const auto items = host.reader().readSnapshot();
        for (int index : comparison.order) {
            if (!ImGui::TableNextColumn()) continue;
            const auto& column = comparison.columns[index];
            const size_t number = comparison.firstNumber + index;
            ImGui::Text("#%zu", number);
            drawGameText(column.name, colorForClass(host, column.rarityClass));
            ImGui::TextDisabled("Lv %u", column.level);
            const auto* current = findPanelItem(items, column.id);
            if (!current || current->hardcore != hardcore) {
                ImGui::TextDisabled("已离库");
                continue;
            }
            ImGui::PushID(static_cast<int>(column.id));
            drawReturnButton(host, snap.world, *current, blocked || panning, false, refreshing);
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
                ImGui::GetWindowDrawList()->AddText(
                    ImGui::GetFont(), ImGui::GetFontSize(), origin,
                    ImGui::GetColorU32(dim ? ImGuiCol_TextDisabled : ImGuiCol_Text), label.c_str(), nullptr, width);
            }
            for (int index : comparison.order) {
                if (!ImGui::TableNextColumn()) continue;
                const std::string& cell = row.cells[index];
                if (cell.empty()) {
                    ImGui::TextDisabled("—");
                    continue;
                }
                const compare::ValueMark mark =
                    static_cast<size_t>(index) < row.marks.size() ? row.marks[index] : compare::ValueMark::None;
                const bool isMax = (mark == compare::ValueMark::Max);
                const bool isMin = (mark == compare::ValueMark::Min);
                if (isMax) {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, IM_COL32(40, 100, 55, 165));
                } else if (isMin) {
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, IM_COL32(42, 74, 118, 165));
                }
                const float width = ImGui::GetContentRegionAvail().x;
                if (dim) ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s", cell.c_str());
                if (dim) ImGui::PopStyleColor();
                if (isMax || isMin) {
                    const char* badge = isMax ? "最大值" : "最小值";
                    const ImVec4 badgeColor = isMax ? ImVec4(0.58f, 0.88f, 0.64f, 1.0f)
                                                    : ImVec4(0.60f, 0.80f, 0.98f, 1.0f);
                    const float gap = ImGui::GetStyle().ItemSpacing.x;
                    if (ImGui::CalcTextSize(cell.c_str()).x + gap + ImGui::CalcTextSize(badge).x <= width)
                        ImGui::SameLine();
                    ImGui::TextColored(badgeColor, "%s", badge);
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

bool drawGroupPane(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                   const DetailPaneBinding& binding, uint32_t id, const std::vector<uint32_t>& members,
                   uint64_t appliedSeq, uint64_t panelSession, bool returnBlocked, bool deleteBlocked,
                   bool refreshing, size_t queuedCount) {
    auto& cache = popups.groupPane;
    const bool hardcore = snap.world.hardcore;
    const uint64_t ver = snap.vault.dataVersion;
    const int modeKey = hardcore ? 1 : 0;
    const bool groupSwitched = (cache.previousId != id || cache.previousMode != modeKey);
    const bool listUpdated = (cache.previousSeq != appliedSeq || cache.previousVer != ver);
    if (groupSwitched) cache.page = 0;
    const size_t pages = std::max<size_t>(1, (members.size() + kComparisonPageSize - 1) / kComparisonPageSize);
    if (cache.page >= pages) cache.page = pages - 1;
    const float headerWidth = ImGui::GetContentRegionAvail().x;
    const float twoColW = twoDetailColumnsWidth();
    ImGui::AlignTextToFramePadding();
    if (queuedCount > 0) {
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "同款 %zu 件（待入仓 %zu）",
                           members.size(), queuedCount);
    } else {
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "同款 %zu 件", members.size());
    }
    bool pageChanged = false;
    if (pages > 1) {
        if (headerWidth >= twoColW) ImGui::SameLine();
        ImGui::BeginDisabled(cache.page == 0);
        if (ImGui::Button("上一页")) {
            --cache.page;
            pageChanged = true;
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::Text("%zu / %zu", cache.page + 1, pages);
        ImGui::SameLine();
        ImGui::BeginDisabled(cache.page + 1 >= pages);
        if (ImGui::Button("下一页")) {
            ++cache.page;
            pageChanged = true;
        }
        ImGui::EndDisabled();
    }
    constexpr uint64_t kGroupLinesRetryMs = 250;
    if (groupSwitched || listUpdated || pageChanged) {
        cache.records.clear();
        cache.previousId = id;
        cache.previousMode = modeKey;
        cache.previousSeq = appliedSeq;
        cache.previousVer = ver;
        cache.linesIncomplete = false;
        cache.retryAfterMs = 0;
        const size_t first = cache.page * kComparisonPageSize;
        for (size_t i = first; i < std::min(members.size(), first + kComparisonPageSize); ++i) {
            ItemRecord item;
            if (!host.reader().readItem(members[i], item, true) || item.hardcore != hardcore) continue;
            if (item.lines.empty() && !host.reader().loadLines(item.id, item.lines)) {
                cache.linesIncomplete = true;
            }
            cache.records.push_back(std::move(item));
        }
        if (cache.linesIncomplete && snap.nowMs > 0) cache.retryAfterMs = snap.nowMs + kGroupLinesRetryMs;
    } else if (!refreshing && cache.linesIncomplete &&
               (snap.nowMs == 0 || cache.retryAfterMs == 0 || snap.nowMs >= cache.retryAfterMs)) {
        bool anyFailed = false;
        for (auto& item : cache.records) {
            if (item.lines.empty() && !host.reader().loadLines(item.id, item.lines)) {
                anyFailed = true;
            }
        }
        cache.linesIncomplete = anyFailed;
        cache.retryAfterMs = (anyFailed && snap.nowMs > 0) ? (snap.nowMs + kGroupLinesRetryMs) : 0;
    }
    if (pages == 1 || headerWidth >= twoColW) ImGui::SameLine();
    const bool hasDetails = std::none_of(cache.records.begin(), cache.records.end(), [](const auto& item) {
        return item.lines.empty();
    });
    ImGui::BeginDisabled(cache.records.size() < 2 || !hasDetails);
    const bool openComparison = ImGui::Button("属性对比");
    if (openComparison) {
        // 取回会改变分组。弹窗保留打开时的列顺序与属性，按钮每帧按编号读取库存状态。
        auto& comparison = popups.groupComparison;
        comparison = {};
        comparison.title = "同款属性对比";
        if (members.size() > kComparisonPageSize)
            comparison.title += "（最多对比" + std::to_string(kComparisonPageSize) + "件装备）";
        comparison.title += "###groupComparison";
        comparison.firstNumber = cache.page * kComparisonPageSize + 1;
        comparison.session = panelSession;
        comparison.hardcore = hardcore;
        std::vector<const ItemRecord*> items;
        for (const auto& item : cache.records) {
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
    const int columns = cache.records.size() > 1 && ImGui::GetContentRegionAvail().x >= twoColW ? 2 : 1;
    if (ImGui::BeginTable("group", columns, ImGuiTableFlags_SizingStretchSame)) {
        for (const auto& item : cache.records) {
            ImGui::TableNextColumn();
            drawItemCard(host, snap, popups, binding, &item, 0, returnBlocked, deleteBlocked, refreshing);
        }
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    ImGui::EndChild();
    return openComparison;
}

}  // namespace overlay
}  // namespace gdia
