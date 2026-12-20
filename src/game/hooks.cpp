// 游戏钩子：AddItem 两个重载、每帧 Update、输入过滤、暂停/音频、地面拾取与装备过滤原子组。
// 钩子里只做“最短路径”：判定 + 转交 ports/bridge/app，不在钩子里写业务。
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "MinHook.h"
#include "app/frame.h"
#include "core/library.h"
#include "game/api.h"
#include "game/bridge.h"
#include "game/filter_runtime.h"
#include "game/hook_plan.h"
#include "game/hooks.h"
#include "game/ports/loot_visual_port.h"
#include "game/ports/pickup_port.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"
#include "gdia.h"
#include "ui/input_gate.h"

namespace gdia {
// 跳板：MinHook 填，钩子里调原函数
static AddItemFn o_addItem = nullptr;
static AddItemDropFn o_addItemDrop = nullptr;
static UpdateFn o_update = nullptr;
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
    if (!previous && canObserveGroundPickup()) pickup.player = game::ports::mainPlayer(g_engine);
    g_groundPickup = pickup.player ? &pickup : nullptr;
    o_executePickup(command);
    g_groundPickup = previous;
    if (pickup.delivered) tryCaptureGroundPickup(pickup.player, pickup.item, pickup.itemId);
}

static void hkRemoveWorldEntity(void* world, void* entity, bool updateSections) {
    // 原版拾取只有在物品位于世界中时才会调用这一步，记录同一件物品的 ID。
    if (g_groundPickup && entity && game::ports::isEntityInWorld(entity) && game::isEquipment(entity)) {
        g_groundPickup->item = entity;
        g_groundPickup->itemId = game::ports::objectIdOf(entity);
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
    // 内部回填/取回调用原版 AddItem 时屏蔽 PlayDropSound 过滤钩子，避免回填音效误触发掉落过滤/日志（G06）
    game::ports::ScopedSuppressDropSoundFilter suppressSound;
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

static GetAsyncKeyStateFn o_getAsyncKeyState = nullptr;
static PeekMessageAFn o_peekMessageA = nullptr;

static SHORT WINAPI hkGetAsyncKeyState(int vk) {
    if (g_panelVisible && vk == VK_ESCAPE) {
        static std::atomic<bool> prevEscDown{false};
        const bool down = o_getAsyncKeyState ? ((o_getAsyncKeyState(vk) & 0x8000) != 0) : false;
        const bool wasDown = prevEscDown.exchange(down, std::memory_order_acq_rel);
        if (down && !wasDown && !o_peekMessageA) {
            overlay::inputGate().requestEscape();
        }
        return 0;
    }
    if (g_panelBlockInput) {
        switch (vk) {
            case VK_LBUTTON:
            case VK_RBUTTON:
            case VK_MBUTTON:
            case VK_XBUTTON1:
            case VK_XBUTTON2:
                return 0;
            default:
                break;
        }
    }
    return o_getAsyncKeyState(vk);
}

static bool isMouseMessage(UINT m) { return m >= WM_MOUSEFIRST && m <= WM_MOUSELAST; }

bool imeComposing() { return overlay::inputGate().imeComposing(); }

static BOOL WINAPI hkPeekMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove) {
    for (int guard = 0; guard < 256; ++guard) {
        const BOOL got = o_peekMessageA(msg, hwnd, min, max, remove);
        if (!got) return got;
        if (!msg) return got;
        if (!(remove & PM_REMOVE)) return got;
        if (!overlay::isGameMessageContext(msg->hwnd)) return got;

        if (g_panelVisible) {
            if (msg->message == WM_IME_STARTCOMPOSITION)
                overlay::inputGate().markImeStart();
            else if (msg->message == WM_IME_ENDCOMPOSITION)
                overlay::inputGate().markImeEnd();
        }

        if (g_panelVisible &&
            (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN || msg->message == WM_KEYUP ||
             msg->message == WM_SYSKEYUP) &&
            msg->wParam == VK_ESCAPE) {
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            continue;
        }

        const bool blockKeyboard = g_panelVisible && (g_panelBlockInput || g_panelBlockKeyboard);
        if (blockKeyboard &&
            (msg->message == WM_CHAR || msg->message == WM_IME_CHAR ||
             msg->message == WM_KEYDOWN || msg->message == WM_KEYUP || msg->message == WM_SYSKEYDOWN ||
             msg->message == WM_SYSKEYUP)) {
            if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) TranslateMessage(msg);
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            continue;
        }
        if (!g_panelBlockInput || !isMouseMessage(msg->message)) return got;

        overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
        static int swallowed = 0;
        if ((++swallowed % 20) == 1) logf("PeekMessage 已吞掉面板鼠标消息 %d 条（msg=0x%04X）", swallowed, msg->message);
    }
    return o_peekMessageA(msg, hwnd, min, max, remove);
}

// ---- 面板打开时暂停游戏时间 + 音频
static std::atomic<bool> g_pausedByUs{false};
static SoundUpdateFn o_soundUpdate = nullptr;
static SoundPauseFn o_soundUnPause = nullptr;
static std::atomic<void*> g_soundManager{nullptr};
static std::atomic<bool> g_audioPausedByUs{false};
static UnpauseGameTimeFn o_unpauseGameTime = nullptr;

static void hkSoundUpdate(void* self, int a, const void* frustum) {
    g_soundManager = self;
    o_soundUpdate(self, a, frustum);
}

static void hkSoundUnPause(void* self) {
    if (g_wantPause && g_audioPausedByUs.load()) {
        static std::atomic<unsigned> n{0};
        if ((++n % 20) == 1) logf("拦下 SoundManager::UnPause（面板打开中，累计 %u 次）", n.load());
        return;
    }
    g_audioPausedByUs = false;
    if (o_soundUnPause) o_soundUnPause(self);
}

static void applyAudioPause(bool pause) {
    void* manager = g_soundManager.load();
    if (!manager) return;
    if (pause) {
        if (!g_audioPausedByUs && game::api().soundPause) {
            game::api().soundPause(manager);
            g_audioPausedByUs = true;
            logf("面板打开 → 已暂停音频");
        }
    } else {
        if (g_audioPausedByUs.exchange(false)) {
            if (o_soundUnPause)
                o_soundUnPause(manager);
            else if (game::api().soundUnPause)
                game::api().soundUnPause(manager);
            logf("面板关闭 → 恢复音频");
        }
    }
}

static void updatePauseStateAt(uint64_t now) {
    if (!game::api().pauseGameTime || !game::api().unpauseGameTime) return;

    static long pendingWant = -1;
    static uint64_t pendingSince = 0;
    const long target = (g_wantPause != 0) ? 1 : 0;
    if (target != pendingWant) {
        pendingWant = target;
        pendingSince = now;
        return;
    }
    if (now - pendingSince < 600) return;

    const bool want = (target != 0);

    if (want) {
        if (g_engine && !game::ports::mainPlayer(g_engine)) return;
        if (game::api().isGameTimePaused && game::api().isGameTimePaused()) return;
        game::api().pauseGameTime();
        applyAudioPause(true);
        if (!g_pausedByUs) {
            g_pausedByUs = true;
            logf("面板打开 → 已暂停游戏时间（角色停止、不会自动存档）");
        } else {
            logf("检测到世界时间被恢复 → 重新暂停（面板仍打开）");
        }
    } else if (g_pausedByUs.load() || g_audioPausedByUs.load()) {
        if (g_pausedByUs.exchange(false)) {
            if (o_unpauseGameTime)
                o_unpauseGameTime();
            else
                game::api().unpauseGameTime();
        }
        applyAudioPause(false);
        logf("面板关闭 → 恢复游戏时间");
    }
}

void updatePauseState() { updatePauseStateAt(GetTickCount64()); }

static void hkUnpauseGameTime() {
    if (g_wantPause && g_pausedByUs.load()) {
        static std::atomic<unsigned> swallowed{0};
        if ((++swallowed % 20) == 1)
            logf("拦下 UnpauseGameTime（面板打开中，累计 %u 次）", swallowed.load());
        return;
    }
    g_pausedByUs = false;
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

    game::HookSpec requiredHooks[] = {
        {"AddItem", (void*)a.addItem, (void*)hkAddItem, (void**)&o_addItem},
        {"AddItemDrop", (void*)a.addItemDrop, (void*)hkAddItemDrop, (void**)&o_addItemDrop},
        {"Update", (void*)a.update, (void*)hkUpdate, (void**)&o_update},
    };
    const bool filterReady = game::lootFilterSymbolsReady();
    if (!filterReady) logf("装备过滤钩子不可用：原版过滤接口不完整（已自动降级）");
    game::HookSpec optionalHooks[] = {
        {"UnpauseGameTime", (void*)a.unpauseGameTime, (void*)hkUnpauseGameTime, (void**)&o_unpauseGameTime},
        {"SoundManager::Update", a.soundUpdate, (void*)hkSoundUpdate, (void**)&o_soundUpdate},
        {"SoundManager::UnPause", (void*)a.soundUnPause, (void*)hkSoundUnPause, (void**)&o_soundUnPause},
        {"PeekMessageA", (void*)a.peekMessageA, (void*)hkPeekMessageA, (void**)&o_peekMessageA},
        {"GetAsyncKeyState", (void*)a.getAsyncKeyState, (void*)hkGetAsyncKeyState, (void**)&o_getAsyncKeyState},
    };
    game::HookSpec filterHooks[] = {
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
    game::HookSpec pickupHooks[] = {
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

    const game::HookInstallReport r = game::runHookInstallPlan(
        ops,
        requiredHooks, std::size(requiredHooks),
        optionalHooks, std::size(optionalHooks),
        pickupHooks, pickupReady ? std::size(pickupHooks) : 0,
        filterHooks, filterReady ? std::size(filterHooks) : 0);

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
        logf("装备过滤钩子已就绪（7/7 原子启用：PassLootFilter/Beam/Minimap/Sound/Pickup；L1 样式覆盖=%s）",
             game::ports::visualOverrideAvailable() ? "开" : "降级");
    } else if (filterReady) {
        logf("WARN 装备过滤钩子原子组启用失败并已撤销，过滤功能已降级");
    }

    for (const auto& h : optionalHooks) {
        if (h.enabled) {
            logf("已挂钩可选目标 %s", h.name);
        } else if (h.target) {
            logf("WARN 可选目标挂钩失败：%s", h.name);
        }
    }

    g_groundPickupAvailable.store(r.atomicGroupEnabled);
    if (r.atomicGroupEnabled) logf("地面拾取转存钩子已就绪");
    else if (pickupReady) logf("地面拾取转存不可用：原子钩子组挂钩失败并已撤销");

    logf("必需钩子已启用：AddItem=%d AddItemDrop=%d Update=%d（共 18 个 MinHook 目标）",
         requiredHooks[0].enabled ? 1 : 0, requiredHooks[1].enabled ? 1 : 0,
         requiredHooks[2].enabled ? 1 : 0);
    return true;
}

}  // namespace gdia
