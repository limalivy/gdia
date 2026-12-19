// 游戏线程的每帧管线。钩子（game/hooks.cpp）只负责转交，顺序都在这里。
#include "app/frame.h"

#include <windows.h>

#include "core/library.h"
#include "game/bridge.h"
#include "game/filter_runtime.h"
#include "game/hooks.h"
#include "game/ports/world_port.h"
#include "gdia.h"

namespace gdia {
namespace app {
namespace {

bool g_updateLogged = false;

}  // namespace

void onGameFrame(void* engine) {
    if (!g_engine) {
        if (!engine) return;
        InterlockedExchange(&g_updateTid, static_cast<LONG>(GetCurrentThreadId()));
        g_engine = engine;
        logf("GameEngine = %p", engine);
        const GameCloudState cloudState = game::ports::queryCloudStorage(engine);
        initStore(cloudState);
        syncRuntimeLanguage();
    }
    if (!g_updateLogged) {
        g_updateLogged = true;
        logf("Update 钩子生效（engine=%p 仓库页数=%zu 线程=%ld）", engine, sackCount(), (long)g_updateTid);
    }

    // 仓库是否打开：用游戏自己的查询（权威），每帧刷新
    bool stashKnown = false;
    const bool stashOpen = game::ports::isTransferOpen(engine, &stashKnown);
    if (stashKnown) {
        const long open = stashOpen ? 1 : 0;
        if (open != g_stashOpen) {
            g_stashOpen = open;
            logf("共享仓库%s → 面板%s", open ? "已打开" : "已关闭", open ? "不可用" : "可用");
        }
    }

    // 世界是否已加载（选人/主菜单为 0）——面板只在世界里可用。
    // 加载过程中 GetMainPlayer 会短暂非空，必须防抖，否则会在加载中途暂停、把加载卡住。
    void* player = game::ports::mainPlayer(engine);
    const int mode = game::ports::currentMode(engine);
    if (player && mode >= 0) {
        const long hc = (mode == 1) ? 1 : 0;
        if (hc != g_hardcore) {
            g_hardcore = hc;
            logf("模式：%s（专家模式的仓库与库存和普通分开）", hc ? "专家" : "普通");
        }
    }
    static int aliveFrames = 0;
    static int deadFrames = 0;
    if (player) {
        if (aliveFrames < 1000) aliveFrames++;
        deadFrames = 0;
    } else {
        if (deadFrames < 1000) deadFrames++;
        aliveFrames = 0;
    }
    long alive = g_worldAlive;
    if (!alive && aliveFrames >= 30) alive = 1;        // 连续 30 帧（约 0.5s）
    else if (alive && deadFrames >= 30) alive = 0;
    if (alive != g_worldAlive) {
        g_worldAlive = alive;
        logf("世界%s → 面板%s", alive ? "已加载" : "已退出", alive ? "可用" : "不可用（自动收起）");
    }

    static int frame = 0;
    ++frame;
    if ((frame % 120) == 0) {
        syncRuntimeLanguage();
        syncActiveModResources();
    }
    if ((frame % 1800) == 0)
        logf("tick frame=%d sacks=%zu captured=%ld pending=%zu", frame, sackCount(), g_captured,
             pendingInsertCount());
    runAutoRequest();
    updatePauseState();
    runRefreshTest(g_worldAlive != 0);
    pollDataStamp();
    startRefresh();
    stepRefresh();
    filter_rt::tick(engine);
    runIconProbe();
    processCloudModeSync();
    processStoreConflictResolution();
    processGroundPickupRecovery();
    processDelete();
    processInserts();
    processStoreCheckpoint();
}

}  // namespace app
}  // namespace gdia
