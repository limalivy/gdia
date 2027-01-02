// 游戏线程的每帧管线与首次进帧装配：钩子（game/hooks.cpp）只负责转交，顺序全收口在这里。
#include "app/frame.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string>

#include "core/library.h"
#include "core/runtime_state.h"
#include "game/desc_refresh.h"
#include "game/item_transfer.h"
#include "game/loot_filter_service.h"
#include "game/ports/abi_guard.h"
#include "game/ports/abi_self_test.h"
#include "game/ports/world_port.h"
#include "game/vault_session.h"
#include "game/world_resources.h"
#include "ui/present.h"
#include "platform/log.h"
#include "platform/user_prefs.h"
#include "platform/win_utf8.h"

namespace gdia {
namespace app {
namespace {

#if GDIB_DEBUG_TRACE
struct FramePerfWindow {
    uint32_t frames = 0;
    uint32_t slow4 = 0;
    uint32_t slow16 = 0;
    double sumMs = 0.0;
    double maxMs = 0.0;
    double maxPortsMs = 0.0;
    double maxModMs = 0.0;
    double maxVaultMs = 0.0;
    double maxInsertsMs = 0.0;
    double maxRefreshMs = 0.0;
    double maxCkptMs = 0.0;
    uint64_t lastSpikeLogMs = 0;

    void reset() {
        frames = 0;
        slow4 = 0;
        slow16 = 0;
        sumMs = 0.0;
        maxMs = 0.0;
        maxPortsMs = 0.0;
        maxModMs = 0.0;
        maxVaultMs = 0.0;
        maxInsertsMs = 0.0;
        maxRefreshMs = 0.0;
        maxCkptMs = 0.0;
    }
};
#endif

struct FrameLoopState {
    bool updateLogged = false;
    int aliveFrames = 0;
    int deadFrames = 0;
    int frame = 0;
    bool selfTestAttemptedOnce = false;
    std::string selfTestAttemptedMod;
#if GDIB_DEBUG_TRACE
    FramePerfWindow perf;
#endif

    void reset() {
        updateLogged = false;
        aliveFrames = 0;
        deadFrames = 0;
        frame = 0;
        selfTestAttemptedOnce = false;
        selfTestAttemptedMod.clear();
#if GDIB_DEBUG_TRACE
        perf.reset();
        perf.lastSpikeLogMs = 0;
#endif
    }
};

FrameLoopState g_frameLoop;

void runStartupSelfTestIfNeeded(void* engine) {
    if (!engine || !runtime::worldAlive()) return;
    if (game::ports::abiReadOnlyLock()) return;
    if (!world_resources::gameDataLoaded() || !game::ports::mainPlayer(engine)) return;
    const std::string curMod = world_resources::activeMod();
    if (g_frameLoop.selfTestAttemptedOnce && g_frameLoop.selfTestAttemptedMod == curMod) return;

#if GDIB_DEBUG_TRACE
    const auto tSelf = PerfClock::now();
#endif
    const auto res = game::ports::runStartupSelfTest(engine);
#if GDIB_DEBUG_TRACE
    const double selfMs = perfMs(PerfClock::now() - tSelf);
    const char* lockCode = game::ports::abiLockCode();
    const char* dtCode = game::ports::displayTextDegradeCode();
    GDIB_DBG_LOG("SELFTEST 完成 mod=%s ok=%d skipped=%d abiLock=%s dtDegrade=%s 用时=%.3fms",
                 curMod.empty() ? "(原版)" : curMod.c_str(), res.ok ? 1 : 0, res.skipped ? 1 : 0,
                 lockCode ? lockCode : "none", dtCode ? dtCode : "none", selfMs);
#endif
    if (res.ok || res.skipped) {
        g_frameLoop.selfTestAttemptedOnce = true;
        g_frameLoop.selfTestAttemptedMod = curMod;
        if (res.skipped) {
            logf("WARN SELFTEST 当前世界/Mod 缺少对象托管能力或自检样本，已跳过本轮自检（mod=%s）",
                 curMod.empty() ? "(原版)" : curMod.c_str());
        }
    }
}

void initStartupServices(GameCloudState gameCloudState) {
    GDIB_TRACE_SCOPE("INIT", "initStartupServices");
#if GDIB_DEBUG_TRACE
    const auto totalStarted = PerfClock::now();
    GDIB_PERF_MEM("initStore.begin", 0.0);
#endif
    const std::string local = platform::win_utf8::readEnvUtf8(L"LOCALAPPDATA");
    if (local.empty()) {
        logf("FATAL 取不到 LOCALAPPDATA [E201]");
        vault::markOpenEnvFailed();
        return;
    }
    const std::string rootDir = local + "\\GDIB";
    platform::win_utf8::ensureDirUtf8(rootDir);

    const std::string activeMod = world_resources::initForStartup();
    vault::setVaultChangedHandler(desc_refresh::onVaultChanged);
    vault::openVault(rootDir, gameCloudState, activeMod);
    runtime::setCaptureReady(runtime::storeInitialized());

    platform::user_prefs::init(rootDir);
    loot_filter_service::initFromPrefs();
#if GDIB_DEBUG_TRACE
    GDIB_PERF_MEM("initStore.total", perfMs(PerfClock::now() - totalStarted));
#endif
}

}  // namespace

void onGameFrame(void* engine) {
#if GDIB_DEBUG_TRACE
    const auto frameT0 = PerfClock::now();
#endif
    if (!runtime::gameEngine()) {
        if (!engine) return;
        const DWORD tid = GetCurrentThreadId();
        runtime::setMainThreadId(static_cast<uint32_t>(tid));
        logSetMainThreadId(static_cast<unsigned long>(tid));
        runtime::setGameEngine(engine);
        logf("GameEngine = %p", engine);
        const GameCloudState cloudState = game::ports::queryCloudStorage(engine);
        initStartupServices(cloudState);
    }
    if (!g_frameLoop.updateLogged) {
        g_frameLoop.updateLogged = true;
        logf("Update 钩子生效（engine=%p 仓库页数=%zu 线程=%lu）", engine, item_transfer::sackCount(),
             static_cast<unsigned long>(runtime::mainThreadId()));
    }

    // 仓库是否打开：用游戏自己的查询（权威），每帧刷新
    bool stashKnown = false;
    const bool stashOpen = game::ports::isTransferOpen(engine, &stashKnown);
    if (stashKnown && stashOpen != runtime::stashOpen()) {
        runtime::setStashOpen(stashOpen);
        logf("共享仓库%s → 面板%s", stashOpen ? "已打开" : "已关闭", stashOpen ? "不可用" : "可用");
    }

    // 世界是否已加载（选人/主菜单为 false）——面板只在世界里可用。
    void* player = game::ports::mainPlayer(engine);
    const int mode = game::ports::currentMode(engine);
    if (player && mode >= 0) {
        const bool hc = (mode == 1);
        if (hc != runtime::hardcore()) {
            runtime::setHardcore(hc);
            logf("模式：%s（专家模式的仓库与库存和普通分开）", hc ? "专家" : "普通");
        }
    }
    if (player) {
        if (g_frameLoop.aliveFrames < 1000) g_frameLoop.aliveFrames++;
        g_frameLoop.deadFrames = 0;
    } else {
        if (g_frameLoop.deadFrames < 1000) g_frameLoop.deadFrames++;
        g_frameLoop.aliveFrames = 0;
    }
    bool alive = runtime::worldAlive();
    if (!alive && g_frameLoop.aliveFrames >= 30) alive = true;
    else if (alive && g_frameLoop.deadFrames >= 30) alive = false;
    bool worldJustEntered = false;
    if (alive != runtime::worldAlive()) {
        runtime::setWorldAlive(alive);
        worldJustEntered = alive;
        loot_filter_service::onWorldAliveChanged(alive);
        logf("世界%s → 面板%s", alive ? "已加载" : "已退出", alive ? "可用" : "不可用（自动收起）");
    }
    overlay::tickPresentWatchdog();
#if GDIB_DEBUG_TRACE
    const auto frameT1 = PerfClock::now();
#endif

    ++g_frameLoop.frame;
    if (worldJustEntered || (g_frameLoop.frame % 120) == 0) {
        world_resources::syncActiveMod();
    }
#if GDIB_DEBUG_TRACE
    const auto frameT2 = PerfClock::now();
#endif

    if (runtime::storeInitialized()) {
        runStartupSelfTestIfNeeded(engine);
    }
#if GDIB_DEBUG_TRACE
    const auto frameT3 = PerfClock::now();
#endif

    // P0/P1 高优先级操作（取回、删除、云切换、恢复）不再被 P3 缓存刷新/索引修复阻塞；
    // 只有低优先级的指纹轮询与空闲切代主动避让维护任务。
    const uint64_t nowMs = GetTickCount64();
    const bool busy = desc_refresh::maintenanceBusy();
    vault::pollDataStamp(busy, nowMs);
    if (vault::storeRecoveryUiState().pending) desc_refresh::cancelIfRunning("存档恢复操作");
    if (vault::deleteStatus() == DeleteStatus::Pending) desc_refresh::cancelIfRunning("删除装备");
    vault::processCloudModeSync(false);
    vault::processStoreRecovery(false);
    vault::processDelete(false);
#if GDIB_DEBUG_TRACE
    const auto frameT4 = PerfClock::now();
#endif

    item_transfer::processInserts(false, nowMs);
#if GDIB_DEBUG_TRACE
    const auto frameT5 = PerfClock::now();
#endif

    desc_refresh::processDescRepair();
    desc_refresh::startRefresh();
    desc_refresh::stepRefresh();
#if GDIB_DEBUG_TRACE
    const auto frameT6 = PerfClock::now();
#endif

    vault::processStoreCheckpoint(desc_refresh::maintenanceBusy());
#if GDIB_DEBUG_TRACE
    const auto frameT7 = PerfClock::now();

    const double portsMs = perfMs(frameT1 - frameT0);
    const double modMs = perfMs(frameT2 - frameT1);
    const double selfMs = perfMs(frameT3 - frameT2);
    const double vaultMs = perfMs(frameT4 - frameT3);
    const double insertsMs = perfMs(frameT5 - frameT4);
    const double refreshMs = perfMs(frameT6 - frameT5);
    const double ckptMs = perfMs(frameT7 - frameT6);
    const double totalMs = perfMs(frameT7 - frameT0);

    auto& p = g_frameLoop.perf;
    ++p.frames;
    p.sumMs += totalMs;
    if (totalMs > p.maxMs) p.maxMs = totalMs;
    if (totalMs >= 4.0) ++p.slow4;
    if (totalMs >= 16.0) ++p.slow16;
    if (portsMs > p.maxPortsMs) p.maxPortsMs = portsMs;
    if (modMs > p.maxModMs) p.maxModMs = modMs;
    if (vaultMs > p.maxVaultMs) p.maxVaultMs = vaultMs;
    if (insertsMs > p.maxInsertsMs) p.maxInsertsMs = insertsMs;
    if (refreshMs > p.maxRefreshMs) p.maxRefreshMs = refreshMs;
    if (ckptMs > p.maxCkptMs) p.maxCkptMs = ckptMs;

    if (totalMs >= 4.0 && (nowMs - p.lastSpikeLogMs) >= 500) {
        p.lastSpikeLogMs = nowMs;
        GDIB_DBG_LOG("FRAME 慢帧 frame=%d total=%.3fms (ports=%.2f mod=%.2f self=%.2f vault=%.2f ins=%.2f ref=%.2f ckpt=%.2f) world=%d stash=%d busy=%d",
                     g_frameLoop.frame, totalMs, portsMs, modMs, selfMs, vaultMs, insertsMs, refreshMs, ckptMs,
                     runtime::worldAlive() ? 1 : 0, runtime::stashOpen() ? 1 : 0,
                     desc_refresh::maintenanceBusy() ? 1 : 0);
    }

    if ((g_frameLoop.frame % 1800) == 0) {
        const double avgMs = p.frames ? (p.sumMs / p.frames) : 0.0;
        ProcessMemSample mem{};
        const bool hasMem = sampleProcessMemory(mem);
        const char* lockCode = game::ports::abiLockCode();
        const char* dtCode = game::ports::displayTextDegradeCode();
        GDIB_DBG_LOG("FRAME 汇总 frame=%d sacks=%zu items=%zu captured=%ld returned=%ld pending=%zu avg=%.3fms max=%.3fms slow4=%u slow16=%u "
                     "(maxP=%.2f maxM=%.2f maxV=%.2f maxI=%.2f maxR=%.2f maxC=%.2f) world=%d stash=%d panel=%d capReady=%d lock=%s dt=%s mem=%.1f/%.1fMiB",
                     g_frameLoop.frame, item_transfer::sackCount(), lib::count(), runtime::capturedCount(),
                     runtime::returnedCount(), lib::pendingCount(), avgMs, p.maxMs, p.slow4, p.slow16,
                     p.maxPortsMs, p.maxModMs, p.maxVaultMs, p.maxInsertsMs, p.maxRefreshMs, p.maxCkptMs,
                     runtime::worldAlive() ? 1 : 0, runtime::stashOpen() ? 1 : 0, runtime::panelVisible() ? 1 : 0,
                     runtime::captureReady() ? 1 : 0, lockCode ? lockCode : "none", dtCode ? dtCode : "none",
                     hasMem ? mem.privateMiB : -1.0, hasMem ? mem.workingSetMiB : -1.0);
        p.reset();
    }
#endif
}

void resetFrameLoopForTest() {
    g_frameLoop.reset();
}

}  // namespace app
}  // namespace gdia
