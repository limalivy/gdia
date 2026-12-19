#include "game/ports/object_lifecycle.h"

#include "game/abi/msvc_abi.h"
#include "game/api.h"

namespace gdia::game::ports {

bool recycleObject(void* obj) {
    if (!obj) return false;
    const auto& a = game::api();
    if (!a.getObjectManager || !a.destroyObjectEx) return false;
    void* om = a.getObjectManager();
    if (!om) return false;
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
    if (!a.createItem) return {};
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
