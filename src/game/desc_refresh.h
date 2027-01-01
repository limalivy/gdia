#pragma once
// 离线描述缓存维护模块：分帧造物刷新缓存（Refresh）与本地 SQLite 检索索引修复（DescRepair）。
// 独立于取回、地面拾取与地面装备过滤，所有状态收拢在模块内部结构体中。
#include <cstdint>

#include "core/store_types.h"

namespace gdia::desc_refresh {

void startRefresh();
void stepRefresh();
void processDescRepair();

bool canRefresh();
bool busy();
// 包含排队和等待重试，涵盖刷新和修复两种操作。
bool maintenanceBusy();
void onVaultChanged();
bool writing();
long done();
long total();
RefreshFailure refreshFailure();
void clearFailed();
void requestRefresh();

DescRepairStatus repairStatus();
DescRebuildFailReason repairFailure();
void requestRepair();

void resetForTest();

}  // namespace gdia::desc_refresh
