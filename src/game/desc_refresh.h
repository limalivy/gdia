#pragma once
// 离线描述缓存维护模块：分帧造物刷新缓存（Refresh）与本地 SQLite 检索索引修复（DescRepair）。
// 独立于取回、地面拾取与地面装备过滤，所有状态收拢在模块内部结构体中。
#include <cstdint>
#include <string>

#include "core/store_types.h"

namespace gdia::desc_refresh {

void startRefresh();
void stepRefresh();
void processDescRepair();

bool canRefresh();
bool busy();
bool writing();
long done();
long total();
std::string failMessage();
void clearFailed();
void requestRefresh();

DescRepairStatus repairStatus();
const char* repairFailMessage();
void requestRepair();

void resetForTest();

}  // namespace gdia::desc_refresh
