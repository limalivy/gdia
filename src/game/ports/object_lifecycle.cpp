#include "game/ports/object_lifecycle.h"

#include "game/abi/msvc_abi.h"
#include "game/api.h"
#include "game/ports/stash_port.h"
#include "game/symbols.h"
#include "platform/log.h"
#include <atomic>

namespace gdia::game::ports {

// 引擎管理器异常消失时不能跨世界追用旧指针，本进程停止继续造临时物品。
static std::atomic<bool> g_recycleFailed{false};

bool canCreateManagedItem() {
    const auto& a = game::api();
    return !g_recycleFailed.load() && !abiReadOnlyLock() && game::hasCapability(abi::CapObjectLifecycle) &&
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

ManagedItem createTempItem(const ItemRecord& record) {
    const auto& a = game::api();
    if (!canCreateManagedItem()) return {};
    ScopedReplica scoped;
    if (!tryBuildItemReplica(record, scoped.rep)) return {};
    return ManagedItem(a.createItem(&scoped.rep));
}

}  // namespace gdia::game::ports
