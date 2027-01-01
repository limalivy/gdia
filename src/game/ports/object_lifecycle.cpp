#include "game/ports/object_lifecycle.h"

#include "game/abi/msvc_abi.h"
#include "game/api.h"
#include "game/ports/abi_guard.h"
#include "game/symbols.h"
#include "platform/log.h"

namespace gdia::game::ports {

bool canCreateManagedItem() {
    const auto& a = game::api();
    return !abiReadOnlyLock() && game::hasCapability(abi::CapObjectLifecycle) &&
           a.createItem && a.getObjectManager && a.destroyObjectEx && a.getObjectManager();
}

bool recycleObject(void* obj) {
    if (!obj) return false;
    const auto& a = game::api();
    void* om = a.getObjectManager ? a.getObjectManager() : nullptr;
    if (!om || !a.destroyObjectEx) {
        if (latchAbiFailure(AbiFailure::Recycle, "E133"))
            logf("OBJECT 临时对象无法交还引擎，已切换只读保护，需重启游戏 [E133]");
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
