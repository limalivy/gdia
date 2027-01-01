#pragma once
// 平台存储控制面：仅由 src/platform/store_vault.cpp 实现，业务层仅允许 src/game/vault_session.cpp 引入。

#include <cstdint>
#include <string>
#include <vector>

#include "core/store_types.h"

namespace gdia {

struct ItemRecord;

// 按当前游戏云存档开关一次完成后端装配、上锁、6 槽首载与首次 IAGD 导入检查；
// 返回本机派生缓存目录（仅供日志与测试核对；开库成功与可写状态一律以 storeStatus() 为准）。
std::string storeOpenAndLoad(const std::string& root, GameCloudState gameCloudState,
                             std::vector<ItemRecord>& outItems);
// 获取当前存储状态快照（完全后端无关，供会话与 UI 消费）。
StoreStatus storeStatus();
// 关闭非阻塞弱提示（不影响存档状态）。
void storeDismissNotice();
// 在游戏线程执行统一恢复动作：LoadedReadOnly/RecoveredWritable/CancelledReloadedWritable 时 outItems 返回最新快照。
StoreRecoveryResult storeRunRecovery(StoreRecoveryAction action, std::vector<ItemRecord>& outItems,
                                     std::string* errOut = nullptr);

bool storeWritable();
uint64_t storeVaultId();
const std::string& storePath();
const std::string& storeImportMessage();   // 本次启动的导入结果，未发现任务时为空

// 纯只读前置检查：交付游戏前确认当前装备库可写且装备仍在库中（零文件/云写入）。
bool storeCanRemove(uint32_t id);

// WAL（预写日志）：满 500 条标记待合并，关仓且空闲时切代；满 600 条或取空后立即尝试切代。
bool storeNeedsCheckpoint();
bool storeCheckpointIfNeeded();

// 关闭当前后端与库锁（供主菜单切换云存档模式前安全收尾）。
void storeShutdown();

}  // namespace gdia
