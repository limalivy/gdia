#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gdia {

struct ItemRecord;

// 在打开库前选定存储，返回本次会话的本机描述和图标缓存目录。
std::string prepareStore(const std::string& root, bool gameCloudEnabled);
bool storeUsesSteam();
bool storeWritable();
void requestIconCachePrune();   // 图标删除受阻后，请求按有效装备重试清理
bool iconCacheWritable();       // 清理受阻时允许显示图标，暂停新建缓存文件

// 先记下云模式的取回意图，再把装备交给游戏。中断后避免再次取回同一件。
bool storeBeginReturn(uint32_t id);
void storeFinishReturn();
uint32_t storeInterruptedReturn();

// WAL（预写日志）：满 1000 条标记待合并，关仓/空闲时合并回主库；满 1200 条强制合并。
const std::string& walPath();
size_t storeWalRecordCount();
bool storeNeedsCheckpoint();
bool storeCheckpointIfNeeded();
bool storeCheckpointNow();

struct WalConflictInfo {
    bool active = false;
    size_t addCount = 0;      // 冲突 WAL 中可抢救的新增装备数（已排除主库已有同件）
    size_t removeCount = 0;   // 冲突 WAL 中指向主库的删除/取回记录数
};
WalConflictInfo storeWalConflict();
// 解决主库与 WAL 不匹配：rescueAdds=true 抢救新增装备并入主库，false 仅保留主库并重置 WAL。
bool storeResolveWalConflict(bool rescueAdds, std::vector<ItemRecord>& rescued);

enum class PickupFile { Missing, Readable, Unreadable };
bool storeStagePickup(const ItemRecord& item);
PickupFile storeReadPickup(ItemRecord& item);
bool storeClearPickup();

}  // namespace gdia
