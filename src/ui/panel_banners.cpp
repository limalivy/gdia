#include "ui/panel_banners.h"
#include "imgui.h"
#include "ui/panel_style.h"
#include "ui/panel_widgets.h"
#include <cfloat>

namespace gdia::overlay {
namespace {

void drawImportNotice(const PanelVaultView& vault, PanelPopupState& popups) {
    // 每次启动只检查一批。关闭只影响当前提示，不取消导入也不干预存档保护；热切换库或消息更新时重新展示。
    if (!vault.storeInitialized) return;
    const std::string& message = vault.storeUi.importMessage;
    if (message.empty()) return;
    const uint64_t gen = vault.generation;
    if (popups.dismissedImportGen == gen && popups.dismissedImportMessage == message) return;

    const bool hasWarnCode = message.find("[E6") != std::string::npos;
    const bool isFailure = vault.storeUi.importFailed ||
                           (hasWarnCode && message.find("导入完成") == std::string::npos);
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
    const StoreStatusView& st = ui.status;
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

    // 破坏性次级恢复操作的二次确认弹窗（文案完全由 StoreStatusView 提供）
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
}  // namespace

void drawPanelBanners(IPanelHost& host, const PanelHostSnapshot& snap, PanelViewState& state) {
    const bool busy = snap.refresh.busy;
    const StoreRecoveryUiState& storeUi = snap.vault.storeUi;
    const bool storeBlocked = !storeUi.issueText.empty();
    const size_t totalCount = snap.vault.totalCount;
    const size_t maxCount = snap.vault.maxItems;
    const bool libraryFull = totalCount >= maxCount;
    const DescRepairStatus repairSt = snap.refresh.repairStatus;
    const bool repairingIndex = (repairSt == DescRepairStatus::Running);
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
                           "未能读取当前游戏或 Mod 的装备数据库，自动入库、地面过滤与刷新缓存暂不可用（将自动重试，也可检查游戏文件完整性或在设置中点「强制重建索引」）[E225]");
        ImGui::PopTextWrapPos();
    }
    if (!snap.refresh.displayTextDegradeCode.empty()) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "装备属性文本读取已自动降级 [%s]，不影响存入、取出与搜索已有装备",
                           snap.refresh.displayTextDegradeCode.c_str());
        ImGui::PopTextWrapPos();
    }
    drawStoreRecoveryBanner(host, state.popups, false, storeUi);
    if (!snap.vault.storeSwitchNotice.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(0.42f, 0.82f, 0.56f, 1.0f), "%s", snap.vault.storeSwitchNotice.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("知道了##switch")) host.dismissStoreSwitchNotice();
    }
    drawImportNotice(snap.vault, state.popups);

    const bool failed = state.query.queryFailed() && totalCount > 0;
    const size_t failedIdx = snap.vault.descIndexFailedCount;
    const auto qErr = state.query.queryError();
    if (failed) {
        ImGui::PushTextWrapPos();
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
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s%s", reasonText,
                           state.query.usingMemoryFallback() ? "（已自动切换为内存应急列表，仍可浏览并取回装备）" : "");
        ImGui::PopTextWrapPos();
    } else if (failedIdx) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "有 %zu 件装备的检索索引未能同步（装备本体已安全保存），修复索引即可同步显示 [E405]",
                           failedIdx);
        ImGui::PopTextWrapPos();
    }
    if (failed || failedIdx) {
        if (repairingIndex) {
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "正在修复本地检索索引，请稍候…");
        } else {
            if (!busy && ImGui::SmallButton(failed ? "修复检索索引##sqlrepair" : "修复检索索引##idxrepair")) {
                state.query.invalidateFilterCache();
                host.requestRepairDescIndex();
            }
            if (failed && qErr != DescQueryError::IdentityBlocked) {
                if (!busy) ImGui::SameLine();
                if (ImGui::SmallButton("重试连接##sqlretry")) {
                    state.query.requestReconnect(host);
                    state.query.clearQueryFailureAndFilterCache();
                }
            }
            if (!busy && refreshAllowed && (!failed || qErr != DescQueryError::BusyOrLocked)) {
                ImGui::SameLine();
                if (ImGui::SmallButton(failed ? "重新生成属性##sqlrefresh" : "刷新缓存##idxretry"))
                    host.requestRefresh();
            }
        }
    }
    if (repairSt == DescRepairStatus::Failed && !snap.refresh.repairFailMessage.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "%s", snap.refresh.repairFailMessage.c_str());
        ImGui::SameLine();
        if (ImGui::SmallButton("知道了##repFail")) host.clearRepairFailed();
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
        ImGui::TextColored(
            panelStyle::color(panelStyle::goldHot), "%s",
            snap.refresh.cacheDetailsMissing
                ? "装备属性缓存待补全，点击「刷新缓存」即可生成完整属性与筛选"
                : "游戏数据或 Mod 已变化，装备描述缓存需要更新 [W109]");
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
}
}  // namespace gdia::overlay
