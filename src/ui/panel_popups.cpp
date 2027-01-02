#include "ui/panel_popups.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <string>
#include <vector>

#include "imgui.h"

#include "core/text.h"
#include "ui/panel_style.h"
#include "ui/panel_widgets.h"

namespace gdia {
namespace overlay {
namespace {

void drawGroundPickupOption(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                            bool resetFailed, bool storeBlocked) {
    if (resetFailed) popups.pickupSaveFailed = false;
    const bool available = snap.settings.groundPickupAvailable;
    const bool writable = snap.vault.storeInitialized && !storeBlocked;
    auto options = snap.settings.interaction;
    ImGui::BeginDisabled(!available || !writable || snap.refresh.busy);
    if (ImGui::Checkbox("捡起装备时自动存入盒子", &options.groundPickup))
        popups.pickupSaveFailed = !host.setInteraction(options);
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
    auto options = snap.settings.interaction;
    if (ImGui::Checkbox("全屏独占下防输入法切出", &options.exclusiveFsImeSuppress))
        popups.imeSaveFailed = !host.setInteraction(options);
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
    (void)refreshing;
    const uint64_t now = snap.nowMs;
    ImGui::BeginDisabled(deleteBlocked || requested || now < popups.deleteEnabledAt);
    if (textButton(deleteLabel, panelStyle::danger)) {
        popups.deleteEnabledAt = now + kDeleteDebounceMs;
        popups.confirmDelete = it->id;
        popups.confirmName = text::stripColorCodes(it->name);
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (queued) ImGui::SetTooltip("装备已排队等待入仓，取消排队后才可删除。");
        else if (requested) ImGui::SetTooltip("该装备已取回。");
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

void handleDeleteShortcut(PanelPopupState& popups, const ItemRecord* sel, bool blocked,
                          bool inGridGroupedItem, uint64_t nowMs) {
    // 同款组没有单件焦点，翻页后代表件甚至不可见。只能用具体卡片的删除按钮。
    if (blocked || !sel || inGridGroupedItem) return;
    if (!ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) && !popups.confirmDelete &&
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

void drawSettingsPopup(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                       bool storeBlocked, bool& fullscreen) {
    if (!ImGui::BeginPopup("设置##toolbar")) return;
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
    const bool repairing = snap.refresh.repairStatus == DescRepairStatus::Running;
    ImGui::BeginDisabled(snap.refresh.busy || repairing || !refreshAllowed);
    if (ImGui::Button("刷新缓存")) {
        host.requestRefresh();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (snap.refresh.busy) ImGui::SetTooltip("正在刷新装备属性缓存，请稍候。");
        else if (repairing) ImGui::SetTooltip("正在重建本地检索索引，请稍候。");
        else if (refreshAllowed) ImGui::SetTooltip("重新读取当前 Mod 装备的最新名称、属性文本与图标资源。");
        else if (snap.vault.totalCount == 0) ImGui::SetTooltip("当前装备库为空，暂无需要刷新的装备。");
        else if (storeBlocked) ImGui::SetTooltip("当前处于只读保护状态，暂不可刷新缓存。");
        else ImGui::SetTooltip("当前世界或当前 Mod 暂无可刷新的装备，请进入对应角色世界后再试。");
    }
    ImGui::SameLine();
    const bool canForceRebuild = snap.vault.storeInitialized && !snap.refresh.busy && !repairing;
    ImGui::BeginDisabled(!canForceRebuild);
    if (ImGui::Button("强制重建索引")) {
        host.requestRepairDescIndex();
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (!snap.vault.storeInitialized) ImGui::SetTooltip("装备库尚未初始化完成。");
        else if (snap.refresh.busy || repairing) ImGui::SetTooltip("当前正在更新缓存或重建索引，请稍候。");
        else ImGui::SetTooltip("从装备本体彻底重写本地检索缓存并重载资源/图标（角色在世界内会自动重新生成装备属性），不修改装备本体存档。");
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
