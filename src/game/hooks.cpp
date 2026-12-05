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

static bool prepareGroundPickupHooks(void* outTargets[3]) {
    if (!game::groundPickupSymbolsReady()) {
        logf("地面拾取转存不可用：原版接口不完整");
        return false;
    }
    const auto& a = game::api();
    const struct { void* target; void* detour; void** original; } hooks[3] = {
        {(void*)a.executePickup, (void*)hkExecutePickup, (void**)&o_executePickup},
        {(void*)a.removeWorldEntity, (void*)hkRemoveWorldEntity, (void**)&o_removeWorldEntity},
        {(void*)a.giveItemToPlayer, (void*)hkGiveItemToPlayer, (void**)&o_giveItemToPlayer},
    };
    size_t created = 0;
    for (size_t i = 0; i < 3; ++i) {
        if (MH_CreateHook(hooks[i].target, hooks[i].detour, hooks[i].original) != MH_OK) break;
        outTargets[i] = hooks[i].target;
        ++created;
    }
    if (created == 3) return true;
    for (size_t i = 0; i < created; ++i) MH_RemoveHook(hooks[i].target);
    logf("地面拾取转存不可用：挂钩失败");
    return false;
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

// 游戏通过轮询 GetAsyncKeyState 读鼠标按键（exe 和 Game.dll 都导入），
// 所以在窗口过程里吞消息不够，必须把轮询结果也改成"没按"。
static GetAsyncKeyStateFn o_getAsyncKeyState = nullptr;

static SHORT WINAPI hkGetAsyncKeyState(int vk) {
    // 面板开着时 ESC 也不让游戏看到（否则它会自己切暂停/弹菜单）
    if (g_panelVisible && vk == VK_ESCAPE) {
        g_requestClosePanel = 1;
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

// 游戏的消息泵（Engine.dll 导入 PeekMessageA）直接从队列取消息，不走窗口过程。
// 所以在队列层过滤：面板上的鼠标消息从队列里吃掉，再手动喂给 ImGui。
static PeekMessageAFn o_peekMessageA = nullptr;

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

        if (!g_panelBlockInput || !(remove & PM_REMOVE)) return got;
        // 面板开着时截获 ESC：请求收起面板，且不让游戏看到（避免弹出游戏菜单）
        if (g_panelVisible &&
            (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN || msg->message == WM_KEYUP ||
             msg->message == WM_SYSKEYUP) &&
            msg->wParam == VK_ESCAPE) {
            g_requestClosePanel = 1;
            continue;
        }
        // 面板开着时，键盘消息也走这里喂给 ImGui（窗口过程可能已被游戏换回，靠它收不到键盘），
        // 并且吞掉，避免在面板里打字触发游戏热键。


        if (g_panelVisible &&
            (msg->message == WM_CHAR || msg->message == WM_IME_CHAR /*0x0286*/ ||
             msg->message == WM_KEYDOWN || msg->message == WM_KEYUP || msg->message == WM_SYSKEYDOWN ||
             msg->message == WM_SYSKEYUP)) {
            // 游戏的消息泵不做 TranslateMessage，WM_KEYDOWN 不会变成 WM_CHAR，
            // 面板里就打不出字。这里自己补一次翻译，产生的 WM_CHAR 会在下一轮被我们捞到。
            if (msg->message == WM_IME_STARTCOMPOSITION) g_imeComposeUntil = GetTickCount64() + 10000;
            if (msg->message == WM_IME_ENDCOMPOSITION) g_imeComposeUntil = 0;
            // 始终翻译：输入法提交的字符要靠它变成 WM_CHAR（跳过会导致中文完全打不出来）
            if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) TranslateMessage(msg);
            if (msg->message == WM_IME_CHAR)
                overlay::feedMessage(msg->hwnd, WM_CHAR, msg->wParam, msg->lParam);
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            continue;
        }
        if (!isMouseMessage(msg->message)) return got;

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
bool installHooks() {
    // 函数地址已经由 resolveSymbols() 按 kSymbols 填好，这里只负责装钩子
    logf("暂停接口: pause=%p unpause=%p isPaused=%p", (void*)game::api().pauseGameTime,
         (void*)game::api().unpauseGameTime, (void*)game::api().isGameTimePaused);
    logf("音频接口: update=%p pause=%p unpause=%p", game::api().soundUpdate, (void*)game::api().soundPause,
         (void*)game::api().soundUnPause);
    if (!game::api().pauseGameTime) logf("WARN 找不到 Engine.dll，暂停功能不可用");

    if (!GetModuleHandleA("Game.dll")) return false;
    if (MH_Initialize() != MH_OK) {
        logf("FATAL MinHook 初始化失败");
        return false;
    }
    if (!game::api().addItem || !game::api().update) {
        logf("FATAL 钩子目标为空（AddItem=%p Update=%p）", (void*)game::api().addItem, (void*)game::api().update);
        return false;
    }

    MH_STATUS s1 = MH_CreateHook((void*)game::api().addItem, (LPVOID)hkAddItem, (LPVOID*)&o_addItem);
    MH_STATUS s2 = MH_CreateHook((void*)game::api().update, (LPVOID)hkUpdate, (LPVOID*)&o_update);
    logf("MH_CreateHook AddItem=%d Update=%d", (int)s1, (int)s2);
    if (s1 != MH_OK || s2 != MH_OK) return false;
    MH_STATUS s4 = (game::api().addItemDrop)
                       ? MH_CreateHook((void*)game::api().addItemDrop, (LPVOID)hkAddItemDrop,
                                       (LPVOID*)&o_addItemDrop)
                       : MH_ERROR_NOT_EXECUTABLE;
    // 面板打开期间禁止任何"恢复世界时间"的调用（切出切回等路径）
    const bool hasUnpause =
        game::api().unpauseGameTime &&
        MH_CreateHook((void*)game::api().unpauseGameTime, (LPVOID)hkUnpauseGameTime,
                      (LPVOID*)&o_unpauseGameTime) == MH_OK;
    if (game::api().unpauseGameTime && !hasUnpause) logf("WARN UnpauseGameTime 挂钩失败");

    const bool hasSoundUpdate =
        game::api().soundUpdate &&
        MH_CreateHook(game::api().soundUpdate, (LPVOID)hkSoundUpdate, (LPVOID*)&o_soundUpdate) == MH_OK;
    const bool hasSoundUnPause =
        game::api().soundUnPause &&
        MH_CreateHook((void*)game::api().soundUnPause, (LPVOID)hkSoundUnPause,
                      (LPVOID*)&o_soundUnPause) == MH_OK;

    MH_STATUS s3 = (game::api().setTransferOpen)
                       ? MH_CreateHook((void*)game::api().setTransferOpen, (LPVOID)hkSetTransferOpen,
                                       (LPVOID*)&o_setTransferOpen)
                       : MH_ERROR_NOT_EXECUTABLE;
    const bool hasPeek =
        game::api().peekMessageA &&
        MH_CreateHook((void*)game::api().peekMessageA, (LPVOID)hkPeekMessageA,
                      (LPVOID*)&o_peekMessageA) == MH_OK;
    if (!hasPeek) logf("WARN PeekMessageA 挂钩失败");

    const bool hasAsyncKey =
        game::api().getAsyncKeyState &&
        MH_CreateHook((void*)game::api().getAsyncKeyState, (LPVOID)hkGetAsyncKeyState,
                      (LPVOID*)&o_getAsyncKeyState) == MH_OK;
    if (!hasAsyncKey) logf("WARN GetAsyncKeyState 挂钩失败");

    void* pickupTargets[3] = {};
    const bool hasPickup = prepareGroundPickupHooks(pickupTargets);

    // 批量一次性启用全部已创建的钩子（避免逐个 MH_EnableHook 反复冻结全进程线程）
    MH_STATUS eAll = MH_EnableHook(MH_ALL_HOOKS);
    MH_STATUS e1 = eAll, e2 = eAll;
    MH_STATUS e3 = (s3 == MH_OK) ? eAll : s3;
    MH_STATUS e4 = (s4 == MH_OK) ? eAll : s4;
    if (eAll == MH_OK) {
        if (hasUnpause) logf("已挂钩 UnpauseGameTime（面板打开期间禁止恢复世界时间）");
        if (hasSoundUpdate) logf("已挂钩 SoundManager::Update（用于取音频实例）");
        if (hasSoundUnPause) logf("已挂钩 SoundManager::UnPause（面板打开期间禁止恢复音频）");
        if (hasPeek) logf("已挂钩 PeekMessageA（队列层拦截面板鼠标消息）");
        if (hasAsyncKey) logf("已挂钩 GetAsyncKeyState（面板挡住时屏蔽鼠标按键）");
        if (hasPickup) {
            g_groundPickupAvailable.store(true);
            logf("地面拾取转存钩子已就绪（默认关闭）");
        }
    } else {
        // 极端回退：逐个启用，保证必需钩子不受可选钩子影响
        logf("WARN MH_EnableHook(MH_ALL_HOOKS)=%d，回退逐个启用", (int)eAll);
        if (hasUnpause && MH_EnableHook((void*)game::api().unpauseGameTime) == MH_OK)
            logf("已挂钩 UnpauseGameTime（面板打开期间禁止恢复世界时间）");
        if (hasSoundUpdate && MH_EnableHook(game::api().soundUpdate) == MH_OK)
            logf("已挂钩 SoundManager::Update（用于取音频实例）");
        if (hasSoundUnPause && MH_EnableHook((void*)game::api().soundUnPause) == MH_OK)
            logf("已挂钩 SoundManager::UnPause（面板打开期间禁止恢复音频）");
        if (hasPeek && MH_EnableHook((void*)game::api().peekMessageA) == MH_OK)
            logf("已挂钩 PeekMessageA（队列层拦截面板鼠标消息）");
        if (hasAsyncKey && MH_EnableHook((void*)game::api().getAsyncKeyState) == MH_OK)
            logf("已挂钩 GetAsyncKeyState（面板挡住时屏蔽鼠标按键）");
        e1 = MH_EnableHook((void*)game::api().addItem);
        e2 = MH_EnableHook((void*)game::api().update);
        e3 = (s3 == MH_OK) ? MH_EnableHook((void*)game::api().setTransferOpen) : s3;
        e4 = (s4 == MH_OK) ? MH_EnableHook((void*)game::api().addItemDrop) : s4;
        if (hasPickup) {
            bool pickupOk = (e1 == MH_OK && e2 == MH_OK);
            for (int i = 0; pickupOk && i < 3; ++i) pickupOk = (MH_EnableHook(pickupTargets[i]) == MH_OK);
            if (pickupOk) {
                g_groundPickupAvailable.store(true);
                logf("地面拾取转存钩子已就绪（默认关闭）");
            } else {
                for (int i = 0; i < 3; ++i) MH_RemoveHook(pickupTargets[i]);
                logf("地面拾取转存不可用：挂钩失败");
            }
        }
    }
    logf("MH_EnableHook AddItem=%d AddItemDrop=%d Update=%d SetTransferOpen=%d", (int)e1, (int)e4,
         (int)e2, (int)e3);
    return e1 == MH_OK && e2 == MH_OK;
}


}  // namespace gdia
