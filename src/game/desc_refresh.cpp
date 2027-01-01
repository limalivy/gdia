// 离线描述缓存维护实现：分帧刷新缓存 + 异步 SQLite 索引修复。
#include "game/desc_refresh.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

#include "app/runtime_state.h"
#include "core/library.h"
#include "core/store_port.h"
#include "core/text.h"
#include "game/abi/msvc_abi.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/stash_port.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"
#include "game/vault_session.h"
#include "game/world_resources.h"
#include "gdia.h"
#include "platform/log.h"

namespace gdia {
namespace desc_refresh_detail {

struct RefreshPerf {
    PerfClock::duration read{}, create{}, text{}, recycle{}, update{}, longestFrame{};
    unsigned long long nextSampleMs = 0;
    size_t frames = 0;
    size_t created = 0;
    size_t recycled = 0;
    size_t lines = 0;
    size_t skipped = 0;
};

struct RefreshState {
    std::atomic<bool> req{false};
    std::atomic<bool> busy{false};
    std::atomic<bool> writing{false};
    std::atomic<long> done{0};
    std::atomic<long> total{0};
    std::atomic<long> failed{0};
    std::atomic<long> failedLast{0};
    std::atomic<long> totalLast{0};
    std::atomic<bool> writeFailed{false};
    std::atomic<const char*> failMsg{nullptr};

    unsigned long long startMs = 0;
    std::vector<uint32_t> ids;
    size_t idx = 0;
    std::string pendingStamp;
    std::string mod;
    std::string sourceStamp;
    size_t pendingCount = 0;
    uint64_t writeStartMutationEpoch = 0;
    MsvcGameTextVector textVec = {};
    RefreshPerf perf;

    void reset() {
        req.store(false, std::memory_order_release);
        busy.store(false, std::memory_order_release);
        writing.store(false, std::memory_order_release);
        done.store(0, std::memory_order_release);
        total.store(0, std::memory_order_release);
        failed.store(0, std::memory_order_release);
        failedLast.store(0, std::memory_order_release);
        totalLast.store(0, std::memory_order_release);
        writeFailed.store(false, std::memory_order_release);
        failMsg.store(nullptr, std::memory_order_release);
        startMs = 0;
        ids.clear();
        idx = 0;
        pendingStamp.clear();
        mod.clear();
        sourceStamp.clear();
        pendingCount = 0;
        writeStartMutationEpoch = 0;
        textVec = {};
        perf = {};
    }
};

struct DescRepairState {
    std::atomic<bool> req{false};
    std::atomic<int> state{static_cast<int>(DescRepairStatus::Idle)};
    std::atomic<const char*> failMsg{nullptr};
    bool running = false;
    int retries = 0;
    uint64_t startMutationEpoch = 0;

    void reset() {
        req.store(false, std::memory_order_release);
        state.store(static_cast<int>(DescRepairStatus::Idle), std::memory_order_release);
        failMsg.store(nullptr, std::memory_order_release);
        running = false;
        retries = 0;
        startMutationEpoch = 0;
    }
};

RefreshState g_ref;
DescRepairState g_rep;

void logRefreshMemory(const char* phase) {
    PROCESS_MEMORY_COUNTERS_EX mem{};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem),
                                 sizeof(mem))) {
        logf("PERF REFRESH 内存 %s 采样失败 err=%lu", phase, GetLastError());
        return;
    }
    constexpr double mib = 1024.0 * 1024.0;
    logf("PERF REFRESH 内存 %s 进度=%ld/%ld 用时=%llums 私有=%.1fMiB 工作集=%.1fMiB",
         phase, g_ref.done.load(std::memory_order_relaxed), g_ref.total.load(std::memory_order_relaxed),
         GetTickCount64() - g_ref.startMs, mem.PrivateUsage / mib, mem.WorkingSetSize / mib);
}

void logRefreshProgress(const char* phase) {
    const auto& p = g_ref.perf;
    logf("PERF REFRESH %s 进度=%ld/%ld 已创建=%zu 已交还=%zu 文本行=%zu 失败=%ld 跳过=%zu "
         "帧数=%zu 最慢批次=%.3fms 累计读取=%.3fms 造物=%.3fms 文本=%.3fms 交还=%.3fms 更新记录=%.3fms",
         phase, g_ref.done.load(std::memory_order_relaxed), g_ref.total.load(std::memory_order_relaxed),
         p.created, p.recycled, p.lines, g_ref.failed.load(std::memory_order_relaxed), p.skipped,
         p.frames, perfMs(p.longestFrame), perfMs(p.read), perfMs(p.create),
         perfMs(p.text), perfMs(p.recycle), perfMs(p.update));
    logRefreshMemory(phase);
}

void finishRefreshState(bool stampUpdated) {
    lib::clearAllLines();
    if (stampUpdated && lib::mutationEpoch() == g_ref.writeStartMutationEpoch) lib::clearDescIndexFailed();
    g_ref.pendingStamp.clear();
    g_ref.pendingCount = 0;
    g_ref.writeStartMutationEpoch = 0;
    g_ref.writing.store(false, std::memory_order_release);
    g_ref.busy.store(false, std::memory_order_release);
    lib::bumpVersion();
    logf("REFRESH 结束：%ld 件，失败 %ld，用时 %llu ms（%s）",
         g_ref.total.load(std::memory_order_relaxed), g_ref.failed.load(std::memory_order_relaxed),
         GetTickCount64() - g_ref.startMs, stampUpdated ? "指纹已更新" : "指纹未更新");
    g_ref.ids.clear();
    g_ref.idx = 0;
    logRefreshMemory("结束");
}

bool refreshOne(uint32_t id) {
    const auto started = PerfClock::now();
    ItemRecord record;
    const bool found = lib::read(id, record, false);
    const auto read = PerfClock::now();
    g_ref.perf.read += read - started;
    if (!found || !sameModName(record.mod, g_ref.mod)) {
        ++g_ref.perf.skipped;
        return true;
    }

    game::ports::ManagedItem item = game::ports::createTempItem(record);
    const auto created = PerfClock::now();
    g_ref.perf.create += created - read;
    if (!item) {
        if (g_ref.failed.load(std::memory_order_relaxed) < 5)
            logf("REFRESH 失败 id=%u base=%s：CreateItem 返回空", id, record.baseRecord.c_str());
        return false;
    }
    ++g_ref.perf.created;
    const auto textStarted = PerfClock::now();
    const auto dtStatus =
        game::ports::fillDisplayText(runtime::gameEngine(), item.get(), record, true, &g_ref.textVec);
    const auto textDone = PerfClock::now();
    g_ref.perf.text += textDone - textStarted;
    if (dtStatus == game::ports::DisplayTextStatus::LayoutMismatch || game::ports::abiReadOnlyLock()) {
        const auto recycleStarted = PerfClock::now();
        if (item.reset()) ++g_ref.perf.recycled;
        g_ref.perf.recycle += PerfClock::now() - recycleStarted;
        return false;
    }
    record.level = game::ports::readItemLevel(item.get());
    record.bitmapName = world_resources::offlineBitmapName(record);

    const auto recycleStarted = PerfClock::now();
    if (item.reset()) ++g_ref.perf.recycled;
    const auto recycleDone = PerfClock::now();
    g_ref.perf.recycle += recycleDone - recycleStarted;

    if (record.lines.empty()) {
        if (g_ref.failed.load(std::memory_order_relaxed) < 5)
            logf("REFRESH 失败 id=%u base=%s：游戏没给文本", id, record.baseRecord.c_str());
        return false;
    }
    g_ref.perf.lines += record.lines.size();
    record.name = text::displayName(record);
    lib::updateDisplay(id, record.level, std::move(record.name), std::move(record.lines), std::move(record.bitmapName));
    g_ref.perf.update += PerfClock::now() - recycleDone;
    return true;
}

const char* refreshWriteFailMsgFor(DescRebuildFailReason reason) {
    switch (reason) {
    case DescRebuildFailReason::OpenTempFailed:
        return "装备属性已读取，但无法创建本地临时缓存文件（请检查目录权限或磁盘空间）[E413]";
    case DescRebuildFailReason::WriteFailed:
        return "装备属性已读取，但写入本地临时缓存失败（请检查磁盘空间后重试）[E414]";
    case DescRebuildFailReason::StaleRejected:
        return "刷新缓存期间装备库发生变动，本次已保留旧缓存，请稍后重试 [E415]";
    case DescRebuildFailReason::ReplaceFailed:
    case DescRebuildFailReason::None:
    default:
        return "装备属性已读取，但替换本地缓存失败（可能正被其他程序占用），请稍后重试 [E407]";
    }
}

const char* descRepairFailMsgFor(DescRebuildFailReason reason) {
    switch (reason) {
    case DescRebuildFailReason::OpenTempFailed:
        return "检索索引修复失败：无法创建临时缓存文件，请检查目录权限或磁盘空间后重试 [E409]";
    case DescRebuildFailReason::WriteFailed:
        return "检索索引修复失败：写入临时缓存库失败，请检查磁盘空间后重试 [E410]";
    case DescRebuildFailReason::StaleRejected:
        return "检索索引修复失败：期间装备库持续变动，请等待存取完成后重试 [E411]";
    case DescRebuildFailReason::ReplaceFailed:
    case DescRebuildFailReason::None:
    default:
        return "检索索引修复失败：目标缓存文件可能正被其他程序占用或无写入权限，请稍后重试 [E404]";
    }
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
    g_rep.failMsg.store(nullptr, std::memory_order_release);
    g_rep.state.store(static_cast<int>(DescRepairStatus::Succeeded), std::memory_order_release);
}

}  // namespace desc_refresh_detail

namespace desc_refresh {

bool canRefresh() {
    if (!storeInitialized() || !runtime::worldAlive()) return false;
    if (!game::hasCapability(game::abi::CapCoreVault) || !game::hasCapability(game::abi::CapDisplayText))
        return false;
    if (game::ports::abiReadOnlyLock() || !game::ports::gameTextLineStrideProbed() ||
        !game::ports::canCreateManagedItem())
        return false;
    if (lib::count() == 0 || !world_resources::activeModKnown()) return false;
    return lib::hasItemsInMod(world_resources::activeMod());
}

bool busy() { return desc_refresh_detail::g_ref.busy.load(std::memory_order_acquire); }
bool writing() { return desc_refresh_detail::g_ref.writing.load(std::memory_order_acquire); }
long done() { return desc_refresh_detail::g_ref.done.load(std::memory_order_acquire); }
long total() { return desc_refresh_detail::g_ref.total.load(std::memory_order_acquire); }

std::string failMessage() {
    using namespace desc_refresh_detail;
    if (const char* msg = g_ref.failMsg.load(std::memory_order_acquire)) return msg;
    const long failedLast = g_ref.failedLast.load(std::memory_order_acquire);
    const long totalLast = g_ref.totalLast.load(std::memory_order_acquire);
    if (failedLast > 0) {
        char buf[160] = {};
        if (totalLast > 0 && failedLast >= totalLast) {
            std::snprintf(buf, sizeof(buf),
                          "上次刷新缓存全部 %ld 件装备均未能生成属性，请确认当前角色世界与 Mod 后重试 [E408]",
                          failedLast);
        } else {
            std::snprintf(buf, sizeof(buf),
                          "上次刷新缓存有 %ld 件装备未能生成属性，其余装备已更新 [E406]",
                          failedLast);
        }
        return buf;
    }
    return {};
}

void clearFailed() {
    using namespace desc_refresh_detail;
    g_ref.failedLast.store(0, std::memory_order_release);
    g_ref.totalLast.store(0, std::memory_order_release);
    g_ref.writeFailed.store(false, std::memory_order_release);
    g_ref.failMsg.store(nullptr, std::memory_order_release);
}

void requestRefresh() {
    using namespace desc_refresh_detail;
    if (!busy() && !g_rep.running && canRefresh())
        g_ref.req.store(true, std::memory_order_release);
}

DescRepairStatus repairStatus() {
    return static_cast<DescRepairStatus>(desc_refresh_detail::g_rep.state.load(std::memory_order_acquire));
}

const char* repairFailMessage() {
    if (repairStatus() != DescRepairStatus::Failed) return nullptr;
    const char* msg = desc_refresh_detail::g_rep.failMsg.load(std::memory_order_acquire);
    return msg ? msg : desc_refresh_detail::descRepairFailMsgFor(DescRebuildFailReason::ReplaceFailed);
}

void requestRepair() {
    using namespace desc_refresh_detail;
    if (busy() || g_rep.running) return;
    g_rep.retries = 0;
    g_rep.failMsg.store(nullptr, std::memory_order_release);
    g_rep.state.store(static_cast<int>(DescRepairStatus::Running), std::memory_order_release);
    g_rep.req.store(true, std::memory_order_release);
}

void startRefresh() {
    using namespace desc_refresh_detail;
    if (!g_ref.req.load(std::memory_order_acquire) || busy() ||
        repairStatus() == DescRepairStatus::Running)
        return;
    g_ref.req.store(false, std::memory_order_release);
    if (!game::hasCapability(game::abi::CapCoreVault) || !game::hasCapability(game::abi::CapDisplayText) ||
        game::ports::abiReadOnlyLock() || !game::ports::mainPlayer(runtime::gameEngine())) {
        logf("REFRESH 跳过：还没进世界或处于 ABI 只读保护模式");
        return;
    }
    if (!game::ports::gameTextLineStrideProbed()) {
        logf("REFRESH 跳过：尚未完成进世界接口自检，等待自检通过后再试");
        return;
    }
    if (!game::ports::canCreateManagedItem()) {
        logf("REFRESH 跳过：托管对象回收接口缺失，禁止批量造物防止内存泄漏");
        return;
    }
    if (lib::count() == 0) {
        logf("REFRESH 跳过：库里没有装备");
        return;
    }

    const auto started = PerfClock::now();
    if (!game::ports::queryActiveModName(g_ref.mod)) return;
    g_ref.sourceStamp = world_resources::computeCurrentDataStamp();
    if (g_ref.sourceStamp.empty()) return;
    g_ref.ids.clear();
    const auto all = lib::snapshot(nullptr);
    for (const auto& item : *all)
        if (item && sameModName(item->mod, g_ref.mod)) g_ref.ids.push_back(item->id);
    if (g_ref.ids.empty()) return;
    const auto idsReady = PerfClock::now();
    g_ref.idx = 0;
    g_ref.done.store(0, std::memory_order_release);
    g_ref.failed.store(0, std::memory_order_release);
    g_ref.failedLast.store(0, std::memory_order_release);
    g_ref.totalLast.store(0, std::memory_order_release);
    g_ref.writeFailed.store(false, std::memory_order_release);
    g_ref.failMsg.store(nullptr, std::memory_order_release);
    g_ref.total.store(static_cast<long>(g_ref.ids.size()), std::memory_order_release);
    g_ref.startMs = GetTickCount64();
    g_ref.perf = {};
    g_ref.perf.nextSampleMs = g_ref.startMs + 1000;
    g_ref.busy.store(true, std::memory_order_release);
    logf("REFRESH 开始：%ld 件，收集 ID=%.3fms", g_ref.total.load(std::memory_order_relaxed),
         perfMs(idsReady - started));
    logRefreshMemory("开始");
}

void stepRefresh() {
    using namespace desc_refresh_detail;
    if (!busy()) return;

    // 阶段 2：文本已全部生成完毕，后台线程正在异步写入 items.desc.db.tmp 并原子替换
    if (writing()) {
        bool running = false;
        bool ok = false;
        double writeMs = 0.0;
        DescRebuildInfo info;
        if (!descRebuildPoll(running, ok, &writeMs, &info) || !running) {
            bool stampUpdated = false;
            if (ok) {
                vault::setDataStampsAfterDescRebuild(g_ref.sourceStamp, g_ref.pendingStamp,
                                                     /*hasCurrentModItems=*/true, /*markChangedWhenSavedEmpty=*/true);
                g_ref.writeFailed.store(false, std::memory_order_release);
                g_ref.failMsg.store(nullptr, std::memory_order_release);
                stampUpdated = true;
                logf("REFRESH 后台描述库重建完成（%zu 件，%.3f ms）", g_ref.pendingCount, writeMs);
            } else {
                const char* msg = refreshWriteFailMsgFor(info.failReason);
                g_ref.writeFailed.store(true, std::memory_order_release);
                g_ref.failMsg.store(msg, std::memory_order_release);
                logf("REFRESH 后台描述库重建失败（reason=%d），保持旧缓存：%s",
                     static_cast<int>(info.failReason), msg);
            }
            finishRefreshState(stampUpdated);
        }
        return;
    }

    // G05：世界或角色退出时立即中止本轮刷新，防止带空角色调用 GetUIDisplayText
    std::string mod;
    if (!game::ports::mainPlayer(runtime::gameEngine()) || !game::ports::queryActiveModName(mod) || mod != g_ref.mod) {
        freeGameTextVector(g_ref.textVec, game::ports::gameTextLineStride());
        logf("REFRESH 中止：角色已离开世界，保持旧描述缓存");
        finishRefreshState(false);
        return;
    }

    const auto started = PerfClock::now();
    constexpr auto kFrameBudget = std::chrono::milliseconds(42);
    PerfClock::duration duration{};
    while (g_ref.idx < g_ref.ids.size()) {
        if (!refreshOne(g_ref.ids[g_ref.idx])) {
            if (!game::ports::canCreateManagedItem() || game::ports::abiReadOnlyLock()) {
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
    ++g_ref.perf.frames;
    g_ref.perf.longestFrame = (std::max)(g_ref.perf.longestFrame, duration);
    if (g_ref.idx < g_ref.ids.size()) {
        const auto now = GetTickCount64();
        if (now >= g_ref.perf.nextSampleMs) {
            g_ref.perf.nextSampleMs = now + 1000;
            logRefreshProgress("分帧");
        }
        return;
    }

    freeGameTextVector(g_ref.textVec, game::ports::gameTextLineStride());
    logRefreshProgress("文本生成结束");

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
        g_ref.failMsg.store("刷新缓存期间游戏数据或 Mod 发生变化，本轮刷新已放弃，请重试 [E417]",
                            std::memory_order_release);
        logf("REFRESH 中止：刷新期间数据指纹变化，保留旧缓存 [E417]");
        finishRefreshState(false);
        return;
    }
    if (failedCnt < totalCnt) {
        const auto stampStarted = PerfClock::now();
        const std::string cur = failedCnt ? std::string{} : sourceNow;
        const auto copying = PerfClock::now();
        const uint64_t startMutEpoch = lib::mutationEpoch();
        const auto all = lib::snapshot(nullptr);
        const bool keepUnrefreshed = failedCnt > 0 || g_ref.ids.size() != all->size();
        logf("PERF REFRESH 描述重建准备 件数=%zu 指纹=%.3fms 复制库存=%.3fms",
             all->size(), perfMs(copying - stampStarted), perfMs(PerfClock::now() - copying));
        logRefreshMemory("复制库存后");
        g_ref.pendingStamp = cur;
        g_ref.pendingCount = all->size();
        g_ref.writeStartMutationEpoch = startMutEpoch;
        if (descRebuildStartAsync(all, cur, keepUnrefreshed)) {
            g_ref.writing.store(true, std::memory_order_release);
            return;
        }
        const auto rebuilding = PerfClock::now();
        DescRebuildInfo syncInfo;
        const bool stampUpdated = descRebuild(*all, cur, keepUnrefreshed, &syncInfo);
        if (stampUpdated) {
            vault::setDataStampsAfterDescRebuild(sourceNow, cur, /*hasCurrentModItems=*/true,
                                                 /*markChangedWhenSavedEmpty=*/true);
            g_ref.writeFailed.store(false, std::memory_order_release);
            g_ref.failMsg.store(nullptr, std::memory_order_release);
            logf("REFRESH 描述库同步重建完成（%zu 件，%.3f ms）", all->size(), perfMs(PerfClock::now() - rebuilding));
        } else {
            const char* msg = refreshWriteFailMsgFor(syncInfo.failReason);
            g_ref.writeFailed.store(true, std::memory_order_release);
            g_ref.failMsg.store(msg, std::memory_order_release);
            logf("REFRESH 描述库同步重建失败（reason=%d），保持旧缓存：%s",
                 static_cast<int>(syncInfo.failReason), msg);
        }
        finishRefreshState(stampUpdated);
        return;
    }

    finishRefreshState(false);
}

void processDescRepair() {
    using namespace desc_refresh_detail;
    if (g_rep.running) {
        bool running = false;
        bool ok = false;
        double writeMs = 0.0;
        DescRebuildInfo info;
        if (!descRebuildPoll(running, ok, &writeMs, &info) || !running) {
            g_rep.running = false;
            const bool mutatedSinceStart = (lib::mutationEpoch() != g_rep.startMutationEpoch);
            if (ok && !mutatedSinceStart) {
                applyDescRepairSuccess(info);
                logf("DESC 检索索引修复完成（%zu 件，全量保留详情=%d，%.3f ms）",
                     lib::count(), info.allDetailsPresent ? 1 : 0, writeMs);
            } else if ((info.staleRejected || (ok && mutatedSinceStart)) && g_rep.retries < 2) {
                ++g_rep.retries;
                logf("DESC 检索索引重建期间发生并发变动，保留新错误并自动重跑（第 %d 次）", g_rep.retries);
                g_rep.req.store(true, std::memory_order_release);
            } else {
                const DescRebuildFailReason reason =
                    (ok && mutatedSinceStart) ? DescRebuildFailReason::StaleRejected : info.failReason;
                const char* msg = descRepairFailMsgFor(reason);
                g_rep.retries = 0;
                g_rep.failMsg.store(msg, std::memory_order_release);
                g_rep.state.store(static_cast<int>(DescRepairStatus::Failed), std::memory_order_release);
                logf("DESC 检索索引修复失败（reason=%d）：%s", static_cast<int>(reason), msg);
            }
        }
        return;
    }

    if (!g_rep.req.load(std::memory_order_acquire) || busy()) return;
    g_rep.req.store(false, std::memory_order_release);
    if (!storeInitialized()) {
        const char* msg = "检索索引修复失败：装备库尚未完成初始化，请稍后重试 [E412]";
        g_rep.failMsg.store(msg, std::memory_order_release);
        g_rep.state.store(static_cast<int>(DescRepairStatus::Failed), std::memory_order_release);
        logf("DESC %s", msg);
        return;
    }
    const uint64_t startMutEpoch = lib::mutationEpoch();
    const auto all = lib::snapshot(nullptr);
    if (!all) {
        const char* msg = "检索索引修复失败：装备库快照暂不可用，请稍后重试 [E419]";
        g_rep.failMsg.store(msg, std::memory_order_release);
        g_rep.state.store(static_cast<int>(DescRepairStatus::Failed), std::memory_order_release);
        logf("DESC %s", msg);
        return;
    }
    g_rep.startMutationEpoch = startMutEpoch;
    logf("DESC 开始修复本地检索索引（%zu 件，优先保留健康属性，不改动装备主档）", all->size());
    if (descRebuildStartAsync(all, "", true)) {
        g_rep.running = true;
        return;
    }
    const auto started = PerfClock::now();
    DescRebuildInfo info;
    const bool ok = descRebuild(*all, "", true, &info);
    const bool mutatedSinceStart = (lib::mutationEpoch() != g_rep.startMutationEpoch);
    if (ok && !mutatedSinceStart) {
        applyDescRepairSuccess(info);
        logf("DESC 检索索引同步修复完成（%zu 件，全量保留详情=%d，%.3f ms）",
             all->size(), info.allDetailsPresent ? 1 : 0, perfMs(PerfClock::now() - started));
    } else {
        const DescRebuildFailReason reason =
            (ok && mutatedSinceStart) ? DescRebuildFailReason::StaleRejected : info.failReason;
        const char* msg = descRepairFailMsgFor(reason);
        g_rep.failMsg.store(msg, std::memory_order_release);
        g_rep.state.store(static_cast<int>(DescRepairStatus::Failed), std::memory_order_release);
        logf("DESC 检索索引同步修复失败（reason=%d）：%s", static_cast<int>(reason), msg);
    }
}

void resetForTest() {
    desc_refresh_detail::g_ref.reset();
    desc_refresh_detail::g_rep.reset();
}

}  // namespace desc_refresh

bool refreshBusy() { return desc_refresh::busy(); }

}  // namespace gdia
