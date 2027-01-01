#pragma once
// 装备流转模块：共享仓库入库、单人地面拾取直存、以及共享仓库取回回填泵。
// 零游戏底层偏移、零 game::api() 直调、零已死缓存状态。
#include <cstddef>
#include <cstdint>

namespace gdia::item_transfer {

void initFromPrefs();

bool groundPickupEnabled();
bool setGroundPickupEnabled(bool enabled);

// 钩子入口：共享仓库收货末页捕获 / 地面拾取进包前直存
bool tryCapture(void* sack, void* item);
bool canObserveGroundPickup();
bool tryCaptureGroundPickup(void* player, void* item);
size_t sackCount();

// 每帧推进待取回队列（仅游戏线程）
void processInserts(bool refreshBusy, uint64_t nowMs);
void requestInsert(uint32_t id);
void cancelPendingInserts();

void resetForTest();

}  // namespace gdia::item_transfer
