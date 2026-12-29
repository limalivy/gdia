// 游戏钩子（极简 7 目标版）：AddItem 两个重载、每帧 Update、消息队列输入过滤、2 钩子地面直存与可选地面装备过滤。
// 钩子里只做“最短路径”：判定 + 转交 ports/bridge/app，不在钩子里写业务。
#include <windows.h>

#include <atomic>
#include <iterator>

#include "MinHook.h"
#include "app/frame.h"
#include "game/api.h"
#include "game/bridge.h"
#include "game/hook_plan.h"
#include "game/hooks.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"
#include "gdia.h"
#include "ui/input_gate.h"
#include "ui/overlay_diag.h"

namespace gdia {
// 跳板：MinHook 填，钩子里调原函数
static AddItemFn o_addItem = nullptr;
static AddItemDropFn o_addItemDrop = nullptr;
static UpdateFn o_update = nullptr;
static void (*o_executePickup)(void*) = nullptr;
static GiveItemToCharacterFn o_giveItemToCharacter = nullptr;
static PassLootFilterFn o_passLootFilter = nullptr;
static std::atomic<bool> g_groundPickupAvailable{false};
static std::atomic<bool> g_lootFilterAvailable{false};

// 单人地面拾取作用域：
// CharPickUpConfigCmd::Execute 内部依次执行 Item::OnPickup → World::RemoveEntity →
// Player::GiveItemToCharacter(item, false, true) → item->pickupOk = 0。
// 我们在 GiveItemToCharacter 进包前直接拦截并同步落盘到 GDIB 仓库，若成功则跳过进包并记录 capturedItem，
// 待 CharPickUpConfigCmd::Execute 彻底返回后再调用 ObjectManager::DestroyObjectEx 延迟销毁，
// 既不触碰玩家背包与装备槽（背包满也能拾取、绝不重复、无需 pickup.pending），又避免对仍在执行的命令产生 UAF。
struct GroundPickupScope {
    void* player = nullptr;
    void* capturedItem = nullptr;
};
static thread_local GroundPickupScope* g_groundPickup = nullptr;

bool groundPickupAvailable() { return g_groundPickupAvailable.load(); }
bool lootFilterAvailable() { return g_lootFilterAvailable.load(); }

// 有限功能地面装备过滤钩子：仅在正常显示模式（ignoreMode == 0）下先走 GDIB，
// 命中规则强制返回 true，否则一律交回原版 Item::PassLootFilter（保留 Alt 显全/全隐藏快捷键等原生行为）。
static bool hkPassLootFilter(const void* item, int ignoreMode) {
    if (ignoreMode == 0 && item && shouldForceShowGroundItem(item)) return true;
    return o_passLootFilter(item, ignoreMode);
}

static void hkExecutePickup(void* command) {
    GroundPickupScope scope;
    auto* previous = g_groundPickup;
    if (!previous && canObserveGroundPickup()) scope.player = game::ports::mainPlayer(g_engine);
    g_groundPickup = scope.player ? &scope : nullptr;
    o_executePickup(command);
    g_groundPickup = previous;
    if (scope.capturedItem) game::ports::recycleObject(scope.capturedItem);
}

static void hkGiveItemToCharacter(void* player, void* item, bool skipSound, bool flag) {
    if (g_groundPickup && !g_groundPickup->capturedItem && player && item &&
        player == g_groundPickup->player && tryCaptureGroundPickup(player, item)) {
        g_groundPickup->capturedItem = item;
        return;
    }
    o_giveItemToCharacter(player, item, skipSound, flag);
}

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
    GDIB_DIAG(overlay::diag::onUpdate());
    app::onGameFrame(engine);
    o_update(engine, unk);
    GDIB_DIAG(overlay::diag::m.updateDone.add());
}

static PeekMessageAFn o_peekMessageA = nullptr;

static bool isMouseMessage(UINT m) { return m >= WM_MOUSEFIRST && m <= WM_MOUSELAST; }

bool imeComposing() { return overlay::inputGate().imeComposing(); }

static BOOL WINAPI hkPeekMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove) {
    for (int guard = 0; guard < 256; ++guard) {
        const BOOL got = o_peekMessageA(msg, hwnd, min, max, remove);
        if (!got) return got;
        if (!msg) return got;
        if (!(remove & PM_REMOVE)) return got;
        if (!overlay::isGameMessageContext(msg->hwnd)) return got;

        GDIB_DIAG(if ((msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) &&
                      msg->wParam == VK_F8 && !(msg->lParam & 0x40000000)) overlay::diag::m.queueF8.add());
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
            GDIB_DIAG(overlay::diag::m.queueKey.add());
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            continue;
        }

        const bool blockKeyboard = g_panelVisible && (g_panelBlockInput || g_panelBlockKeyboard);
        if (blockKeyboard &&
            (msg->message == WM_CHAR || msg->message == WM_IME_CHAR ||
             msg->message == WM_KEYDOWN || msg->message == WM_KEYUP || msg->message == WM_SYSKEYDOWN ||
             msg->message == WM_SYSKEYUP)) {
            GDIB_DIAG(overlay::diag::m.queueKey.add());
            if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) TranslateMessage(msg);
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            continue;
        }
        if (!g_panelBlockInput || !isMouseMessage(msg->message)) return got;

        GDIB_DIAG(overlay::diag::m.queueMouse.add());
        overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
    }
    if (g_panelVisible) logf("FOCUS 队列连续拦截达到 256 条，下一条直接放行");
    return o_peekMessageA(msg, hwnd, min, max, remove);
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
    const bool lootFilterReady = game::lootFilterSymbolsReady();
    if (!lootFilterReady) logf("地面装备过滤不可用：原版接口不完整");
    game::HookSpec optionalHooks[] = {
        {"PeekMessageA", (void*)a.peekMessageA, (void*)hkPeekMessageA, (void**)&o_peekMessageA},
        {"Item::PassLootFilter", lootFilterReady ? (void*)a.passLootFilter : nullptr, (void*)hkPassLootFilter,
         (void**)&o_passLootFilter},
    };
    const bool pickupReady = game::groundPickupSymbolsReady();
    if (!pickupReady) logf("地面拾取直存不可用：原版接口不完整");
    game::HookSpec pickupHooks[] = {
        {"CharPickUpConfigCmd::Execute", pickupReady ? (void*)a.executePickup : nullptr, (void*)hkExecutePickup,
         (void**)&o_executePickup},
        {"Player::GiveItemToCharacter", pickupReady ? (void*)a.giveItemToCharacter : nullptr,
         (void*)hkGiveItemToCharacter, (void**)&o_giveItemToCharacter},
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
        pickupHooks, pickupReady ? std::size(pickupHooks) : 0);

    if (!r.initialized) {
        logf("FATAL MinHook 初始化失败");
        return false;
    }
    if (!r.requiredOk) {
        g_groundPickupAvailable.store(false);
        g_lootFilterAvailable.store(false);
        logf("FATAL 必需钩子安装或启用失败（batch=%d），已全量回滚（rolledBack=%d）",
             r.batchEnableStatus, r.rolledBack ? 1 : 0);
        return false;
    }
    if (!r.batchEnableOk) {
        logf("WARN MH_EnableHook(MH_ALL_HOOKS)=%d，已通过逐个启用恢复必需钩子（兼容 MH_ERROR_ENABLED）",
             r.batchEnableStatus);
    }

    for (const auto& h : optionalHooks) {
        if (h.enabled) {
            logf("已挂钩可选目标 %s", h.name);
        } else if (h.target) {
            logf("WARN 可选目标挂钩失败：%s", h.name);
        }
    }

    g_groundPickupAvailable.store(r.atomicGroupEnabled);
    if (r.atomicGroupEnabled) logf("地面拾取直存钩子已就绪（2 钩子进包前直存，无 pickup.pending）");
    else if (pickupReady) logf("地面拾取直存不可用：原子钩子组挂钩失败并已撤销");

    const bool lootFilterEnabled = lootFilterReady && optionalHooks[1].enabled;
    g_lootFilterAvailable.store(lootFilterEnabled);
    if (lootFilterEnabled) logf("地面装备过滤钩子已就绪（Object::GetObjectId + Item::PassLootFilter）");
    else if (lootFilterReady) logf("地面装备过滤不可用：Item::PassLootFilter 挂钩失败");

    logf("必需钩子已启用：AddItem=%d AddItemDrop=%d Update=%d LootFilter=%d（最多 7 个 MinHook 目标）",
         requiredHooks[0].enabled ? 1 : 0, requiredHooks[1].enabled ? 1 : 0,
         requiredHooks[2].enabled ? 1 : 0, lootFilterEnabled ? 1 : 0);
    return true;
}

}  // namespace gdia
