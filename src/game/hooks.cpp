// 游戏与引擎钩子：两个 AddItem 重载、每帧 Update、两个地面直存钩子与可选的地面过滤。
// 钩子接收原始事件，物品处理交给 item_transfer 和 loot_filter_service，每帧调度交给 app。
#include <windows.h>

#include <atomic>
#include <iterator>

#include "MinHook.h"
#include "core/runtime_state.h"
#include "game/api.h"
#include "game/hook_plan.h"
#include "game/hooks.h"
#include "game/item_transfer.h"
#include "game/loot_filter_service.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"
#include "platform/log.h"
#include "game/ports/stash_port.h"

namespace gdia {
static std::atomic<GameFrameCallback> g_onGameFrame{nullptr};

void setGameFrameCallback(GameFrameCallback cb) {
    g_onGameFrame.store(cb, std::memory_order_release);
}
// 跳板：MinHook 填，钩子里调原函数
static AddItemFn o_addItem = nullptr;
static AddItemDropFn o_addItemDrop = nullptr;
static UpdateFn o_update = nullptr;
static void (*o_executePickup)(void*) = nullptr;
static GiveItemToCharacterFn o_giveItemToCharacter = nullptr;
static PassLootFilterFn o_passLootFilter = nullptr;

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

// 有限功能地面装备过滤钩子：仅在正常显示模式（ignoreMode == 0）下先走 GDIB，
// 命中规则强制返回 true，否则一律交回原版 Item::PassLootFilter（保留 Alt 显全/全隐藏快捷键等原生行为）。
static bool hkPassLootFilter(const void* item, int ignoreMode) {
    if (ignoreMode == 0 && item && loot_filter_service::shouldForceShowGroundItem(item)) return true;
    return o_passLootFilter(item, ignoreMode);
}

static void hkExecutePickup(void* command) {
    GroundPickupScope scope;
    auto* previous = g_groundPickup;
    if (!previous && item_transfer::canObserveGroundPickup())
        scope.player = game::ports::mainPlayer(runtime::gameEngine());
    g_groundPickup = scope.player ? &scope : nullptr;
    o_executePickup(command);
    g_groundPickup = previous;
    if (scope.capturedItem) {
        const bool recycled = game::ports::recycleObject(scope.capturedItem);
        GDIB_TRACE("HOOK", "ExecutePickup captured=%p recycled=%d", scope.capturedItem, recycled ? 1 : 0);
        (void)recycled;
    }
}

static void hkGiveItemToCharacter(void* player, void* item, bool skipSound, bool flag) {
    if (g_groundPickup && !g_groundPickup->capturedItem && player && item &&
        player == g_groundPickup->player && item_transfer::tryCaptureGroundPickup(player, item)) {
        g_groundPickup->capturedItem = item;
        GDIB_TRACE("HOOK", "GiveItemToCharacter intercepted item=%p player=%p", item, player);
        return;
    }
    o_giveItemToCharacter(player, item, skipSound, flag);
}

static bool hkAddItem(void* sack, const void* pos, void* item, bool skipSound) {
    if (item_transfer::tryCapture(sack, item)) {
        GDIB_TRACE("HOOK", "AddItem captured item=%p sack=%p", item, sack);
        return true;
    }
    return o_addItem(sack, pos, item, skipSound);
}

// 另一个重载：AddItem(Item*, bool findPosition, bool skipSound) —— 拖放/未指定坐标时走这里
static bool hkAddItemDrop(void* sack, void* item, bool findPosition, bool skipSound) {
    if (item_transfer::tryCapture(sack, item)) {
        GDIB_TRACE("HOOK", "AddItemDrop captured item=%p sack=%p", item, sack);
        return true;
    }
    return o_addItemDrop(sack, item, findPosition, skipSound);
}

static void hkUpdate(void* engine, int unk) {
    if (auto cb = g_onGameFrame.load(std::memory_order_acquire)) cb(engine);
    o_update(engine, unk);
}

static int mhInitAdapter() { return static_cast<int>(MH_Initialize()); }
static int mhUninitAdapter() { return static_cast<int>(MH_Uninitialize()); }
static int mhCreateAdapter(void* target, void* detour, void** orig) {
    const auto result = MH_CreateHook(target, detour, orig);
    if (result == MH_OK && orig == reinterpret_cast<void**>(&o_addItem))
        game::ports::bindOriginalAddItem(o_addItem);
    return static_cast<int>(result);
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
        game::ports::bindOriginalAddItem(nullptr);
        runtime::setHookAvailability(false, false);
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

    if (r.atomicGroupEnabled) logf("地面拾取直存钩子已就绪（2 钩子进包前直存，无 pickup.pending）");
    else if (pickupReady) logf("地面拾取直存不可用：原子钩子组挂钩失败并已撤销");

    const bool lootFilterEnabled = lootFilterReady && optionalHooks[0].enabled;
    runtime::setHookAvailability(r.atomicGroupEnabled, lootFilterEnabled);
    if (lootFilterEnabled) logf("地面装备过滤钩子已就绪（Object::GetObjectId + Item::PassLootFilter）");
    else if (lootFilterReady) logf("地面装备过滤不可用：Item::PassLootFilter 挂钩失败");

    logf("必需钩子已启用：AddItem=%d AddItemDrop=%d Update=%d LootFilter=%d（最多 6 个游戏目标）",
         requiredHooks[0].enabled ? 1 : 0, requiredHooks[1].enabled ? 1 : 0,
         requiredHooks[2].enabled ? 1 : 0, lootFilterEnabled ? 1 : 0);
    return true;
}

void uninstallHooks() {
    runtime::setHookAvailability(false, false);
    runtime::setCaptureReady(false);
    // 仅在本 DLL 的 MinHook 初始化成功后调用，撤销其创建的全部钩子。
    const auto status = MH_Uninitialize();
    if (status == MH_OK) game::ports::bindOriginalAddItem(nullptr);
    logf("覆盖层启动失败，游戏钩子回滚结果=%d", int(status));
}

}  // namespace gdia
