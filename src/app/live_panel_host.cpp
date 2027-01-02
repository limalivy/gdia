#include "app/live_panel_host.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "core/runtime_state.h"
#include "core/store_messages.h"
#include "core/library.h"
#include "app/panel_reader.h"
#include "game/desc_refresh.h"
#include "game/item_transfer.h"
#include "game/loot_filter_service.h"
#include "game/ports/abi_guard.h"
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
        s.vault.storeInitialized = runtime::storeInitialized();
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
        s.refresh.cacheDetailsMissing = vault::cacheDetailsMissing();
        s.refresh.canRefreshCache = desc_refresh::canRefresh();
        s.refresh.busy = desc_refresh::busy();
        s.refresh.writing = desc_refresh::writing();
        s.refresh.done = desc_refresh::done();
        s.refresh.total = desc_refresh::total();
        s.refresh.failMessage = messages::refreshText(desc_refresh::refreshFailure());
        s.refresh.repairStatus = desc_refresh::repairStatus();
        if (s.refresh.repairStatus == DescRepairStatus::Failed)
            s.refresh.repairFailMessage = messages::repairText(desc_refresh::repairFailure());
        if (const char* dtCode = game::ports::displayTextDegradeCode())
            s.refresh.displayTextDegradeCode = dtCode;

        s.deletion.status = vault::deleteStatus();
        if (const char* delFail = vault::deleteFailMessage()) {
            s.deletion.failMessage = delFail;
        }

        s.settings.groundPickupAvailable = runtime::groundPickupAvailable();
        s.settings.interaction = platform::user_prefs::interaction();
        s.settings.lootFilterAvailable = runtime::lootFilterAvailable();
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
        GDIB_TRACE("UI", "requestClosePanel");
        overlay::inputGate().requestClosePanel();
    }

    void requestInsert(uint32_t id) override {
        GDIB_TRACE("UI", "requestInsert id=%u", id);
        item_transfer::requestInsert(id);
    }

    void cancelPendingInserts() override {
        GDIB_TRACE("UI", "cancelPendingInserts pending=%zu", lib::pendingCount());
        item_transfer::cancelPendingInserts();
    }

    void requestDelete(uint32_t id) override {
        GDIB_TRACE("UI", "requestDelete id=%u", id);
        vault::requestDelete(id);
    }

    void clearDeleteFailed() override {
        GDIB_TRACE("UI", "clearDeleteFailed");
        vault::clearDeleteFailed();
    }

    void requestStoreRecovery(StoreRecoveryAction action) override {
        GDIB_TRACE("UI", "requestStoreRecovery action=%d", static_cast<int>(action));
        vault::requestStoreRecovery(action);
    }

    void dismissStoreNotice() override {
        GDIB_TRACE("UI", "dismissStoreNotice");
        vault::dismissStoreNotice();
    }

    void dismissStoreSwitchNotice() override {
        GDIB_TRACE("UI", "dismissStoreSwitchNotice");
        vault::dismissStoreSwitchNotice();
    }

    void requestRefresh() override {
        GDIB_TRACE("UI", "requestRefresh canRefresh=%d busy=%d",
                   desc_refresh::canRefresh() ? 1 : 0, desc_refresh::maintenanceBusy() ? 1 : 0);
        desc_refresh::requestRefresh();
    }

    void clearRefreshFailed() override {
        GDIB_TRACE("UI", "clearRefreshFailed");
        desc_refresh::clearFailed();
    }

    void requestRepairDescIndex() override {
        GDIB_TRACE("UI", "requestRepairDescIndex busy=%d", desc_refresh::maintenanceBusy() ? 1 : 0);
        desc_refresh::requestRepair();
    }

    void clearRepairFailed() override {
        GDIB_TRACE("UI", "clearRepairFailed");
        desc_refresh::clearRepairFailed();
    }

    bool setInteraction(const InteractionPrefs& options) override {
        const bool ok = platform::user_prefs::setInteraction(options);
        GDIB_TRACE("UI", "setInteraction pickup=%d imeSuppress=%d ok=%d",
                   options.groundPickup ? 1 : 0, options.exclusiveFsImeSuppress ? 1 : 0, ok ? 1 : 0);
        return ok;
    }

    bool setLootFilterConfig(const loot_filter::Config& cfg) override {
        const bool ok = loot_filter_service::setConfig(cfg);
        GDIB_TRACE("UI", "setLootFilter enabled=%d max=%d mi=%d epic=%d leg=%d uniq=%d asc=%d ok=%d",
                   cfg.enabled ? 1 : 0, cfg.maxOwnedToShow, cfg.showMonsterInfrequent ? 1 : 0,
                   cfg.showEpic ? 1 : 0, cfg.showLegendary ? 1 : 0,
                   cfg.forceShowUniqueAffix ? 1 : 0, cfg.forceShowAscendant ? 1 : 0, ok ? 1 : 0);
        return ok;
    }

    bool savePanelLayout(const PanelLayoutPrefs& prefs) override {
        const bool ok = platform::user_prefs::setPanelLayout(prefs);
        GDIB_TRACE("UI", "savePanelLayout fs=%d grid=%d sort=%d split=%d rect=(%d,%d %dx%d) ok=%d",
                   prefs.fullscreen ? 1 : 0, prefs.grid ? 1 : 0, prefs.sort, prefs.split,
                   prefs.winX, prefs.winY, prefs.winW, prefs.winH, ok ? 1 : 0);
        return ok;
    }

    std::optional<text::Color> textStyleColor(uint32_t cls) const override {
        return world_resources::textStyleColor(cls);
    }

    uintptr_t itemIconTexture(const ItemRecord& item, uint32_t* w, uint32_t* h) override {
        return reinterpret_cast<uintptr_t>(icons::srvOf(item, w, h));
    }

    uintptr_t overlayIconTexture(const ItemRecord& item, uint32_t* w, uint32_t* h) override {
        return reinterpret_cast<uintptr_t>(icons::srvOverlayOf(item, w, h));
    }

    const overlay::IPanelReader& reader() const override { return panelReader(); }

    void logQueryPerf(uint64_t ver, uint64_t seq, size_t matchedRows, size_t modeCount,
                      double elapsedMs) const override {
        GDIB_DBG_LOG("PERF UI SQLite查询 v=%llu seq=%llu 匹配=%zu/%zu 用时=%.3fms",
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
