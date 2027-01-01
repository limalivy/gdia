#include "ui/panel_popups.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>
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

void drawGroundPickupOption(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                            bool resetFailed, bool storeBlocked) {
    if (resetFailed) popups.pickupSaveFailed = false;
    const bool available = snap.settings.groundPickupAvailable;
    const bool writable = snap.vault.storeInitialized && !storeBlocked;
    bool enabled = snap.settings.groundPickupEnabled;
    ImGui::BeginDisabled(!available || !writable || snap.refresh.busy);
    if (ImGui::Checkbox("捡起装备时自动存入盒子", &enabled))
        popups.pickupSaveFailed = !host.setGroundPickupEnabled(enabled);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(available ? "单人模式下捡起地面未绑定装备时直接存入盒子（不占用背包）。"
                                    : "当前游戏的地面拾取接口不可用 [W111]。");
    }
    if (popups.pickupSaveFailed) {
        ImGui::TextColored(panelStyle::color(panelStyle::danger),
                           "自动入库设置保存失败，本次仍生效；下次启动时请检查开关 [E508]");
    }
}

void drawExclusiveFsImeOption(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                              bool resetFailed) {
    if (resetFailed) popups.imeSaveFailed = false;
    bool enabled = snap.settings.exclusiveFsImeSuppress;
    if (ImGui::Checkbox("全屏独占下防输入法切出", &enabled)) {
        popups.imeSaveFailed = !host.setExclusiveFsImeSuppress(enabled);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("仅在游戏处于全屏独占模式且盒子面板关闭时生效：\n"
                          "进世界后临时禁用窗口输入法，防止按键弹出中文候选窗把游戏顶出全屏。\n"
                          "按 F8 打开盒子时自动恢复中文搜索；窗口模式、无边框与主菜单不受影响。");
    }
    if (popups.imeSaveFailed) {
        ImGui::TextColored(panelStyle::color(panelStyle::danger),
                           "输入法保护设置保存失败，本次仍生效；下次启动时请检查开关 [E509]");
    }
}

void drawLootFilterOption(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                          bool resetFailed, bool storeBlocked) {
    if (resetFailed) popups.lootFilterSaveFailed = false;
    const bool available = snap.settings.lootFilterAvailable;
    const bool usable = available && snap.vault.storeInitialized && !storeBlocked;
    loot_filter::Config cfg = snap.settings.lootFilterConfig;
    bool changed = false;

    ImGui::BeginDisabled(!usable || snap.refresh.busy);
    if (ImGui::Checkbox("启用地面装备过滤", &cfg.enabled)) changed = true;
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(available
                              ? "按当前模式与当前 Mod 的仓库件数及特殊词缀，放行满足条件的地面装备显示。"
                              : "当前游戏的地面过滤接口不可用 [W112]。");
    }

    ImGui::BeginDisabled(!usable || snap.refresh.busy || !cfg.enabled);
    ImGui::Indent(12.0f);

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("仓库少于");
    ImGui::SameLine();
    char thresholdPreview[16];
    std::snprintf(thresholdPreview, sizeof(thresholdPreview), "%d", cfg.maxOwnedToShow);
    ImGui::SetNextItemWidth(84.0f);
    if (ImGui::BeginCombo("##loot_filter_max", thresholdPreview)) {
        popups.modalOpen = true;
        for (int n = loot_filter::kMinOwnedThreshold; n <= loot_filter::kMaxOwnedThreshold; ++n) {
            char label[16];
            std::snprintf(label, sizeof(label), "%d", n);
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
        popups.modalOpen = true;
        ImGui::PushStyleColor(ImGuiCol_CheckMark, colorForClass(host, 5));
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

        ImGui::PushStyleColor(ImGuiCol_CheckMark, colorForClass(host, 6));
        if (ImGui::Checkbox("史诗", &cfg.showEpic)) changed = true;
        ImGui::PopStyleColor();

        ImGui::PushStyleColor(ImGuiCol_CheckMark, colorForClass(host, 7));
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

    if (changed) popups.lootFilterSaveFailed = !host.setLootFilterConfig(cfg);
    if (popups.lootFilterSaveFailed) {
        ImGui::TextColored(panelStyle::color(panelStyle::danger),
                           "地面过滤设置保存失败，本次仍生效；下次启动时请检查开关 [E510]");
    }
}

}  // namespace

void drawDetailPane(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                    const DetailPaneBinding& binding, const ItemRecord* it, int side,
                    bool returnBlocked, bool deleteBlocked, bool refreshing) {
    if (!it) {
        ImGui::TextDisabled("选择一件装备查看属性。");
        return;
    }

    if (!binding.grid && binding.pinned && binding.pinnedSide && binding.selected) {
        // 列表全局只固定一件，勾选会替换上次的固定件。
        bool pinnedHere = (*binding.pinned == it->id) && (*binding.pinnedSide == side);
        if (ImGui::Checkbox("固定", &pinnedHere)) {
            if (pinnedHere) {
                *binding.pinned = it->id;
                *binding.pinnedSide = side;
            } else {
                *binding.pinned = 0;
                *binding.pinnedSide = -1;
                *binding.selected = it->id;  // 取消固定后仍匹配的装备继续显示
            }
        }
    }
    const bool queued = it->returnState == ReturnState::Queued;
    const bool requested = it->returnState != ReturnState::Available;
    drawReturnButton(host, snap.world, *it, returnBlocked, !binding.grid, refreshing);
    const float returnRight = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;

    const char* deleteLabel = "删除";
    const ImGuiStyle& style = ImGui::GetStyle();
    const float deleteWidth = ImGui::CalcTextSize(deleteLabel).x + 2.0f * style.FramePadding.x;
    const float deleteX = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - deleteWidth;
    if (deleteX >= returnRight + style.ItemSpacing.x)
        ImGui::SameLine(deleteX);
    else
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), deleteX));
    ImGui::PushID(static_cast<int>(it->id));
    const uint64_t now = snap.nowMs;
    ImGui::BeginDisabled(deleteBlocked || refreshing || requested || now < popups.deleteEnabledAt);
    if (textButton(deleteLabel, panelStyle::danger)) {
        popups.deleteEnabledAt = now + kDeleteDebounceMs;
        popups.confirmDelete = it->id;
        popups.confirmName = text::stripColorCodes(it->name);
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (queued) ImGui::SetTooltip("装备已排队等待入仓，取消排队后才可删除。");
        else if (requested) ImGui::SetTooltip("该装备已取回。");
        else if (refreshing) ImGui::SetTooltip("正在刷新装备属性缓存，请等待完成后再删除。");
        else if (deleteBlocked)
            ImGui::SetTooltip(snap.deletion.status == DeleteStatus::Pending ? "正在执行上一次删除，请稍候。"
                                                                            : "存档当前处于只读保护状态，暂不可删除。");
        else ImGui::SetTooltip("永久从盒子删除这件装备。");
    }
    ImGui::PopID();
    ImGui::Separator();

    const bool crossMod = isCrossModItem(*it, snap.world);
    if (crossMod) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "所属 Mod：%s（需切回对应世界取回）",
                           modDisplayLabel(it->mod).c_str());
        ImGui::PopTextWrapPos();
    }

    uint32_t iw = 0, ih = 0, ow = 0, oh = 0;
    const uintptr_t iconTex = host.itemIconTexture(*it, &iw, &ih);
    const uintptr_t ovlTex = host.overlayIconTexture(*it, &ow, &oh);
    const ImVec2 imgPos = ImGui::GetCursorScreenPos();
    float drawW = 56.0f, drawH = 56.0f;
    if (iconTex) {
        const float maxW = 72.0f, maxH = 96.0f;
        const float w = static_cast<float>(iw);
        const float h = static_cast<float>(ih);
        float scale = 1.0f;
        if (w > 0 && h > 0) scale = std::min(maxW / w, maxH / h);
        drawW = w * scale;
        drawH = h * scale;
        ImGui::Image(reinterpret_cast<ImTextureID>(iconTex), ImVec2(drawW, drawH));
    } else {
        const ImVec2 q(imgPos.x + drawW, imgPos.y + drawH);
        const ImU32 col = ImGui::GetColorU32(colorForClass(host, text::rarityOf(*it)));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(imgPos, q, ImGui::GetColorU32(panelStyle::pane), 8.0f);
        dl->AddRect(imgPos, q, col, 8.0f);
        ImGui::Dummy(ImVec2(drawW, drawH));
    }
    if (ovlTex) {
        // 游戏里镶嵌物画在物品格右下角，约占格子 30%（64px 格子实测约 19px）
        const float cell = std::max(drawW, drawH);
        const float sideSz = cell * 0.30f;
        float oW = sideSz, oH = sideSz;
        if (ow && oh) {
            if (ow >= oh) oH = sideSz * static_cast<float>(oh) / static_cast<float>(ow);
            else oW = sideSz * static_cast<float>(ow) / static_cast<float>(oh);
        }
        const float pad = std::max(1.0f, cell * 0.02f);
        const ImVec2 a(imgPos.x + drawW - oW - pad, imgPos.y + drawH - oH - pad);
        ImGui::GetWindowDrawList()->AddImage(reinterpret_cast<ImTextureID>(ovlTex), a,
                                             ImVec2(a.x + oW, a.y + oH));
    }
    if (ImGui::GetContentRegionAvail().x >= drawW + ImGui::GetFontSize() * 6.0f) ImGui::SameLine();
    ImGui::BeginGroup();
    if (std::none_of(it->lines.begin(), it->lines.end(), [](const auto& line) { return text::isNameClass(line.cls); }))
        drawGameText(text::displayName(*it), colorForClass(host, text::rarityOf(*it)));
    if (it->lines.empty()) {
        ImGui::TextDisabled(crossMod ? "缺少属性文本（切回对应 Mod 后可刷新缓存）。"
                                     : "缺少属性文本，可在设置中刷新缓存。");
    }
    for (const auto& l : it->lines) {
        if (text::stripColorCodes(l.text).empty()) {
            ImGui::Spacing();
            continue;
        }
        drawGameText(l.text, colorForClass(host, l.cls));
    }
    ImGui::EndGroup();
}

void drawItemCard(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                  const DetailPaneBinding& binding, const ItemRecord* item, int side,
                  bool returnBlocked, bool deleteBlocked, bool refreshing) {
    if (!item) {
        drawDetailPane(host, snap, popups, binding, nullptr, side, returnBlocked, deleteBlocked, refreshing);
        return;
    }
    ImGui::PushID(static_cast<int>(item->id));
    const ImU32 quality = ImGui::ColorConvertFloat4ToU32(colorForClass(host, text::rarityOf(*item)));
    if (beginSurface("itemCard", ImVec2(0, 0), panelStyle::card, quality, ImGuiChildFlags_AutoResizeY))
        drawDetailPane(host, snap, popups, binding, item, side, returnBlocked, deleteBlocked, refreshing);
    ImGui::EndChild();
    ImGui::PopID();
}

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

    popups.modalOpen = true;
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
        for (int index : comparison.order) {
            if (!ImGui::TableNextColumn()) continue;
            const auto& column = comparison.columns[index];
            const size_t number = comparison.firstNumber + index;
            if (summary.candidate == index)
                ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "#%zu 最优候选", number);
            else
                ImGui::Text("#%zu", number);
            drawGameText(column.name, colorForClass(host, column.rarityClass));
            ImGui::TextDisabled("Lv %u", column.level);
            ItemRecord current;
            if (!host.readItem(column.id, current, false) || current.hardcore != hardcore) {
                ImGui::TextDisabled("已离库");
                continue;
            }
            ImGui::PushID(static_cast<int>(column.id));
            drawReturnButton(host, snap.world, current, blocked || panning, false, refreshing);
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

bool drawGroupPane(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                   const DetailPaneBinding& binding, uint32_t id, const std::vector<uint32_t>& members,
                   uint64_t appliedSeq, uint64_t panelSession, bool returnBlocked, bool deleteBlocked,
                   bool refreshing) {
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
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "同款 %zu 件", members.size());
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
            if (!host.readItem(members[i], item, true) || item.hardcore != hardcore) continue;
            if (item.lines.empty() && !host.loadLines(item.id, item.lines)) {
                cache.linesIncomplete = true;
            }
            cache.records.push_back(std::move(item));
        }
        if (cache.linesIncomplete && snap.nowMs > 0) cache.retryAfterMs = snap.nowMs + kGroupLinesRetryMs;
    } else if (!refreshing && cache.linesIncomplete &&
               (snap.nowMs == 0 || cache.retryAfterMs == 0 || snap.nowMs >= cache.retryAfterMs)) {
        bool anyFailed = false;
        for (auto& item : cache.records) {
            if (item.lines.empty() && !host.loadLines(item.id, item.lines)) {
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

void handleDeleteShortcut(PanelPopupState& popups, const ItemRecord* sel, bool blocked,
                          bool inGridGroupedItem, uint64_t nowMs) {
    // 同款组没有单件焦点，翻页后代表件甚至不可见。只能用具体卡片的删除按钮。
    if (blocked || !sel || inGridGroupedItem) return;
    if (!popups.modalOpen && !popups.confirmDelete &&
        sel->returnState == ReturnState::Available &&
        !ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Delete)) {
        if (nowMs >= popups.deleteEnabledAt) {
            popups.deleteEnabledAt = nowMs + kDeleteDebounceMs;
            popups.confirmDelete = sel->id;
            popups.confirmName = text::stripColorCodes(sel->name);
        }
    }
}

void drawDeleteConfirmation(IPanelHost& host, PanelPopupState& popups, bool blocked) {
    if (popups.confirmDelete) ImGui::OpenPopup("确认删除装备");
    const float fs = ImGui::GetFontSize();
    if (ImGui::IsPopupOpen("确认删除装备")) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(std::max(360.0f, fs * 21.0f), 0.0f),
                                            ImVec2(std::max(520.0f, fs * 30.0f), FLT_MAX));
        if (const auto* vp = ImGui::GetMainViewport()) {
            ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        }
    }
    if (ImGui::BeginPopupModal("确认删除装备", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        popups.modalOpen = true;
        if (!popups.confirmDelete || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            popups.confirmDelete = 0;
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(320.0f, fs * 19.0f));
        ImGui::TextWrapped("永久删除「%s」(#%u)？此操作无法恢复。", popups.confirmName.c_str(),
                           popups.confirmDelete);
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        ImGui::BeginDisabled(blocked);
        if (ImGui::Button("确认删除")) {
            host.requestDelete(popups.confirmDelete);
            popups.confirmDelete = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("取消")) {
            popups.confirmDelete = 0;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SetItemDefaultFocus();  // 键盘导航默认取消，仅由当前焦点按钮处理确认键
        ImGui::EndPopup();
    }
}

void drawImportNotice(const PanelVaultView& vault, PanelPopupState& popups) {
    // 每次启动只检查一批。关闭只影响当前提示，不取消导入也不干预存档保护；热切换库或消息更新时重新展示。
    if (!vault.storeInitialized) return;
    const std::string& message = vault.storeUi.importMessage;
    if (message.empty()) return;
    const uint64_t gen = vault.generation;
    if (popups.dismissedImportGen == gen && popups.dismissedImportMessage == message) return;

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
            popups.dismissedImportGen = gen;
            popups.dismissedImportMessage = message;
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("仅隐藏此提示，不会影响导入结果。");
        ImGui::EndTable();
    }
}

void drawStoreRecoveryBanner(IPanelHost& host, PanelPopupState& popups, bool busy,
                             const StoreRecoveryUiState& ui) {
    const StoreStatus& st = ui.status;
    const bool lockActions = busy || ui.pending;

    if (st.primaryAction != StoreRecoveryAction::None || st.secondaryAction != StoreRecoveryAction::None) {
        bool drewFirst = false;
        if (st.primaryAction != StoreRecoveryAction::None && st.primaryLabel && st.primaryLabel[0]) {
            ImGui::BeginDisabled(lockActions);
            if (ImGui::Button(ui.pending ? "正在处理..." : st.primaryLabel)) {
                host.requestStoreRecovery(st.primaryAction);
            }
            ImGui::EndDisabled();
            drewFirst = true;
        }
        if (st.secondaryAction != StoreRecoveryAction::None && st.secondaryLabel && st.secondaryLabel[0]) {
            if (drewFirst) ImGui::SameLine();
            ImGui::BeginDisabled(lockActions);
            if (ImGui::Button(st.secondaryLabel)) {
                if (st.secondaryConfirmText && st.secondaryConfirmText[0]) {
                    popups.confirmRecoveryAction = st.secondaryAction;
                    popups.confirmRecoveryTitle = st.secondaryLabel;
                    popups.confirmRecoveryText = st.secondaryConfirmText;
                    ImGui::OpenPopup("确认存档操作");
                } else {
                    host.requestStoreRecovery(st.secondaryAction);
                }
            }
            ImGui::EndDisabled();
        }
        if (ui.pending) {
            ImGui::SameLine();
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "正在处理，请稍候...");
        }
        if (ui.failed && !ui.failReason.empty()) {
            ImGui::PushTextWrapPos();
            ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", ui.failReason.c_str());
            ImGui::PopTextWrapPos();
        }
    }

    // 破坏性次级恢复操作的二次确认弹窗（文案完全由 StoreStatus 驱动）
    const float fs = ImGui::GetFontSize();
    if (ImGui::IsPopupOpen("确认存档操作")) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(std::max(380.0f, fs * 22.0f), 0.0f),
                                            ImVec2(std::max(540.0f, fs * 32.0f), FLT_MAX));
        if (const auto* vp = ImGui::GetMainViewport()) {
            ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        }
    }
    if (ImGui::BeginPopupModal("确认存档操作", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
        popups.modalOpen = true;
        if (popups.confirmRecoveryAction == StoreRecoveryAction::None || ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            popups.confirmRecoveryAction = StoreRecoveryAction::None;
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        } else {
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "%s", popups.confirmRecoveryTitle.c_str());
            ImGui::Spacing();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(340.0f, fs * 20.0f));
            ImGui::TextWrapped("%s", popups.confirmRecoveryText.c_str());
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
            ImGui::BeginDisabled(lockActions);
            if (ImGui::Button("确认继续")) {
                const auto act = popups.confirmRecoveryAction;
                popups.confirmRecoveryAction = StoreRecoveryAction::None;
                host.requestStoreRecovery(act);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("取消")) {
                popups.confirmRecoveryAction = StoreRecoveryAction::None;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SetItemDefaultFocus();
            ImGui::EndPopup();
        }
    }

    if (!st.notice.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "%s", st.notice.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::SmallButton("知道了##storeNotice")) host.dismissStoreNotice();
    }
}

void drawSettingsPopup(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                       bool storeBlocked, bool& fullscreen) {
    if (!ImGui::BeginPopup("设置##toolbar")) return;
    popups.modalOpen = true;
    const bool appearing = ImGui::IsWindowAppearing();
    ImGui::Text("总库存 %zu / %zu 件", snap.vault.totalCount, snap.vault.maxItems);
    ImGui::TextDisabled("存储模式：%s", snap.vault.storeModeLabel.c_str());
    if (snap.world.returnedCount > 0) ImGui::TextDisabled("本次取回 %ld 件", snap.world.returnedCount);
    ImGui::Separator();
    drawGroundPickupOption(host, snap, popups, appearing, storeBlocked);
    drawExclusiveFsImeOption(host, snap, popups, appearing);
    ImGui::Separator();
    drawLootFilterOption(host, snap, popups, appearing, storeBlocked);
    ImGui::Separator();
    const bool refreshAllowed = snap.refresh.canRefreshCache;
    ImGui::BeginDisabled(snap.refresh.busy || !refreshAllowed);
    if (ImGui::Button("刷新缓存")) {
        host.requestRefresh();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (snap.refresh.busy) ImGui::SetTooltip("正在刷新装备属性缓存，请稍候。");
        else if (refreshAllowed) ImGui::SetTooltip("重新从游戏读取当前 Mod 装备的最新名称与属性文本。");
        else if (snap.vault.totalCount == 0) ImGui::SetTooltip("当前装备库为空，暂无需要刷新的装备。");
        else if (storeBlocked) ImGui::SetTooltip("当前处于只读保护状态，暂不可刷新缓存。");
        else ImGui::SetTooltip("当前世界或当前 Mod 暂无可刷新的装备，请进入对应角色世界后再试。");
    }
    if (ImGui::Button(fullscreen ? "窗口模式" : "全屏模式")) {
        fullscreen = !fullscreen;
        ImGui::CloseCurrentPopup();
    }
    ImGui::Separator();
    ImGui::TextDisabled("官方QQ群 992769284");
    ImGui::EndPopup();
}

}  // namespace overlay
}  // namespace gdia
