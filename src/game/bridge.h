#pragma once
// 游戏侧内部接口：钩子（game/hooks.cpp）交给用例层（game/bridge.cpp）的入口。
// 面板侧 API（snapshot/requestInsert…）仍在 gdia.h，不属于这里。
#include <cstddef>
#include <cstdint>

namespace gdia {

// 钩子入口：sack 是收货页时捕获，返回 true 表示已吞掉（物品不进仓库）
bool tryCapture(void* sack, void* item);
bool canObserveGroundPickup();
void tryCaptureGroundPickup(void* player, void* item, uint32_t itemId);
size_t sackCount();

// 每帧由 Update 钩子推进的用例（都在游戏线程，单帧内完成）
void processInserts();
void processDelete();
void processGroundPickupRecovery();
void processCloudModeSync();
void processStoreConflictResolution();
void processStoreCheckpoint();
void startRefresh();
void stepRefresh();
void runIconProbe();
void pollDataStamp();
void syncRuntimeLanguage();
void syncActiveModResources();

// 测试开关（autotest.txt / refresh_test.txt）的一次性动作
void runAutoRequest();
void runRefreshTest(bool worldAlive);

}  // namespace gdia
