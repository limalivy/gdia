#include "app/live_panel_host.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "app/runtime_state.h"
#include "core/library.h"
#include "core/store_port.h"
#include "game/desc_refresh.h"
#include "game/item_transfer.h"
#include "game/loot_filter_service.h"
#include "game/vault_session.h"
#include "game/world_resources.h"
#include "gdia.h"
#include "platform/icons.h"
#include "platform/log.h"
#include "platform/user_prefs.h"
#include "ui/ime.h"
#include "ui/input_gate.h"

namespace gdia {
namespace app {
namespace {

class LivePanelHost final : public overlay::IPanelHost {
public:
    overlay::PanelHostSnapshot snapshot() const override {
        overlay::PanelHostSnapshot s;
        s.nowMs = GetTickCount64();
        s.buildCommit = kBuildGitCommit;

        const bool hc = runtime::hardcore();
        s.world.gameConnected = (runtime::gameEngine() != nullptr);
        s.world.worldAlive = runtime::worldAlive();
        s.world.hardcore = hc;
        s.world.gameDataLoaded = world_resources::gameDataLoaded();
        s.world.activeModKnown = world_resources::activeModKnown();
        s.world.activeMod = world_resources::activeMod();
        s.world.returnedCount = runtime::returnedCount();

        size_t nNorm = 0, nHard = 0;
        lib::countByMode(nNorm, nHard);
        s.vault.storeInitialized = storeInitialized();
        s.vault.dataVersion = lib::version();
        s.vault.generation = lib::generation();
        s.vault.totalCount = lib::count();
        s.vault.modeCount = hc ? nHard : nNorm;
        s.vault.maxItems = lib::maxItems();
        s.vault.pendingInsertCount = lib::pendingCount();
        s.vault.descIndexFailedCount = lib::descIndexFailedCount();
        s.vault.storeModeLabel = vault::storeModeLabel();
        s.vault.storeSwitchNotice = vault::storeSwitchNotice();
        s.vault.storeUi = vault::storeRecoveryUiState();

        s.refresh.dataChanged = vault::dataChanged();
        s.refresh.canRefreshCache = desc_refresh::canRefresh();
        s.refresh.busy = desc_refresh::busy();
        s.refresh.writing = desc_refresh::writing();
        s.refresh.done = desc_refresh::done();
        s.refresh.total = desc_refresh::total();
        s.refresh.failMessage = desc_refresh::failMessage();
        s.refresh.repairStatus = desc_refresh::repairStatus();
        if (const char* repairFail = desc_refresh::repairFailMessage()) {
            s.refresh.repairFailMessage = repairFail;
        }

        s.deletion.status = vault::deleteStatus();
        if (const char* delFail = vault::deleteFailMessage()) {
            s.deletion.failMessage = delFail;
        }

        s.settings.groundPickupAvailable = groundPickupAvailable();
        s.settings.groundPickupEnabled = item_transfer::groundPickupEnabled();
        s.settings.exclusiveFsImeSuppress = overlay::ime::exclusiveFsSuppressEnabled();
        s.settings.lootFilterAvailable = lootFilterAvailable();
        s.settings.lootFilterConfig = loot_filter_service::config();
        s.settings.prefsInitialized = platform::user_prefs::initialized();
        if (s.settings.prefsInitialized) {
            s.settings.panelLayout = platform::user_prefs::panelLayout();
            s.settings.layoutNeedsUpgrade = platform::user_prefs::layoutNeedsUpgrade();
        }

        s.ime = overlay::ime::currentBarView();
        return s;
    }

    void setPanelRect(int32_t left, int32_t top, int32_t right, int32_t bottom) override {
        runtime::setPanelRect({left, top, right, bottom});
    }

    void requestClosePanel() override {
        overlay::inputGate().requestClosePanel();
    }

    void requestInsert(uint32_t id) override {
        item_transfer::requestInsert(id);
    }

    void cancelPendingInserts() override {
        item_transfer::cancelPendingInserts();
    }

    void requestDelete(uint32_t id) override {
        vault::requestDelete(id);
    }

    void clearDeleteFailed() override {
        vault::clearDeleteFailed();
    }

    void requestStoreRecovery(StoreRecoveryAction action) override {
        vault::requestStoreRecovery(action);
    }

    void dismissStoreNotice() override {
        vault::dismissStoreNotice();
    }

    void dismissStoreSwitchNotice() override {
        vault::dismissStoreSwitchNotice();
    }

    void requestRefresh() override {
        desc_refresh::requestRefresh();
    }

    void clearRefreshFailed() override {
        desc_refresh::clearFailed();
    }

    void requestRepairDescIndex() override {
        desc_refresh::requestRepair();
    }

    bool setGroundPickupEnabled(bool enabled) override {
        return item_transfer::setGroundPickupEnabled(enabled);
    }

    bool setExclusiveFsImeSuppress(bool enabled) override {
        return overlay::ime::setExclusiveFsSuppressEnabled(enabled);
    }

    bool setLootFilterConfig(const loot_filter::Config& cfg) override {
        return loot_filter_service::setConfig(cfg);
    }

    bool savePanelLayout(const PanelLayoutPrefs& prefs) override {
        return platform::user_prefs::setPanelLayout(prefs);
    }

    const text::Color* textStyleColor(uint32_t cls) const override {
        return world_resources::textStyleColor(cls);
    }

    uintptr_t itemIconTexture(const ItemRecord& item, uint32_t* w, uint32_t* h) override {
        return reinterpret_cast<uintptr_t>(icons::srvOf(item, w, h));
    }

    uintptr_t overlayIconTexture(const ItemRecord& item, uint32_t* w, uint32_t* h) override {
        return reinterpret_cast<uintptr_t>(icons::srvOverlayOf(item, w, h));
    }

    bool readItem(uint32_t id, ItemRecord& out, bool withLines) const override {
        return lib::read(id, out, withLines);
    }

    std::shared_ptr<const ItemList> readSnapshot(uint64_t* versionOut) const override {
        return lib::snapshot(versionOut);
    }

    std::vector<uint32_t> readQueuedIds() const override {
        return lib::queuedIds();
    }

    std::vector<uint32_t> readNonAvailableIds() const override {
        return lib::nonAvailableIds();
    }

    bool queryIds(const DescQueryParams& params, DescQueryIdsResult& out) const override {
        return descQueryIds(params, out);
    }

    bool listTypes(bool hardcore, std::vector<std::string>& outTypes, size_t* modeCount) const override {
        return descListTypes(hardcore, outTypes, modeCount);
    }

    bool fetchRows(const std::vector<uint32_t>& ids, std::vector<DescQueryRow>& outRows) const override {
        return descFetchRows(ids, outRows);
    }

    bool loadLines(uint32_t id, std::vector<TextLine>& outLines) const override {
        return descLoadLines(id, outLines);
    }

    void interruptQuery() const override {
        descInterruptQuery();
    }

    void closeQueryConn() const override {
        descCloseQueryConn();
    }

    void logQueryPerf(uint64_t ver, uint64_t seq, size_t matchedRows, size_t modeCount,
                      double elapsedMs) const override {
        logf("PERF UI SQLite查询 v=%llu seq=%llu 匹配=%zu/%zu 用时=%.3fms",
             static_cast<unsigned long long>(ver), static_cast<unsigned long long>(seq),
             matchedRows, modeCount, elapsedMs);
    }
};

}  // namespace

overlay::IPanelHost& livePanelHost() {
    static LivePanelHost s_host;
    return s_host;
}

}  // namespace app
}  // namespace gdia
