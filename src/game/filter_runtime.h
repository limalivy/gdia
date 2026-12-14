#pragma once
// 游戏内装备过滤运行时：枚举桥接、ItemEquipment 实测属性读取、光柱管理、评估缓存与钩子处理。
// 仅由游戏主线程调用（钩子回调 + app::onGameFrame）。

#include <cstdint>

#include "game/api.h"

namespace gdia::filter_rt {

// 标记过滤钩子组是否已成功启用（供 UI 展示就绪状态）
void setHooksActive(bool active);
bool hooksActive();

// 每帧维护：同步仓库计数（按普通/专家隔离）与图鉴词缀索引
void tick(void* engine);

// 游戏钩子转交入口
bool onPassLootFilter(const void* item, int ignoreMode, PassLootFilterFn orig);
void onCreateBeamLoop(void* item, ItemVoidFn orig);
void onCreateBeamEnd(void* item, ItemVoidFn orig);
void onToggleLootBeam(void* item, bool show, ToggleLootBeamFn orig);
void onAppendDetailMapData(void* item, void* outMinimapVec, AppendDetailMapFn orig);
void onPlayDropSound(void* item, ItemVoidFn orig);
void onPickup(void* item, void* character, OnPickupFn orig);

}  // namespace gdia::filter_rt
