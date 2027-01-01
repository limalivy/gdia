#pragma once
// 地面装备过滤宿主模块：封装本机配置、仓库件数索引与地面物品 L1 元数据/决策缓存。
// 通过比对 world_resources::resourceEpoch() 在切 Mod/重载 ARZ 时自动失效，零外部硬编码清缓存。
#include "core/loot_filter.h"

namespace gdia::loot_filter_service {

void initFromPrefs();
loot_filter::Config config();
bool setConfig(const loot_filter::Config& rawCfg);
void onWorldAliveChanged(bool alive);
bool shouldForceShowGroundItem(const void* item);
void resetForTest();

}  // namespace gdia::loot_filter_service
