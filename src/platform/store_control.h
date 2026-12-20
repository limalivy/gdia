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
uint64_t storeVaultId();
const std::string& storeImportMessage();   // 本次启动的导入结果，未发现任务时为空
void requestIconCachePrune();   // 图标删除受阻后，请求按有效装备重试清理
bool iconCacheWritable();       // 清理受阻时允许显示图标，暂停新建缓存文件

// 先记下本地或云模式的取回意图，再把装备交给游戏。中断后避免再次取回同一件。
bool storeBeginReturn(uint32_t id);
void storeFinishReturn();
uint32_t storeInterruptedReturn();

// WAL（预写日志）：满 500 条标记待合并，关仓且空闲时合并回主库；满 600 条强制合并。
const std::string& walPath();
size_t storeWalRecordCount();
bool storeNeedsCheckpoint();
bool storeCheckpointIfNeeded();
bool storeCheckpointNow();

// ---------------------------------------------------------------- 统一冲突、版本切换与滚动历史备份

enum class StoreConflictKind {
    None,
    VersionSwitched,        // 非阻塞：Steam 交付了完整版本 C，本机旧镜像 M 已归档至 history
    WalNewerThanMain,       // 阻塞：WAL 基线代数 > 主档代数（含 64 B 空头），疑为 Steam 半同步
    WalMismatch,            // 阻塞：主档与 WAL 基线不匹配（无已完成检查点证明）
    CloudWalMissing,        // 阻塞：云主档存在但云 WAL 缺失，本机镜像含绑定该主档的未合并 WAL
    CloudMainMissing,       // 阻塞：云端主档缺失（或仅剩 WAL），但本机保留有效镜像
    DamagedRescue,          // 阻塞：主档或 WAL 存在损坏/序号断档/未明残片，需人工确认
    PendingReturnUnresolved // 阻塞：存在未核对的取回意图（含跨分支/跨快照取回意图）
};

enum class StoreConflictAction {
    AdoptA,                 // 采用存档 A（Steam / 当前版本）
    AdoptB,                 // 采用存档 B（本机镜像 / 冲突 WAL 历史 / 选定历史备份）
    MergeUniqueAdds,        // 以 A 为基线，按多集合计数合并 B 中独有存活新增（绝不复活旧删除）
    ResolvePendingRemove,   // 未决取回：游戏里已有原件 → 从盒子移除并结案
    ResolvePendingKeep      // 未决取回：游戏里没有原件 → 保留在盒子中并结案
};

struct StoreItemPreview {
    uint32_t id = 0;
    bool hardcore = false;
    uint64_t timeMs = 0;    // >= 2020-01-01 为 Unix 毫秒，否则为旧版开机毫秒
    std::string baseRecord;
    std::string prefixRecord;
    std::string suffixRecord;
    std::string displayName;
};

struct StoreVaultSummary {
    bool valid = false;
    std::string label;
    std::string status;
    size_t totalCount = 0;
    size_t normalCount = 0;
    size_t hardcoreCount = 0;
    uint64_t vaultId = 0;
    uint64_t generation = 0;
    uint64_t snapshotId = 0;
    uint32_t nextId = 1;
    size_t walRecordCount = 0;
    int damagedFrames = 0;
    uint64_t lastItemTimeMs = 0; // 最近存入装备的 Unix 毫秒时间（旧数据为 0）
    uint64_t fileTimeMs = 0;     // 存档文件修改时间（Unix 毫秒，旧数据回退显示）
    std::vector<StoreItemPreview> lastItems; // 最近存入的 1~3 件（按 id 降序）
};

struct StoreDiffSummary {
    size_t onlyInACount = 0;
    size_t onlyInBCount = 0;
    size_t mergeableCount = 0;
    size_t skippedOldCount = 0;
    size_t skippedLimitCount = 0;
    size_t sameIdDiffCount = 0;
    size_t removedInACount = 0; // B 中存在但 A 中缺失的旧 ID（可能已在 A 侧取回/删除）
    size_t removedInBCount = 0; // A 中存在但 B 中缺失的旧 ID（可能已在 B 侧取回/删除）
    std::vector<StoreItemPreview> onlyInAPreview;
    std::vector<StoreItemPreview> onlyInBPreview;
    std::vector<StoreItemPreview> sameIdDiffPreview;
};

struct StorePendingReturnInfo {
    bool active = false;
    bool crossBranch = false;
    uint32_t itemId = 0;
    bool hardcore = false;
    uint64_t timeMs = 0;
    std::string baseRecord;
    std::string displayName;
    bool presentInCurrent = false;
    bool cleanupOnly = false; // 移除已持久化，只能重试清理取回凭据
    int stagedDecision = 0; // 阻塞冲突并存时已登记的核对决定：0=未决，-1=随裁决移除，+1=随裁决保留
};

struct StoreConflictReport {
    bool active = false;
    bool blocking = false;
    StoreConflictKind kind = StoreConflictKind::None;
    std::string title;
    std::string summary;
    std::string riskHint;
    std::string historyArchiveId;
    StoreVaultSummary sideA;
    StoreVaultSummary sideB;
    StoreDiffSummary diff;
    StorePendingReturnInfo pendingReturn;
    bool canWaitForSync = false;
    bool canAdoptA = false;
    bool canAdoptB = false;
    bool canMergeUniqueAdds = false;
};

struct StoreHistoryEntry {
    std::string id;
    std::string reason;
    uint64_t archivedTimeMs = 0;
    StoreVaultSummary summary;
};

// 获取当前统一的冲突/版本切换报告（只读快照，无副作用）。
StoreConflictReport storeConflictReport();
// 关闭非阻塞的版本切换提示条（不影响已落盘的 history 归档）。
void storeDismissVersionNotice();
// 执行统一冲突裁决：成功后 outItems 返回最新完整库存（供 lib::replaceAll 同步内存）。
bool storeResolveConflict(StoreConflictAction action, std::vector<ItemRecord>& outItems);
// 列出当前模式的滚动历史归档（按时间倒序，最多保留最近 10 份）。
std::vector<StoreHistoryEntry> storeListHistory();
// 只读对比当前库存与指定历史归档，生成用于游戏内对比弹窗的报告（不修改任何文件）。
bool storeBuildHistoryCompare(const std::string& historyId, StoreConflictReport& outReport);
// 从指定历史归档执行切换/合并（AdoptB=切回该历史，MergeUniqueAdds=合并该历史独有新增）。
bool storeApplyHistoryAction(const std::string& historyId, StoreConflictAction action,
                             std::vector<ItemRecord>& outItems);
// 关闭本地文件句柄与库锁（供主菜单切换云存档模式前安全收尾）。
void storeShutdown();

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
