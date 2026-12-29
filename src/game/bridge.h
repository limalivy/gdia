#pragma once
// 游戏侧内部接口：钩子（game/hooks.cpp）交给用例层（game/bridge.cpp）的入口。
// 面板侧 API（dataVersion/requestInsert…）仍在 gdia.h，不属于这里。
#include <cstddef>
#include <cstdint>

namespace gdia {

// 钩子入口：sack 是收货页时捕获，返回 true 表示已吞掉（物品不进仓库）
bool tryCapture(void* sack, void* item);
bool canObserveGroundPickup();
// 地面拾取进包前拦截：写入成功返回 true（跳过进包，待命令返回后回收对象）；失败返回 false（原样进背包）
bool tryCaptureGroundPickup(void* player, void* item);
// 有限功能地面装备过滤：命中规则返回 true 强制显示；否则返回 false 交回游戏自带过滤器
bool shouldForceShowGroundItem(const void* item);
// 进出世界切换时清空地面对象元数据与决策缓存
void onWorldAliveChanged(bool alive);
size_t sackCount();

// 每帧由 Update 钩子推进的用例（都在游戏线程，单帧内完成）
void processInserts();
void processDelete();
void processCloudModeSync();
void processStoreConflictResolution();
void processStoreCheckpoint();
void startRefresh();
void stepRefresh();
void processDescRepair();
void pollDataStamp();
void syncActiveModResources();
void runStartupSelfTestIfNeeded();

}  // namespace gdia
