// 地面装备过滤宿主实现：按 resourceEpoch 自动感知 ARZ/Mod 切换。
#include "game/loot_filter_service.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <mutex>

#include "core/library.h"
#include "core/runtime_state.h"
#include "game/ports/abi_guard.h"
#include "game/ports/item_port.h"
#include "game/ports/world_port.h"
#include "game/world_resources.h"
#include "platform/log.h"
#include "platform/user_prefs.h"

namespace gdia {
namespace loot_filter_service {
namespace {

#if GDIB_DEBUG_TRACE
struct LootFilterPerf {
    uint64_t calls = 0;
    uint64_t cacheHits = 0;
    uint64_t forceShows = 0;
    uint64_t rebuilds = 0;
    double sumUs = 0.0;
    double maxUs = 0.0;
    uint64_t lastReportMs = 0;

    void resetWindow(uint64_t nowMs) {
        calls = 0;
        cacheHits = 0;
        forceShows = 0;
        rebuilds = 0;
        sumUs = 0.0;
        maxUs = 0.0;
        lastReportMs = nowMs;
    }
};
#endif

struct LootFilterState {
    std::atomic<bool> active{false};
    std::atomic<uint64_t> configVersion{1};
    std::mutex mu;
    uint64_t observedResourceEpoch = 0;
    loot_filter::Config cfg;
    loot_filter::VaultCountIndex counts;
    loot_filter::GroundFilterCache cache;
#if GDIB_DEBUG_TRACE
    LootFilterPerf perf;
#endif

    void reset() {
        std::lock_guard<std::mutex> lk(mu);
        cfg = {};
        counts.clear();
        cache.clearAll();
        observedResourceEpoch = 0;
#if GDIB_DEBUG_TRACE
        perf.resetWindow(0);
#endif
        configVersion.fetch_add(1, std::memory_order_release);
        active.store(false, std::memory_order_release);
    }
};

LootFilterState g_lf;

}  // namespace

void initFromPrefs() {
    const loot_filter::Config loadedCfg = platform::user_prefs::lootFilter();
    std::lock_guard<std::mutex> lk(g_lf.mu);
    g_lf.cfg = loadedCfg;
    g_lf.counts.clear();
    g_lf.cache.clearAll();
    g_lf.observedResourceEpoch = world_resources::resourceEpoch();
    g_lf.configVersion.fetch_add(1, std::memory_order_release);
    g_lf.active.store(loot_filter::hasAnyActiveRule(loadedCfg), std::memory_order_release);
    logf("地面装备过滤设置：%s（阈值<%d 特绿=%d/%s 史诗=%d 传奇=%d 专属=%d 飞升=%d）",
         loadedCfg.enabled ? "开" : "关", loadedCfg.maxOwnedToShow,
         loadedCfg.showMonsterInfrequent ? 1 : 0,
         loadedCfg.miAffixMode == loot_filter::AffixMatchMode::BaseOnly ? "仅底材" : "底材+词缀",
         loadedCfg.showEpic ? 1 : 0, loadedCfg.showLegendary ? 1 : 0,
         loadedCfg.forceShowUniqueAffix ? 1 : 0, loadedCfg.forceShowAscendant ? 1 : 0);
}

loot_filter::Config config() {
    std::lock_guard<std::mutex> lk(g_lf.mu);
    return g_lf.cfg;
}

bool setConfig(const loot_filter::Config& rawCfg) {
    const loot_filter::Config cfg = loot_filter::sanitizeConfig(rawCfg);
    {
        std::lock_guard<std::mutex> lk(g_lf.mu);
        g_lf.cfg = cfg;
        g_lf.cache.clearDecisions();
        g_lf.configVersion.fetch_add(1, std::memory_order_release);
        g_lf.active.store(loot_filter::hasAnyActiveRule(cfg), std::memory_order_release);
    }
    if (platform::user_prefs::setLootFilter(cfg)) return true;
    logf("地面装备过滤设置保存失败，本次游戏仍按新配置生效");
    return false;
}

void onWorldAliveChanged(bool /*alive*/) {
    std::lock_guard<std::mutex> lk(g_lf.mu);
    g_lf.cache.clearAll();
}

bool shouldForceShowGroundItem(const void* item) {
    if (!item || !g_lf.active.load(std::memory_order_acquire)) return false;
    if (!runtime::storeInitialized() || !runtime::worldAlive()) return false;
    if (game::ports::abiReadOnlyLock() || !world_resources::gameDataLoaded()) return false;

#if GDIB_DEBUG_TRACE
    const auto callT0 = PerfClock::now();
#endif
    const uint32_t oid = game::ports::objectIdOf(item);
    const uint64_t curEpoch = world_resources::resourceEpoch();
    std::lock_guard<std::mutex> lk(g_lf.mu);
    auto recordPerf = [&](bool hit, bool shown) {
#if GDIB_DEBUG_TRACE
        const double us = perfMs(PerfClock::now() - callT0) * 1000.0;
        auto& pf = g_lf.perf;
        ++pf.calls;
        if (hit) ++pf.cacheHits;
        if (shown) ++pf.forceShows;
        pf.sumUs += us;
        if (us > pf.maxUs) pf.maxUs = us;
        const uint64_t nowMs = GetTickCount64();
        if (pf.lastReportMs == 0) pf.lastReportMs = nowMs;
        if (nowMs - pf.lastReportMs >= 30000 && pf.calls > 0) {
            const double hitPct = (100.0 * static_cast<double>(pf.cacheHits)) / static_cast<double>(pf.calls);
            GDIB_DBG_LOG("FILTER 30s汇总 calls=%llu hit=%.1f%% forceShow=%llu rebuilds=%llu avg=%.2fus max=%.2fus",
                         static_cast<unsigned long long>(pf.calls), hitPct,
                         static_cast<unsigned long long>(pf.forceShows),
                         static_cast<unsigned long long>(pf.rebuilds),
                         pf.sumUs / static_cast<double>(pf.calls), pf.maxUs);
            pf.resetWindow(nowMs);
        }
#else
        (void)hit;
        (void)shown;
#endif
    };
    if (g_lf.observedResourceEpoch != curEpoch) {
        g_lf.observedResourceEpoch = curEpoch;
        g_lf.cache.clearAll();
        g_lf.counts.clear();
    }
    const loot_filter::Config cfg = g_lf.cfg;
    if (!loot_filter::hasAnyActiveRule(cfg)) return false;

    loot_filter::FilterEpoch epoch;
    epoch.libVersion = lib::version();
    epoch.configVersion = g_lf.configVersion.load(std::memory_order_acquire);
    epoch.hardcore = runtime::hardcore();
    epoch.mod = world_resources::activeMod();

    bool cachedShow = false;
    if (g_lf.cache.tryGetDecision(oid, epoch, cachedShow)) {
        recordPerf(true, cachedShow);
        return cachedShow;
    }

    loot_filter::GroundItemMeta localMeta;
    const loot_filter::GroundItemMeta* meta = g_lf.cache.findMeta(oid);
    if (!meta) {
        const bool soulbound = game::ports::isItemSoulbound(item);
        if (soulbound) {
            localMeta = {};
        } else {
            ItemRecord probe;
            if (!game::ports::readItemReplica(item, probe)) {
                if (game::ports::abiReadOnlyLock()) return false;
                localMeta = {};
            } else {
                const bool isEq = world_resources::isEquipmentRecord(probe.baseRecord);
                const bool dbrSb = isEq && world_resources::isSoulboundRecord(probe.baseRecord);
                const std::string baseCls =
                    isEq ? world_resources::itemClassification(probe.baseRecord) : std::string{};
                localMeta = loot_filter::buildGroundItemMeta(probe, isEq, soulbound || dbrSb, baseCls);
            }
        }
        if (oid != 0) {
            meta = &g_lf.cache.putMeta(oid, std::move(localMeta));
        } else {
            meta = &localMeta;
        }
    }

    if (!meta->eligible) {
        g_lf.cache.putDecision(oid, epoch, false);
        recordPerf(false, false);
        return false;
    }

    if (loot_filter::needsVaultCounts(cfg) &&
        !g_lf.counts.matches(epoch.libVersion, epoch.hardcore, epoch.mod)) {
        uint64_t snapVer = 0;
        const auto snap = lib::snapshot(&snapVer);
        if (snap) {
#if GDIB_DEBUG_TRACE
            const auto tRb = PerfClock::now();
#endif
            g_lf.counts.rebuild(*snap, snapVer, epoch.hardcore, epoch.mod,
                                [](const std::string& path) { return world_resources::itemClassification(path); });
            epoch.libVersion = snapVer;
#if GDIB_DEBUG_TRACE
            ++g_lf.perf.rebuilds;
            GDIB_DBG_LOG("FILTER 重建拥有计数表 items=%zu hc=%d mod=%s 用时=%.3fms",
                         snap->size(), epoch.hardcore ? 1 : 0, epoch.mod.empty() ? "(原版)" : epoch.mod.c_str(),
                         perfMs(PerfClock::now() - tRb));
#endif
        }
    }

    const bool show = loot_filter::shouldForceShow(*meta, cfg, g_lf.counts);
    g_lf.cache.putDecision(oid, epoch, show);
    recordPerf(false, show);
    return show;
}

void resetForTest() {
    g_lf.reset();
}

}  // namespace loot_filter_service

}  // namespace gdia
