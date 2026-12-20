#include "game/ports/object_lifecycle.h"

#include "game/abi/msvc_abi.h"
#include "game/api.h"
#include "game/symbols.h"
#include "gdia.h"
#include <atomic>

namespace gdia::game::ports {

// 引擎管理器异常消失时不能跨世界追用旧指针，本进程停止继续造临时物品。
static std::atomic<bool> g_recycleFailed{false};

bool canCreateManagedItem() {
    const auto& a = game::api();
    return !g_recycleFailed.load() && game::hasCapability(abi::CapObjectLifecycle) &&
           a.createItem && a.getObjectManager && a.destroyObjectEx && a.getObjectManager();
}

bool recycleObject(void* obj) {
    if (!obj) return false;
    const auto& a = game::api();
    void* om = a.getObjectManager ? a.getObjectManager() : nullptr;
    if (!om || !a.destroyObjectEx) {
        if (!g_recycleFailed.exchange(true))
            logf("OBJECT 临时对象无法交还引擎，已停止创建，需重启游戏");
        return false;
    }
    a.destroyObjectEx(om, obj, nullptr, 0);
    return true;
}

uint32_t pendingDeletedCount() {
    const auto& a = game::api();
    if (!a.getObjectManager || !a.getNumDeletedObjects) return 0;
    void* om = a.getObjectManager();
    return om ? a.getNumDeletedObjects(om) : 0;
}

void drainDeletedObjects(uint32_t maxCount) {
    if (maxCount == 0) return;
    const auto& a = game::api();
    if (!a.getObjectManager || !a.destroyPendingObjects) return;
    void* om = a.getObjectManager();
    if (om) a.destroyPendingObjects(om, maxCount);
}

ManagedItem createTempItem(const ItemRecord& record, bool bareOnly) {
    const auto& a = game::api();
    if (!canCreateManagedItem()) return {};
    ItemRecord src = record;
    if (bareOnly) {
        src.materiaRecord.clear();
        src.relicBonus.clear();
        src.relicSeed = 0;
        src.var1 = 0;
        src.enchantmentRecord.clear();
        src.enchantmentLevel = 0;
        src.enchantmentSeed = 0;
    }
    ScopedReplica scoped;
    if (!tryBuildItemReplica(src, scoped.rep)) return {};
    return ManagedItem(a.createItem(&scoped.rep));
}

}  // namespace gdia::game::ports
