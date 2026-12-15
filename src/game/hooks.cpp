// 游戏钩子：AddItem 两个重载、每帧 Update、仓库开关、输入过滤、暂停/音频、安装。
// 钩子里只做“最短路径”：判定 + 转交 bridge/app，不在钩子里写业务。
#include <windows.h>

#include <cstdio>
#include <cstring>

#include "app/frame.h"
#include "MinHook.h"
#include "core/library.h"
#include <atomic>

#include "game/api.h"
#include "game/bridge.h"
#include "game/filter_runtime.h"
#include "game/hook_plan.h"
#include "game/hooks.h"
#include "game/symbols.h"
#include "gdia.h"

namespace gdia {
// 跳板：MinHook 填，钩子里调原函数
static AddItemFn o_addItem = nullptr;
static AddItemDropFn o_addItemDrop = nullptr;
static UpdateFn o_update = nullptr;
static SetTransferOpenFn o_setTransferOpen = nullptr;
static void (*o_executePickup)(void*) = nullptr;
static void (*o_removeWorldEntity)(void*, void*, bool) = nullptr;
static bool (*o_giveItemToPlayer)(void*, uint32_t, bool) = nullptr;
static PassLootFilterFn o_passLootFilter = nullptr;
static ItemVoidFn o_createBeamLoop = nullptr;
static ItemVoidFn o_createBeamEnd = nullptr;
static ToggleLootBeamFn o_toggleLootBeam = nullptr;
static AppendDetailMapFn o_appendDetailMapData = nullptr;
static ItemVoidFn o_playDropSound = nullptr;
static OnPickupFn o_onPickup = nullptr;
static std::atomic<bool> g_groundPickupAvailable{false};

struct GroundPickupContext {
    void* player = nullptr;
    void* item = nullptr;
    uint32_t itemId = 0;
    bool delivered = false;
};
static thread_local GroundPickupContext* g_groundPickup = nullptr;

bool groundPickupAvailable() { return g_groundPickupAvailable.load(); }

static void hkExecutePickup(void* command) {
    GroundPickupContext pickup;
    auto* previous = g_groundPickup;
    if (!previous && canObserveGroundPickup()) pickup.player = game::api().getMainPlayer(g_engine);
    g_groundPickup = pickup.player ? &pickup : nullptr;
    o_executePickup(command);
    g_groundPickup = previous;
    if (pickup.delivered) tryCaptureGroundPickup(pickup.player, pickup.item, pickup.itemId);
}

static void hkRemoveWorldEntity(void* world, void* entity, bool updateSections) {
    // 原版拾取只有在物品位于世界中时才会调用这一步，记录同一件物品的 ID。
    if (g_groundPickup && entity && game::api().isInWorld(entity) && game::isEquipment(entity)) {
        g_groundPickup->item = entity;
        g_groundPickup->itemId = game::api().getObjectId(entity);
        g_groundPickup->delivered = false;
    }
    o_removeWorldEntity(world, entity, updateSections);
}

static bool hkGiveItemToPlayer(void* controller, uint32_t itemId, bool flag) {
    const bool given = o_giveItemToPlayer(controller, itemId, flag);
    if (given && g_groundPickup && itemId && g_groundPickup->itemId == itemId)
        g_groundPickup->delivered = true;
    return given;
}

void updatePauseState();   // 实现在本文件末尾

bool callOriginalAddItem(void* sack, const void* pos, void* item, bool skipSound) {
    return o_addItem(sack, pos, item, skipSound);
}

static bool hkAddItem(void* sack, const void* pos, void* item, bool skipSound) {
    if (tryCapture(sack, item)) return true;
    return o_addItem(sack, pos, item, skipSound);
}

// 另一个重载：AddItem(Item*, bool findPosition, bool skipSound) —— 拖放/未指定坐标时走这里
static bool hkAddItemDrop(void* sack, void* item, bool findPosition, bool skipSound) {
    if (tryCapture(sack, item)) return true;
    return o_addItemDrop(sack, item, findPosition, skipSound);
}

static void hkUpdate(void* engine, int unk) {
    app::onGameFrame(engine);
    o_update(engine, unk);
}

static void hkSetTransferOpen(void* engine, bool open) {
    // 状态以每帧的 IsTransferOpen() 查询为准，这里只在变化时留一条日志便于排查。
    // 游戏每帧都会调一次，逐条打印会把日志刷爆（手动测试时根本看不到别的行）。
    static bool last = false;
    if (open != last) {
        last = open;
        logf("SetTransferOpen(%s)", open ? "true" : "false");
    }
    o_setTransferOpen(engine, open);
}

// ---- 装备过滤钩子（最短路径转交 filter_runtime）
static bool hkPassLootFilter(const void* item, int ignoreMode) {
    return filter_rt::onPassLootFilter(item, ignoreMode, o_passLootFilter);
}
static void hkCreateBeamLoop(void* item) { filter_rt::onCreateBeamLoop(item, o_createBeamLoop); }
static void hkCreateBeamEnd(void* item) { filter_rt::onCreateBeamEnd(item, o_createBeamEnd); }
static void hkToggleLootBeam(void* item, bool show) { filter_rt::onToggleLootBeam(item, show, o_toggleLootBeam); }
static void hkAppendDetailMapData(void* item, void* outVec) {
    filter_rt::onAppendDetailMapData(item, outVec, o_appendDetailMapData);
}
static void hkPlayDropSound(void* item) { filter_rt::onPlayDropSound(item, o_playDropSound); }
static void hkOnPickup(void* item, void* character) { filter_rt::onPickup(item, character, o_onPickup); }

// 游戏通过轮询 GetAsyncKeyState 读鼠标按键（exe 和 Game.dll 都导入），
// 所以在窗口过程里吞消息不够，必须把轮询结果也改成"没按"。
static GetAsyncKeyStateFn o_getAsyncKeyState = nullptr;
// 游戏的消息泵（Engine.dll 导入 PeekMessageA）直接从队列取消息，不走窗口过程。
// 所以在队列层过滤：面板上的鼠标消息从队列里吃掉，再手动喂给 ImGui。
static PeekMessageAFn o_peekMessageA = nullptr;

static SHORT WINAPI hkGetAsyncKeyState(int vk) {
    // 面板开着时 ESC 不让游戏看到（否则它会自己切暂停/弹菜单）。
    // 仅在真正按下上升沿且未接管 PeekMessageA 时作为兜底触发分层 ESC，避免背景轮询误关面板。
    if (g_panelVisible && vk == VK_ESCAPE) {
        static bool prevEscDown = false;
        const bool down = o_getAsyncKeyState ? ((o_getAsyncKeyState(vk) & 0x8000) != 0) : false;
        if (down && !prevEscDown && !o_peekMessageA) {
            InterlockedExchange(&g_requestEscape, 1);
        }
        prevEscDown = down;
        return 0;
    }
    if (g_panelBlockInput) {
        switch (vk) {
            case VK_LBUTTON:
            case VK_RBUTTON:
            case VK_MBUTTON:
            case VK_XBUTTON1:
            case VK_XBUTTON2:
                return 0;   // 面板上的点击不传给游戏
            default:
                break;
        }
    }
    return o_getAsyncKeyState(vk);
}

static bool isMouseMessage(UINT m) { return m >= WM_MOUSEFIRST && m <= WM_MOUSELAST; }

// 输入法正在组合（拼音阶段）。组合期间不要再代翻译，否则拼音按键会被额外转成拉丁字符，
// 和最终提交的汉字一起进输入框（这就是"偶发乱码/多出几个字母"的来源）。
// 带 10 秒超时：万一 WM_IME_ENDCOMPOSITION 没送到，也不会永久卡死键盘输入。
uint64_t g_imeComposeUntil = 0;
bool imeComposing() {
    return g_imeComposeUntil && GetTickCount64() < g_imeComposeUntil;
}


static BOOL WINAPI hkPeekMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove) {
    for (int guard = 0; guard < 256; ++guard) {
        const BOOL got = o_peekMessageA(msg, hwnd, min, max, remove);
        if (!got) return got;
        if (!msg) return got;
        if (!(remove & PM_REMOVE)) return got;

        // 跟踪 IME 组合态（不吞消息，留给 wndProc 里的 ime::handleMessage 读取候选词）
        if (g_panelVisible) {
            if (msg->message == WM_IME_STARTCOMPOSITION) g_imeComposeUntil = GetTickCount64() + 10000;
            else if (msg->message == WM_IME_ENDCOMPOSITION) g_imeComposeUntil = 0;
        }

        // 面板开着时截获 ESC（窗口模式下即使鼠标在面板外也不让游戏弹菜单），交给 UI 按层消费
        if (g_panelVisible &&
            (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN || msg->message == WM_KEYUP ||
             msg->message == WM_SYSKEYUP) &&
            msg->wParam == VK_ESCAPE) {
            const bool isDown = (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN);
            const bool isRepeat = (msg->lParam & 0x40000000) != 0;
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            if (isDown && !isRepeat) {
                InterlockedExchange(&g_requestEscape, 1);
            }
            continue;
        }

        // 键盘拦截与鼠标拦截解耦：窗口模式下只要面板聚焦输入框/弹窗或鼠标在面板内，就吃掉键盘消息不漏给游戏
        const bool blockKeyboard = g_panelVisible && (g_panelBlockInput || g_panelBlockKeyboard);
        if (blockKeyboard &&
            (msg->message == WM_CHAR || msg->message == WM_IME_CHAR /*0x0286*/ ||
             msg->message == WM_KEYDOWN || msg->message == WM_KEYUP || msg->message == WM_SYSKEYDOWN ||
             msg->message == WM_SYSKEYUP)) {
            // 游戏的消息泵不做 TranslateMessage，WM_KEYDOWN 不会变成 WM_CHAR，
            // 面板里就打不出字。这里自己补一次翻译，产生的 WM_CHAR 会在下一轮被我们捞到。
            if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) TranslateMessage(msg);
            // feedMessage 内部对 WM_CHAR 与 WM_IME_CHAR 走同一字符通道，禁止重复投递
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            continue;
        }
        if (!g_panelBlockInput || !isMouseMessage(msg->message)) return got;

        // 面板区域的鼠标消息：喂给 ImGui，然后继续取（等于丢弃）
        overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
        static int swallowed = 0;
        if ((++swallowed % 20) == 1) logf("PeekMessage 已吞掉面板鼠标消息 %d 条（msg=0x%04X）", swallowed, msg->message);
    }
    return o_peekMessageA(msg, hwnd, min, max, remove);
}

// 引擎自己的 DirectInput.dll 和 Widget.dll 走的是 GetCursorPos / GetKeyState / GetKeyboardState，
// 不是 GetAsyncKeyState。这三个必须一起封，否则"位置+按下"会从它们漏给游戏。
// ---- 面板打开时暂停游戏时间（和 ESC 菜单同一个机制：世界停住、不会自动存档）
// 函数地址在 kSymbols 里统一解析，这里只留状态
static bool g_pausedByUs = false;

// ---- 音频：SoundManager 是成员函数，先钩每帧调用的 Update 拿到实例
static SoundUpdateFn o_soundUpdate = nullptr;
static SoundPauseFn o_soundUnPause = nullptr;   // UnPause 的跳板
static void* g_soundManager = nullptr;
static bool g_audioPausedByUs = false;

static void hkSoundUpdate(void* self, int a, const void* frustum) {
    g_soundManager = self;   // 每帧刷新，保持有效
    o_soundUpdate(self, a, frustum);
}

static void hkSoundUnPause(void* self) {
    if (g_wantPause) {
        static unsigned n = 0;
        if ((++n % 20) == 1) logf("拦下 SoundManager::UnPause（面板打开中，累计 %u 次）", n);
        return;
    }
    if (o_soundUnPause) o_soundUnPause(self);
}

static void applyAudioPause(bool pause) {
    if (!g_soundManager) return;
    if (pause) {
        if (!g_audioPausedByUs && game::api().soundPause) {
            game::api().soundPause(g_soundManager);
            g_audioPausedByUs = true;
            logf("面板打开 → 已暂停音频");
        }
    } else {
        if (g_audioPausedByUs) {
            if (o_soundUnPause)
                o_soundUnPause(g_soundManager);
            else if (game::api().soundUnPause)
                game::api().soundUnPause(g_soundManager);
            g_audioPausedByUs = false;
            logf("面板关闭 → 恢复音频");
        }
    }
}

// 面板打开期间，任何来源（切出切回、菜单、其它逻辑）对 UnpauseGameTime 的调用都吞掉
static UnpauseGameTimeFn o_unpauseGameTime = nullptr;
static void hkUnpauseGameTime();

void updatePauseState() {
    if (!game::api().pauseGameTime || !game::api().unpauseGameTime) return;

    // 防抖：目标状态稳定 600ms 才执行，避免加载/切场景时反复暂停恢复
    static long pendingWant = -1;
    static uint64_t pendingSince = 0;
    const long target = (g_wantPause != 0) ? 1 : 0;
    const uint64_t now = GetTickCount64();
    if (target != pendingWant) {
        pendingWant = target;
        pendingSince = now;
        return;
    }
    if (now - pendingSince < 600) return;

    const bool want = (target != 0);

    if (want) {
        if (game::api().getMainPlayer && g_engine && !game::api().getMainPlayer(g_engine)) return;  // 没世界不碰
        if (game::api().isGameTimePaused && game::api().isGameTimePaused()) return;                // 已经暂停
        // 面板开着但世界没暂停 —— 不管是被谁恢复的，一律重新暂停（自愈）
        game::api().pauseGameTime();
        applyAudioPause(true);
        if (!g_pausedByUs) {
            g_pausedByUs = true;
            logf("面板打开 → 已暂停游戏时间（角色停止、不会自动存档）");
        } else {
            logf("检测到世界时间被恢复 → 重新暂停（面板仍打开）");
        }
    } else if (g_pausedByUs) {
        // 只有"是我们暂停的"才由我们恢复；且直接调原始函数，绕过下面的拦截钩子
        if (o_unpauseGameTime)
            o_unpauseGameTime();
        else
            game::api().unpauseGameTime();
        g_pausedByUs = false;
        applyAudioPause(false);
        logf("面板关闭 → 恢复游戏时间");
    }
}

static void hkUnpauseGameTime() {
    if (g_wantPause) {
        static unsigned swallowed = 0;
        if ((++swallowed % 20) == 1)
            logf("拦下 UnpauseGameTime（面板打开中，累计 %u 次）", swallowed);
        return;
    }
    if (o_unpauseGameTime) o_unpauseGameTime();
}
static int mhInitAdapter() { return static_cast<int>(MH_Initialize()); }
static int mhUninitAdapter() { return static_cast<int>(MH_Uninitialize()); }
static int mhCreateAdapter(void* target, void* detour, void** orig) {
    return static_cast<int>(MH_CreateHook(target, detour, orig));
}
static int mhEnableAdapter(void* target) { return static_cast<int>(MH_EnableHook(target)); }
static int mhDisableAdapter(void* target) { return static_cast<int>(MH_DisableHook(target)); }
static int mhRemoveAdapter(void* target) { return static_cast<int>(MH_RemoveHook(target)); }

bool installHooks() {
    // 函数地址已经由 resolveSymbols() 按 kSymbols 填好，这里只负责装钩子
    logf("暂停接口: pause=%p unpause=%p isPaused=%p", (void*)game::api().pauseGameTime,
         (void*)game::api().unpauseGameTime, (void*)game::api().isGameTimePaused);
    logf("音频接口: update=%p pause=%p unpause=%p", game::api().soundUpdate, (void*)game::api().soundPause,
         (void*)game::api().soundUnPause);
    if (!game::api().pauseGameTime) logf("WARN 找不到 Engine.dll，暂停功能不可用");

    if (!GetModuleHandleA("Game.dll")) return false;
    const auto& a = game::api();
    if (!a.addItem || !a.addItemDrop || !a.update) {
        logf("FATAL 必需钩子目标为空（AddItem=%p AddItemDrop=%p Update=%p）",
             (void*)a.addItem, (void*)a.addItemDrop, (void*)a.update);
        return false;
    }

    game::HookSpec requiredHooks[3] = {
        {"AddItem", (void*)a.addItem, (void*)hkAddItem, (void**)&o_addItem},
        {"AddItemDrop", (void*)a.addItemDrop, (void*)hkAddItemDrop, (void**)&o_addItemDrop},
        {"Update", (void*)a.update, (void*)hkUpdate, (void**)&o_update},
    };
    const bool filterReady = game::lootFilterSymbolsReady();
    if (!filterReady) logf("装备过滤钩子不可用：原版过滤接口不完整（已自动降级）");
    game::HookSpec optionalHooks[6] = {
        {"UnpauseGameTime", (void*)a.unpauseGameTime, (void*)hkUnpauseGameTime, (void**)&o_unpauseGameTime},
        {"SoundManager::Update", a.soundUpdate, (void*)hkSoundUpdate, (void**)&o_soundUpdate},
        {"SoundManager::UnPause", (void*)a.soundUnPause, (void*)hkSoundUnPause, (void**)&o_soundUnPause},
        {"SetTransferOpen", (void*)a.setTransferOpen, (void*)hkSetTransferOpen, (void**)&o_setTransferOpen},
        {"PeekMessageA", (void*)a.peekMessageA, (void*)hkPeekMessageA, (void**)&o_peekMessageA},
        {"GetAsyncKeyState", (void*)a.getAsyncKeyState, (void*)hkGetAsyncKeyState, (void**)&o_getAsyncKeyState},
    };
    game::HookSpec filterHooks[7] = {
        {"Item::PassLootFilter", filterReady ? (void*)a.passLootFilter : nullptr, (void*)hkPassLootFilter, (void**)&o_passLootFilter},
        {"Item::CreateBeamLoop", filterReady ? (void*)a.createBeamLoop : nullptr, (void*)hkCreateBeamLoop, (void**)&o_createBeamLoop},
        {"Item::CreateBeamEnd", filterReady ? (void*)a.createBeamEnd : nullptr, (void*)hkCreateBeamEnd, (void**)&o_createBeamEnd},
        {"Item::ToggleLootBeam", filterReady ? (void*)a.toggleLootBeam : nullptr, (void*)hkToggleLootBeam, (void**)&o_toggleLootBeam},
        {"Item::AppendDetailMapData", filterReady ? (void*)a.appendDetailMapData : nullptr, (void*)hkAppendDetailMapData, (void**)&o_appendDetailMapData},
        {"Item::PlayDropSound", filterReady ? (void*)a.playDropSound : nullptr, (void*)hkPlayDropSound, (void**)&o_playDropSound},
        {"Item::OnPickup", filterReady ? (void*)a.onPickup : nullptr, (void*)hkOnPickup, (void**)&o_onPickup},
    };
    const bool pickupReady = game::groundPickupSymbolsReady();
    if (!pickupReady) logf("地面拾取转存不可用：原版接口不完整");
    game::HookSpec pickupHooks[3] = {
        {"CharPickUpConfigCmd::Execute", pickupReady ? (void*)a.executePickup : nullptr, (void*)hkExecutePickup,
         (void**)&o_executePickup},
        {"World::RemoveEntity", pickupReady ? (void*)a.removeWorldEntity : nullptr, (void*)hkRemoveWorldEntity,
         (void**)&o_removeWorldEntity},
        {"ControllerPlayer::GiveItemToPlayer", pickupReady ? (void*)a.giveItemToPlayer : nullptr,
         (void*)hkGiveItemToPlayer, (void**)&o_giveItemToPlayer},
    };

    const game::HookOps ops = {
        mhInitAdapter,
        mhUninitAdapter,
        mhCreateAdapter,
        mhEnableAdapter,
        mhDisableAdapter,
        mhRemoveAdapter,
        MH_ALL_HOOKS,
        static_cast<int>(MH_OK),
        static_cast<int>(MH_ERROR_ENABLED),
    };

    const game::HookInstallReport r =
        game::runHookInstallPlan(ops, requiredHooks, 3, optionalHooks, 6,
                                 pickupHooks, pickupReady ? 3 : 0,
                                 filterHooks, filterReady ? 7 : 0);

    if (!r.initialized) {
        logf("FATAL MinHook 初始化失败");
        return false;
    }
    if (!r.requiredOk) {
        g_groundPickupAvailable.store(false);
        filter_rt::setHooksActive(false);
        logf("FATAL 必需钩子安装或启用失败（batch=%d），已全量回滚（rolledBack=%d）",
             r.batchEnableStatus, r.rolledBack ? 1 : 0);
        return false;
    }
    if (!r.batchEnableOk) {
        logf("WARN MH_EnableHook(MH_ALL_HOOKS)=%d，已通过逐个启用恢复必需钩子（兼容 MH_ERROR_ENABLED）",
             r.batchEnableStatus);
    }

    const bool filterHooksOk = r.atomicGroup2Enabled;
    filter_rt::setHooksActive(filterHooksOk);
    if (filterHooksOk) {
        logf("装备过滤钩子已就绪（7/7 原子启用：PassLootFilter/Beam/Minimap/Sound/Pickup）");
    } else if (filterReady) {
        logf("WARN 装备过滤钩子原子组启用失败并已撤销，过滤功能已降级");
    }

    if (optionalHooks[0].enabled) logf("已挂钩 UnpauseGameTime（面板打开期间禁止恢复世界时间）");
    else if (a.unpauseGameTime) logf("WARN UnpauseGameTime 挂钩失败");
    if (optionalHooks[1].enabled) logf("已挂钩 SoundManager::Update（用于取音频实例）");
    if (optionalHooks[2].enabled) logf("已挂钩 SoundManager::UnPause（面板打开期间禁止恢复音频）");
    if (optionalHooks[4].enabled) logf("已挂钩 PeekMessageA（队列层拦截面板鼠标消息）");
    else logf("WARN PeekMessageA 挂钩失败");
    if (optionalHooks[5].enabled) logf("已挂钩 GetAsyncKeyState（面板挡住时屏蔽鼠标按键）");
    else logf("WARN GetAsyncKeyState 挂钩失败");

    g_groundPickupAvailable.store(r.atomicGroupEnabled);
    if (r.atomicGroupEnabled) logf("地面拾取转存钩子已就绪（默认关闭）");
    else if (pickupReady) logf("地面拾取转存不可用：原子钩子组挂钩失败并已撤销");

    logf("必需钩子已启用：AddItem=%d AddItemDrop=%d Update=%d SetTransferOpen=%d",
         requiredHooks[0].enabled ? 1 : 0, requiredHooks[1].enabled ? 1 : 0,
         requiredHooks[2].enabled ? 1 : 0, optionalHooks[3].enabled ? 1 : 0);
    return true;
}


}  // namespace gdia
