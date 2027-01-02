// 离线描述缓存维护实现：分帧刷新缓存 + 异步 SQLite 索引修复。
#include "game/desc_refresh.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/library.h"
#include "core/runtime_state.h"
#include "core/store_port.h"
#include "core/text.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/abi_guard.h"
#include "game/ports/item_port.h"
#include "game/ports/world_port.h"
#include "game/vault_session.h"
#include "game/world_resources.h"
#include "platform/log.h"

namespace gdia {
namespace desc_refresh_detail {

#if GDIB_DEBUG_TRACE
struct RefreshPerf {
    PerfClock::duration read{}, create{}, text{}, recycle{}, update{}, longestFrame{};
    unsigned long long nextSampleMs = 0;
    size_t frames = 0;
    size_t created = 0;
    size_t recycled = 0;
    size_t lines = 0;
    size_t skipped = 0;
};
#endif

struct RefreshedEntry {
    uint32_t id = 0;
    uint32_t level = 0;
    std::string name;
    std::string bitmapName;
    std::vector<TextLine> lines;
};

void discardStagedAsync(std::vector<RefreshedEntry>& staged) {
    if (staged.empty()) return;
    if (staged.size() < 256) {
        staged.clear();
        staged.shrink_to_fit();
        return;
    }
    auto victim = std::make_shared<std::vector<RefreshedEntry>>(std::move(staged));
    staged.clear();
    std::thread([v = std::move(victim)]() mutable { v.reset(); }).detach();
}

std::shared_ptr<const ItemList> buildRefreshWriteSnapshot(const std::shared_ptr<const ItemList>& baseItems,
                                                          std::vector<RefreshedEntry>& staged,
                                                          std::vector<lib::DisplayMetaUpdate>& pendingMeta) {
    pendingMeta.clear();
    if (!baseItems || staged.empty()) return baseItems;
    pendingMeta.reserve(staged.size());
    auto merged = std::make_shared<ItemList>();
    merged->reserve(baseItems->size());
    size_t si = 0;
    for (const auto& cur : *baseItems) {
        if (!cur) continue;
        while (si < staged.size() && staged[si].id < cur->id) ++si;
        if (si < staged.size() && staged[si].id == cur->id) {
            auto& e = staged[si++];
            pendingMeta.push_back({e.id, e.level, e.name, e.bitmapName});
            auto copy = std::make_shared<ItemRecord>(*cur);
            copy->level = e.level;
            copy->name = std::move(e.name);
            copy->bitmapName = std::move(e.bitmapName);
            copy->lines = std::move(e.lines);
            merged->push_back(std::move(copy));
        } else {
            merged->push_back(cur);
        }
    }
    staged.clear();
    staged.shrink_to_fit();
    return merged;
}

struct RefreshState {
    std::atomic<bool> req{false};
    std::atomic<bool> skipNextResourceReload{false};
    std::atomic<bool> pendingForceFresh{false};
    bool activeForceFresh = false;
    std::atomic<bool> busy{false};
    std::atomic<bool> writing{false};
    std::atomic<long> done{0};
    std::atomic<long> total{0};
    std::atomic<long> failed{0};
    std::atomic<long> failedLast{0};
    std::atomic<long> totalLast{0};
    std::atomic<DescRebuildFailReason> failure{DescRebuildFailReason::None};

    unsigned long long startMs = 0;
    std::vector<uint32_t> ids;
    std::vector<RefreshedEntry> staged;
    std::vector<lib::DisplayMetaUpdate> pendingMeta;
    size_t idx = 0;
    std::string mod;
    std::string sourceStamp;
    game::ports::DisplayTextBuffer textVec;
#if GDIB_DEBUG_TRACE
    RefreshPerf perf;
#endif

    void reset() {
        req.store(false, std::memory_order_release);
        skipNextResourceReload.store(false, std::memory_order_release);
        pendingForceFresh.store(false, std::memory_order_release);
        activeForceFresh = false;
        busy.store(false, std::memory_order_release);
        runtime::setRefreshBusy(false);
        writing.store(false, std::memory_order_release);
        done.store(0, std::memory_order_release);
        total.store(0, std::memory_order_release);
        failed.store(0, std::memory_order_release);
        failedLast.store(0, std::memory_order_release);
        totalLast.store(0, std::memory_order_release);
        failure.store(DescRebuildFailReason::None, std::memory_order_release);
        startMs = 0;
        ids.clear();
        staged.clear();
        pendingMeta.clear();
        idx = 0;
        mod.clear();
        sourceStamp.clear();
        textVec.reset();
#if GDIB_DEBUG_TRACE
        perf = {};
#endif
    }
};

struct DescRepairState {
    std::atomic<DescRepairStatus> state{DescRepairStatus::Idle};
    std::atomic<DescRebuildFailReason> failure{DescRebuildFailReason::None};
    int retries = 0;           // 只在游戏线程更新
    bool resourcesReloaded = false;  // 本轮修复是否已触发一次 ARZ/ARC/图标强制重载

    void reset() {
        retries = 0;
        resourcesReloaded = false;
        failure.store(DescRebuildFailReason::None);
        state.store(DescRepairStatus::Idle);
    }
};

// 刷新与修复共用同一个后台写入任务。启动失败时走同步路径，完成后使用相同的处理逻辑。
struct RebuildTask {
    bool active = false;
    uint64_t epoch = 0;
    size_t count = 0;
    std::string stamp;
    bool ok = false;
    double elapsed = 0;
    DescRebuildInfo info;

    bool advance(const std::string& newStamp, size_t refreshed, bool forceFresh = false,
                 std::shared_ptr<const ItemList> customItems = nullptr) {
        if (!active) {
            // 若上一轮被高优先级操作取消的异步写入线程仍在收尾，延后一帧等待其结束，避免误落同步路径阻塞主线程
            if (descRebuildRunning()) return false;
            epoch = lib::mutationEpoch();
            auto items = customItems ? std::move(customItems) : lib::snapshot(nullptr);
            count = items->size();
            stamp = newStamp;
            info = {};
            const bool keepExisting = !forceFresh && (stamp.empty() || count != refreshed);
            active = descRebuildStartAsync(items, stamp, keepExisting);
            if (active) return false;
            const auto start = PerfClock::now();
            ok = descRebuild(*items, stamp, keepExisting, &info);
            elapsed = perfMs(PerfClock::now() - start);
        } else {
            bool running = false;
            if (!descRebuildPoll(running, ok, &elapsed, &info)) ok = false;
            if (running) return false;
            active = false;
        }
        if (!ok && info.failReason == DescRebuildFailReason::None)
            info.failReason = DescRebuildFailReason::ReplaceFailed;
        if (ok && epoch != lib::mutationEpoch()) {
            ok = false;
            info.failReason = DescRebuildFailReason::StaleRejected;
        }
        return true;
    }
};
RebuildTask rebuild;

RefreshState g_ref;
DescRepairState g_rep;

#if GDIB_DEBUG_TRACE
void logRefreshMemory(const char* phase) {
    ProcessMemSample mem{};
    if (!sampleProcessMemory(mem)) return;
    GDIB_DBG_LOG("PERF REFRESH 内存 %s 进度=%ld/%ld 用时=%llums 私有=%.1fMiB 工作集=%.1fMiB",
                 phase, g_ref.done.load(), g_ref.total.load(),
                 GetTickCount64() - g_ref.startMs, mem.privateMiB, mem.workingSetMiB);
}

void logRefreshProgress(const char* phase) {
    const auto& p = g_ref.perf;
    GDIB_DBG_LOG("PERF REFRESH %s 进度=%ld/%ld 已创建=%zu 已交还=%zu 文本行=%zu 失败=%ld 跳过=%zu "
                 "帧数=%zu 最慢批次=%.3fms 累计读取=%.3fms 造物=%.3fms 文本=%.3fms 交还=%.3fms 更新记录=%.3fms",
                 phase, g_ref.done.load(std::memory_order_relaxed), g_ref.total.load(std::memory_order_relaxed),
                 p.created, p.recycled, p.lines, g_ref.failed.load(std::memory_order_relaxed), p.skipped,
                 p.frames, perfMs(p.longestFrame), perfMs(p.read), perfMs(p.create),
                 perfMs(p.text), perfMs(p.recycle), perfMs(p.update));
    logRefreshMemory(phase);
}
#endif

void finishRefreshState(bool stampUpdated) {
    discardStagedAsync(g_ref.staged);
    g_ref.pendingMeta.clear();
    g_ref.pendingMeta.shrink_to_fit();
    if (stampUpdated) lib::clearDescIndexFailed();
    g_ref.activeForceFresh = false;
    g_ref.writing.store(false, std::memory_order_release);
    g_ref.busy.store(false, std::memory_order_release);
    runtime::setRefreshBusy(false);
    lib::bumpVersion();
    logf("REFRESH 结束：%ld 件，失败 %ld，用时 %llu ms（%s）",
         g_ref.total.load(std::memory_order_relaxed), g_ref.failed.load(std::memory_order_relaxed),
         GetTickCount64() - g_ref.startMs, stampUpdated ? "指纹已更新" : "指纹未更新");
    g_ref.ids.clear();
    g_ref.idx = 0;
#if GDIB_DEBUG_TRACE
    logRefreshMemory("结束");
#endif
}

bool refreshOne(uint32_t id) {
#if GDIB_DEBUG_TRACE
    const auto started = PerfClock::now();
#endif
    ItemRecord record;
    const bool found = lib::read(id, record, false);
#if GDIB_DEBUG_TRACE
    const auto read = PerfClock::now();
    g_ref.perf.read += read - started;
#endif
    if (!found || !sameModName(record.mod, g_ref.mod)) {
#if GDIB_DEBUG_TRACE
        ++g_ref.perf.skipped;
#endif
        return true;
    }

    game::ports::ManagedItem item = game::ports::createTempItem(record);
#if GDIB_DEBUG_TRACE
    const auto created = PerfClock::now();
    g_ref.perf.create += created - read;
#endif
    if (!item) {
        if (g_ref.failed.load(std::memory_order_relaxed) < 5)
            logf("REFRESH 失败 id=%u base=%s：CreateItem 返回空", id, record.baseRecord.c_str());
        return false;
    }
#if GDIB_DEBUG_TRACE
    ++g_ref.perf.created;
    const auto textStarted = PerfClock::now();
#endif
    const auto dtStatus =
        game::ports::fillDisplayText(runtime::gameEngine(), item.get(), record, true, &g_ref.textVec);
#if GDIB_DEBUG_TRACE
    const auto textDone = PerfClock::now();
    g_ref.perf.text += textDone - textStarted;
#endif
    if (dtStatus == game::ports::DisplayTextStatus::LayoutMismatch || game::ports::abiReadOnlyLock()) {
#if GDIB_DEBUG_TRACE
        const auto recycleStarted = PerfClock::now();
        if (item.reset()) ++g_ref.perf.recycled;
        g_ref.perf.recycle += PerfClock::now() - recycleStarted;
#else
        item.reset();
#endif
        return false;
    }
    record.level = game::ports::readItemLevel(item.get());
    record.bitmapName = world_resources::offlineBitmapName(record);

#if GDIB_DEBUG_TRACE
    const auto recycleStarted = PerfClock::now();
    if (item.reset()) ++g_ref.perf.recycled;
    const auto recycleDone = PerfClock::now();
    g_ref.perf.recycle += recycleDone - recycleStarted;
#else
    item.reset();
#endif

    if (record.lines.empty()) {
        if (g_ref.failed.load(std::memory_order_relaxed) < 5)
            logf("REFRESH 失败 id=%u base=%s：游戏没给文本", id, record.baseRecord.c_str());
        return false;
    }
#if GDIB_DEBUG_TRACE
    g_ref.perf.lines += record.lines.size();
#endif
    record.name = text::displayName(record);
    // 写入模块私有暂存区，不触碰 lib:: 主库存：避免逐件重置只读快照引发缩略图视图 COW，也无需结束时主线程 clearAllLines。
    g_ref.staged.push_back(
        {id, record.level, std::move(record.name), std::move(record.bitmapName), std::move(record.lines)});
#if GDIB_DEBUG_TRACE
    g_ref.perf.update += PerfClock::now() - recycleDone;
#endif
    return true;
}

void applyDescRepairSuccess(const DescRebuildInfo& info) {
    lib::clearDescIndexFailed();
    const bool hasCurMod = lib::count() > 0 && lib::hasItemsInMod(world_resources::activeMod());
    const std::string savedStamp =
        (info.allDetailsPresent && !info.effectiveStamp.empty()) ? info.effectiveStamp : std::string{};
    vault::setDataStampsAfterDescRebuild(std::string{}, savedStamp, hasCurMod,
                                         /*markChangedWhenSavedEmpty=*/hasCurMod);
    lib::bumpVersion();
    g_rep.retries = 0;
    g_rep.failure.store(DescRebuildFailReason::None, std::memory_order_release);
    g_rep.state.store(DescRepairStatus::Succeeded);
    if ((!info.allDetailsPresent || savedStamp.empty()) && desc_refresh::canRefresh()) {
        g_ref.skipNextResourceReload.store(true, std::memory_order_release);
        g_ref.pendingForceFresh.store(true, std::memory_order_release);
        g_ref.req.store(true, std::memory_order_release);
        logf("DESC 检索索引重建完成，当前处于角色世界，自动联动刷新装备属性缓存");
    }
}

}  // namespace desc_refresh_detail

namespace desc_refresh {

bool canRefresh() {
    if (!runtime::storeInitialized() || !runtime::worldAlive() || !world_resources::gameDataLoaded()) return false;
    if (!game::ports::displayTextAvailable() || !game::ports::canCreateManagedItem()) return false;
    if (lib::count() == 0 || !world_resources::activeModKnown()) return false;
    return lib::hasItemsInMod(world_resources::activeMod());
}

bool maintenanceBusy() {
    return busy() || desc_refresh_detail::g_ref.req.load() || repairStatus() == DescRepairStatus::Running;
}

bool busy() { return desc_refresh_detail::g_ref.busy.load(std::memory_order_acquire); }
bool writing() { return desc_refresh_detail::g_ref.writing.load(std::memory_order_acquire); }
long done() { return desc_refresh_detail::g_ref.done.load(std::memory_order_acquire); }
long total() { return desc_refresh_detail::g_ref.total.load(std::memory_order_acquire); }

RefreshFailure refreshFailure() {
    using namespace desc_refresh_detail;
    return {g_ref.failure.load(), g_ref.failedLast.load(), g_ref.totalLast.load()};
}

void clearFailed() {
    using namespace desc_refresh_detail;
    g_ref.failedLast.store(0, std::memory_order_release);
    g_ref.totalLast.store(0, std::memory_order_release);
    g_ref.failure.store(DescRebuildFailReason::None, std::memory_order_release);
}

void requestRefresh() {
    using namespace desc_refresh_detail;
    if (!maintenanceBusy() && canRefresh())
        g_ref.req.store(true, std::memory_order_release);
}

DescRepairStatus repairStatus() {
    return desc_refresh_detail::g_rep.state.load();
}

DescRebuildFailReason repairFailure() {
    return desc_refresh_detail::g_rep.failure.load();
}

void requestRepair() {
    using namespace desc_refresh_detail;
    if (maintenanceBusy()) return;
    g_rep.retries = 0;
    g_rep.resourcesReloaded = false;
    g_rep.failure.store(DescRebuildFailReason::None);
    g_rep.state.store(DescRepairStatus::Running);
}

void clearRepairFailed() {
    using namespace desc_refresh_detail;
    if (g_rep.state.load(std::memory_order_acquire) == DescRepairStatus::Running) return;
    g_rep.failure.store(DescRebuildFailReason::None, std::memory_order_release);
    if (g_rep.state.load(std::memory_order_acquire) == DescRepairStatus::Failed) {
        g_rep.state.store(DescRepairStatus::Idle, std::memory_order_release);
    }
}

void cancelIfRunning(const char* reason) {
    using namespace desc_refresh_detail;
    g_ref.req.store(false, std::memory_order_release);
    g_ref.skipNextResourceReload.store(false, std::memory_order_release);
    g_ref.pendingForceFresh.store(false, std::memory_order_release);
    if (g_ref.busy.load(std::memory_order_acquire)) {
        g_ref.textVec.reset();
        rebuild.active = false;
        logf("REFRESH 已为主动存取操作让路中止（原因=%s）", reason ? reason : "高优先级操作");
        finishRefreshState(false);
    }
    if (g_rep.state.load(std::memory_order_acquire) == DescRepairStatus::Running) {
        g_rep.reset();
        rebuild.active = false;
        logf("DESC 索引修复已为主动存取操作让路中止（原因=%s）", reason ? reason : "高优先级操作");
    }
}

void startRefresh() {
    using namespace desc_refresh_detail;
    if (!g_ref.req.load(std::memory_order_acquire) || busy() ||
        repairStatus() == DescRepairStatus::Running)
        return;
    g_ref.req.store(false, std::memory_order_release);
    const bool skipReload = g_ref.skipNextResourceReload.exchange(false, std::memory_order_acq_rel);
    const bool forceFresh = g_ref.pendingForceFresh.exchange(false, std::memory_order_acq_rel);
    if (!canRefresh() || !game::ports::mainPlayer(runtime::gameEngine())) return;

    // 强制缓存更新同时刷新图标与 ARC 缓存（清除旧负缓存）；
    // 仅在 ARZ 未打开或游戏/Mod 原始数据真有变化时同步重载 ARZ，避免常规刷新首帧 110ms 无谓冻帧；
    // 若由 processDescRepair 同帧联动而来，则复用其刚完成的资源重载。
    if (!skipReload) {
        const bool needArzReload =
            !world_resources::gameDataLoaded() || (vault::dataChanged() && !vault::cacheDetailsMissing());
        world_resources::forceReloadResources(needArzReload);
    }
    if (!world_resources::gameDataLoaded()) return;

#if GDIB_DEBUG_TRACE
    const auto started = PerfClock::now();
#endif
    if (!game::ports::queryActiveModName(g_ref.mod)) return;
    g_ref.sourceStamp = world_resources::computeCurrentDataStamp();
    if (g_ref.sourceStamp.empty()) return;
    g_ref.ids.clear();
    discardStagedAsync(g_ref.staged);
    g_ref.pendingMeta.clear();
    const auto all = lib::snapshot(nullptr);
    for (const auto& item : *all)
        if (item && sameModName(item->mod, g_ref.mod)) g_ref.ids.push_back(item->id);
    if (g_ref.ids.empty()) return;
    g_ref.staged.reserve(g_ref.ids.size());
#if GDIB_DEBUG_TRACE
    const auto idsReady = PerfClock::now();
#endif
    g_ref.activeForceFresh = forceFresh;
    g_ref.idx = 0;
    g_ref.done.store(0, std::memory_order_release);
    g_ref.failed.store(0, std::memory_order_release);
    clearFailed();
    g_ref.total.store(static_cast<long>(g_ref.ids.size()), std::memory_order_release);
    g_ref.startMs = GetTickCount64();
#if GDIB_DEBUG_TRACE
    g_ref.perf = {};
    g_ref.perf.nextSampleMs = g_ref.startMs + 1000;
#endif
    g_ref.busy.store(true, std::memory_order_release);
    runtime::setRefreshBusy(true);
    logf("REFRESH 开始：%ld 件", g_ref.total.load(std::memory_order_relaxed));
#if GDIB_DEBUG_TRACE
    GDIB_TRACE("REFRESH", "startRefresh forceFresh=%d skipReload=%d collectIds=%.3fms",
               forceFresh ? 1 : 0, skipReload ? 1 : 0, perfMs(idsReady - started));
    logRefreshMemory("开始");
#endif
}

static void writeRefresh() {
    using namespace desc_refresh_detail;
    const auto& stamp = g_ref.sourceStamp;
    const long failedCnt = g_ref.failed.load(std::memory_order_relaxed);
    const long totalCnt = g_ref.total.load(std::memory_order_relaxed);
    // 只要至少 1 件成功生成文本，就落盘最新数据指纹（避免单件失效旧装备导致 [W109] 死循环）；
    // 全量单 Mod 刷新或历史存在索引同步失败时强制从零重写，绝不从旧损坏库复用脏行。
    const std::string writeStamp = (failedCnt < totalCnt) ? stamp : std::string{};
    const bool forceFresh = g_ref.activeForceFresh ||
                            (g_ref.ids.size() == lib::count()) || (lib::descIndexFailedCount() > 0) ||
                            (failedCnt == totalCnt);
    std::shared_ptr<const ItemList> mergedItems;
    if (!rebuild.active) {
        if (descRebuildRunning()) return;
        mergedItems = buildRefreshWriteSnapshot(lib::snapshot(nullptr), g_ref.staged, g_ref.pendingMeta);
    }
    if (!rebuild.advance(writeStamp, g_ref.ids.size(), forceFresh, std::move(mergedItems))) return;
    if (rebuild.ok) {
        lib::applyDisplayMetaBatch(g_ref.pendingMeta);
        vault::setDataStampsAfterDescRebuild(stamp, rebuild.stamp, true, failedCnt == totalCnt);
        logf("REFRESH 描述库重建完成（%zu 件，forceFresh=%d，%.3f ms）",
             rebuild.count, forceFresh ? 1 : 0, rebuild.elapsed);
    } else {
        g_ref.failure.store(rebuild.info.failReason);
        logf("REFRESH 描述库重建失败，保留旧缓存（原因=%d）", int(rebuild.info.failReason));
    }
    finishRefreshState(rebuild.ok);
}

void stepRefresh() {
    using namespace desc_refresh_detail;
    if (!busy()) return;
    if (writing()) return writeRefresh();

    // G05：世界或角色退出时立即中止本轮刷新，防止带空角色调用 GetUIDisplayText
    std::string mod;
    if (!game::ports::mainPlayer(runtime::gameEngine()) || !game::ports::queryActiveModName(mod) || mod != g_ref.mod) {
        g_ref.textVec.reset();
        logf("REFRESH 中止：角色已离开世界，保持旧描述缓存");
        finishRefreshState(false);
        return;
    }

    const auto started = PerfClock::now();
    constexpr auto kFrameBudget = std::chrono::milliseconds(12);
    PerfClock::duration duration{};
    while (g_ref.idx < g_ref.ids.size()) {
        if (!refreshOne(g_ref.ids[g_ref.idx])) {
            if (!game::ports::canCreateManagedItem() || game::ports::abiReadOnlyLock() ||
                game::ports::displayTextLayoutMismatch()) {
                g_ref.failed.fetch_add(static_cast<long>(g_ref.ids.size() - g_ref.idx),
                                       std::memory_order_relaxed);
                g_ref.idx = g_ref.ids.size();
                break;
            }
            g_ref.failed.fetch_add(1, std::memory_order_relaxed);
        }
        g_ref.idx++;
        g_ref.done.fetch_add(1, std::memory_order_release);
        duration = PerfClock::now() - started;
        if (duration >= kFrameBudget) break;
    }
#if GDIB_DEBUG_TRACE
    ++g_ref.perf.frames;
    g_ref.perf.longestFrame = (std::max)(g_ref.perf.longestFrame, duration);
#endif
    if (g_ref.idx < g_ref.ids.size()) {
#if GDIB_DEBUG_TRACE
        const auto now = GetTickCount64();
        if (now >= g_ref.perf.nextSampleMs) {
            g_ref.perf.nextSampleMs = now + 1000;
            logRefreshProgress("分帧");
        }
#endif
        return;
    }

    g_ref.textVec.reset();
#if GDIB_DEBUG_TRACE
    logRefreshProgress("文本生成结束");
#endif

    const long failedCnt = g_ref.failed.load(std::memory_order_relaxed);
    const long totalCnt = g_ref.total.load(std::memory_order_relaxed);
    g_ref.failedLast.store(failedCnt, std::memory_order_release);
    g_ref.totalLast.store(totalCnt, std::memory_order_release);
    if (game::ports::abiReadOnlyLock()) {
        logf("REFRESH 中止：刷新过程中触发 ABI 只读保护，不发布新缓存或指纹");
        finishRefreshState(false);
        return;
    }
    const auto sourceNow = world_resources::computeCurrentDataStamp();
    if (g_ref.sourceStamp != sourceNow) {
        g_ref.failure.store(DescRebuildFailReason::SourceChanged);
        logf("REFRESH 中止：刷新期间数据指纹变化，保留旧缓存 [E417]");
        finishRefreshState(false);
        return;
    }
    // 若全部文本生成失败但历史上存在索引损坏，仍用干净骨架替换坏缓存，避免留下损坏文件
    if (failedCnt == totalCnt && lib::descIndexFailedCount() == 0) return finishRefreshState(false);
    g_ref.writing.store(true);
    writeRefresh();
}

void processDescRepair() {
    using namespace desc_refresh_detail;
    if (repairStatus() != DescRepairStatus::Running || busy()) return;
    DescRebuildFailReason failure;
    if (!runtime::storeInitialized()) {
        failure = DescRebuildFailReason::NotReady;
    } else {
        if (!g_rep.resourcesReloaded) {
            g_rep.resourcesReloaded = true;
            world_resources::forceReloadResources();
        }
        // 强制修复检索索引始终从内存装备本体零复用重写（forceFresh=true），彻底清除旧库逻辑脏数据与伴生文件
        if (!rebuild.advance({}, 0, /*forceFresh=*/true)) return;
        if (rebuild.ok) {
            applyDescRepairSuccess(rebuild.info);
            g_rep.resourcesReloaded = false;
            logf("DESC 检索索引强制重建完成（%zu 件，%.3f ms）", rebuild.count, rebuild.elapsed);
            return;
        }
        if (rebuild.info.failReason == DescRebuildFailReason::StaleRejected && g_rep.retries < 2) {
            ++g_rep.retries;
            logf("DESC 修复期间库存变化，下帧重试（第 %d 次）", g_rep.retries);
            return;
        }
        failure = rebuild.info.failReason;
    }
    g_rep.retries = 0;
    g_rep.resourcesReloaded = false;
    g_rep.failure.store(failure);
    g_rep.state.store(DescRepairStatus::Failed);
    logf("DESC 检索索引修复失败（原因=%d）", int(failure));
}

void onVaultChanged() {
    cancelIfRunning("装备库切换或恢复");
    clearFailed();
    desc_refresh_detail::g_rep.reset();
    desc_refresh_detail::g_ref.req.store(false);
}

void resetForTest() {
    desc_refresh_detail::rebuild = {};
    desc_refresh_detail::g_ref.reset();
    desc_refresh_detail::g_rep.reset();
}

}  // namespace desc_refresh

}  // namespace gdia
