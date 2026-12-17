#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gdia {

struct ItemRecord;

enum class GameCloudState { Disabled, Enabled, Unknown };

// 在打开库前选定存储，返回本次会话的本机描述和图标缓存目录。
// legacyRoot 为只读旧版 GDIA 根目录（如 %LOCALAPPDATA%\GDIA），空字符串表示不执行旧目录迁移。
std::string prepareStore(const std::string& root, GameCloudState gameCloudState,
                         const std::string& legacyRoot = {});
bool storeUsesSteam();
bool storeWritable();
const std::string& storeImportMessage();   // 本次启动的导入结果，未发现任务时为空
void requestIconCachePrune();   // 图标删除受阻后，请求按有效装备重试清理
bool iconCacheWritable();       // 清理受阻时允许显示图标，暂停新建缓存文件

// 先记下云模式的取回意图，再把装备交给游戏。中断后避免再次取回同一件。
bool storeBeginReturn(uint32_t id);
void storeFinishReturn();
uint32_t storeInterruptedReturn();

// WAL（预写日志）：满 30 条标记待合并，关仓且空闲时合并回主库。满 50 条强制合并。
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

// 检测到更新版本存档（formatVer > 2 或 WAL version > 2）时返回对应版本号，0 表示无。
uint32_t storeUnsupportedVersion();

// 主存档存在无法自动补齐的损坏帧或双端锚点损坏时，只读展示抢救结果，待用户确认后再发布新一代。
struct StoreRescueInfo {
    bool active = false;
    size_t rescuedCount = 0;
    int damagedFrames = 0;
    bool anchorUnverified = false;
};
StoreRescueInfo storeRescueInfo();
bool storeConfirmRescue();

// 旧版 GDIA 云存档保护标记（gdia/items.gsv）异常状态：不影响 GDIB 正式主档安全。
enum class LegacyGuardKind { None, TombstoneMissing, LegacyChanged, UnknownSource };
struct LegacyGuardInfo {
    bool active = false;
    LegacyGuardKind kind = LegacyGuardKind::None;
    size_t addedCount = 0;     // 旧档中存在但当前 GDIB 库没有的装备数（可解析时）
    size_t missingCount = 0;   // 当前 GDIB 库存在但旧档没有的装备数（可解析时）
    std::string backupPath;    // 已保全的旧档冲突副本路径
};
LegacyGuardInfo storeLegacyGuardInfo();
// 用户确认后重锁旧版 gdia/items.gsv 墓碑（写回前复读校验，若期间再次变化则中止并刷新状态）。
bool storeRelockLegacyTombstone();

// 迁移或打开库时因保护护栏而暂停（如先收到墓碑未收到新主档、双本地库冲突等），返回简短原因。
const char* storeBlockReason();

enum class PickupFile { Missing, Readable, Unreadable };
bool storeStagePickup(const ItemRecord& item);
PickupFile storeReadPickup(ItemRecord& item);
bool storeClearPickup();

}  // namespace gdia
