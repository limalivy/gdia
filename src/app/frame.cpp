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

struct FrameLoopState {
    bool updateLogged = false;
    int aliveFrames = 0;
    int deadFrames = 0;
    int frame = 0;
    bool selfTestAttemptedOnce = false;
    std::string selfTestAttemptedMod;

    void reset() {
        updateLogged = false;
        aliveFrames = 0;
        deadFrames = 0;
        frame = 0;
        selfTestAttemptedOnce = false;
        selfTestAttemptedMod.clear();
    }
};

FrameLoopState g_frameLoop;

void runStartupSelfTestIfNeeded(void* engine) {
    if (!engine || !runtime::worldAlive()) return;
    if (game::ports::abiReadOnlyLock()) return;
    if (!world_resources::gameDataLoaded() || !game::ports::mainPlayer(engine)) return;
    const std::string curMod = world_resources::activeMod();
    if (g_frameLoop.selfTestAttemptedOnce && g_frameLoop.selfTestAttemptedMod == curMod) return;

    const auto res = game::ports::runStartupSelfTest(engine);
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
    const auto totalStarted = PerfClock::now();
    logPerfMem("initStore.begin", 0.0);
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
    logPerfMem("initStore.total", perfMs(PerfClock::now() - totalStarted));
}

}  // namespace

void onGameFrame(void* engine) {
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

    ++g_frameLoop.frame;
    if (worldJustEntered || (g_frameLoop.frame % 120) == 0) {
        world_resources::syncActiveMod();
    }
    if ((g_frameLoop.frame % 1800) == 0)
        logf("tick frame=%d sacks=%zu captured=%ld pending=%zu", g_frameLoop.frame, item_transfer::sackCount(),
             runtime::capturedCount(), lib::pendingCount());

    if (runtime::storeInitialized()) {
        runStartupSelfTestIfNeeded(engine);
    }
    // P0/P1 高优先级操作（取回、删除、云切换、恢复）不再被 P3 缓存刷新/索引修复阻塞；
    // 只有低优先级的指纹轮询与空闲切代主动避让维护任务。
    const bool busy = desc_refresh::maintenanceBusy();
    vault::pollDataStamp(busy, GetTickCount64());
    if (vault::storeRecoveryUiState().pending) desc_refresh::cancelIfRunning("存档恢复操作");
    if (vault::deleteStatus() == DeleteStatus::Pending) desc_refresh::cancelIfRunning("删除装备");
    vault::processCloudModeSync(false);
    vault::processStoreRecovery(false);
    vault::processDelete(false);
    item_transfer::processInserts(false, GetTickCount64());
    desc_refresh::startRefresh();
    desc_refresh::stepRefresh();
    desc_refresh::processDescRepair();
    vault::processStoreCheckpoint(desc_refresh::maintenanceBusy());
}

void resetFrameLoopForTest() {
    g_frameLoop.reset();
}

}  // namespace app
}  // namespace gdia
