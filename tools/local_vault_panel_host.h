#pragma once
// 真实临时副本存档宿主适配器（由 tests/ui_sim_test.cpp 与 tools/ui_sandbox.cpp 共同复用）：
// 强制校验挂载目录严格位于 %TEMP% 且远离真实用户存档，完整对接双槽存储、SQLite 检索与 UTF-16 本机偏好。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/library.h"
#include "core/store_port.h"
#include "platform/store_control.h"
#include "platform/user_prefs.h"
#include "ui/panel_host.h"

#include "save_copy_guard.h"

namespace gdia::tools {

class LocalVaultPanelHost final : public overlay::IPanelHost {
public:
    LocalVaultPanelHost(const std::string& tempCopyDir, bool useVirtualClock = false,
                        const char* commitTag = "sandbox")
        : dir_(tempCopyDir), useVirtualClock_(useVirtualClock), commitTag_(commitTag) {
        if (!isStrictTempSubdir(tempCopyDir) || isProtectedLiveSaveDir(tempCopyDir)) {
            return;
        }
        platform::user_prefs::init(dir_);
        std::vector<ItemRecord> items;
        (void)storeOpenAndLoad(dir_, GameCloudState::Disabled, items);
        std::string stamp;
        lib::replaceAll(std::move(items), stamp);
        opened_ = true;
    }

    ~LocalVaultPanelHost() override {
        if (opened_) {
            storeShutdown();
            platform::user_prefs::resetForTest();
        }
    }

    LocalVaultPanelHost(const LocalVaultPanelHost&) = delete;
    LocalVaultPanelHost& operator=(const LocalVaultPanelHost&) = delete;

    bool opened() const { return opened_; }
    bool writable() const { return opened_ && storeWritable(); }

    bool hardcore = false;
    bool closeRequested = false;

    void advanceMs(uint64_t dt) { nowMs_ += dt; }
    void setNowMs(uint64_t ms) { nowMs_ = ms; }

    overlay::PanelHostSnapshot snapshot() const override {
        overlay::PanelHostSnapshot s;
        s.nowMs = useVirtualClock_ ? nowMs_ : GetTickCount64();
        s.buildCommit = commitTag_ ? commitTag_ : "sandbox";
        s.world.gameConnected = false;
        s.world.worldAlive = true;
        s.world.hardcore = hardcore;
        s.world.gameDataLoaded = true;
        s.world.activeModKnown = true;

        s.vault.storeInitialized = opened_;
        s.vault.dataVersion = lib::version();
        s.vault.generation = lib::generation();
        s.vault.totalCount = lib::count();
        size_t nNorm = 0, nHard = 0;
        lib::countByMode(nNorm, nHard);
        s.vault.modeCount = hardcore ? nHard : nNorm;
        s.vault.maxItems = lib::maxItems();
        s.vault.pendingInsertCount = lib::pendingCount();
        s.vault.descIndexFailedCount = lib::descIndexFailedCount();
        s.vault.storeModeLabel = "隔离临时副本（绝不改动原档）";
        s.vault.storeUi.status = storeStatus();
        s.vault.storeUi.issueText = s.vault.storeUi.status.blockReason;

        // 完整回显本机偏好，防止沙盒打开设置时覆写已有开关
        s.settings.groundPickupAvailable = false;
        s.settings.lootFilterAvailable = false;
        s.settings.prefsInitialized = platform::user_prefs::initialized();
        if (s.settings.prefsInitialized) {
            s.settings.groundPickupEnabled = platform::user_prefs::groundPickup();
            s.settings.exclusiveFsImeSuppress = platform::user_prefs::exclusiveFsImeSuppress();
            s.settings.lootFilterConfig = platform::user_prefs::lootFilter();
            s.settings.panelLayout = platform::user_prefs::panelLayout();
            s.settings.layoutNeedsUpgrade = platform::user_prefs::layoutNeedsUpgrade();
        }
        return s;
    }

    void setPanelRect(int32_t, int32_t, int32_t, int32_t) override {}
    void requestClosePanel() override { closeRequested = true; }
    void requestInsert(uint32_t id) override { (void)lib::enqueueInsert(id); }
    void cancelPendingInserts() override { lib::cancelAllQueued(); }
    void requestDelete(uint32_t id) override { (void)lib::remove(id); }
    void clearDeleteFailed() override {}
    void requestStoreRecovery(StoreRecoveryAction) override {}
    void dismissStoreNotice() override { storeDismissNotice(); }
    void dismissStoreSwitchNotice() override {}
    void requestRefresh() override {}
    void clearRefreshFailed() override {}

    void requestRepairDescIndex() override {
        const auto all = lib::snapshot(nullptr);
        if (all && descRebuild(*all, "", true)) {
            lib::clearDescIndexFailed();
            lib::bumpVersion();
        }
    }

    bool setGroundPickupEnabled(bool enabled) override { return platform::user_prefs::setGroundPickup(enabled); }
    bool setExclusiveFsImeSuppress(bool enabled) override {
        return platform::user_prefs::setExclusiveFsImeSuppress(enabled);
    }
    bool setLootFilterConfig(const loot_filter::Config& cfg) override {
        return platform::user_prefs::setLootFilter(cfg);
    }
    bool savePanelLayout(const PanelLayoutPrefs& prefs) override {
        return platform::user_prefs::setPanelLayout(prefs);
    }

    const text::Color* textStyleColor(uint32_t) const override { return nullptr; }
    uintptr_t itemIconTexture(const ItemRecord&, uint32_t*, uint32_t*) override { return 0; }
    uintptr_t overlayIconTexture(const ItemRecord&, uint32_t*, uint32_t*) override { return 0; }

    bool readItem(uint32_t id, ItemRecord& out, bool withLines) const override { return lib::read(id, out, withLines); }
    std::shared_ptr<const ItemList> readSnapshot(uint64_t* versionOut) const override {
        return lib::snapshot(versionOut);
    }
    std::vector<uint32_t> readQueuedIds() const override { return lib::queuedIds(); }
    std::vector<uint32_t> readNonAvailableIds() const override { return lib::nonAvailableIds(); }
    bool queryIds(const DescQueryParams& params, DescQueryIdsResult& out) const override {
        return descQueryIds(params, out);
    }
    bool listTypes(bool hc, std::vector<std::string>& outTypes, size_t* modeCount) const override {
        return descListTypes(hc, outTypes, modeCount);
    }
    bool fetchRows(const std::vector<uint32_t>& ids, std::vector<DescQueryRow>& outRows) const override {
        return descFetchRows(ids, outRows);
    }
    bool loadLines(uint32_t id, std::vector<TextLine>& outLines) const override {
        return descLoadLines(id, outLines);
    }
    void interruptQuery() const override { descInterruptQuery(); }
    void closeQueryConn() const override { descCloseQueryConn(); }

private:
    std::string dir_;
    bool useVirtualClock_ = false;
    const char* commitTag_ = "sandbox";
    bool opened_ = false;
    uint64_t nowMs_ = 20000;
};

}  // namespace gdia::tools
