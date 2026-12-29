// 装备存储实现：items.gsv（GSV2 双端锚定 + 自同步紧凑装备帧）+ items.wal（WAL v2 变长帧）+ items.desc.db（SQLite 描述缓存）。
// 首次加载 v1 定长主存档时自动单向升级至 v2；检测到更高版本号（v3+）时只读保护并提示升级工具。
// 规范见 docs/store-format.md，改格式前先读那一份。
#include "core/library.h"
#include "core/query.h"
#include "core/pinyin.h"
#include "core/store_port.h"
#include "core/text.h"

#include <windows.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "gdia.h"
#include "platform/steam_cloud.h"
#include "platform/store_control.h"
#include "platform/win_utf8.h"

namespace gdia {

namespace {

// ---------------------------------------------------------------- 格式常量与二进制头

// GSV2 主存档（同路径 items.gsv，通过文件头/尾魔数与 formatVer 区分版本）
const uint8_t kGsv2HeaderMagic[8] = {0x89, 'G', 'D', 'S', 'V', 0x00, 0x0D, 0x0A};
const uint8_t kGsv2FooterMagic[8] = {0x89, 'G', 'D', 'E', 'N', 'D', 0x0D, 0x0A};
const uint16_t kGsv2Version = 2;
const uint16_t kGsv2TombstoneVersion = 0xFFFEu;   // 永久保留：GDIA→GDIB 已迁移墓碑版本号（同时拦截线上 v1 与旧开发版 v2）
const size_t kGsv2AnchorSize = 64;
const char kGdibTombTag[8] = {'G', 'D', 'I', 'B', 'T', 'O', 'M', 'B'};
const uint16_t kGdibTombVer = 1;
const char kMigMetaMagic[8] = {'G', 'D', 'I', 'B', 'M', 'I', 'G', '1'};
const uint32_t kMigMetaVersion = 1;
const uint8_t kFrameSync[4] = {0x89, 'G', 'I', 0x0A};
const uint8_t kFrameVersion = 1;
const size_t kFrameHeaderSize = 16;
const size_t kFrameTailSize = 4;
const size_t kFrameOverhead = kFrameHeaderSize + kFrameTailSize;
const size_t kMinPayloadLen = 8;
const size_t kMaxPayloadLen = 4096;
const size_t kMaxStrV2 = 255;
const uint8_t kCtrlPickupUpperGuid = 0x7Fu;   // 特殊控制字节：pickup:{UPPER_GUID} 紧跟 16 字节原始 GUID 二进制

// WAL v2（同路径 items.wal）
const char kWalV2HeaderMagic[8] = {'G', 'D', 'I', 'A', 'W', 'H', '0', '2'};
const char kWalV2RecordMagic[8] = {'G', 'D', 'I', 'A', 'W', 'R', '0', '2'};
const uint32_t kWalV2Version = 2;
const size_t kWalHeaderSize = 64;
const size_t kWalRecordHeaderSize = 28;
const size_t kWalSoftThreshold = 500;
const size_t kWalHardThreshold = 600;

// V1 遗留常量（仅用于只读升级到 v2，绝无写回 v1 主档路径）
const char kV1Magic[8] = {'G', 'D', 'I', 'A', 'S', 'V', '0', '1'};
const uint32_t kV1Version = 1;
const uint32_t kV1BlockSize = 2048;
const uint32_t kV1HeaderSize = 64;
const uint32_t kV1SlotFree = 0;
const uint32_t kV1SlotUsed = 1;
const uint32_t kV1MaxStr = 128;
const char kWalV1HeaderMagic[8] = {'G', 'D', 'I', 'A', 'W', 'H', '0', '1'};
const char kWalV1RecordMagic[8] = {'G', 'D', 'I', 'A', 'W', 'R', '0', '1'};

enum WalOp : uint8_t {
    kWalOpAdd = 1,
    kWalOpRemove = 2,
    kWalOpCheckpoint = 3,
};

struct Gsv2Anchor {   // Header 与 Footer 共享同一 64 字节自然对齐布局
    uint8_t magic[8];
    uint16_t formatVer;
    uint16_t flags;
    uint32_t nextId;
    uint64_t vaultId;
    uint64_t generation;
    uint64_t snapshotId;
    uint64_t contentHash;
    uint64_t streamBytes;
    uint32_t itemCount;
    uint32_t crc32;
};
static_assert(sizeof(Gsv2Anchor) == 64, "GSV2 锚点必须是 64 字节");

struct Gsv2FrameHeader {   // 16 字节自然对齐帧头
    uint8_t sync[4];
    uint8_t frameVer;
    uint8_t frameFlags;
    uint16_t payLen;
    uint32_t itemId;
    uint32_t hdrCrc;
};
static_assert(sizeof(Gsv2FrameHeader) == 16, "GSV2 帧头必须是 16 字节");

struct WalHeaderV2 {   // 64 字节自然对齐
    char magic[8];
    uint32_t version;
    uint32_t headerCrc;   // 覆盖全 64 字节（计算时本字段置 0）
    uint64_t baseVaultId;
    uint64_t baseGeneration;
    uint64_t baseSnapshotId;
    uint64_t baseContentHash;
    uint32_t baseItemCount;
    uint32_t baseNextId;
    uint8_t reserved[8];
};
static_assert(sizeof(WalHeaderV2) == 64, "WAL v2 文件头必须是 64 字节");

struct WalCheckpointV2 {   // 24 字节
    uint64_t targetGeneration;
    uint64_t targetSnapshotId;
    uint64_t targetContentHash;
};
static_assert(sizeof(WalCheckpointV2) == 24, "WAL v2 检查点载荷必须是 24 字节");

struct V1Header {   // 64 字节（只读升级用）
    char magic[8];
    uint32_t version;
    uint32_t blockSize;
    uint32_t slotCount;
    uint32_t headerCrc;
    uint64_t createTimeMs;
    uint32_t nextId;
    uint8_t reserved[28];
};
static_assert(sizeof(V1Header) == 64, "v1 文件头必须是 64 字节");

struct WalHeaderV1 {   // 64 字节（只读升级用）
    char magic[8];
    uint32_t version;
    uint32_t headerCrc;
    uint64_t baseCreateTimeMs;
    uint32_t baseCrc32;
    uint32_t baseSlotCount;
    uint32_t baseNextId;
    uint8_t reserved[28];
};
static_assert(sizeof(WalHeaderV1) == 64, "WAL v1 文件头必须是 64 字节");

#pragma pack(push, 1)
struct WalRecordHeader {   // 28 字节（v1 与 v2 帧头布局相同，仅 sync 魔数与载荷上限不同）
    char sync[8];
    uint32_t seq;
    uint8_t op;
    uint8_t flags;
    uint16_t payloadLen;
    uint32_t itemId;
    uint32_t headerCrc;    // 覆盖 [0,20)
    uint32_t payloadCrc;   // 覆盖紧随其后的 payloadLen 字节
};
#pragma pack(pop)
static_assert(sizeof(WalRecordHeader) == 28, "WAL 帧头必须是 28 字节");

// 128 字节旧云键禁写墓碑（写到 gdia/items.gsv）：
// - 线上 v1 冷启动因魔数/块对齐不符直接暂停只读；
// - 旧开发版 7d21429 因 formatVer=0xFFFE > 2 直接暂停只读；
// - GDIB 可解析账号、目标库 ID 与原始源摘要，并校验整块 CRC32。
struct GdibTombstone {
    uint8_t magic[8];        // 0..8:   kGsv2HeaderMagic
    uint16_t formatVer;      // 8..10:  0xFFFE（永久保留）
    uint16_t tombVer;        // 10..12: 1
    uint32_t crc32;          // 12..16: 覆盖全 128 字节（计算时置 0）
    char tag[8];             // 16..24: "GDIBTOMB"
    uint64_t steamAccount;   // 24..32
    uint64_t targetVaultId;  // 32..40
    uint64_t sourceMainHash; // 40..48
    uint64_t sourceWalHash;  // 48..56
    uint64_t sourceMainSize; // 56..64
    char notice[64];         // 64..128: 人类可读提示
};
static_assert(sizeof(GdibTombstone) == 128, "GDIBTOMB 必须是 128 字节");

enum MigrationStage : uint32_t {
    kMigStageArchived = 1,      // 已归档原件，待提交目标主档
    kMigStageTargetWritten = 2, // 目标主档/WAL/meta 已提交，待写旧键墓碑
    kMigStageCompleted = 3,     // 墓碑已写，迁移闭环
};

enum MigrationFlags : uint32_t {
    kMigFlagSourceWasV1 = 1u << 0,
    kMigFlagExpectEmptyWal = 1u << 1,
    kMigFlagFromLocalLegacy = 1u << 2,
};

// 128 字节迁移凭据（本机 migration.receipt 与云端 gdib/migration.meta 共享布局）
struct MigrationMeta {
    char magic[8];             // 0..8:   "GDIBMIG1"
    uint32_t version;          // 8..12:  1
    uint32_t crc32;            // 12..16: 覆盖全 128 字节（计算时置 0）
    uint64_t steamAccount;     // 16..24
    uint64_t sourceMainHash;   // 24..32
    uint64_t sourceWalHash;    // 32..40
    uint64_t sourceMainSize;   // 40..48
    uint64_t targetVaultId;    // 48..56
    uint64_t targetGeneration; // 56..64
    uint64_t targetSnapshotId; // 64..72
    uint64_t targetContentHash;// 72..80
    uint32_t targetNextId;     // 80..84
    uint32_t stage;            // 84..88
    uint32_t sourceWalSize;    // 88..92
    uint32_t flags;            // 92..96
    uint64_t sourceMainHash2;  // 96..104: 第二独立 64 位摘要通道（合计 128 位）
    uint64_t sourceWalHash2;   // 104..112
    uint8_t reserved[16];      // 112..128
};
static_assert(sizeof(MigrationMeta) == 128, "MigrationMeta 必须是 128 字节");

// GSV2 规范固化的只读静态路径前缀表（基于 27,487 件真实装备存档统计定稿，永久冻结索引，0x7F 留给 pickup:{GUID}）
constexpr const char* kStaticPrefixes[] = {
    "",                                                 // 0x00: 无前缀兜底
    "records/",                                         // 0x01
    "records/items/",                                   // 0x02
    "records/items/lootaffixes/",                       // 0x03
    "records/items/lootaffixes/prefix/",                // 0x04
    "records/items/lootaffixes/suffix/",                // 0x05
    "records/items/lootaffixes/crafting/",              // 0x06
    "records/items/lootaffixes/completionrelics/",      // 0x07
    "records/items/lootaffixes/ascended/",              // 0x08
    "records/items/lootaffixes/ascended/mastery/",      // 0x09
    "records/items/lootaffixes/prefixunique/",          // 0x0A
    "records/items/lootaffixes/suffixunique/",          // 0x0B
    "records/items/gearweapons/",                       // 0x0C
    "records/items/gearweapons/melee2h/",               // 0x0D
    "records/items/gearweapons/focus/",                 // 0x0E
    "records/items/gearweapons/shields/",               // 0x0F
    "records/items/gearweapons/caster/",                // 0x10
    "records/items/gearweapons/guns2h/",                // 0x11
    "records/items/gearweapons/guns1h/",                // 0x12
    "records/items/gearweapons/swords1h/",              // 0x13
    "records/items/gearweapons/axe1h/",                 // 0x14
    "records/items/gearweapons/blunt1h/",               // 0x15
    "records/items/gearaccessories/",                   // 0x16
    "records/items/gearaccessories/medals/",            // 0x17
    "records/items/gearaccessories/necklaces/",         // 0x18
    "records/items/gearaccessories/rings/",             // 0x19
    "records/items/gearaccessories/waist/",             // 0x1A
    "records/items/gearshoulders/",                     // 0x1B
    "records/items/gearhead/",                          // 0x1C
    "records/items/gearrelic/",                         // 0x1D
    "records/items/geartorso/",                         // 0x1E
    "records/items/gearlegs/",                          // 0x1F
    "records/items/gearfeet/",                          // 0x20
    "records/items/gearhands/",                         // 0x21
    "records/items/upgraded/",                          // 0x22
    "records/items/upgraded/gearweapons/",              // 0x23
    "records/items/upgraded/gearweapons/melee2h/",      // 0x24
    "records/items/upgraded/gearweapons/shields/",      // 0x25
    "records/items/upgraded/gearweapons/focus/",        // 0x26
    "records/items/upgraded/gearweapons/caster/",       // 0x27
    "records/items/upgraded/gearweapons/swords1h/",     // 0x28
    "records/items/upgraded/gearweapons/axe1h/",        // 0x29
    "records/items/upgraded/gearweapons/blunt1h/",      // 0x2A
    "records/items/upgraded/gearweapons/guns1h/",       // 0x2B
    "records/items/upgraded/gearweapons/guns2h/",       // 0x2C
    "records/items/upgraded/gearaccessories/",          // 0x2D
    "records/items/upgraded/gearaccessories/medals/",   // 0x2E
    "records/items/upgraded/gearaccessories/necklaces/",// 0x2F
    "records/items/upgraded/gearaccessories/rings/",    // 0x30
    "records/items/upgraded/gearaccessories/waist/",    // 0x31
    "records/items/upgraded/gearshoulders/",            // 0x32
    "records/items/upgraded/gearhead/",                 // 0x33
    "records/items/upgraded/geartorso/",                // 0x34
    "records/items/upgraded/gearlegs/",                 // 0x35
    "records/items/upgraded/gearfeet/",                 // 0x36
    "records/items/upgraded/gearhands/",                // 0x37
    "records/items/awakened/",                          // 0x38
    "records/items/awakened/gearweapons/",              // 0x39
    "records/items/awakened/gearaccessories/",          // 0x3A
    "records/items/materia/",                           // 0x3B
    "records/items/enchantments/",                      // 0x3C
    "records/items/faction/",                           // 0x3D
    "records/items/misc/",                              // 0x3E
    "records/endlessdungeon/items/",                    // 0x3F
    "records/storyelements/",                           // 0x40
    "pickup:",                                          // 0x41
};
constexpr size_t kStaticPrefixCount = sizeof(kStaticPrefixes) / sizeof(kStaticPrefixes[0]);
static_assert(kStaticPrefixCount <= kCtrlPickupUpperGuid, "静态前缀表不得占用 0x7F 特殊控制字节");

// fieldMask 位分配（按真实存档字段非零/非空频率排序：低 7 位覆盖绝大多数装备使掩码仅占 1 字节；stackSize 默认 1 仅非 1 写出）
enum FieldBit : uint32_t {
    kBitPrefixRecord     = 1u << 0,   // 68.0%
    kBitSuffixRecord     = 1u << 1,   // 67.9%
    kBitCloudId          = 1u << 2,   // 52.3%
    kBitModifierRecord   = 1u << 3,   // 13.3%
    kBitRelicBonus       = 1u << 4,   //  6.5%
    kBitRawFlags         = 1u << 5,   // 专家模式高频，含完整 32 位 flags
    kBitAscendant1       = 1u << 6,   //  2.1%
    kBitSeedRerolls      = 1u << 7,   //  1.6%（对应 Replica+0x17C / IAGD RerollsUsed / 游戏 GetAffixRerolls，严禁互换位号）
    kBitRelicSeed        = 1u << 8,   //  1.3%
    kBitMateriaRecord    = 1u << 9,   //  0.9%
    kBitVar1             = 1u << 10,  //  0.5%
    kBitTransmuteRecord  = 1u << 11,  //  0.4%
    kBitStackSize        = 1u << 12,  // 默认 1，仅 stackSize != 1 时写出（无损支持 0 及任意 u32）
    kBitAffixRerolls     = 1u << 13,  //  0.1%（对应 Replica+0x180 / IAGD AffixRerollsUsed / 游戏 GetSeedRerolls，严禁互换位号）
    kBitEnchantmentRec   = 1u << 14,
    kBitEnchantmentSeed  = 1u << 15,
    kBitEnchantmentLevel = 1u << 16,
    kBitAscendant2       = 1u << 17,
    kBitMateriaCombines  = 1u << 18,
    kBitPrefixRarity     = 1u << 19,
    kBitMod              = 1u << 20,
    kBitReserved0        = 1u << 21,
    kBitReserved1        = 1u << 22,
    kBitReservedMask     = 0x7F800000u,   // bit 23..30 保留必须为 0
    kBitHasExtension     = 1u << 31,
};

// ---------------------------------------------------------------- 运行时状态

HANDLE g_file = INVALID_HANDLE_VALUE;
HANDLE g_walFile = INVALID_HANDLE_VALUE;
HANDLE g_storeLock = INVALID_HANDLE_VALUE;
bool g_steamMode = false;
bool g_steamAvailable = false;
bool g_steamLoaded = false;
bool g_steamMainCommitted = false;
bool g_steamReadOnly = false;
bool g_walMismatch = false;
bool g_walReadError = false;
bool g_localMainLoaded = false;
bool g_repairPending = false;
uint32_t g_unsupportedVersion = 0;
uint64_t g_steamAccount = 0;
std::string g_root;
GameCloudState g_importMode = GameCloudState::Unknown;
bool g_checkImport = false;
std::string g_importMessage;
std::string g_legacyRoot;      // 只读旧版 GDIA 根目录（绝不向此目录写入或删除）
std::string g_storeDir;
std::string g_legacyStoreDir;  // 只读旧版 GDIA 当前模式目录（本地=g_legacyRoot，Steam=g_legacyRoot\steam\<id>）
bool g_storeModeUnknown = false;
std::string g_blockReason;

// Steam 迁移与旧云键保护状态
bool g_needFirstCommitTombstone = false;
bool g_hasCloudMigrationMeta = false;
MigrationMeta g_cloudMigrationMeta{};
bool g_hasLocalReceipt = false;
MigrationMeta g_localReceipt{};
bool g_hasPendingLegacyMigration = false;
std::vector<uint8_t> g_pendingLegacyMain;
std::vector<uint8_t> g_pendingLegacyWal;
bool g_pendingLegacyWalPresent = false;
bool g_pendingLegacyWalReadOk = true;
bool g_pendingLegacyFromLocal = false;
std::string g_pendingLegacySourceDir;

struct LegacyGuardState {
    bool active = false;
    LegacyGuardKind kind = LegacyGuardKind::None;
    size_t addedCount = 0;
    size_t missingCount = 0;
    std::string backupPath;
    uint64_t observedHash1 = 0;
    uint64_t observedHash2 = 0;
    size_t observedSize = 0;
};
LegacyGuardState g_legacyGuard;

// Steam 内存快照与待定备份状态（推迟到完整校验后才决定是否更新本机备份）
std::vector<uint8_t> g_steamBytes;
std::vector<uint8_t> g_walBytes;
std::vector<uint8_t> g_steamDiskBackup;
std::vector<uint8_t> g_walDiskBackup;
bool g_steamDiskBackupReadable = false;
bool g_walDiskBackupReadable = false;
bool g_steamBackupSynced = false;
bool g_walBackupSynced = false;
bool g_walFileInitialized = false;
bool g_steamMigratedLegacy = false;

// GSV2 主档紧凑载荷池：把全部装备的 Compact Payload 连续存放在单一 arena 中，
// 按 itemId 升序维护 16B 索引槽（50 万件约占 ~38 MiB，替代原 50 万次独立 vector 分配 + 双哈希表的 ~590 MiB）。
struct CompactPayloadTable {
    struct Slot {
        uint32_t id = 0;
        uint32_t offset = 0;
        uint16_t length = 0;
        uint16_t reserved = 0;
        uint32_t payCrc = 0;
    };
    std::vector<uint8_t> arena;
    std::vector<Slot> slots;

    void clear() {
        std::vector<uint8_t>().swap(arena);
        std::vector<Slot>().swap(slots);
    }
    size_t size() const { return slots.size(); }
    bool empty() const { return slots.empty(); }

    const Slot* find(uint32_t id) const {
        auto it = std::lower_bound(slots.begin(), slots.end(), id,
                                   [](const Slot& s, uint32_t key) { return s.id < key; });
        return (it != slots.end() && it->id == id) ? &(*it) : nullptr;
    }
    bool contains(uint32_t id) const { return find(id) != nullptr; }
    const uint8_t* dataOf(const Slot& s) const { return arena.data() + s.offset; }

    void appendRaw(uint32_t id, const uint8_t* data, uint16_t len, uint32_t payCrc) {
        const uint32_t off = static_cast<uint32_t>(arena.size());
        if (len > 0) arena.insert(arena.end(), data, data + len);
        slots.push_back(Slot{id, off, len, 0, payCrc});
    }

    void finalizeSorted() {
        bool strictlySorted = true;
        for (size_t i = 1; i < slots.size(); ++i) {
            if (slots[i].id <= slots[i - 1].id) {
                strictlySorted = false;
                break;
            }
        }
        if (strictlySorted) return;
        std::stable_sort(slots.begin(), slots.end(),
                         [](const Slot& a, const Slot& b) { return a.id < b.id; });
        // 重复 id 保留后者（与 parseGsv2File / map 覆盖语义一致）
        size_t w = 0;
        for (size_t i = 0; i < slots.size(); ++i) {
            if (w > 0 && slots[w - 1].id == slots[i].id) {
                slots[w - 1] = slots[i];
            } else {
                slots[w++] = slots[i];
            }
        }
        slots.resize(w);
    }

    std::unordered_map<uint32_t, std::vector<uint8_t>> toMap() const {
        std::unordered_map<uint32_t, std::vector<uint8_t>> m;
        m.reserve(slots.size() * 2 + 1);
        for (const auto& s : slots) {
            const uint8_t* p = dataOf(s);
            m.emplace(s.id, std::vector<uint8_t>(p, p + s.length));
        }
        return m;
    }
};

// GSV2 主档元数据与内存镜像
uint64_t g_vaultId = 0;
uint64_t g_generation = 0;
uint64_t g_snapshotId = 0;
uint64_t g_contentHash = 0;
uint32_t g_mainItemCount = 0;
uint32_t g_nextId = 1;
uint32_t g_mainBaseNextId = 1;
CompactPayloadTable g_mainPayloads;   // 主档内各装备 Compact Payload 紧凑池

// 重试同一次提交时沿用同一 targetSnapshotId（评审 §2.1）
uint64_t g_pendingTargetGen = 0;
uint64_t g_pendingTargetHash = 0;
uint64_t g_pendingTargetSnap = 0;

// WAL 内存增量
uint32_t g_walSeq = 0;
size_t g_walRecordCount = 0;
int g_walDamaged = 0;
bool g_walNeedsCheckpoint = false;
std::unordered_map<uint32_t, std::vector<uint8_t>> g_walItems;   // WAL 中未合并装备 Compact Payload
std::unordered_set<uint32_t> g_walRemoved;                       // WAL 中删除的主库装备 ID

struct WalConflictState {
    bool active = false;
    size_t removeCount = 0;
    std::vector<ItemRecord> rescueItems;
    std::vector<uint8_t> rawWal;
    std::vector<uint8_t> rawMain;
    bool sourceIsV1 = false;
};
WalConflictState g_walConflict;

struct RescueState {
    bool active = false;
    size_t rescuedCount = 0;
    int damagedFrames = 0;
    bool anchorUnverified = false;
    std::vector<uint8_t> rawMain;
    std::vector<uint8_t> rawWal;
    bool sourceIsV1 = false;
};
RescueState g_rescue;

struct UnifiedConflictState {
    StoreConflictReport report;
    std::vector<uint8_t> rawMainA;
    std::vector<uint8_t> rawWalA;
    std::vector<uint8_t> rawMainB;
    std::vector<uint8_t> rawWalB;
    std::vector<ItemRecord> itemsA;
    std::vector<ItemRecord> itemsB;
    std::unordered_map<uint32_t, std::vector<uint8_t>> payloadsA;
    std::unordered_map<uint32_t, std::vector<uint8_t>> payloadsB;
    uint32_t nextIdA = 1;
    uint32_t nextIdB = 1;
    uint32_t initialNextIdA = 1;
    uint64_t liveGen = 0;
    uint64_t liveSnap = 0;
    uint32_t liveWalSeq = 0;
    uint32_t liveNextId = 1;
    size_t liveWalCount = 0;
    int stagedPendingDecision = 0; // 0=未决，-1=随裁决移除，+1=随裁决保留
    uint32_t stagedPendingItemId = 0;
    uint32_t stagedPendingSlotCrc = 0;
    bool sideAClean = false;
    bool sideBClean = false;
    bool walRescuePreview = false; // 无本机镜像时，显式构造的冲突日志抢救候选
    uint32_t pendingRescueId = 0; // 冲突日志中的待核对原件在候选 B 中分配的新编号
    bool cloudMainMissingMirror = false;
};
UnifiedConflictState g_conflictState;
StorePendingReturnInfo g_pendingReturnInfo;
uint32_t g_pendingReturnSlotCrc = 0;
bool g_crossBranchReturn = false;

std::string g_returnFile;
uint32_t g_returnIntent = 0;
bool g_unreadableIntent = false;
std::string g_storeFile;
std::string g_walFilePath;
std::string g_descFile;
int g_damaged = 0;
bool g_layoutVerified = false;
bool g_descNeedsPrune = false;
std::atomic<bool> g_descIdentityBlocked{false}; // 身份未核实或修复失败时不向 UI 提供旧行

// ---------------------------------------------------------------- 基础工具

constexpr uint64_t kMinWallClockTimeMs = 1577836800000ULL;   // 2020-01-01 00:00:00 UTC
constexpr size_t kMaxHistoryEntries = 10;
constexpr size_t kMaxDiffPreviewItems = 50;

bool isWallClockTimeMs(uint64_t ms) { return ms >= kMinWallClockTimeMs; }

uint64_t fileTimeToUnixMs(const FILETIME& ft) {
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
    return ticks > kEpochDiff100ns ? (ticks - kEpochDiff100ns) / 10000ULL : 0ULL;
}

uint64_t currentWallTimeMs() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return fileTimeToUnixMs(ft);
}

std::wstring toWidePath(const std::string& s) {
    return platform::win_utf8::toWide(s);
}

std::string wideToUtf8(const wchar_t* ws) {
    return platform::win_utf8::toUtf8(ws);
}

std::string toUtf8Path(const std::string& s) {
    const std::string utf8 = platform::win_utf8::pathToUtf8(s);
    return utf8.empty() ? s : utf8;
}

uint64_t fileWriteTimeMs(const std::string& path) {
    const std::wstring wpath = toWidePath(path);
    if (wpath.empty()) return 0;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(wpath.c_str(), GetFileExInfoStandard, &data)) return 0;
    return fileTimeToUnixMs(data.ftLastWriteTime);
}

uint64_t steamFileTimeMs(const char* key) {
    const int64_t sec = steam_cloud::fileTimestamp(key);
    return sec > 0 ? static_cast<uint64_t>(sec) * 1000ULL : 0ULL;
}

std::string formatLocalStampCompact(uint64_t unixMs) {
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
    const uint64_t ticks = unixMs * 10000ULL + kEpochDiff100ns;
    FILETIME utc{}, loc{};
    utc.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFu);
    utc.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    SYSTEMTIME st{};
    if (FileTimeToLocalFileTime(&utc, &loc) && FileTimeToSystemTime(&loc, &st)) {
        char buf[32] = {};
        snprintf(buf, sizeof(buf), "%04u%02u%02u_%02u%02u%02u",
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return buf;
    }
    return std::to_string(unixMs);
}

sqlite3* openDescDb(const std::string& path, int flags, int* rcOut = nullptr) {
    const std::string utf8 = toUtf8Path(path);
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(utf8.c_str(), &db, flags, nullptr);
    if (rcOut) *rcOut = rc;
    if (rc != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return nullptr;
    }
    return db;
}

DescQueryError classifyDescSqliteError(int rc, const std::string& path) {
    const int primary = rc & 0xFF;
    if (primary == SQLITE_BUSY || primary == SQLITE_LOCKED) return DescQueryError::BusyOrLocked;
    if (primary == SQLITE_CORRUPT || primary == SQLITE_NOTADB || primary == SQLITE_FORMAT ||
        primary == SQLITE_SCHEMA) {
        return DescQueryError::CorruptOrBad;
    }
    const std::wstring wpath = toWidePath(path);
    if (!wpath.empty()) {
        const DWORD attr = GetFileAttributesW(wpath.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            const DWORD we = GetLastError();
            if (we == ERROR_FILE_NOT_FOUND || we == ERROR_PATH_NOT_FOUND) return DescQueryError::Missing;
            if (we == ERROR_SHARING_VIOLATION || we == ERROR_LOCK_VIOLATION) return DescQueryError::BusyOrLocked;
            return DescQueryError::IoOrOther;
        }
        HANDLE probe = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (probe == INVALID_HANDLE_VALUE) {
            const DWORD we = GetLastError();
            if (we == ERROR_SHARING_VIOLATION || we == ERROR_LOCK_VIOLATION) return DescQueryError::BusyOrLocked;
            return DescQueryError::IoOrOther;
        }
        CloseHandle(probe);
    }
    return DescQueryError::IoOrOther;
}

uint32_t crc32Update(uint32_t state, const uint8_t* p, size_t n) {
    static uint32_t table[8][256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[0][i] = c;
        }
        for (int t = 1; t < 8; ++t)
            for (uint32_t i = 0; i < 256; ++i)
                table[t][i] = (table[t - 1][i] >> 8) ^ table[0][table[t - 1][i] & 0xFF];
        init = true;
    }
    uint32_t c = state;
    while (n >= 8) {
        uint32_t lo = 0, hi = 0;
        memcpy(&lo, p, 4);
        memcpy(&hi, p + 4, 4);
        c ^= lo;
        c = table[7][c & 0xFF] ^ table[6][(c >> 8) & 0xFF] ^ table[5][(c >> 16) & 0xFF] ^
            table[4][c >> 24] ^ table[3][hi & 0xFF] ^ table[2][(hi >> 8) & 0xFF] ^
            table[1][(hi >> 16) & 0xFF] ^ table[0][hi >> 24];
        p += 8;
        n -= 8;
    }
    while (n--) c = table[0][(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c;
}

uint32_t crc32(const uint8_t* p, size_t n) {
    return crc32Update(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

uint64_t splitMix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

uint64_t generateRandom64() {
    using RtlGenRandomFn = BOOLEAN(WINAPI*)(PVOID, ULONG);
    static RtlGenRandomFn rtlRandom = []() -> RtlGenRandomFn {
        HMODULE mod = GetModuleHandleA("advapi32.dll");
        if (!mod) mod = LoadLibraryA("advapi32.dll");
        return mod ? reinterpret_cast<RtlGenRandomFn>(reinterpret_cast<void*>(GetProcAddress(mod, "SystemFunction036")))
                   : nullptr;
    }();
    uint64_t v = 0;
    if (rtlRandom && rtlRandom(&v, sizeof(v)) && v != 0) return v;
    static std::atomic<uint64_t> seq{1};
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    v = splitMix64(static_cast<uint64_t>(qpc.QuadPart) ^ t ^
                   (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                   static_cast<uint64_t>(GetCurrentThreadId()) ^ seq.fetch_add(1, std::memory_order_relaxed));
    return v ? v : 1ULL;
}

// 独立 64-bit 逻辑内容摘要（仅依赖按 itemId 升序排列的 ID、载荷长度、原始载荷，绝不含帧尾 CRC）
uint64_t computeContentHash(const std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>>& ordered) {
    uint64_t h = 0xCBF29CE484222325ULL;
    auto mixBytes = [&h](const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 0x100000001B3ULL;
        }
    };
    const uint64_t count = ordered.size();
    mixBytes(reinterpret_cast<const uint8_t*>(&count), sizeof(count));
    for (const auto& entry : ordered) {
        const uint32_t id = entry.first;
        const uint32_t len = static_cast<uint32_t>(entry.second->size());
        mixBytes(reinterpret_cast<const uint8_t*>(&id), sizeof(id));
        mixBytes(reinterpret_cast<const uint8_t*>(&len), sizeof(len));
        if (len > 0) mixBytes(entry.second->data(), len);
        h = splitMix64(h);
    }
    return splitMix64(h ^ 0x4753563248415348ULL);
}

uint64_t computeContentHashFromMap(const std::unordered_map<uint32_t, std::vector<uint8_t>>& items) {
    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> ordered;
    ordered.reserve(items.size());
    for (const auto& kv : items) ordered.emplace_back(kv.first, &kv.second);
    std::sort(ordered.begin(), ordered.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return computeContentHash(ordered);
}

uint64_t computeContentHashTable(const CompactPayloadTable& table) {
    uint64_t h = 0xCBF29CE484222325ULL;
    auto mixBytes = [&h](const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 0x100000001B3ULL;
        }
    };
    const uint64_t count = table.slots.size();
    mixBytes(reinterpret_cast<const uint8_t*>(&count), sizeof(count));
    for (const auto& s : table.slots) {
        const uint32_t id = s.id;
        const uint32_t len = s.length;
        mixBytes(reinterpret_cast<const uint8_t*>(&id), sizeof(id));
        mixBytes(reinterpret_cast<const uint8_t*>(&len), sizeof(len));
        if (len > 0) mixBytes(table.dataOf(s), len);
        h = splitMix64(h);
    }
    return splitMix64(h ^ 0x4753563248415348ULL);
}

bool missingFile(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool readDiskBytesAllowEmpty(const std::string& path, std::vector<uint8_t>& bytes, bool& missing) {
    bytes.clear();
    missing = false;
    const std::wstring wpath = toWidePath(path);
    if (wpath.empty()) return false;
    const HANDLE file = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (missingFile(GetLastError())) {
            missing = true;
            return true;
        }
        return false;
    }
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart >= 0 &&
              static_cast<uint64_t>(size.QuadPart) <= steam_cloud::kMaxBytes;
    if (ok && size.QuadPart > 0) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) &&
             got == bytes.size();
    }
    CloseHandle(file);
    return ok;
}

bool readDiskBytes(const std::string& path, std::vector<uint8_t>& bytes) {
    bool missing = false;
    if (!readDiskBytesAllowEmpty(path, bytes, missing)) return false;
    return missing || !bytes.empty();
}

bool writeDiskFile(const std::string& path, const void* bytes, DWORD size) {
    const std::wstring wpath = toWidePath(path);
    if (wpath.empty()) return false;
    const HANDLE file = CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    const bool ok = (size == 0 || (WriteFile(file, bytes, size, &put, nullptr) && put == size)) &&
                    FlushFileBuffers(file) != 0;
    CloseHandle(file);
    return ok;
}

bool writeDiskBytes(const std::string& path, const void* bytes, DWORD size) {
    const std::string tmp = path + ".tmp";
    const std::wstring wtmp = toWidePath(tmp);
    const std::wstring wpath = toWidePath(path);
    if (!wtmp.empty() && !wpath.empty() && writeDiskFile(tmp, bytes, size) &&
        MoveFileExW(wtmp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    if (!wtmp.empty()) DeleteFileW(wtmp.c_str());
    return false;
}

bool removeDiskFile(const std::string& path) {
    const std::wstring wpath = toWidePath(path);
    if (wpath.empty()) return false;
    return DeleteFileW(wpath.c_str()) || missingFile(GetLastError());
}

// ---------------------------------------------------------------- 强摘要、墓碑、迁移凭据与严格归档

struct Hash128 {
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    bool operator==(const Hash128& o) const { return h1 == o.h1 && h2 == o.h2; }
    bool operator!=(const Hash128& o) const { return !(*this == o); }
};

Hash128 computeStrongHash128(const std::vector<uint8_t>& bytes) {
    uint64_t a = 0xCBF29CE484222325ULL ^ splitMix64(bytes.size());
    uint64_t b = 0x9E3779B97F4A7C15ULL ^ splitMix64(bytes.size() ^ 0xA5A5A5A5A5A5A5A5ULL);
    size_t i = 0;
    while (i + 8 <= bytes.size()) {
        uint64_t w = 0;
        memcpy(&w, bytes.data() + i, 8);
        a ^= splitMix64(w + i);
        a *= 0x100000001B3ULL;
        b ^= splitMix64(w ^ (b >> 17) ^ static_cast<uint64_t>(i * 0x9E3779B9ULL));
        b = (b << 29) | (b >> 35);
        i += 8;
    }
    for (; i < bytes.size(); ++i) {
        a ^= bytes[i];
        a *= 0x100000001B3ULL;
        b ^= splitMix64(static_cast<uint64_t>(bytes[i]) + (i << 8));
    }
    const uint32_t c = crc32(bytes.data(), bytes.size());
    return {splitMix64(a ^ c), splitMix64(b ^ (static_cast<uint64_t>(c) << 32) ^ bytes.size())};
}

std::string hashHex16(uint64_t h) {
    char buf[17] = {};
    snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::vector<uint8_t> makeGdibTombstone(uint64_t steamAccount, uint64_t targetVaultId,
                                       uint64_t sourceMainHash, uint64_t sourceWalHash,
                                       uint64_t sourceMainSize) {
    GdibTombstone t{};
    memcpy(t.magic, kGsv2HeaderMagic, 8);
    t.formatVer = kGsv2TombstoneVersion;
    t.tombVer = kGdibTombVer;
    t.crc32 = 0;
    memcpy(t.tag, kGdibTombTag, 8);
    t.steamAccount = steamAccount;
    t.targetVaultId = targetVaultId;
    t.sourceMainHash = sourceMainHash;
    t.sourceWalHash = sourceWalHash;
    t.sourceMainSize = sourceMainSize;
    snprintf(t.notice, sizeof(t.notice), "GDIB: migrated to gdib/items.gsv. Update GDIB.dll.");
    t.crc32 = crc32(reinterpret_cast<const uint8_t*>(&t), sizeof(t));
    std::vector<uint8_t> out(sizeof(t));
    memcpy(out.data(), &t, sizeof(t));
    return out;
}

bool parseGdibTombstone(const std::vector<uint8_t>& bytes, GdibTombstone& out) {
    if (bytes.size() != sizeof(GdibTombstone)) return false;
    memcpy(&out, bytes.data(), sizeof(out));
    if (memcmp(out.magic, kGsv2HeaderMagic, 8) != 0) return false;
    if (out.formatVer != kGsv2TombstoneVersion || out.tombVer != kGdibTombVer) return false;
    if (memcmp(out.tag, kGdibTombTag, 8) != 0) return false;
    GdibTombstone tmp = out;
    tmp.crc32 = 0;
    return crc32(reinterpret_cast<const uint8_t*>(&tmp), sizeof(tmp)) == out.crc32;
}

bool isGdibTombstone(const std::vector<uint8_t>& bytes) {
    GdibTombstone t{};
    return parseGdibTombstone(bytes, t);
}

std::vector<uint8_t> makeMigrationMetaBytes(const MigrationMeta& in) {
    MigrationMeta m = in;
    memcpy(m.magic, kMigMetaMagic, 8);
    m.version = kMigMetaVersion;
    m.crc32 = 0;
    m.crc32 = crc32(reinterpret_cast<const uint8_t*>(&m), sizeof(m));
    std::vector<uint8_t> out(sizeof(m));
    memcpy(out.data(), &m, sizeof(m));
    return out;
}

bool parseMigrationMetaBytes(const std::vector<uint8_t>& bytes, MigrationMeta& out) {
    if (bytes.size() != sizeof(MigrationMeta)) return false;
    memcpy(&out, bytes.data(), sizeof(out));
    if (memcmp(out.magic, kMigMetaMagic, 8) != 0 || out.version != kMigMetaVersion) return false;
    MigrationMeta tmp = out;
    tmp.crc32 = 0;
    return crc32(reinterpret_cast<const uint8_t*>(&tmp), sizeof(tmp)) == out.crc32;
}

std::string localReceiptPath(const std::string& dir) { return dir + "\\migration.receipt"; }

bool readLocalReceipt(const std::string& dir, MigrationMeta& out) {
    std::vector<uint8_t> raw;
    bool missing = false;
    if (!readDiskBytesAllowEmpty(localReceiptPath(dir), raw, missing) || missing) return false;
    return parseMigrationMetaBytes(raw, out);
}

bool writeLocalReceipt(const std::string& dir, const MigrationMeta& meta) {
    const auto bytes = makeMigrationMetaBytes(meta);
    const std::string path = localReceiptPath(dir);
    if (!writeDiskBytes(path, bytes.data(), static_cast<DWORD>(bytes.size()))) return false;
    std::vector<uint8_t> check;
    bool missing = false;
    return readDiskBytesAllowEmpty(path, check, missing) && !missing && check == bytes;
}

// 严格归档原件：逐字节校验已有归档，若已有同名无关文件则按摘要另存，写后必须回读校验一致。
bool archiveOriginalBytes(const std::string& dir, const std::string& stem, const std::string& ext,
                          const std::vector<uint8_t>& bytes, std::string* outPath = nullptr) {
    if (dir.empty() || bytes.empty()) return false;
    const Hash128 h = computeStrongHash128(bytes);
    const std::string basePath = dir + "\\" + stem + ext;
    auto tryPath = [&](const std::string& p, bool& alreadyMatched) -> bool {
        alreadyMatched = false;
        const std::wstring wp = toWidePath(p);
        const DWORD attrs = wp.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wp.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
            if (attrs & FILE_ATTRIBUTE_DIRECTORY) return false;
            std::vector<uint8_t> existing;
            bool missing = false;
            if (!readDiskBytesAllowEmpty(p, existing, missing) || missing) return false;
            if (existing == bytes) {
                alreadyMatched = true;
                if (outPath) *outPath = p;
                return true;
            }
            return false;
        }
        if (!missingFile(GetLastError())) return false;
        if (!writeDiskBytes(p, bytes.data(), static_cast<DWORD>(bytes.size()))) return false;
        std::vector<uint8_t> check;
        bool missing = false;
        if (!readDiskBytesAllowEmpty(p, check, missing) || missing || check != bytes) {
            removeDiskFile(p);
            return false;
        }
        if (outPath) *outPath = p;
        return true;
    };

    const std::wstring wbase = toWidePath(basePath);
    const DWORD baseAttrs = wbase.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wbase.c_str());
    if (baseAttrs != INVALID_FILE_ATTRIBUTES && (baseAttrs & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }

    bool matched = false;
    if (tryPath(basePath, matched)) return true;

    const std::string hashTag = hashHex16(h.h1);
    const std::string hashedBase = dir + "\\" + stem + "." + hashTag + ext;
    if (tryPath(hashedBase, matched)) return true;
    for (int idx = 2; idx <= 32; ++idx) {
        const std::string candidate = dir + "\\" + stem + "." + hashTag + "." + std::to_string(idx) + ext;
        if (tryPath(candidate, matched)) return true;
    }
    return false;
}

bool isLegacyLibraryLocked(const std::string& legacyDir) {
    if (legacyDir.empty()) return false;
    const std::string lockPath = legacyDir + "\\library.lock";
    const std::wstring wlock = toWidePath(lockPath);
    if (wlock.empty()) return false;
    const DWORD attrs = GetFileAttributesW(wlock.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES && missingFile(GetLastError())) return false;
    const HANDLE h = CreateFileW(wlock.c_str(), GENERIC_READ, 0, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return false;
    }
    const DWORD err = GetLastError();
    return err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION;
}

// ---------------------------------------------------------------- 版本前向兼容探测（v3+ 拦截）

bool parseTwoDigits(uint8_t hi, uint8_t lo, uint32_t& out) {
    if (hi < '0' || hi > '9' || lo < '0' || lo > '9') return false;
    out = static_cast<uint32_t>((hi - '0') * 10 + (lo - '0'));
    return true;
}

uint32_t detectUnsupportedMainVersion(const std::vector<uint8_t>& bytes) {
    if (bytes.size() >= 12) {
        // 1) GSV2 家族头魔数：{0x89,'G','D','S','V',0x00,0x0D,0x0A} + u16 formatVer
        if (memcmp(bytes.data(), kGsv2HeaderMagic, 8) == 0) {
            uint16_t ver = 0;
            memcpy(&ver, bytes.data() + 8, 2);
            if (ver > kGsv2Version) return ver;
        }
        // 2) 未来变体：{0x89,'G','D','S','V',<'3'..'9'>,0x0D,0x0A}
        if (bytes[0] == 0x89 && memcmp(bytes.data() + 1, "GDSV", 4) == 0 &&
            bytes[6] == 0x0D && bytes[7] == 0x0A && bytes[5] >= '3' && bytes[5] <= '9') {
            uint16_t ver = 0;
            memcpy(&ver, bytes.data() + 8, 2);
            const uint32_t digitVer = static_cast<uint32_t>(bytes[5] - '0');
            return (ver > kGsv2Version && ver <= 9999) ? ver : digitVer;
        }
        // 3) 旧系魔数升版：GDIASV03... 或 GDIASV01 + u32 version > 2
        if (memcmp(bytes.data(), "GDIASV", 6) == 0) {
            uint32_t magicVer = 0;
            const bool hasMagicVer = parseTwoDigits(bytes[6], bytes[7], magicVer);
            uint32_t hdrVer = 0;
            memcpy(&hdrVer, bytes.data() + 8, 4);
            if (hdrVer > kGsv2Version && hdrVer <= 9999) return hdrVer;
            if (hasMagicVer && magicVer > kGsv2Version) return magicVer;
        }
    }
    // 4) 文件头损坏时再探查末尾 64 B Footer 的版本号
    if (bytes.size() >= kGsv2AnchorSize) {
        const uint8_t* tail = bytes.data() + bytes.size() - kGsv2AnchorSize;
        if (memcmp(tail, kGsv2FooterMagic, 8) == 0) {
            uint16_t ver = 0;
            memcpy(&ver, tail + 8, 2);
            if (ver > kGsv2Version) return ver;
        }
    }
    return 0;
}

uint32_t detectUnsupportedWalVersion(const std::vector<uint8_t>& bytes) {
    if (bytes.size() >= 12 &&
        (memcmp(bytes.data(), "GDIAWH", 6) == 0 || memcmp(bytes.data(), "GDIBWH", 6) == 0)) {
        uint32_t magicVer = 0;
        const bool hasMagicVer = parseTwoDigits(bytes[6], bytes[7], magicVer);
        uint32_t hdrVer = 0;
        memcpy(&hdrVer, bytes.data() + 8, 4);
        if (hdrVer > kWalV2Version && hdrVer <= 9999) return hdrVer;
        if (hasMagicVer && magicVer > kWalV2Version) return magicVer;
    }
    return 0;
}

// ---------------------------------------------------------------- V1 遗留只读编解码（仅升级用）

void putU32Le(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
}

struct V1Rd {
    const uint8_t* p;
    size_t left;
    bool ok = true;

    uint32_t u32() {
        if (left < 4) { ok = false; return 0; }
        uint32_t x = 0;
        memcpy(&x, p, 4);
        p += 4;
        left -= 4;
        return x;
    }
    uint64_t u64() {
        const uint64_t lo = u32();
        const uint64_t hi = u32();
        return lo | (hi << 32);
    }
    std::string str() {
        if (left < 1) { ok = false; return {}; }
        const uint32_t n = *p++;
        left--;
        if (n > kV1MaxStr || left < n) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p), n);
        p += n;
        left -= n;
        return s;
    }
};

// 全字段保真解码 v1 装备载荷（保留完整 rawFlags、reserved0、reserved1）
bool decodeV1Payload(const uint8_t* p, uint32_t len, ItemRecord& r) {
    V1Rd rd{p, len};
    r = ItemRecord{};
    r.id = rd.u32();
    r.rawFlags = rd.u32();
    r.hardcore = (r.rawFlags & 1u) != 0;
    r.seed = rd.u32();
    r.seedRerolls = rd.u32();
    r.affixRerolls = rd.u32();
    r.relicSeed = rd.u32();
    r.enchantmentSeed = rd.u32();
    r.enchantmentLevel = rd.u32();
    r.var1 = rd.u32();
    r.stackSize = rd.u32();
    r.materiaCombines = rd.u32();
    r.prefixRarity = rd.u32();
    r.timeMs = rd.u64();
    r.reserved0 = rd.u32();
    r.reserved1 = rd.u32();
    r.baseRecord = rd.str();
    r.prefixRecord = rd.str();
    r.suffixRecord = rd.str();
    r.modifierRecord = rd.str();
    r.materiaRecord = rd.str();
    r.relicBonus = rd.str();
    r.enchantmentRecord = rd.str();
    r.transmuteRecord = rd.str();
    r.ascendant1 = rd.str();
    r.ascendant2 = rd.str();
    r.mod = rd.str();
    r.cloudId = rd.str();
    return rd.ok;
}

bool validV1Header(const V1Header& h) {
    return memcmp(h.magic, kV1Magic, 8) == 0 && h.version == kV1Version &&
           h.blockSize == kV1BlockSize && h.headerCrc == crc32(reinterpret_cast<const uint8_t*>(&h), 20);
}

bool isV1MainBytes(const std::vector<uint8_t>& bytes) {
    if (bytes.size() < kV1HeaderSize) return false;
    if (memcmp(bytes.data(), kV1Magic, 8) != 0) return false;
    uint32_t ver = 0;
    memcpy(&ver, bytes.data() + 8, 4);
    return ver == kV1Version;
}

const char* decodeV1UsedSlot(uint8_t* block, ItemRecord& item) {
    uint32_t len = 0, crc = 0;
    memcpy(&len, block + 4, 4);
    memcpy(&crc, block + 8, 4);
    if (len > kV1BlockSize - 12) return "长度非法";
    memset(block + 8, 0, 4);
    if (crc32(block, kV1BlockSize) != crc) return "校验失败";
    if (!decodeV1Payload(block + 12, len, item) || item.id == 0 ||
        item.id == (std::numeric_limits<uint32_t>::max)()) return "内容解析失败";
    return nullptr;
}

bool validWalHeaderV1(const WalHeaderV1& raw) {
    if (memcmp(raw.magic, kWalV1HeaderMagic, 8) != 0 || raw.version != kV1Version) return false;
    WalHeaderV1 copy = raw;
    const uint32_t saved = copy.headerCrc;
    copy.headerCrc = 0;
    return crc32(reinterpret_cast<const uint8_t*>(&copy), sizeof(copy)) == saved;
}

// ---------------------------------------------------------------- GSV2 紧凑载荷编解码

void putVarU32(std::vector<uint8_t>& v, uint32_t x) {
    while (x >= 0x80u) {
        v.push_back(static_cast<uint8_t>((x & 0x7Fu) | 0x80u));
        x >>= 7;
    }
    v.push_back(static_cast<uint8_t>(x));
}

void putVarU64(std::vector<uint8_t>& v, uint64_t x) {
    while (x >= 0x80ULL) {
        v.push_back(static_cast<uint8_t>((x & 0x7FULL) | 0x80ULL));
        x >>= 7;
    }
    v.push_back(static_cast<uint8_t>(x));
}

bool parseUpperHexNibble(char c, uint8_t& out) {
    if (c >= '0' && c <= '9') { out = static_cast<uint8_t>(c - '0'); return true; }
    if (c >= 'A' && c <= 'F') { out = static_cast<uint8_t>(c - 'A' + 10); return true; }
    return false;
}

// 尝试将标准大写 "pickup:{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" 压为 16 字节二进制（40B → 17B，100% 无损）
bool tryEncodePickupUpperGuid(std::string_view sv, uint8_t out[16]) {
    if (sv.size() != 45 || sv.substr(0, 8) != "pickup:{" || sv[44] != '}') return false;
    if (sv[16] != '-' || sv[21] != '-' || sv[26] != '-' || sv[31] != '-') return false;
    static constexpr uint8_t kHexOffsets[16] = {8, 10, 12, 14, 17, 19, 22, 24, 27, 29, 32, 34, 36, 38, 40, 42};
    for (int i = 0; i < 16; ++i) {
        uint8_t hi = 0, lo = 0;
        if (!parseUpperHexNibble(sv[kHexOffsets[i]], hi) ||
            !parseUpperHexNibble(sv[kHexOffsets[i] + 1], lo))
            return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string decodePickupUpperGuid(const uint8_t in[16]) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out = "pickup:{";
    out.reserve(45);
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out.push_back('-');
        out.push_back(kHex[(in[i] >> 4) & 0xFu]);
        out.push_back(kHex[in[i] & 0xFu]);
    }
    out.push_back('}');
    return out;
}

bool putCompactStr(std::vector<uint8_t>& v, const std::string& s) {
    if (s.size() > kMaxStrV2) {
        logf("STORE 字段超长（%zu > %zu）：%s", s.size(), kMaxStrV2, s.substr(0, 40).c_str());
        return false;
    }
    std::string_view sv(s);
    uint8_t guid[16];
    if (tryEncodePickupUpperGuid(sv, guid)) {
        v.push_back(kCtrlPickupUpperGuid);
        v.insert(v.end(), guid, guid + 16);
        return true;
    }
    uint8_t ctrl = 0;
    if (sv.size() >= 4 && sv.substr(sv.size() - 4) == ".dbr") {
        ctrl |= 0x80u;
        sv.remove_suffix(4);
    }
    size_t bestIdx = 0;
    size_t bestLen = 0;
    for (size_t i = 1; i < kStaticPrefixCount; ++i) {
        const std::string_view pref(kStaticPrefixes[i]);
        if (pref.size() > bestLen && sv.size() >= pref.size() && sv.substr(0, pref.size()) == pref) {
            bestIdx = i;
            bestLen = pref.size();
        }
    }
    ctrl |= static_cast<uint8_t>(bestIdx & 0x7Fu);
    sv.remove_prefix(bestLen);
    if (sv.size() > 255) return false;
    v.push_back(ctrl);
    v.push_back(static_cast<uint8_t>(sv.size()));
    v.insert(v.end(), sv.begin(), sv.end());
    return true;
}

struct CompactRd {
    const uint8_t* p;
    size_t left;
    bool ok = true;

    uint32_t u32Fixed() {
        if (left < 4) { ok = false; return 0; }
        uint32_t x = 0;
        memcpy(&x, p, 4);
        p += 4;
        left -= 4;
        return x;
    }
    uint32_t varU32() {
        uint32_t res = 0;
        int shift = 0;
        for (int i = 0; i < 5; ++i) {
            if (left < 1) { ok = false; return 0; }
            const uint8_t b = *p++;
            --left;
            if (i == 4 && (b & 0xF0u) != 0) { ok = false; return 0; }
            res |= static_cast<uint32_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) return res;
            shift += 7;
        }
        ok = false;
        return 0;
    }
    uint64_t varU64() {
        uint64_t res = 0;
        int shift = 0;
        for (int i = 0; i < 10; ++i) {
            if (left < 1) { ok = false; return 0; }
            const uint8_t b = *p++;
            --left;
            if (i == 9 && (b & 0xFEu) != 0) { ok = false; return 0; }
            res |= static_cast<uint64_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) return res;
            shift += 7;
        }
        ok = false;
        return 0;
    }
    std::string compactStr() {
        if (left < 1) { ok = false; return {}; }
        const uint8_t ctrl = *p++;
        --left;
        if (ctrl == kCtrlPickupUpperGuid) {
            if (left < 16) { ok = false; return {}; }
            std::string out = decodePickupUpperGuid(p);
            p += 16;
            left -= 16;
            return out;
        }
        if (left < 1) { ok = false; return {}; }
        const uint8_t bodyLen = *p++;
        --left;
        const size_t prefIdx = ctrl & 0x7Fu;
        const bool hasDbr = (ctrl & 0x80u) != 0;
        if (prefIdx >= kStaticPrefixCount || left < bodyLen) { ok = false; return {}; }
        const std::string_view pref(kStaticPrefixes[prefIdx]);
        const size_t total = pref.size() + bodyLen + (hasDbr ? 4u : 0u);
        if (total > kMaxStrV2) { ok = false; return {}; }
        std::string out;
        out.reserve(total);
        out.append(pref.data(), pref.size());
        out.append(reinterpret_cast<const char*>(p), bodyLen);
        if (hasDbr) out.append(".dbr", 4);
        p += bodyLen;
        left -= bodyLen;
        return out;
    }
};

bool validUnknownExtBytes(const std::vector<uint8_t>& ext) {
    if (ext.empty()) return true;
    CompactRd rd{ext.data(), ext.size()};
    while (rd.left > 0 && rd.ok) {
        rd.varU32();   // tag
        const uint32_t len = rd.varU32();
        if (!rd.ok || len > rd.left) return false;
        rd.p += len;
        rd.left -= len;
    }
    return rd.ok && rd.left == 0;
}

bool encodeCompactPayload(const ItemRecord& r, std::vector<uint8_t>& v) {
    v.clear();
    if (r.baseRecord.empty()) return false;
    if (!validUnknownExtBytes(r.unknownExt)) return false;

    const uint32_t flags = (r.rawFlags & ~1u) | (r.hardcore ? 1u : 0u);
    uint32_t mask = 0;
    if (!r.prefixRecord.empty()) mask |= kBitPrefixRecord;
    if (!r.suffixRecord.empty()) mask |= kBitSuffixRecord;
    if (!r.cloudId.empty()) mask |= kBitCloudId;
    if (!r.modifierRecord.empty()) mask |= kBitModifierRecord;
    if (!r.relicBonus.empty()) mask |= kBitRelicBonus;
    if (flags != 0) mask |= kBitRawFlags;
    if (!r.ascendant1.empty()) mask |= kBitAscendant1;
    if (r.seedRerolls != 0) mask |= kBitSeedRerolls;
    if (r.relicSeed != 0) mask |= kBitRelicSeed;
    if (!r.materiaRecord.empty()) mask |= kBitMateriaRecord;
    if (r.var1 != 0) mask |= kBitVar1;
    if (!r.transmuteRecord.empty()) mask |= kBitTransmuteRecord;
    if (r.stackSize != 1) mask |= kBitStackSize;
    if (r.affixRerolls != 0) mask |= kBitAffixRerolls;
    if (!r.enchantmentRecord.empty()) mask |= kBitEnchantmentRec;
    if (r.enchantmentSeed != 0) mask |= kBitEnchantmentSeed;
    if (r.enchantmentLevel != 0) mask |= kBitEnchantmentLevel;
    if (!r.ascendant2.empty()) mask |= kBitAscendant2;
    if (r.materiaCombines != 0) mask |= kBitMateriaCombines;
    if (r.prefixRarity != 0) mask |= kBitPrefixRarity;
    if (!r.mod.empty()) mask |= kBitMod;
    if (r.reserved0 != 0) mask |= kBitReserved0;
    if (r.reserved1 != 0) mask |= kBitReserved1;
    if (!r.unknownExt.empty()) mask |= kBitHasExtension;

    v.reserve(128);
    putVarU32(v, mask);
    putU32Le(v, r.seed);
    putVarU64(v, r.timeMs);
    if (!putCompactStr(v, r.baseRecord)) return false;

    if (mask & kBitPrefixRecord) { if (!putCompactStr(v, r.prefixRecord)) return false; }
    if (mask & kBitSuffixRecord) { if (!putCompactStr(v, r.suffixRecord)) return false; }
    if (mask & kBitCloudId) { if (!putCompactStr(v, r.cloudId)) return false; }
    if (mask & kBitModifierRecord) { if (!putCompactStr(v, r.modifierRecord)) return false; }
    if (mask & kBitRelicBonus) { if (!putCompactStr(v, r.relicBonus)) return false; }
    if (mask & kBitRawFlags) putVarU32(v, flags);
    if (mask & kBitAscendant1) { if (!putCompactStr(v, r.ascendant1)) return false; }
    if (mask & kBitSeedRerolls) putVarU32(v, r.seedRerolls);
    if (mask & kBitRelicSeed) putU32Le(v, r.relicSeed);
    if (mask & kBitMateriaRecord) { if (!putCompactStr(v, r.materiaRecord)) return false; }
    if (mask & kBitVar1) putVarU32(v, r.var1);
    if (mask & kBitTransmuteRecord) { if (!putCompactStr(v, r.transmuteRecord)) return false; }
    if (mask & kBitStackSize) putVarU32(v, r.stackSize);
    if (mask & kBitAffixRerolls) putVarU32(v, r.affixRerolls);
    if (mask & kBitEnchantmentRec) { if (!putCompactStr(v, r.enchantmentRecord)) return false; }
    if (mask & kBitEnchantmentSeed) putU32Le(v, r.enchantmentSeed);
    if (mask & kBitEnchantmentLevel) putVarU32(v, r.enchantmentLevel);
    if (mask & kBitAscendant2) { if (!putCompactStr(v, r.ascendant2)) return false; }
    if (mask & kBitMateriaCombines) putVarU32(v, r.materiaCombines);
    if (mask & kBitPrefixRarity) putVarU32(v, r.prefixRarity);
    if (mask & kBitMod) { if (!putCompactStr(v, r.mod)) return false; }
    if (mask & kBitReserved0) putVarU32(v, r.reserved0);
    if (mask & kBitReserved1) putVarU32(v, r.reserved1);
    if (mask & kBitHasExtension) v.insert(v.end(), r.unknownExt.begin(), r.unknownExt.end());

    if (v.size() < kMinPayloadLen || v.size() > kMaxPayloadLen) {
        logf("STORE 载荷长度越界（%zu，范围 [%zu, %zu]）", v.size(), kMinPayloadLen, kMaxPayloadLen);
        return false;
    }
    return true;
}

bool decodeCompactPayload(const uint8_t* p, size_t len, uint32_t itemId, ItemRecord& r) {
    if (len < kMinPayloadLen || len > kMaxPayloadLen) return false;
    CompactRd rd{p, len};
    r = ItemRecord{};
    r.id = itemId;
    r.stackSize = 1;   // 默认值 1；若 kBitStackSize 置位则覆写为真实值（含 0）
    const uint32_t mask = rd.varU32();
    if (!rd.ok || (mask & kBitReservedMask) != 0) return false;

    r.seed = rd.u32Fixed();
    r.timeMs = rd.varU64();
    r.baseRecord = rd.compactStr();
    if (!rd.ok || r.baseRecord.empty()) return false;

    if (mask & kBitPrefixRecord) r.prefixRecord = rd.compactStr();
    if (mask & kBitSuffixRecord) r.suffixRecord = rd.compactStr();
    if (mask & kBitCloudId) r.cloudId = rd.compactStr();
    if (mask & kBitModifierRecord) r.modifierRecord = rd.compactStr();
    if (mask & kBitRelicBonus) r.relicBonus = rd.compactStr();
    if (mask & kBitRawFlags) {
        r.rawFlags = rd.varU32();
        r.hardcore = (r.rawFlags & 1u) != 0;
    }
    if (mask & kBitAscendant1) r.ascendant1 = rd.compactStr();
    if (mask & kBitSeedRerolls) r.seedRerolls = rd.varU32();
    if (mask & kBitRelicSeed) r.relicSeed = rd.u32Fixed();
    if (mask & kBitMateriaRecord) r.materiaRecord = rd.compactStr();
    if (mask & kBitVar1) r.var1 = rd.varU32();
    if (mask & kBitTransmuteRecord) r.transmuteRecord = rd.compactStr();
    if (mask & kBitStackSize) r.stackSize = rd.varU32();
    if (mask & kBitAffixRerolls) r.affixRerolls = rd.varU32();
    if (mask & kBitEnchantmentRec) r.enchantmentRecord = rd.compactStr();
    if (mask & kBitEnchantmentSeed) r.enchantmentSeed = rd.u32Fixed();
    if (mask & kBitEnchantmentLevel) r.enchantmentLevel = rd.varU32();
    if (mask & kBitAscendant2) r.ascendant2 = rd.compactStr();
    if (mask & kBitMateriaCombines) r.materiaCombines = rd.varU32();
    if (mask & kBitPrefixRarity) r.prefixRarity = rd.varU32();
    if (mask & kBitMod) r.mod = rd.compactStr();
    if (mask & kBitReserved0) r.reserved0 = rd.varU32();
    if (mask & kBitReserved1) r.reserved1 = rd.varU32();
    if (!rd.ok) return false;

    if (mask & kBitHasExtension) {
        if (rd.left == 0) return false;
        const uint8_t* extStart = rd.p;
        const size_t extLen = rd.left;
        while (rd.left > 0 && rd.ok) {
            rd.varU32();   // tag
            const uint32_t tlvLen = rd.varU32();
            if (!rd.ok || tlvLen > rd.left) return false;
            rd.p += tlvLen;
            rd.left -= tlvLen;
        }
        if (!rd.ok || rd.left != 0) return false;
        r.unknownExt.assign(extStart, extStart + extLen);
    }
    return rd.ok && rd.left == 0;
}

// ---------------------------------------------------------------- GSV2 帧与锚点构建/解析

Gsv2FrameHeader makeFrameHeader(uint32_t itemId, uint16_t payLen) {
    Gsv2FrameHeader hdr{};
    memcpy(hdr.sync, kFrameSync, 4);
    hdr.frameVer = kFrameVersion;
    hdr.frameFlags = 0;
    hdr.payLen = payLen;
    hdr.itemId = itemId;
    hdr.hdrCrc = crc32(reinterpret_cast<const uint8_t*>(&hdr), 12);
    return hdr;
}

uint32_t computeFramePayCrc(uint32_t itemId, const uint8_t* data, size_t len) {
    const Gsv2FrameHeader hdr = makeFrameHeader(itemId, static_cast<uint16_t>(len));
    uint32_t st = crc32Update(0xFFFFFFFFu, reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr));
    if (len > 0 && data) st = crc32Update(st, data, len);
    return st ^ 0xFFFFFFFFu;
}

uint32_t computeFramePayCrc(uint32_t itemId, const std::vector<uint8_t>& payload) {
    return computeFramePayCrc(itemId, payload.data(), payload.size());
}

CompactPayloadTable tableFromMap(const std::unordered_map<uint32_t, std::vector<uint8_t>>& map) {
    CompactPayloadTable t;
    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> ordered;
    ordered.reserve(map.size());
    size_t totalBytes = 0;
    for (const auto& kv : map) {
        ordered.emplace_back(kv.first, &kv.second);
        totalBytes += kv.second.size();
    }
    std::sort(ordered.begin(), ordered.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    t.slots.reserve(ordered.size());
    t.arena.reserve(totalBytes);
    for (const auto& e : ordered) {
        const uint32_t payCrc = computeFramePayCrc(e.first, *e.second);
        t.appendRaw(e.first, e.second->data(), static_cast<uint16_t>(e.second->size()), payCrc);
    }
    return t;
}

CompactPayloadTable mergeTableWithWal(const CompactPayloadTable& base,
                                      const std::unordered_set<uint32_t>& removed,
                                      const std::unordered_map<uint32_t, std::vector<uint8_t>>& added) {
    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> walSorted;
    walSorted.reserve(added.size());
    size_t addedBytes = 0;
    for (const auto& kv : added) {
        walSorted.emplace_back(kv.first, &kv.second);
        addedBytes += kv.second.size();
    }
    std::sort(walSorted.begin(), walSorted.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    CompactPayloadTable out;
    out.slots.reserve(base.size() + walSorted.size());
    out.arena.reserve(base.arena.size() + addedBytes);

    size_t bi = 0, wi = 0;
    while (bi < base.slots.size() || wi < walSorted.size()) {
        if (wi == walSorted.size() || (bi < base.slots.size() && base.slots[bi].id < walSorted[wi].first)) {
            const auto& s = base.slots[bi++];
            if (removed.count(s.id)) continue;
            out.appendRaw(s.id, base.dataOf(s), s.length, s.payCrc);
        } else if (bi < base.slots.size() && base.slots[bi].id == walSorted[wi].first) {
            ++bi;
            const auto& w = walSorted[wi++];
            const uint32_t payCrc = computeFramePayCrc(w.first, *w.second);
            out.appendRaw(w.first, w.second->data(), static_cast<uint16_t>(w.second->size()), payCrc);
        } else {
            const auto& w = walSorted[wi++];
            const uint32_t payCrc = computeFramePayCrc(w.first, *w.second);
            out.appendRaw(w.first, w.second->data(), static_cast<uint16_t>(w.second->size()), payCrc);
        }
    }
    return out;
}

bool liveContains(uint32_t id) {
    if (g_walItems.count(id)) return true;
    if (g_walRemoved.count(id)) return false;
    return g_mainPayloads.contains(id);
}

bool livePayCrc(uint32_t id, uint32_t& crcOut) {
    const auto wit = g_walItems.find(id);
    if (wit != g_walItems.end()) {
        crcOut = computeFramePayCrc(id, wit->second);
        return true;
    }
    if (g_walRemoved.count(id)) return false;
    if (const auto* slot = g_mainPayloads.find(id)) {
        crcOut = slot->payCrc;
        return true;
    }
    return false;
}

size_t liveCount() {
    size_t n = g_mainPayloads.size();
    if (n >= g_walRemoved.size()) n -= g_walRemoved.size();
    else n = 0;
    for (const auto& kv : g_walItems) {
        if (!g_mainPayloads.contains(kv.first) || g_walRemoved.count(kv.first)) ++n;
    }
    return n;
}

bool liveIsEmpty() { return liveCount() == 0; }

// 主档与 WAL 读取均有字节上限。普通库存按最坏的增量大小快速放行，只有接近上限才核算实际净增量。
bool fitsNextSnapshot(size_t payloadSize) {
    size_t bytes = 2 * kGsv2AnchorSize + g_mainPayloads.arena.size() +
                   (g_mainPayloads.size() + 1) * kFrameOverhead + payloadSize;
    if (bytes + g_walItems.size() * (kMaxPayloadLen + kFrameOverhead) <= steam_cloud::kMaxBytes)
        return true;
    for (uint32_t id : g_walRemoved) {
        if (const auto* old = g_mainPayloads.find(id)) bytes -= kFrameOverhead + old->length;
    }
    for (const auto& [id, payload] : g_walItems) {
        if (const auto* old = g_mainPayloads.find(id)) bytes -= kFrameOverhead + old->length;
        bytes += kFrameOverhead + payload.size();
    }
    if (bytes <= steam_cloud::kMaxBytes) return true;
    logf("STORE 合并后主档将超过 100 MiB（%zu 字节），拒绝新增并保留原件", bytes);
    return false;
}

void appendGsv2FrameRaw(std::vector<uint8_t>& out, uint32_t itemId, const uint8_t* payload, size_t payLen,
                        uint32_t* payCrcOut = nullptr) {
    const Gsv2FrameHeader hdr = makeFrameHeader(itemId, static_cast<uint16_t>(payLen));
    uint32_t st = crc32Update(0xFFFFFFFFu, reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr));
    if (payLen > 0) st = crc32Update(st, payload, payLen);
    const uint32_t payCrc = st ^ 0xFFFFFFFFu;
    if (payCrcOut) *payCrcOut = payCrc;

    const size_t base = out.size();
    out.resize(base + kFrameHeaderSize + payLen + kFrameTailSize);
    memcpy(out.data() + base, &hdr, kFrameHeaderSize);
    if (payLen > 0) memcpy(out.data() + base + kFrameHeaderSize, payload, payLen);
    memcpy(out.data() + base + kFrameHeaderSize + payLen, &payCrc, kFrameTailSize);
}

void appendGsv2Frame(std::vector<uint8_t>& out, uint32_t itemId, const std::vector<uint8_t>& payload,
                     uint32_t* payCrcOut = nullptr) {
    appendGsv2FrameRaw(out, itemId, payload.data(), payload.size(), payCrcOut);
}

Gsv2Anchor makeAnchor(const uint8_t magic[8], uint32_t nextId, uint64_t vaultId, uint64_t generation,
                      uint64_t snapshotId, uint64_t contentHash, uint64_t streamBytes, uint32_t itemCount) {
    Gsv2Anchor a{};
    memcpy(a.magic, magic, 8);
    a.formatVer = kGsv2Version;
    a.flags = 0;
    a.nextId = nextId;
    a.vaultId = vaultId;
    a.generation = generation;
    a.snapshotId = snapshotId;
    a.contentHash = contentHash;
    a.streamBytes = streamBytes;
    a.itemCount = itemCount;
    a.crc32 = crc32(reinterpret_cast<const uint8_t*>(&a), 60);
    return a;
}

bool validAnchor(const Gsv2Anchor& a, const uint8_t expectedMagic[8]) {
    return memcmp(a.magic, expectedMagic, 8) == 0 && a.formatVer == kGsv2Version && a.flags == 0 &&
           a.vaultId != 0 && a.generation != 0 && a.snapshotId != 0 &&
           a.crc32 == crc32(reinterpret_cast<const uint8_t*>(&a), 60);
}

bool anchorsConsistent(const Gsv2Anchor& h, const Gsv2Anchor& f) {
    return h.formatVer == f.formatVer && h.flags == f.flags && h.nextId == f.nextId &&
           h.vaultId == f.vaultId && h.generation == f.generation && h.snapshotId == f.snapshotId &&
           h.contentHash == f.contentHash && h.streamBytes == f.streamBytes && h.itemCount == f.itemCount;
}

std::vector<uint8_t> buildGsv2SnapshotFromTable(const CompactPayloadTable& table,
                                                uint32_t nextId, uint64_t vaultId, uint64_t generation,
                                                uint64_t snapshotId, uint64_t* contentHashOut = nullptr) {
    const uint64_t contentHash = computeContentHashTable(table);
    if (contentHashOut) *contentHashOut = contentHash;

    const size_t estStream = table.arena.size() + table.slots.size() * kFrameOverhead;
    std::vector<uint8_t> out;
    out.reserve(kGsv2AnchorSize * 2 + estStream);
    out.resize(kGsv2AnchorSize, 0);
    for (const auto& s : table.slots) {
        appendGsv2FrameRaw(out, s.id, table.dataOf(s), s.length);
    }

    const uint64_t streamBytes = out.size() - kGsv2AnchorSize;
    const uint32_t itemCount = static_cast<uint32_t>(table.slots.size());
    const Gsv2Anchor hdr = makeAnchor(kGsv2HeaderMagic, nextId, vaultId, generation, snapshotId,
                                      contentHash, streamBytes, itemCount);
    const Gsv2Anchor ftr = makeAnchor(kGsv2FooterMagic, nextId, vaultId, generation, snapshotId,
                                      contentHash, streamBytes, itemCount);
    memcpy(out.data(), &hdr, kGsv2AnchorSize);
    const size_t ftrOff = out.size();
    out.resize(ftrOff + kGsv2AnchorSize);
    memcpy(out.data() + ftrOff, &ftr, kGsv2AnchorSize);
    return out;
}

std::vector<uint8_t> buildGsv2Snapshot(const std::unordered_map<uint32_t, std::vector<uint8_t>>& items,
                                       uint32_t nextId, uint64_t vaultId, uint64_t generation,
                                       uint64_t snapshotId, uint64_t* contentHashOut = nullptr) {
    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> ordered;
    ordered.reserve(items.size());
    size_t estStream = 0;
    for (const auto& kv : items) {
        ordered.emplace_back(kv.first, &kv.second);
        estStream += kFrameOverhead + kv.second.size();
    }
    std::sort(ordered.begin(), ordered.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    const uint64_t contentHash = computeContentHash(ordered);
    if (contentHashOut) *contentHashOut = contentHash;

    std::vector<uint8_t> out;
    out.reserve(kGsv2AnchorSize * 2 + estStream);
    out.resize(kGsv2AnchorSize, 0);
    for (const auto& entry : ordered) appendGsv2Frame(out, entry.first, *entry.second);

    const uint64_t streamBytes = out.size() - kGsv2AnchorSize;
    const uint32_t itemCount = static_cast<uint32_t>(ordered.size());
    const Gsv2Anchor hdr = makeAnchor(kGsv2HeaderMagic, nextId, vaultId, generation, snapshotId,
                                      contentHash, streamBytes, itemCount);
    const Gsv2Anchor ftr = makeAnchor(kGsv2FooterMagic, nextId, vaultId, generation, snapshotId,
                                      contentHash, streamBytes, itemCount);
    memcpy(out.data(), &hdr, kGsv2AnchorSize);
    const size_t ftrOff = out.size();
    out.resize(ftrOff + kGsv2AnchorSize);
    memcpy(out.data() + ftrOff, &ftr, kGsv2AnchorSize);
    return out;
}

bool validFrameHeaderAt(const std::vector<uint8_t>& bytes, size_t pos, size_t limit, Gsv2FrameHeader& hdr) {
    if (pos + kFrameHeaderSize > limit) return false;
    if (memcmp(bytes.data() + pos, kFrameSync, 4) != 0) return false;
    memcpy(&hdr, bytes.data() + pos, kFrameHeaderSize);
    if (hdr.frameVer != kFrameVersion || hdr.frameFlags != 0) return false;
    if (hdr.payLen < kMinPayloadLen || hdr.payLen > kMaxPayloadLen) return false;
    if (hdr.itemId == 0 || hdr.itemId == (std::numeric_limits<uint32_t>::max)()) return false;
    return crc32(reinterpret_cast<const uint8_t*>(&hdr), 12) == hdr.hdrCrc;
}

// 四重联锁校验：只有帧头、帧尾 payCrc 与载荷解码全过，才算重同步命中真帧
bool validCompleteFrameAt(const std::vector<uint8_t>& bytes, size_t pos, size_t limit, Gsv2FrameHeader& hdr,
                          ItemRecord& item, uint32_t& payCrcOut) {
    if (!validFrameHeaderAt(bytes, pos, limit, hdr)) return false;
    const size_t frameSize = kFrameOverhead + hdr.payLen;
    if (pos + frameSize > limit) return false;
    uint32_t storedCrc = 0;
    memcpy(&storedCrc, bytes.data() + pos + kFrameHeaderSize + hdr.payLen, kFrameTailSize);
    const uint32_t actualCrc = crc32(bytes.data() + pos, kFrameHeaderSize + hdr.payLen);
    if (actualCrc != storedCrc) return false;
    if (!decodeCompactPayload(bytes.data() + pos + kFrameHeaderSize, hdr.payLen, hdr.itemId, item)) return false;
    payCrcOut = storedCrc;
    return true;
}

bool looksLikeBoundaryAt(const std::vector<uint8_t>& bytes, size_t pos, size_t streamEnd) {
    if (pos == streamEnd) return true;
    Gsv2FrameHeader nextHdr{};
    if (validFrameHeaderAt(bytes, pos, streamEnd, nextHdr)) return true;
    if (pos + kGsv2AnchorSize <= bytes.size()) {
        Gsv2Anchor ftr{};
        memcpy(&ftr, bytes.data() + pos, kGsv2AnchorSize);
        if (validAnchor(ftr, kGsv2FooterMagic)) return true;
    }
    return false;
}

struct Gsv2ParseResult {
    bool headerValid = false;
    bool footerValid = false;
    bool anchorsMatch = false;
    bool anchorTrusted = false;
    Gsv2Anchor anchor{};
    bool exactComplete = false;
    bool singleEndRepairable = false;
    int damagedFrames = 0;
    bool duplicateIds = false;
    std::vector<ItemRecord> items;
    CompactPayloadTable payloads;
    uint32_t maxItemId = 0;
};

Gsv2ParseResult parseGsv2File(const std::vector<uint8_t>& bytes) {
    Gsv2ParseResult res;
    Gsv2Anchor hdr{};
    Gsv2Anchor ftr{};
    if (bytes.size() >= kGsv2AnchorSize) {
        memcpy(&hdr, bytes.data(), kGsv2AnchorSize);
        res.headerValid = validAnchor(hdr, kGsv2HeaderMagic);
        memcpy(&ftr, bytes.data() + bytes.size() - kGsv2AnchorSize, kGsv2AnchorSize);
        res.footerValid = validAnchor(ftr, kGsv2FooterMagic);
    }

    if (res.headerValid && res.footerValid) {
        if (anchorsConsistent(hdr, ftr)) {
            res.anchorsMatch = true;
            res.anchorTrusted = true;
            res.anchor = hdr;
        } else {
            res.anchorsMatch = false;
            res.anchorTrusted = false;
        }
    } else if (res.headerValid) {
        res.anchorTrusted = true;
        res.anchor = hdr;
    } else if (res.footerValid) {
        res.anchorTrusted = true;
        res.anchor = ftr;
    }

    size_t scanStart = res.headerValid ? kGsv2AnchorSize : 0;
    size_t scanEnd = res.footerValid ? (bytes.size() - kGsv2AnchorSize) : bytes.size();
    // 仅头损坏但文件长度正好匹配 Footer 的 streamBytes + 128：直接从偏移 64 扫流（跳过受损的 64B 头，免误记 1 个坏帧）
    if (!res.headerValid && res.footerValid && bytes.size() == kGsv2AnchorSize * 2 + ftr.streamBytes) {
        scanStart = kGsv2AnchorSize;
        scanEnd = kGsv2AnchorSize + static_cast<size_t>(ftr.streamBytes);
    } else if (res.headerValid && !res.footerValid &&
               bytes.size() >= kGsv2AnchorSize + hdr.streamBytes &&
               bytes.size() <= kGsv2AnchorSize * 2 + hdr.streamBytes) {
        // 仅尾损坏或尾半截：先只扫描 Header 声明的 streamBytes 区间（避免把受损 Footer 字节错计为坏帧）
        scanStart = kGsv2AnchorSize;
        scanEnd = kGsv2AnchorSize + static_cast<size_t>(hdr.streamBytes);
    }
    if (scanStart > scanEnd) scanStart = scanEnd;

    // 预分配容量：避免 50 万件解析过程中 vector 反复扩容重分配
    if (res.anchorTrusted && res.anchor.itemCount > 0 && res.anchor.itemCount <= 2000000u) {
        res.items.reserve(res.anchor.itemCount);
        res.payloads.slots.reserve(res.anchor.itemCount);
    }
    if (scanEnd > scanStart) {
        res.payloads.arena.reserve(scanEnd - scanStart);
    }

    auto resyncFrom = [&](size_t from) -> size_t {
        for (size_t scan = from; scan + kFrameOverhead + kMinPayloadLen <= scanEnd; ++scan) {
            if (bytes[scan] != kFrameSync[0]) continue;
            Gsv2FrameHeader cand{};
            ItemRecord candItem;
            uint32_t candCrc = 0;
            if (validCompleteFrameAt(bytes, scan, scanEnd, cand, candItem, candCrc)) return scan;
        }
        return scanEnd;
    };

    // 常规 GSV2 文件按 itemId 严格升序：仅当遇到乱序/重复 id 时才惰性建立哈希索引（正常启动零哈希表开销）
    std::unordered_map<uint32_t, size_t> indexOfId;
    bool usingIndexMap = false;
    uint32_t lastItemId = 0;
    size_t pos = scanStart;
    while (pos < scanEnd) {
        Gsv2FrameHeader fh{};
        if (!validFrameHeaderAt(bytes, pos, scanEnd, fh)) {
            ++res.damagedFrames;
            logf("STORE GSV2 帧头损坏（offset=%zu），扫描下一个自同步帧", pos);
            pos = resyncFrom(pos + 1);
            continue;
        }
        // 帧头校验通过即可信记录历史已分配 ID 上界，防止尾帧载荷损坏导致重启后复用 ID（S10）
        res.maxItemId = std::max(res.maxItemId, fh.itemId);
        const size_t frameSize = kFrameOverhead + fh.payLen;
        if (pos + frameSize > scanEnd) {
            ++res.damagedFrames;
            logf("STORE GSV2 尾部帧截断（offset=%zu id=%u 需要=%zu 剩余=%zu）",
                 pos, fh.itemId, frameSize, scanEnd - pos);
            pos = resyncFrom(pos + kFrameHeaderSize);
            continue;
        }
        uint32_t storedCrc = 0;
        memcpy(&storedCrc, bytes.data() + pos + kFrameHeaderSize + fh.payLen, kFrameTailSize);
        const uint32_t actualCrc = crc32(bytes.data() + pos, kFrameHeaderSize + fh.payLen);
        ItemRecord item;
        if (actualCrc != storedCrc ||
            !decodeCompactPayload(bytes.data() + pos + kFrameHeaderSize, fh.payLen, fh.itemId, item)) {
            ++res.damagedFrames;
            logf("STORE GSV2 帧载荷校验/解码失败（offset=%zu id=%u len=%u），隔离该件",
                 pos, fh.itemId, static_cast<unsigned>(fh.payLen));
            const size_t expectedNext = pos + frameSize;
            // 关键防错位探测：若预期落脚点正好是合法边界则 O(1) 跳过；否则回退从载荷起点重同步扫描（防载荷删字节跨过下一帧）
            if (looksLikeBoundaryAt(bytes, expectedNext, scanEnd)) {
                pos = expectedNext;
            } else {
                logf("STORE GSV2 检测到帧长错位（offset=%zu id=%u），从载荷起点重同步", pos, fh.itemId);
                pos = resyncFrom(pos + kFrameHeaderSize);
            }
            continue;
        }

        const uint8_t* payPtr = bytes.data() + pos + kFrameHeaderSize;
        if (!usingIndexMap && fh.itemId > lastItemId) {
            lastItemId = fh.itemId;
            res.items.push_back(std::move(item));
        } else {
            if (!usingIndexMap) {
                usingIndexMap = true;
                indexOfId.reserve(res.items.size() * 2 + 16);
                for (size_t i = 0; i < res.items.size(); ++i) indexOfId.emplace(res.items[i].id, i);
            }
            auto it = indexOfId.find(item.id);
            if (it != indexOfId.end()) {
                res.duplicateIds = true;
                ++res.damagedFrames;
                logf("STORE GSV2 发现重复 id=%u，保留后续条目", item.id);
                res.items[it->second] = std::move(item);
            } else {
                indexOfId.emplace(fh.itemId, res.items.size());
                res.items.push_back(std::move(item));
            }
        }
        res.payloads.appendRaw(fh.itemId, payPtr, fh.payLen, storedCrc);
        res.maxItemId = std::max(res.maxItemId, fh.itemId);
        pos += frameSize;
    }

    res.payloads.finalizeSorted();
    const uint64_t actualHash = computeContentHashTable(res.payloads);
    const bool streamComplete = res.anchorTrusted && res.damagedFrames == 0 && !res.duplicateIds &&
                                res.items.size() == res.anchor.itemCount &&
                                actualHash == res.anchor.contentHash;
    res.exactComplete = res.headerValid && res.footerValid && res.anchorsMatch && streamComplete &&
                        bytes.size() == kGsv2AnchorSize * 2 + res.anchor.streamBytes;
    res.singleEndRepairable = (res.headerValid != res.footerValid) && streamComplete &&
                              bytes.size() >= kGsv2AnchorSize + res.anchor.streamBytes;
    return res;
}

// ---------------------------------------------------------------- WAL v2 编解码与容错解析

WalHeaderV2 makeWalHeaderV2(uint64_t vaultId, uint64_t generation, uint64_t snapshotId,
                            uint64_t contentHash, uint32_t itemCount, uint32_t nextId) {
    WalHeaderV2 h{};
    memcpy(h.magic, kWalV2HeaderMagic, 8);
    h.version = kWalV2Version;
    h.baseVaultId = vaultId;
    h.baseGeneration = generation;
    h.baseSnapshotId = snapshotId;
    h.baseContentHash = contentHash;
    h.baseItemCount = itemCount;
    h.baseNextId = nextId;
    h.headerCrc = crc32(reinterpret_cast<const uint8_t*>(&h), sizeof(h));
    return h;
}

bool validWalHeaderV2(const WalHeaderV2& raw) {
    if (memcmp(raw.magic, kWalV2HeaderMagic, 8) != 0 || raw.version != kWalV2Version) return false;
    WalHeaderV2 copy = raw;
    const uint32_t saved = copy.headerCrc;
    copy.headerCrc = 0;
    return crc32(reinterpret_cast<const uint8_t*>(&copy), sizeof(copy)) == saved &&
           copy.baseVaultId != 0 && copy.baseGeneration != 0 && copy.baseSnapshotId != 0;
}

std::vector<uint8_t> makeEmptyWalV2Bytes(uint64_t vaultId, uint64_t generation, uint64_t snapshotId,
                                         uint64_t contentHash, uint32_t itemCount, uint32_t nextId) {
    const WalHeaderV2 h = makeWalHeaderV2(vaultId, generation, snapshotId, contentHash, itemCount, nextId);
    std::vector<uint8_t> bytes(kWalHeaderSize);
    memcpy(bytes.data(), &h, sizeof(h));
    return bytes;
}

std::vector<uint8_t> encodeWalRecordRaw(const char magic[8], uint32_t seq, WalOp op, uint32_t itemId,
                                        const std::vector<uint8_t>& payload, size_t maxPayload) {
    if (payload.size() > maxPayload) return {};
    WalRecordHeader hdr{};
    memcpy(hdr.sync, magic, 8);
    hdr.seq = seq;
    hdr.op = static_cast<uint8_t>(op);
    hdr.flags = 0;
    hdr.payloadLen = static_cast<uint16_t>(payload.size());
    hdr.itemId = itemId;
    hdr.headerCrc = crc32(reinterpret_cast<const uint8_t*>(&hdr), 20);
    hdr.payloadCrc = payload.empty() ? 0u : crc32(payload.data(), payload.size());

    std::vector<uint8_t> frame(kWalRecordHeaderSize + payload.size());
    memcpy(frame.data(), &hdr, sizeof(hdr));
    if (!payload.empty()) memcpy(frame.data() + kWalRecordHeaderSize, payload.data(), payload.size());
    return frame;
}

struct ParsedWalRecord {
    uint32_t seq = 0;
    WalOp op = kWalOpAdd;
    uint32_t itemId = 0;
    uint32_t payCrc = 0;
    uint32_t targetV1Crc = 0;
    WalCheckpointV2 targetV2{};
    std::vector<uint8_t> payload;   // 始终转换为 GSV2 Compact Payload（v1 解析时自动转码保真）
    ItemRecord item;
};

struct WalParseResult {
    std::vector<ParsedWalRecord> records;
    uint32_t maxSeq = 0;
    uint32_t maxSeenItemId = 0;
    size_t businessRecords = 0;
    int damaged = 0;
    bool hasUncertainOrRemovedDamage = false;
    bool hasSeqGap = false;
    bool invalidOrder = false;
    bool hasUnknownHeaderDamage = false;
    bool hasCheckpointV1 = false;
    uint32_t checkpointV1Crc = 0;
    bool hasPostCheckpointV1Biz = false;
    bool hasCheckpointV2 = false;
    WalCheckpointV2 checkpointV2{};
    bool hasPostCheckpointV2Biz = false;
};

bool validWalRecordHeaderAt(const std::vector<uint8_t>& bytes, size_t pos, bool isV2, WalRecordHeader& hdr) {
    if (pos + kWalRecordHeaderSize > bytes.size()) return false;
    const char* magic = isV2 ? kWalV2RecordMagic : kWalV1RecordMagic;
    if (memcmp(bytes.data() + pos, magic, 8) != 0) return false;
    memcpy(&hdr, bytes.data() + pos, sizeof(hdr));
    const size_t maxPay = isV2 ? kMaxPayloadLen : (kV1BlockSize - 12);
    if (hdr.flags != 0 || hdr.payloadLen > maxPay) return false;
    if (crc32(reinterpret_cast<const uint8_t*>(&hdr), 20) != hdr.headerCrc) return false;
    if (hdr.op == kWalOpAdd) {
        const size_t minPay = isV2 ? kMinPayloadLen : 1u;
        return hdr.payloadLen >= minPay && hdr.itemId != 0 &&
               hdr.itemId != (std::numeric_limits<uint32_t>::max)();
    }
    if (hdr.op == kWalOpRemove) {
        return hdr.payloadLen == 0 && hdr.itemId != 0 &&
               hdr.itemId != (std::numeric_limits<uint32_t>::max)();
    }
    if (hdr.op == kWalOpCheckpoint) {
        const size_t cpSize = isV2 ? sizeof(WalCheckpointV2) : 4u;
        return hdr.payloadLen == cpSize && hdr.itemId == 0;
    }
    return false;
}

WalParseResult parseWalRecords(const std::vector<uint8_t>& bytes, size_t startOffset, bool isV2) {
    WalParseResult res;
    size_t pos = startOffset;
    uint32_t maxAddId = 0;
    bool seenValidHdr = false;
    uint32_t lastAccountedSeq = 0;
    bool nextGapProvenAllAdds = false;
    size_t provenTargetPos = 0;
    auto resyncFrom = [&](size_t from) -> size_t {
        for (size_t scan = from; scan + kWalRecordHeaderSize <= bytes.size(); ++scan) {
            WalRecordHeader cand{};
            if (validWalRecordHeaderAt(bytes, scan, isV2, cand)) return scan;
        }
        return bytes.size();
    };

    while (pos < bytes.size()) {
        WalRecordHeader hdr{};
        if (!validWalRecordHeaderAt(bytes, pos, isV2, hdr)) {
            ++res.damaged;
            const char* magic = isV2 ? kWalV2RecordMagic : kWalV1RecordMagic;
            const size_t avail = bytes.size() - pos;
            const size_t nextPos = resyncFrom(pos + 1);
            if (avail < 8) {
                // 尾部极短残片若匹配魔数前缀，无法判断是 ADD 还是 REMOVE，须视为高风险损坏
                if (memcmp(bytes.data() + pos, magic, avail) == 0)
                    res.hasUncertainOrRemovedDamage = true;
                else
                    res.hasUnknownHeaderDamage = true;
            } else if (memcmp(bytes.data() + pos, magic, 8) == 0) {
                // 魔数匹配但帧头校验失败（含操作码篡改/位翻转、长度或 CRC 损坏）：
                // 除能明确证明是未写完的 ADD/CHECKPOINT 尾部截断外，其余一律视为可能丢失删除记录
                const bool provenNonRemoveTruncated =
                    (pos + kWalRecordHeaderSize > bytes.size()) &&
                    (pos + 13 <= bytes.size()) &&
                    (bytes[pos + 12] == kWalOpAdd || bytes[pos + 12] == kWalOpCheckpoint);
                if (!provenNonRemoveTruncated)
                    res.hasUncertainOrRemovedDamage = true;
            } else {
                // 未知帧头损坏：仅当后继合法 ADD 的 (seq 间隔 == 消耗的 itemId 间隔) 数学证明缺口全为 ADD（0 删除）时才可自愈
                bool provenAllAdds = false;
                if (isV2 && nextPos < bytes.size() && seenValidHdr && lastAccountedSeq > 0 && maxAddId > 0) {
                    WalRecordHeader nextHdr{};
                    if (validWalRecordHeaderAt(bytes, nextPos, isV2, nextHdr) && nextHdr.op == kWalOpAdd &&
                        nextHdr.seq > lastAccountedSeq + 1 && nextHdr.itemId > maxAddId &&
                        (nextHdr.seq - lastAccountedSeq - 1) == (nextHdr.itemId - maxAddId - 1)) {
                        provenAllAdds = true;
                        nextGapProvenAllAdds = true;
                        provenTargetPos = nextPos;
                    }
                }
                if (!provenAllAdds) {
                    res.hasUnknownHeaderDamage = true;
                }
            }
            logf("WAL 帧头损坏（offset=%zu），扫描下一个同步标记", pos);
            pos = nextPos;
            continue;
        }

        // 帧头 CRC 已校验通过：先记入已分配 ID 上界与逐帧序号账本，防止坏 ADD 掩盖独立缺口或尾帧坏载荷导致 ID 复用（S04/S10）
        if (hdr.op == kWalOpAdd || hdr.op == kWalOpRemove) {
            res.maxSeenItemId = std::max(res.maxSeenItemId, hdr.itemId);
            if (hdr.op == kWalOpAdd) maxAddId = std::max(maxAddId, hdr.itemId);
        }
        if (!hdr.seq || (seenValidHdr && hdr.seq <= lastAccountedSeq)) {
            res.invalidOrder = res.hasSeqGap = res.hasUncertainOrRemovedDamage = true;
        } else if ((seenValidHdr && hdr.seq != lastAccountedSeq + 1) ||
                   (!seenValidHdr && hdr.seq > 1 &&
                    hdr.seq != (std::numeric_limits<uint32_t>::max)())) {
            res.hasSeqGap = true;
            if (!(nextGapProvenAllAdds && pos == provenTargetPos)) {
                res.hasUncertainOrRemovedDamage = true;
            }
        }
        nextGapProvenAllAdds = false;
        seenValidHdr = true;
        if (hdr.seq > lastAccountedSeq) lastAccountedSeq = hdr.seq;
        if (hdr.seq > res.maxSeq) res.maxSeq = hdr.seq;

        const size_t frameSize = kWalRecordHeaderSize + hdr.payloadLen;
        if (pos + frameSize > bytes.size()) {
            ++res.damaged;
            if (hdr.op == kWalOpRemove) res.hasUncertainOrRemovedDamage = true;
            logf("WAL 尾部记录截断（offset=%zu seq=%u op=%u 需要=%zu 剩余=%zu），已丢弃",
                 pos, hdr.seq, static_cast<unsigned>(hdr.op), frameSize, bytes.size() - pos);
            break;
        }
        const uint8_t* payloadPtr = bytes.data() + pos + kWalRecordHeaderSize;
        const uint32_t actualCrc = hdr.payloadLen ? crc32(payloadPtr, hdr.payloadLen) : 0u;
        if (actualCrc != hdr.payloadCrc) {
            ++res.damaged;
            if (hdr.op == kWalOpRemove) res.hasUncertainOrRemovedDamage = true;
            logf("WAL 记录载荷校验失败（seq=%u op=%u id=%u），跳过该条",
                 hdr.seq, static_cast<unsigned>(hdr.op), hdr.itemId);
            const size_t expectedNext = pos + frameSize;
            WalRecordHeader nextHdr{};
            if (expectedNext == bytes.size() || validWalRecordHeaderAt(bytes, expectedNext, isV2, nextHdr))
                pos = expectedNext;
            else
                pos = resyncFrom(pos + kWalRecordHeaderSize);
            continue;
        }

        ParsedWalRecord rec;
        rec.seq = hdr.seq;
        rec.op = static_cast<WalOp>(hdr.op);
        rec.itemId = hdr.itemId;
        if (rec.op == kWalOpAdd) {
            if (isV2) {
                if (!decodeCompactPayload(payloadPtr, hdr.payloadLen, hdr.itemId, rec.item)) {
                    ++res.damaged;
                    logf("WAL v2 入库记录解析失败（seq=%u id=%u），跳过该条", hdr.seq, hdr.itemId);
                    pos += frameSize;
                    continue;
                }
                rec.payload.assign(payloadPtr, payloadPtr + hdr.payloadLen);
                rec.payCrc = computeFramePayCrc(hdr.itemId, rec.payload);
            } else {
                if (!decodeV1Payload(payloadPtr, hdr.payloadLen, rec.item) || rec.item.id != hdr.itemId ||
                    !encodeCompactPayload(rec.item, rec.payload)) {
                    ++res.damaged;
                    logf("WAL v1 入库记录解析失败（seq=%u id=%u），跳过该条", hdr.seq, hdr.itemId);
                    pos += frameSize;
                    continue;
                }
                rec.payCrc = hdr.payloadCrc;   // 供 v1 未确认取回核对
            }
            ++res.businessRecords;
            if (res.hasCheckpointV1) res.hasPostCheckpointV1Biz = true;
            if (res.hasCheckpointV2) res.hasPostCheckpointV2Biz = true;
        } else if (rec.op == kWalOpRemove) {
            ++res.businessRecords;
            if (res.hasCheckpointV1) res.hasPostCheckpointV1Biz = true;
            if (res.hasCheckpointV2) res.hasPostCheckpointV2Biz = true;
        } else if (rec.op == kWalOpCheckpoint) {
            if (isV2) {
                memcpy(&rec.targetV2, payloadPtr, sizeof(WalCheckpointV2));
                res.hasCheckpointV2 = true;
                res.checkpointV2 = rec.targetV2;
                res.hasPostCheckpointV2Biz = false;
            } else {
                memcpy(&rec.targetV1Crc, payloadPtr, 4);
                res.hasCheckpointV1 = true;
                res.checkpointV1Crc = rec.targetV1Crc;
                res.hasPostCheckpointV1Biz = false;
            }
        }
        res.records.push_back(std::move(rec));
        pos += frameSize;
    }
    return res;
}

std::vector<const ParsedWalRecord*> extractBizRecords(const std::vector<ParsedWalRecord>& recs) {
    std::vector<const ParsedWalRecord*> biz;
    for (const auto& r : recs) {
        if (r.op == kWalOpAdd || r.op == kWalOpRemove) biz.push_back(&r);
    }
    return biz;
}

bool sameBizRecord(const ParsedWalRecord& a, const ParsedWalRecord& b) {
    return a.op == b.op && a.itemId == b.itemId && a.payload == b.payload;
}

// 判断 prefix 的业务操作序列是否为 full 的前缀（有方向：用于区分云端扩展 vs 云端回退/分叉）
bool walOpsIsPrefixOf(const std::vector<ParsedWalRecord>& prefix, const std::vector<ParsedWalRecord>& full) {
    const auto bp = extractBizRecords(prefix);
    const auto bf = extractBizRecords(full);
    if (bp.size() > bf.size()) return false;
    for (size_t i = 0; i < bp.size(); ++i) {
        if (!sameBizRecord(*bp[i], *bf[i])) return false;
    }
    return true;
}

// 判断受损 WAL 中幸存的有序业务操作是否全部作为子序列包含在健康 WAL 备份中（用于 W04 健康备份还原）
bool walOpsIsSubsequenceOf(const std::vector<ParsedWalRecord>& sub, const std::vector<ParsedWalRecord>& sup) {
    const auto bs = extractBizRecords(sub);
    const auto bsup = extractBizRecords(sup);
    size_t j = 0;
    for (size_t i = 0; i < bs.size(); ++i) {
        while (j < bsup.size() && !sameBizRecord(*bs[i], *bsup[j])) ++j;
        if (j == bsup.size()) return false;
        ++j;
    }
    return true;
}

// ---------------------------------------------------------------- 文件句柄与本地/云备份辅助

void closeLocalMainFile() {
    if (g_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
    }
}

void closeLocalWalFile() {
    if (g_walFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_walFile);
        g_walFile = INVALID_HANDLE_VALUE;
    }
}

HANDLE openLocalMainFile(DWORD disposition) {
    const std::wstring wp = toWidePath(g_storeFile);
    if (wp.empty()) return INVALID_HANDLE_VALUE;
    return CreateFileW(wp.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                       disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
}

HANDLE openLocalWalFile(DWORD disposition) {
    const std::wstring wp = toWidePath(g_walFilePath);
    if (wp.empty()) return INVALID_HANDLE_VALUE;
    return CreateFileW(wp.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                       disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool replaceLocalMainSnapshot(const std::vector<uint8_t>& packed) {
    const std::string tmp = g_storeFile + ".tmp";
    if (!writeDiskFile(tmp, packed.data(), static_cast<DWORD>(packed.size()))) {
        removeDiskFile(tmp);
        return false;
    }
    closeLocalMainFile();
    const std::wstring wtmp = toWidePath(tmp);
    const std::wstring wdst = toWidePath(g_storeFile);
    const bool replaced = !wtmp.empty() && !wdst.empty() &&
                          MoveFileExW(wtmp.c_str(), wdst.c_str(),
                                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    g_file = openLocalMainFile(OPEN_EXISTING);
    if (g_file == INVALID_HANDLE_VALUE) logf("STORE 替换主库后无法重新打开，本次暂停装备操作");
    if (!replaced) removeDiskFile(tmp);
    return replaced;
}

void saveCorruptCopy(const std::string& path, const std::vector<uint8_t>& bytes, const char* tag) {
    if (path.empty() || bytes.empty()) return;
    const std::string copyPath = path + ".corrupt";
    if (writeDiskBytes(copyPath, bytes.data(), static_cast<DWORD>(bytes.size())))
        logf("%s 已保留损坏诊断副本：%s（%zu 字节）", tag, copyPath.c_str(), bytes.size());
}

bool saveV1UpgradeBackup(const std::string& path, const std::vector<uint8_t>& bytes,
                         std::string* outArchivedPath = nullptr) {
    if (path.empty() || bytes.empty()) return true;
    const size_t slash = path.find_last_of("\\/");
    const std::string dir = (slash == std::string::npos) ? std::string(".") : path.substr(0, slash);
    const std::string fileName = (slash == std::string::npos) ? path : path.substr(slash + 1);
    std::string archived;
    if (!archiveOriginalBytes(dir, fileName, ".v1.bak", bytes, &archived)) {
        logf("STORE 留存升级原件备份失败（可能被目录占用、不可读或写入校验失败），暂缓升级：%s", path.c_str());
        return false;
    }
    if (outArchivedPath) *outArchivedPath = archived;
    logf("STORE 升级前已留存原件备份：%s（%zu 字节）", archived.c_str(), bytes.size());
    return true;
}

uint32_t v1TransitionTag(uint64_t snapshotId, uint64_t contentHash) {
    const uint64_t mixed = splitMix64(snapshotId ^ splitMix64(contentHash ^ 0x5631544F56325447ULL));
    return static_cast<uint32_t>((mixed ^ (mixed >> 32)) & 0xFFFFFFFFu);
}

bool discardCloudCache() {
    return removeDiskFile(g_descFile) && removeDiskFile(g_descFile + "-journal");
}

enum class OwnerCheck { Missing, OwnedBySelf, OwnedByOther, Invalid };

OwnerCheck inspectLegacyOwnerFile(const std::string& path) {
    std::vector<uint8_t> saved;
    bool missing = false;
    if (!readDiskBytesAllowEmpty(path, saved, missing)) return OwnerCheck::Invalid;
    if (missing) return OwnerCheck::Missing;
    if (saved.size() != sizeof(g_steamAccount)) return OwnerCheck::Invalid;
    uint64_t owner = 0;
    memcpy(&owner, saved.data(), sizeof(owner));
    if (owner == 0) return OwnerCheck::Invalid;
    return owner == g_steamAccount ? OwnerCheck::OwnedBySelf : OwnerCheck::OwnedByOther;
}

bool claimLegacyStore(bool checkLegacyGdiaOwner) {
    if (checkLegacyGdiaOwner && !g_legacyRoot.empty() && g_legacyRoot != g_root) {
        const OwnerCheck oldOwner = inspectLegacyOwnerFile(g_legacyRoot + "\\steam\\legacy-owner");
        if (oldOwner == OwnerCheck::OwnedByOther || oldOwner == OwnerCheck::Invalid) {
            logf("STEAM 旧版 GDIA legacy-owner 属于其他账号或已损坏，拒绝自动认领旧本地库");
            return false;
        }
    }
    const std::string path = g_root + "\\steam\\legacy-owner";
    const OwnerCheck cur = inspectLegacyOwnerFile(path);
    if (cur == OwnerCheck::OwnedByOther || cur == OwnerCheck::Invalid) {
        logf("STEAM 当前 GDIB legacy-owner 属于其他账号或已损坏，拒绝自动认领本地库");
        return false;
    }
    if (cur == OwnerCheck::OwnedBySelf) return true;

    const std::wstring wpath = toWidePath(path);
    const HANDLE file = wpath.empty() ? INVALID_HANDLE_VALUE
                                      : CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr,
                                                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD put = 0;
        const bool ok = WriteFile(file, &g_steamAccount, sizeof(g_steamAccount), &put, nullptr) &&
                        put == sizeof(g_steamAccount) && FlushFileBuffers(file);
        CloseHandle(file);
        return ok;
    }
    return inspectLegacyOwnerFile(path) == OwnerCheck::OwnedBySelf;
}

bool backupSteamSnapshot() {
    const bool ok = writeDiskBytes(g_storeFile, g_steamBytes.data(), static_cast<DWORD>(g_steamBytes.size()));
    if (!ok) logf("STEAM 装备库本地备份写入失败");
    g_steamBackupSynced = ok;
    // 本机备份落盘同步后不再在内存常驻第二份 40MB 副本
    if (ok) std::vector<uint8_t>().swap(g_steamDiskBackup);
    return ok;
}

bool backupWalSnapshot() {
    if (g_walBytes.empty()) {
        g_walBackupSynced = false;
        g_walDiskBackup.clear();
        return removeDiskFile(g_walFilePath);
    }
    const bool ok = writeDiskBytes(g_walFilePath, g_walBytes.data(), static_cast<DWORD>(g_walBytes.size()));
    if (!ok) logf("STEAM WAL 本地备份写入失败");
    g_walBackupSynced = ok;
    if (ok) g_walDiskBackup = g_walBytes;
    return ok;
}

bool appendWalBackup(uint64_t oldSize, const void* frame, DWORD frameLen, bool& incremental) {
    incremental = false;
    if (!g_walBackupSynced) return backupWalSnapshot();
    const std::wstring wwal = toWidePath(g_walFilePath);
    const HANDLE file = wwal.empty()
                            ? INVALID_HANDLE_VALUE
                            : CreateFileW(wwal.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                                          FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        g_walBackupSynced = false;
        return backupWalSnapshot();
    }
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && static_cast<uint64_t>(size.QuadPart) == oldSize;
    if (ok) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(oldSize & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(oldSize >> 32);
        DWORD put = 0;
        ok = WriteFile(file, frame, frameLen, &put, &ov) && put == frameLen && FlushFileBuffers(file) != 0;
    }
    CloseHandle(file);
    if (ok) {
        incremental = true;
        g_walDiskBackup = g_walBytes;
        return true;
    }
    g_walBackupSynced = false;
    return backupWalSnapshot();
}

// ---------------------------------------------------------------- 取回意图校验（兼容 8 B 旧版与带快照绑定的 v2）

struct ReturnIntent {
    uint32_t id;
    uint32_t slotCrc;
};

constexpr char kReturnIntentV2Magic[8] = {'G', 'D', 'I', 'B', 'R', 'E', 'T', '2'};
constexpr uint32_t kReturnIntentV2Version = 2;

struct ReturnIntentV2 {
    char magic[8];
    uint32_t version;
    uint32_t id;
    uint32_t slotCrc;
    uint32_t flags;         // bit0 = hardcore
    uint64_t vaultId;
    uint64_t generation;
    uint64_t snapshotId;
    uint64_t timeMs;
    char baseRecord[256];
    uint32_t crc32;
};

struct ParsedReturnIntent {
    bool isV2 = false;
    uint32_t id = 0;
    uint32_t slotCrc = 0;
    bool hardcore = false;
    uint64_t vaultId = 0;
    uint64_t generation = 0;
    uint64_t snapshotId = 0;
    uint64_t timeMs = 0;
    std::string baseRecord;
};

bool parseReturnIntentBytes(const std::vector<uint8_t>& bytes, ParsedReturnIntent& out) {
    out = {};
    if (bytes.size() == sizeof(ReturnIntent)) {
        ReturnIntent v1{};
        memcpy(&v1, bytes.data(), sizeof(v1));
        out.isV2 = false;
        out.id = v1.id;
        out.slotCrc = v1.slotCrc;
        return out.id != 0;
    }
    if (bytes.size() == sizeof(ReturnIntentV2)) {
        ReturnIntentV2 v2{};
        memcpy(&v2, bytes.data(), sizeof(v2));
        if (memcmp(v2.magic, kReturnIntentV2Magic, 8) != 0 || v2.version != kReturnIntentV2Version)
            return false;
        const uint32_t savedCrc = v2.crc32;
        v2.crc32 = 0;
        if (crc32(reinterpret_cast<const uint8_t*>(&v2), sizeof(v2)) != savedCrc) return false;
        out.isV2 = true;
        out.id = v2.id;
        out.slotCrc = v2.slotCrc;
        out.hardcore = (v2.flags & 1u) != 0;
        out.vaultId = v2.vaultId;
        out.generation = v2.generation;
        out.snapshotId = v2.snapshotId;
        out.timeMs = v2.timeMs;
        v2.baseRecord[sizeof(v2.baseRecord) - 1] = '\0';
        out.baseRecord = v2.baseRecord;
        return out.id != 0;
    }
    return false;
}

bool liveDecodeItem(uint32_t id, ItemRecord& out) {
    const auto wit = g_walItems.find(id);
    if (wit != g_walItems.end()) {
        return decodeCompactPayload(wit->second.data(), wit->second.size(), id, out);
    }
    if (g_walRemoved.count(id)) return false;
    if (const auto* slot = g_mainPayloads.find(id)) {
        return decodeCompactPayload(g_mainPayloads.dataOf(*slot), slot->length, id, out);
    }
    return false;
}

bool returnIntentForMap(uint32_t id, const std::unordered_map<uint32_t, uint32_t>& crcMap, ReturnIntent& intent) {
    const auto it = crcMap.find(id);
    if (it == crcMap.end()) return false;
    intent.id = id;
    intent.slotCrc = it->second;
    return true;
}

// 检查是否存在待确认的取回意图；allowCleanup=false 时只读检测（供 v1 升级前置护栏使用）
bool checkReturnIntent(const std::unordered_map<uint32_t, uint32_t>& crcMap,
                       const std::unordered_map<uint32_t, std::vector<uint8_t>>& upgraded, bool allowCleanup) {
    g_pendingReturnInfo = {};
    g_crossBranchReturn = false;
    std::vector<uint8_t> bytes;
    if (!readDiskBytes(g_returnFile, bytes)) {
        g_unreadableIntent = true;
        logf("STEAM 取回记录无法校验，本次暂停装备操作");
        return true;
    }
    if (bytes.empty()) return false;
    ParsedReturnIntent saved{};
    if (!parseReturnIntentBytes(bytes, saved)) {
        g_unreadableIntent = true;
        logf("STEAM 取回记录格式损坏，本次暂停装备操作");
        return true;
    }
    ReturnIntent current{};
    if (returnIntentForMap(saved.id, crcMap, current) && current.slotCrc == saved.slotCrc) {
        // v1 凭据绑定旧槽位，仅在旧校验命中后换算为裁决时使用的紧凑帧校验。
        const auto it = upgraded.find(saved.id);
        if (it == upgraded.end()) {
            g_unreadableIntent = true;
            return true;
        }
        g_pendingReturnSlotCrc = computeFramePayCrc(saved.id, it->second);
        g_returnIntent = saved.id;
        g_pendingReturnInfo.active = true;
        g_pendingReturnInfo.crossBranch = false;
        g_pendingReturnInfo.itemId = saved.id;
        g_pendingReturnInfo.hardcore = saved.hardcore;
        g_pendingReturnInfo.timeMs = saved.timeMs;
        g_pendingReturnInfo.baseRecord = saved.baseRecord;
        g_pendingReturnInfo.presentInCurrent = true;
        logf("STEAM 上次取回未确认 id=%u，已禁止重复取回，需核对共享仓库", saved.id);
        return true;
    }
    if (!allowCleanup) {
        g_returnIntent = saved.id;
        g_pendingReturnSlotCrc = saved.slotCrc;
        g_crossBranchReturn = true;
        g_pendingReturnInfo.active = true;
        g_pendingReturnInfo.crossBranch = true;
        g_pendingReturnInfo.itemId = saved.id;
        g_pendingReturnInfo.hardcore = saved.hardcore;
        g_pendingReturnInfo.timeMs = saved.timeMs;
        g_pendingReturnInfo.baseRecord = saved.baseRecord;
        ItemRecord fake{};
        fake.baseRecord = saved.baseRecord;
        g_pendingReturnInfo.displayName = text::displayName(fake);
        g_pendingReturnInfo.presentInCurrent = false;
        logf("STEAM 冲突/抢救态检测到未命中当前主档的取回凭据 id=%u，保留并展示核对入口", saved.id);
        return true;
    }
    if (!removeDiskFile(g_returnFile)) {
        g_unreadableIntent = true;
        logf("STEAM 已采用的库不含待确认条目，但无法清理取回记录");
        return true;
    }
    return false;
}

bool checkReturnIntentLive(bool allowCleanup) {
    g_pendingReturnInfo = {};
    g_crossBranchReturn = false;
    std::vector<uint8_t> bytes;
    if (!readDiskBytes(g_returnFile, bytes)) {
        g_unreadableIntent = true;
        logf("STORE 取回记录无法校验，本次暂停装备操作");
        return true;
    }
    if (bytes.empty()) return false;
    ParsedReturnIntent saved{};
    if (!parseReturnIntentBytes(bytes, saved)) {
        g_unreadableIntent = true;
        logf("STORE 取回记录格式损坏，本次暂停装备操作");
        return true;
    }
    uint32_t currentCrc = 0;
    if (livePayCrc(saved.id, currentCrc) && currentCrc == saved.slotCrc) {
        g_returnIntent = saved.id;
        g_pendingReturnSlotCrc = saved.slotCrc;
        g_pendingReturnInfo.active = true;
        g_pendingReturnInfo.crossBranch = false;
        g_pendingReturnInfo.itemId = saved.id;
        g_pendingReturnInfo.timeMs = saved.timeMs;
        g_pendingReturnInfo.presentInCurrent = true;
        ItemRecord live{};
        if (liveDecodeItem(saved.id, live)) {
            g_pendingReturnInfo.hardcore = live.hardcore;
            g_pendingReturnInfo.baseRecord = live.baseRecord;
            g_pendingReturnInfo.displayName = text::displayName(live);
        } else {
            g_pendingReturnInfo.hardcore = saved.hardcore;
            g_pendingReturnInfo.baseRecord = saved.baseRecord;
        }
        logf("STORE 上次取回未确认 id=%u，已禁止重复取回，需核对共享仓库", saved.id);
        return true;
    }
    // P0-8 / S08：跨分支或当前处于冲突/抢救不可清理态时，一律保留凭据并激活可见核对状态，避免按钮死锁
    const bool snapshotMismatch =
        saved.isV2 && saved.vaultId != 0 &&
        (saved.vaultId != g_vaultId ||
         (saved.snapshotId != 0 && saved.snapshotId != g_snapshotId && saved.generation >= g_generation));
    if (snapshotMismatch || !allowCleanup) {
        g_returnIntent = saved.id;
        g_pendingReturnSlotCrc = saved.slotCrc;
        g_crossBranchReturn = true;
        g_pendingReturnInfo.active = true;
        g_pendingReturnInfo.crossBranch = true;
        g_pendingReturnInfo.itemId = saved.id;
        g_pendingReturnInfo.hardcore = saved.hardcore;
        g_pendingReturnInfo.timeMs = saved.timeMs;
        g_pendingReturnInfo.baseRecord = saved.baseRecord;
        ItemRecord fake{};
        fake.baseRecord = saved.baseRecord;
        g_pendingReturnInfo.displayName = text::displayName(fake);
        g_pendingReturnInfo.presentInCurrent = false;
        logf("STORE 检测到%s待核对取回记录 id=%u（原快照 gen=%llu snap=%016llx，当前 gen=%llu snap=%016llx），保留凭据待确认",
             snapshotMismatch ? "跨分支" : "冲突/抢救态未命中当前主档的",
             saved.id, static_cast<unsigned long long>(saved.generation),
             static_cast<unsigned long long>(saved.snapshotId),
             static_cast<unsigned long long>(g_generation),
             static_cast<unsigned long long>(g_snapshotId));
        return true;
    }
    if (!removeDiskFile(g_returnFile)) {
        g_unreadableIntent = true;
        logf("STORE 已采用的库不含待确认条目，但无法清理取回记录");
        return true;
    }
    return false;
}

// P0-03：云主档缺失但走本机镜像恢复路径时，同样必须先核对磁盘上的 return.pending
bool checkReturnIntentOnCandidateMap(const std::unordered_map<uint32_t, std::vector<uint8_t>>& payloads,
                                     const StoreVaultSummary& vault) {
    g_pendingReturnInfo = {};
    g_pendingReturnSlotCrc = 0;
    g_crossBranchReturn = false;
    g_returnIntent = 0;
    std::vector<uint8_t> bytes;
    if (!readDiskBytes(g_returnFile, bytes)) {
        g_unreadableIntent = true;
        logf("STEAM 镜像恢复路径：取回记录无法读取，禁止跳过核对");
        return true;
    }
    if (bytes.empty()) return false;
    ParsedReturnIntent saved{};
    if (!parseReturnIntentBytes(bytes, saved)) {
        g_unreadableIntent = true;
        logf("STEAM 镜像恢复路径：取回记录格式损坏，禁止跳过核对");
        return true;
    }
    auto it = payloads.find(saved.id);
    if (it != payloads.end() && computeFramePayCrc(saved.id, it->second) == saved.slotCrc) {
        g_returnIntent = saved.id;
        g_pendingReturnSlotCrc = saved.slotCrc;
        g_pendingReturnInfo.active = true;
        g_pendingReturnInfo.crossBranch = false;
        g_pendingReturnInfo.itemId = saved.id;
        g_pendingReturnInfo.timeMs = saved.timeMs;
        g_pendingReturnInfo.presentInCurrent = true;
        ItemRecord rec{};
        if (decodeCompactPayload(it->second.data(), it->second.size(), saved.id, rec)) {
            g_pendingReturnInfo.hardcore = rec.hardcore;
            g_pendingReturnInfo.baseRecord = rec.baseRecord;
            g_pendingReturnInfo.displayName = text::displayName(rec);
        } else {
            g_pendingReturnInfo.hardcore = saved.hardcore;
            g_pendingReturnInfo.baseRecord = saved.baseRecord;
        }
        logf("STEAM 镜像恢复检测到未决取回 id=%u，恢复前必须先核对装备归属", saved.id);
        return true;
    }
    // 候选镜像中未命中精确记录，但 return.pending 仍存在且有效：同样交由人工核对，绝不静默丢弃
    g_returnIntent = saved.id;
    g_pendingReturnSlotCrc = saved.slotCrc;
    g_crossBranchReturn = true;
    g_pendingReturnInfo.active = true;
    g_pendingReturnInfo.crossBranch = true;
    g_pendingReturnInfo.itemId = saved.id;
    g_pendingReturnInfo.hardcore = saved.hardcore;
    g_pendingReturnInfo.timeMs = saved.timeMs;
    g_pendingReturnInfo.baseRecord = saved.baseRecord;
    ItemRecord fake{};
    fake.baseRecord = saved.baseRecord;
    g_pendingReturnInfo.displayName = text::displayName(fake);
    g_pendingReturnInfo.presentInCurrent = false;
    logf("STEAM 镜像恢复检测到跨版本/未命中取回记录 id=%u（候选 gen=%llu snap=%016llx），保留凭据待确认",
         saved.id, static_cast<unsigned long long>(vault.generation),
         static_cast<unsigned long long>(vault.snapshotId));
    return true;
}

// ---------------------------------------------------------------- WAL v2 写入与检查点合并

bool resetWalToEmpty(steam_cloud::WriteBatchGuard* batch = nullptr) {
    // 旧日志已并入主档或明确废弃。即便空头写入失败，下次原子替换也必须从序号 1 开始。
    g_walSeq = 0;
    g_walRecordCount = 0;
    g_walDamaged = 0;
    g_walNeedsCheckpoint = false;
    auto emptyWal = makeEmptyWalV2Bytes(g_vaultId, g_generation, g_snapshotId, g_contentHash,
                                        g_mainItemCount, g_nextId);
    if (g_steamMode) {
        const bool ok = steam_cloud::writeFile(steam_cloud::kWalFile, emptyWal);
        if (batch && !batch->finish()) {
            logf("STEAM 结束文件批提交失败（resetWalToEmpty）");
        }
        if (!ok) {
            g_walFileInitialized = false;
            return false;
        }
        g_walBytes = std::move(emptyWal);
        backupWalSnapshot();
        g_walFileInitialized = true;
        return true;
    }
    closeLocalWalFile();
    if (!writeDiskBytes(g_walFilePath, emptyWal.data(), static_cast<DWORD>(emptyWal.size()))) {
        g_walFileInitialized = false;
        return false;
    }
    g_walFile = openLocalWalFile(OPEN_EXISTING);
    g_walFileInitialized = (g_walFile != INVALID_HANDLE_VALUE);
    return g_walFileInitialized;
}

// 普通操作提交一帧，启动导入一次提交整批新增。两者共享首次云提交、旧键保护和镜像更新。
bool commitWalFrames(const std::vector<uint8_t>& frame, uint32_t count, WalOp op,
                     uint32_t itemId, const char* action, bool importBatch) {
    const auto started = PerfClock::now();
    // 纵深防御（S02）：恢复结果尚在内存未完成持久化前，或存在未持久化的内存 WAL 增量但底层 WAL 文件未初始化时，严禁覆写重建 WAL
    if (g_repairPending && op != kWalOpCheckpoint) {
        logf("STORE 恢复修复尚未落盘，拒绝新 WAL %s", action);
        return false;
    }
    if (!g_walFileInitialized && (!g_walItems.empty() || !g_walRemoved.empty())) {
        logf("STORE 存在尚未落盘的抢救增量且 WAL 文件未就绪，拒绝以空头覆盖（%s）", action);
        return false;
    }
    const size_t reserve = op == kWalOpCheckpoint ? 0 : kWalRecordHeaderSize + sizeof(WalCheckpointV2);
    if (kWalHeaderSize + frame.size() + reserve > steam_cloud::kMaxBytes) return false;
    if (g_steamMode) {
        if (!g_steamLoaded) return false;
        const bool firstCommit = !g_steamMainCommitted;
        steam_cloud::WriteBatchGuard batch(firstCommit);
        if (firstCommit) {
            if (!steam_cloud::writeFile(steam_cloud::kMainFile, g_steamBytes)) {
                logf("STEAM 首次提交主装备库失败，放弃本次%s", action);
                return false;
            }
            backupSteamSnapshot();
            g_steamMainCommitted = true;
        }
        const bool needHeader = !g_walFileInitialized || g_walBytes.size() < kWalHeaderSize;
        if (needHeader) {
            g_walBytes = makeEmptyWalV2Bytes(g_vaultId, g_generation, g_snapshotId, g_contentHash,
                                             g_mainItemCount, g_mainBaseNextId);
            g_walBackupSynced = false;
        }
        const size_t appendOffset = g_walBytes.size();
        if (appendOffset + frame.size() + reserve > steam_cloud::kMaxBytes) return false;
        g_walBytes.insert(g_walBytes.end(), frame.begin(), frame.end());
        const auto prepared = PerfClock::now();

        const bool ok = steam_cloud::writeFile(steam_cloud::kWalFile, g_walBytes);
        const auto written = PerfClock::now();
        if (!ok) {
            g_walBytes.resize(appendOffset);
            logf("STEAM WAL %s提交失败（%zu 字节） 准备=%.3fms Steam写入=%.3fms",
                 action, appendOffset + frame.size(), perfMs(prepared - started), perfMs(written - prepared));
            return false;
        }
        // 全新空库首次真实业务提交成功后，若旧云键仍为空，则补写 GDIBTOMB 防止其他电脑旧版 GDIA 误建空库
        if (g_needFirstCommitTombstone && op != kWalOpCheckpoint) {
            std::vector<uint8_t> oldKeyNow;
            if (steam_cloud::readFile(steam_cloud::kLegacyMainFile, oldKeyNow)) {
                if (oldKeyNow.empty()) {
                    const auto tomb = makeGdibTombstone(g_steamAccount, g_vaultId, 0, 0, 0);
                    if (steam_cloud::writeFile(steam_cloud::kLegacyMainFile, tomb)) {
                        g_needFirstCommitTombstone = false;
                        logf("STEAM 新建 GDIB 库首次业务提交完成，已为旧云键写入 GDIBTOMB 保护标记");
                    }
                } else {
                    g_needFirstCommitTombstone = false;
                    logf("STEAM 首次业务提交时检测到旧云键已非空（%zu 字节），保留旧键未覆盖", oldKeyNow.size());
                }
            }
        }
        if (!batch.finish()) {
            logf("STEAM 结束文件批提交失败（commitWalFrames）");
        }
        bool incremental = false;
        if (!needHeader && g_walBackupSynced)
            appendWalBackup(appendOffset, frame.data(), static_cast<DWORD>(frame.size()), incremental);
        else
            backupWalSnapshot();
        const auto backedUp = PerfClock::now();
        g_walFileInitialized = true;
        g_walSeq += count;
        if (op != kWalOpCheckpoint) {
            logf("STEAM WAL %s已提交：wal=%zu 字节 条数=%zu seq=%u id=%u（等待 Steam 同步） "
                 "准备=%.3fms Steam写入=%.3fms 本机备份(%s)=%.3fms",
                 action, g_walBytes.size(), g_walRecordCount + count, g_walSeq, itemId,
                 perfMs(prepared - started), perfMs(written - prepared),
                 incremental ? "增量" : "全量", perfMs(backedUp - written));
        }
        return true;
    }

    if (g_file == INVALID_HANDLE_VALUE) return false;
    if (importBatch || !g_walFileInitialized) {
        std::vector<uint8_t> initial;
        if (g_walFileInitialized) {
            // 保留已验证 WAL 的全部操作，防止崩溃留下半批新增。
            if (!readDiskBytes(g_walFilePath, initial) || initial.size() < kWalHeaderSize ||
                initial.size() + frame.size() + reserve > steam_cloud::kMaxBytes) return false;
        } else {
            initial = makeEmptyWalV2Bytes(g_vaultId, g_generation, g_snapshotId, g_contentHash,
                                          g_mainItemCount, g_mainBaseNextId);
        }
        initial.insert(initial.end(), frame.begin(), frame.end());
        closeLocalWalFile();
        if (!writeDiskBytes(g_walFilePath, initial.data(), static_cast<DWORD>(initial.size()))) return false;
        g_walFile = openLocalWalFile(OPEN_EXISTING);
        // 已原子落盘，句柄打不开时下次追加会重试打开，不能再覆盖已提交的批次。
        g_walFileInitialized = true;
        g_walSeq += count;
        return true;
    }
    if (g_walFile == INVALID_HANDLE_VALUE) {
        g_walFile = openLocalWalFile(OPEN_EXISTING);
        if (g_walFile == INVALID_HANDLE_VALUE) return false;
    }
    LARGE_INTEGER oldSize{};
    if (!GetFileSizeEx(g_walFile, &oldSize)) return false;
    if (static_cast<uint64_t>(oldSize.QuadPart) + frame.size() + reserve > steam_cloud::kMaxBytes)
        return false;
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(static_cast<uint64_t>(oldSize.QuadPart) & 0xFFFFFFFFull);
    ov.OffsetHigh = static_cast<DWORD>(static_cast<uint64_t>(oldSize.QuadPart) >> 32);
    DWORD put = 0;
    const bool ok = WriteFile(g_walFile, frame.data(), static_cast<DWORD>(frame.size()), &put, &ov) &&
                    put == frame.size() && FlushFileBuffers(g_walFile) != 0;
    if (!ok) {
        const bool rollbackOk = SetFilePointerEx(g_walFile, oldSize, nullptr, FILE_BEGIN) != 0 &&
                                SetEndOfFile(g_walFile) != 0 &&
                                FlushFileBuffers(g_walFile) != 0;
        if (!rollbackOk) {
            closeLocalWalFile();
            g_walReadError = true;
            g_blockReason = "改动日志写入失败且回滚未确认，已暂停写入以防错配";
            logf("STORE 本地 WAL 追加失败后回滚截断/刷盘失败，已锁定只读");
        }
        return false;
    }
    ++g_walSeq;
    return true;
}

bool appendWalRecordV2(WalOp op, uint32_t itemId, const std::vector<uint8_t>& payload, const char* action) {
    if (g_walSeq == (std::numeric_limits<uint32_t>::max)()) {
        logf("WAL 序号已达 32 位上限，拒绝回绕写入（%s）", action);
        return false;
    }
    const auto frame = encodeWalRecordRaw(kWalV2RecordMagic, g_walSeq + 1, op, itemId, payload, kMaxPayloadLen);
    return !frame.empty() && commitWalFrames(frame, 1, op, itemId, action, false);
}

bool canCheckpointStore() {
    if (g_storeModeUnknown || g_unsupportedVersion != 0 || g_walMismatch || g_walReadError ||
        g_rescue.active || g_returnIntent || g_unreadableIntent) return false;
    return g_steamMode ? (g_steamLoaded && !g_steamReadOnly)
                       : (g_file != INVALID_HANDLE_VALUE && g_localMainLoaded);
}

bool checkpointStore(bool force) {
    if (!canCheckpointStore()) return false;
    const bool hasWalWork = g_walRecordCount > 0 || g_walDamaged > 0 || !g_walItems.empty() || !g_walRemoved.empty();
    if (!hasWalWork && !g_walNeedsCheckpoint && !g_repairPending && !force) return true;
    if (!force && g_walRecordCount < kWalSoftThreshold && !g_walNeedsCheckpoint && !g_repairPending) return true;

    const auto started = PerfClock::now();
    CompactPayloadTable nextMainItems = mergeTableWithWal(g_mainPayloads, g_walRemoved, g_walItems);

    if (g_vaultId == 0) g_vaultId = generateRandom64();
    const uint64_t targetGen = g_generation + 1;
    const uint64_t targetHash = computeContentHashTable(nextMainItems);
    // 同一次提交失败重试沿用同一 targetSnapshotId（评审 §2.1）
    uint64_t targetSnap = 0;
    if (g_pendingTargetGen == targetGen && g_pendingTargetHash == targetHash && g_pendingTargetSnap != 0) {
        targetSnap = g_pendingTargetSnap;
    } else {
        targetSnap = generateRandom64();
        g_pendingTargetGen = targetGen;
        g_pendingTargetHash = targetHash;
        g_pendingTargetSnap = targetSnap;
    }

    const std::vector<uint8_t> nextMain = buildGsv2SnapshotFromTable(nextMainItems, g_nextId, g_vaultId,
                                                                     targetGen, targetSnap);
    if (nextMain.size() > steam_cloud::kMaxBytes) {
        logf("STORE WAL 合并后主库超过 100 MiB 上限（%zu 字节），取消合并并保留 WAL", nextMain.size());
        return false;
    }
    const auto built = PerfClock::now();

    // 三步原子协议：Step 1 写 OP_CHECKPOINT(targetGen, targetSnap, targetHash) → Step 2 提交主库 → Step 3 清空 WAL
    if (hasWalWork && g_walFileInitialized && g_walSeq < (std::numeric_limits<uint32_t>::max)()) {
        WalCheckpointV2 cp{targetGen, targetSnap, targetHash};
        std::vector<uint8_t> cpPayload(sizeof(cp));
        memcpy(cpPayload.data(), &cp, sizeof(cp));
        if (!appendWalRecordV2(kWalOpCheckpoint, 0, cpPayload, "合并标记")) {
            logf("WAL 写入合并准备标记失败，保留现有 WAL");
            return false;
        }
    }
    const auto marked = PerfClock::now();

    const size_t mergedRecords = g_walRecordCount;
    steam_cloud::WriteBatchGuard batch(g_steamMode);
    if (g_steamMode) {
        if (!steam_cloud::writeFile(steam_cloud::kMainFile, nextMain)) {
            logf("STEAM WAL 合并主库提交失败，保留现有主库与 WAL");
            return false;
        }
    } else {
        if (!replaceLocalMainSnapshot(nextMain)) {
            logf("STORE WAL 合并主库替换失败，保留现有主库与 WAL");
            return false;
        }
    }
    const auto mainWritten = PerfClock::now();

    // 主库已持久化：更新内存状态
    g_mainPayloads = std::move(nextMainItems);
    g_generation = targetGen;
    g_snapshotId = targetSnap;
    g_contentHash = targetHash;
    g_mainItemCount = static_cast<uint32_t>(g_mainPayloads.size());
    g_mainBaseNextId = g_nextId;
    g_pendingTargetGen = 0;
    g_pendingTargetHash = 0;
    g_pendingTargetSnap = 0;
    g_walItems.clear();
    g_walRemoved.clear();

    if (g_steamMode) {
        g_steamBytes = nextMain;
        g_steamMainCommitted = true;
        backupSteamSnapshot();
    }
    const bool walCleared = resetWalToEmpty(&batch);
    if (!walCleared) {
        logf("WAL 合并主库已提交，但清空 WAL 失败（重启后将按检查点自动清理）");
        // 若此前处于恢复未落盘状态，在空 WAL 成功持久化前继续保持修复屏障
    } else {
        g_repairPending = false;
    }
    if (g_damaged == 0 && !g_walMismatch && !g_walReadError && !g_rescue.active && !g_repairPending)
        g_layoutVerified = true;

    logf("WAL 合并完成：合并 %zu 条记录，装备 %u 件（GSV2 %zu 字节 gen=%llu snap=%016llx） "
         "合成=%.3fms 标记=%.3fms 主库=%.3fms 清WAL=%.3fms",
         mergedRecords, g_mainItemCount, nextMain.size(),
         static_cast<unsigned long long>(g_generation), static_cast<unsigned long long>(g_snapshotId),
         perfMs(built - started), perfMs(marked - built),
         perfMs(mainWritten - marked), perfMs(PerfClock::now() - mainWritten));
    return true;
}

// ---------------------------------------------------------------- 冲突抢救数据收集辅助

void collectConflictRescueItems(const std::vector<ItemRecord>& mainItems,
                                const std::vector<ParsedWalRecord>& walRecords,
                                std::vector<ItemRecord>& outRescue,
                                size_t& outRemoveCount) {
    // S09：按载荷多集合计数逐件抵扣，保留同一 WAL 内不同 ID 的多份相同装备，绝不压缩成单件
    std::unordered_map<std::string, size_t> deductCounts;
    deductCounts.reserve((mainItems.size() + outRescue.size()) * 2 + 1);
    std::unordered_map<uint32_t, std::string> mainIdFp;
    mainIdFp.reserve(mainItems.size() * 2 + 1);
    std::vector<uint8_t> enc;
    for (const auto& existing : mainItems) {
        if (encodeCompactPayload(existing, enc)) {
            std::string fp(reinterpret_cast<const char*>(enc.data()), enc.size());
            ++deductCounts[fp];
            mainIdFp.emplace(existing.id, std::move(fp));
        }
    }
    // 兼顾多次调用（如云 WAL + 本机备份 WAL 合并收集）：对已收集的候选份数同样逐件抵扣，取并集最大份数
    for (const auto& existing : outRescue) {
        if (encodeCompactPayload(existing, enc)) {
            ++deductCounts[std::string(reinterpret_cast<const char*>(enc.data()), enc.size())];
        }
    }

    std::vector<ItemRecord> walAdds;
    std::unordered_map<uint32_t, size_t> walAddIndex;
    for (const auto& rec : walRecords) {
        if (rec.op == kWalOpAdd) {
            auto prev = walAddIndex.find(rec.itemId);
            if (prev != walAddIndex.end()) walAdds[prev->second].id = 0;
            walAddIndex[rec.itemId] = walAdds.size();
            walAdds.push_back(rec.item);
        } else if (rec.op == kWalOpRemove) {
            auto it = walAddIndex.find(rec.itemId);
            if (it != walAddIndex.end()) {
                walAdds[it->second].id = 0;   // 同一 WAL 内先增后删
                walAddIndex.erase(it);
            } else {
                ++outRemoveCount;
            }
        }
    }
    std::vector<std::string> candFps(walAdds.size());
    std::vector<bool> candHasFp(walAdds.size(), false);
    std::vector<bool> candDeducted(walAdds.size(), false);
    for (size_t i = 0; i < walAdds.size(); ++i) {
        if (walAdds[i].id == 0) continue;
        if (encodeCompactPayload(walAdds[i], enc)) {
            candFps[i].assign(reinterpret_cast<const char*>(enc.data()), enc.size());
            candHasFp[i] = true;
            // 优先按同 (id, 载荷) 与主档抵扣，确保跨 ID 同载荷时不影响原 ID 归属匹配
            auto mit = mainIdFp.find(walAdds[i].id);
            if (mit != mainIdFp.end() && mit->second == candFps[i]) {
                auto dit = deductCounts.find(candFps[i]);
                if (dit != deductCounts.end() && dit->second > 0) {
                    --dit->second;
                    candDeducted[i] = true;
                }
            }
        }
    }
    for (size_t i = 0; i < walAdds.size(); ++i) {
        if (walAdds[i].id == 0 || candDeducted[i]) continue;
        if (candHasFp[i]) {
            auto dit = deductCounts.find(candFps[i]);
            if (dit != deductCounts.end() && dit->second > 0) {
                --dit->second;
                continue;
            }
        }
        outRescue.push_back(std::move(walAdds[i]));
    }
}

// ---------------------------------------------------------------- 滚动历史归档、只读摘要与差异比对

std::string historyRootDir() { return g_storeDir.empty() ? std::string() : (g_storeDir + "\\history"); }

bool isSafeHistoryId(const std::string& id) {
    if (id.empty() || id == "." || id == ".." || id.size() > 120) return false;
    for (char c : id) {
        if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' ||
            c == '<' || c == '>' || c == '|')
            return false;
    }
    return true;
}

bool removeDirectoryRecursive(const std::string& dir) {
    const std::wstring wdir = toWidePath(dir);
    if (wdir.empty()) return false;
    const DWORD dirAttrs = GetFileAttributesW(wdir.c_str());
    if (dirAttrs == INVALID_FILE_ATTRIBUTES) return missingFile(GetLastError());
    // 绝不跟随目录重解析点/联接点递归删除
    if (dirAttrs & FILE_ATTRIBUTE_REPARSE_POINT) return false;
    const std::wstring wpat = toWidePath(dir + "\\*");
    if (!wpat.empty()) {
        WIN32_FIND_DATAW fd{};
        const HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
                const std::string child = dir + "\\" + wideToUtf8(fd.cFileName);
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) removeDirectoryRecursive(child);
                else removeDiskFile(child);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    return RemoveDirectoryW(wdir.c_str()) != 0 || missingFile(GetLastError());
}

StoreItemPreview makeItemPreview(const ItemRecord& r) {
    StoreItemPreview p;
    p.id = r.id;
    p.hardcore = r.hardcore;
    p.timeMs = r.timeMs;
    p.baseRecord = r.baseRecord;
    p.prefixRecord = r.prefixRecord;
    p.suffixRecord = r.suffixRecord;
    p.displayName = text::displayName(r);
    return p;
}

void fillVaultSummaryStats(const std::vector<ItemRecord>& items, StoreVaultSummary& s) {
    s.totalCount = items.size();
    s.normalCount = 0;
    s.hardcoreCount = 0;
    s.lastItemTimeMs = 0;
    s.lastItems.clear();

    // 找出 ID 最大的最近 3 件装备（避免旧版开机毫秒或多机时钟偏差干扰）
    std::vector<size_t> topIdx;
    topIdx.reserve(4);
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].hardcore) ++s.hardcoreCount;
        else ++s.normalCount;
        if (isWallClockTimeMs(items[i].timeMs) && items[i].timeMs > s.lastItemTimeMs)
            s.lastItemTimeMs = items[i].timeMs;
        if (topIdx.size() < 3) {
            topIdx.push_back(i);
            std::sort(topIdx.begin(), topIdx.end(),
                      [&](size_t a, size_t b) { return items[a].id > items[b].id; });
        } else if (items[i].id > items[topIdx.back()].id) {
            topIdx.back() = i;
            std::sort(topIdx.begin(), topIdx.end(),
                      [&](size_t a, size_t b) { return items[a].id > items[b].id; });
        }
    }
    for (size_t idx : topIdx) s.lastItems.push_back(makeItemPreview(items[idx]));
    if (!s.lastItems.empty() && isWallClockTimeMs(s.lastItems.front().timeMs)) {
        s.lastItemTimeMs = s.lastItems.front().timeMs;
    }
}

std::string buildVaultStatusText(uint64_t gen, size_t walCount, int damaged, bool anchorValid) {
    char buf[128] = {};
    if (!anchorValid && damaged > 0) {
        snprintf(buf, sizeof(buf), "存在损坏（%d 处，锚点不可信）", damaged);
    } else if (damaged > 0) {
        snprintf(buf, sizeof(buf), "存在损坏（主档 gen=%llu，异常 %d 处）",
                 static_cast<unsigned long long>(gen), damaged);
    } else if (walCount > 0) {
        snprintf(buf, sizeof(buf), "完整（主档 gen=%llu + 日志 %zu 条）",
                 static_cast<unsigned long long>(gen), walCount);
    } else if (gen > 0) {
        snprintf(buf, sizeof(buf), "完整（主档 gen=%llu）", static_cast<unsigned long long>(gen));
    } else {
        snprintf(buf, sizeof(buf), "只读视图");
    }
    return buf;
}

bool reconstructVaultReadOnly(const std::vector<uint8_t>& mainRaw,
                              const std::vector<uint8_t>& walRaw,
                              bool allowWalReplay,
                              const std::string& label,
                              uint64_t fileTimeMs,
                              std::vector<ItemRecord>& itemsOut,
                              std::unordered_map<uint32_t, std::vector<uint8_t>>& payloadsOut,
                              uint32_t& nextIdOut,
                              StoreVaultSummary& summaryOut,
                              bool& cleanOut) {
    itemsOut.clear();
    payloadsOut.clear();
    nextIdOut = 1;
    summaryOut = {};
    summaryOut.label = label;
    summaryOut.fileTimeMs = fileTimeMs;
    cleanOut = false;

    if (mainRaw.empty()) {
        summaryOut.valid = false;
        summaryOut.status = "主存档缺失";
        return false;
    }
    if (isV1MainBytes(mainRaw)) {
        // 兼容只读展示 v1 主档
        V1Header vh{};
        if (mainRaw.size() < kV1HeaderSize) return false;
        memcpy(&vh, mainRaw.data(), sizeof(vh));
        const size_t body = mainRaw.size() - kV1HeaderSize;
        const size_t nSlots = body / kV1BlockSize;
        uint32_t maxId = 0;
        int damaged = 0;
        for (size_t i = 0; i < nSlots; ++i) {
            uint8_t blk[kV1BlockSize];
            memcpy(blk, mainRaw.data() + kV1HeaderSize + i * kV1BlockSize, kV1BlockSize);
            uint32_t st = 0;
            memcpy(&st, blk, 4);
            if (st == 0) continue;
            if (st != kV1SlotUsed) { ++damaged; continue; }
            ItemRecord rec{};
            std::vector<uint8_t> enc;
            if (decodeV1UsedSlot(blk, rec) == nullptr && encodeCompactPayload(rec, enc)) {
                maxId = std::max(maxId, rec.id);
                payloadsOut[rec.id] = std::move(enc);
                itemsOut.push_back(std::move(rec));
            } else {
                ++damaged;
            }
        }
        nextIdOut = std::max(maxId + 1, validV1Header(vh) ? vh.nextId : 1u);
        summaryOut.valid = true;
        summaryOut.nextId = nextIdOut;
        summaryOut.damagedFrames = damaged;
        summaryOut.status = damaged > 0 ? "旧版 v1（存在损坏）" : "旧版 v1 完整";
        fillVaultSummaryStats(itemsOut, summaryOut);
        WalHeaderV1 emptyWal{};
        const bool noChanges = walRaw.empty() ||
            (walRaw.size() == sizeof(emptyWal) &&
             (memcpy(&emptyWal, walRaw.data(), sizeof(emptyWal)), validWalHeaderV1(emptyWal)));
        cleanOut = damaged == 0 && validV1Header(vh) && body % kV1BlockSize == 0 && noChanges;
        if (!cleanOut) summaryOut.status = "旧版主档或日志无法完整验证";
        return true;
    }

    Gsv2ParseResult parsed = parseGsv2File(mainRaw);
    if (!parsed.anchorTrusted && parsed.items.empty() && parsed.damagedFrames > 0) {
        summaryOut.valid = false;
        summaryOut.damagedFrames = parsed.damagedFrames;
        summaryOut.status = "主存档无法解析";
        return false;
    }

    itemsOut = std::move(parsed.items);
    payloadsOut = parsed.payloads.toMap();
    uint32_t maxId = parsed.maxItemId;
    uint32_t nextUpper = parsed.anchorTrusted ? std::max(maxId + 1, parsed.anchor.nextId) : (maxId + 1);
    size_t walBiz = 0;
    int walDamaged = 0;
    bool walMatched = false;

    if (allowWalReplay && !walRaw.empty()) {
        if (walRaw.size() < kWalHeaderSize) {
            walDamaged += 1;
        } else {
            WalHeaderV2 wh{};
            memcpy(&wh, walRaw.data(), sizeof(wh));
            if (validWalHeaderV2(wh) && parsed.anchorTrusted &&
                wh.baseVaultId == parsed.anchor.vaultId &&
                wh.baseGeneration == parsed.anchor.generation &&
                wh.baseSnapshotId == parsed.anchor.snapshotId &&
                wh.baseContentHash == parsed.anchor.contentHash) {
                walMatched = true;
                nextUpper = std::max(nextUpper, wh.baseNextId);
                WalParseResult pw = parseWalRecords(walRaw, kWalHeaderSize, true);
                walDamaged = pw.damaged + (pw.hasSeqGap ? 1 : 0);
                std::unordered_map<uint32_t, size_t> posById;
                posById.reserve(itemsOut.size() * 2 + 1);
                for (size_t i = 0; i < itemsOut.size(); ++i) posById[itemsOut[i].id] = i;
                std::unordered_set<uint32_t> removedIds;
                for (const auto& rec : pw.records) {
                    if (rec.op == kWalOpAdd) {
                        maxId = std::max(maxId, rec.item.id);
                        removedIds.erase(rec.item.id);
                        payloadsOut[rec.item.id] = rec.payload;
                        auto it = posById.find(rec.item.id);
                        if (it != posById.end()) {
                            itemsOut[it->second] = rec.item;
                        } else {
                            posById[rec.item.id] = itemsOut.size();
                            itemsOut.push_back(rec.item);
                        }
                        ++walBiz;
                    } else if (rec.op == kWalOpRemove) {
                        maxId = std::max(maxId, rec.itemId);
                        payloadsOut.erase(rec.itemId);
                        removedIds.insert(rec.itemId);
                        ++walBiz;
                    }
                }
                if (!removedIds.empty()) {
                    itemsOut.erase(std::remove_if(itemsOut.begin(), itemsOut.end(),
                                                  [&](const ItemRecord& x) { return removedIds.count(x.id) > 0; }),
                                   itemsOut.end());
                }
                nextUpper = std::max(nextUpper, pw.maxSeenItemId + 1);
            } else {
                walDamaged += 1;
            }
        }
    }

    nextIdOut = std::max(nextUpper, maxId + 1);
    summaryOut.valid = true;
    summaryOut.vaultId = parsed.anchorTrusted ? parsed.anchor.vaultId : 0;
    summaryOut.generation = parsed.anchorTrusted ? parsed.anchor.generation : 0;
    summaryOut.snapshotId = parsed.anchorTrusted ? parsed.anchor.snapshotId : 0;
    summaryOut.nextId = nextIdOut;
    summaryOut.walRecordCount = walBiz;
    summaryOut.damagedFrames = parsed.damagedFrames + walDamaged;
    summaryOut.status = buildVaultStatusText(summaryOut.generation, walBiz, summaryOut.damagedFrames, parsed.anchorTrusted);
    fillVaultSummaryStats(itemsOut, summaryOut);
    cleanOut = (parsed.exactComplete || parsed.singleEndRepairable) && walDamaged == 0 &&
               (!allowWalReplay || walRaw.empty() || walMatched);
    return true;
}

// 能列出幸存装备不代表镜像完整。读取失败也不能当成原本没有日志。
void reconstructMirrorB(const char* label, uint64_t fileTimeMs) {
    auto& c = g_conflictState;
    reconstructVaultReadOnly(c.rawMainB, c.rawWalB, true, label, fileTimeMs,
                             c.itemsB, c.payloadsB, c.nextIdB, c.report.sideB, c.sideBClean);
    if (!g_walDiskBackupReadable) {
        c.sideBClean = false;
        c.report.sideB.status = "本机镜像日志无法读取，暂不能恢复";
    }
}

bool canPublishSideB() {
    return g_conflictState.report.sideB.valid &&
           (g_conflictState.sideBClean || g_conflictState.walRescuePreview);
}

std::string itemContentKey(const ItemRecord& item, const std::unordered_map<uint32_t, std::vector<uint8_t>>& payloads) {
    std::string key;
    key.push_back(item.hardcore ? '1' : '0');
    auto it = payloads.find(item.id);
    if (it != payloads.end()) {
        key.append(reinterpret_cast<const char*>(it->second.data()), it->second.size());
        return key;
    }
    std::vector<uint8_t> enc;
    if (encodeCompactPayload(item, enc)) {
        key.append(reinterpret_cast<const char*>(enc.data()), enc.size());
    } else {
        key += item.baseRecord + "#" + std::to_string(item.seed);
    }
    return key;
}

void computeVaultDiff(const std::vector<ItemRecord>& itemsA,
                      const std::unordered_map<uint32_t, std::vector<uint8_t>>& payloadsA,
                      uint32_t nextIdA,
                      const std::vector<ItemRecord>& itemsB,
                      const std::unordered_map<uint32_t, std::vector<uint8_t>>& payloadsB,
                      uint32_t nextIdB,
                      StoreDiffSummary& diff, uint32_t liveNextId = 0,
                      std::vector<uint32_t>* mergeIds = nullptr) {
    diff = {};
    // 1) 多集合内容差（按完整载荷+模式计数，绝不把同载荷多件压成一件）
    // 先抵消同号同载荷，再按内容比较余下的装备。否则 B 的已删旧号会抢占
    // A 中仍在的同款，导致真正的共同项被当成新增并重新编号。
    auto sameSlot = [&](uint32_t id) {
        const auto a = payloadsA.find(id), b = payloadsB.find(id);
        return a != payloadsA.end() && b != payloadsB.end() && a->second == b->second;
    };
    std::unordered_map<std::string, size_t> remA, remB;
    for (const auto& a : itemsA)
        if (!sameSlot(a.id)) ++remA[itemContentKey(a, payloadsA)];
    for (const auto& b : itemsB)
        if (!sameSlot(b.id)) ++remB[itemContentKey(b, payloadsB)];

    for (const auto& a : itemsA) {
        if (sameSlot(a.id)) continue;
        const std::string k = itemContentKey(a, payloadsA);
        auto it = remB.find(k);
        if (it != remB.end() && it->second > 0) {
            --it->second;
        } else {
            ++diff.onlyInACount;
            if (diff.onlyInAPreview.size() < kMaxDiffPreviewItems)
                diff.onlyInAPreview.push_back(makeItemPreview(a));
        }
    }
    // 预览与提交均按 B 的编号顺序消耗重复件，保留原分支的防复活边界。
    uint32_t availableId = std::max({nextIdA, nextIdB, liveNextId});
    std::vector<const ItemRecord*> ordered;
    ordered.reserve(itemsB.size());
    for (const auto& item : itemsB) if (!sameSlot(item.id)) ordered.push_back(&item);
    std::sort(ordered.begin(), ordered.end(), [](const auto* a, const auto* b) { return a->id < b->id; });
    for (const auto* ptr : ordered) {
        const auto& b = *ptr;
        const std::string k = itemContentKey(b, payloadsB);
        auto it = remA.find(k);
        if (it != remA.end() && it->second > 0) {
            --it->second;
        } else {
            ++diff.onlyInBCount;
            if ((b.id < nextIdA && !payloadsA.count(b.id)) || !payloadsB.count(b.id)) {
                ++diff.skippedOldCount;
            } else if (payloadsA.size() + diff.mergeableCount >= lib::kMaxItems ||
                       availableId == (std::numeric_limits<uint32_t>::max)()) {
                ++diff.skippedLimitCount;
            } else {
                if (mergeIds) mergeIds->push_back(b.id);
                ++availableId;
                ++diff.mergeableCount;
            }
            if (diff.onlyInBPreview.size() < kMaxDiffPreviewItems)
                diff.onlyInBPreview.push_back(makeItemPreview(b));
        }
    }

    // 2) 按 ID 对照同号异物与旧 ID 缺失（提示可能已取回/删除）
    std::unordered_map<uint32_t, const ItemRecord*> mapA, mapB;
    mapA.reserve(itemsA.size() * 2 + 1);
    mapB.reserve(itemsB.size() * 2 + 1);
    for (const auto& a : itemsA) mapA[a.id] = &a;
    for (const auto& b : itemsB) mapB[b.id] = &b;
    const uint32_t sharedIdCeiling = std::min(nextIdA, nextIdB);

    for (const auto& a : itemsA) {
        auto bit = mapB.find(a.id);
        if (bit == mapB.end()) {
            if (a.id < sharedIdCeiling) ++diff.removedInBCount;
        } else if (itemContentKey(a, payloadsA) != itemContentKey(*bit->second, payloadsB)) {
            ++diff.sameIdDiffCount;
            if (diff.sameIdDiffPreview.size() < kMaxDiffPreviewItems)
                diff.sameIdDiffPreview.push_back(makeItemPreview(*bit->second));
        }
    }
    for (const auto& b : itemsB) {
        if (!mapA.count(b.id) && b.id < sharedIdCeiling) ++diff.removedInACount;
    }
}

struct HistoryCheck {
    std::string files;
    std::string walCount;
};
bool parseHistoryMetaFile(const std::string& path, StoreHistoryEntry& entry, HistoryCheck* check = nullptr);

bool matchesOwnedHistoryDirName(const std::string& name) {
    // 严格匹配 archiveHistorySnapshot 生成格式：YYYYMMDD_HHMMSS_<tag>_gen<digits>_<8hex>[_<2digits>]
    if (name.size() < 29 || name.size() > 120) return false;
    auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
    auto isHex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
    for (int i = 0; i < 8; ++i) if (!isDigit(name[i])) return false;
    if (name[8] != '_') return false;
    for (int i = 9; i < 15; ++i) if (!isDigit(name[i])) return false;
    if (name[15] != '_') return false;

    size_t end = name.size();
    // 可选 _NN 后缀（02..99）
    if (end >= 3 && name[end - 3] == '_' && isDigit(name[end - 2]) && isDigit(name[end - 1])) {
        // 检查前面是否为 _<8hex>
        if (end >= 12 && name[end - 12] == '_') {
            bool hexOk = true;
            for (size_t i = end - 11; i < end - 3; ++i) if (!isHex(name[i])) { hexOk = false; break; }
            if (hexOk) end -= 3;
        }
    }
    if (end < 29) return false;
    if (name[end - 9] != '_') return false;
    for (size_t i = end - 8; i < end; ++i) if (!isHex(name[i])) return false;
    const size_t genSep = name.rfind("_gen", end - 9);
    if (genSep == std::string::npos || genSep <= 16) return false;
    const size_t genStart = genSep + 4;
    if (genStart >= end - 9) return false;
    for (size_t i = genStart; i < end - 9; ++i) if (!isDigit(name[i])) return false;
    // tag 段位于 [16, genSep)
    for (size_t i = 16; i < genSep; ++i) {
        const char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    return true;
}

bool isOwnedHistoryArchiveDir(const std::string& dir, const std::string& name, DWORD attrs) {
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return false;
    if (!matchesOwnedHistoryDirName(name)) return false;
    const std::wstring wpat = toWidePath(dir + "\\*");
    if (wpat.empty()) return false;
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool hasMeta = false, hasPayload = false, validStructure = true;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
            validStructure = false;
            break;
        }
        const std::string fn = wideToUtf8(fd.cFileName);
        if (_stricmp(fn.c_str(), "meta.txt") == 0) hasMeta = true;
        else if (_stricmp(fn.c_str(), "items.gsv") == 0 || _stricmp(fn.c_str(), "items.wal") == 0) hasPayload = true;
        else {
            validStructure = false;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!validStructure || !hasMeta || !hasPayload) return false;

    StoreHistoryEntry entry{};
    HistoryCheck check{};
    if (!parseHistoryMetaFile(dir + "\\meta.txt", entry, &check)) return false;
    return entry.archivedTimeMs > 0 && (!check.files.empty() || !check.walCount.empty());
}

bool removeOwnedHistoryArchiveDir(const std::string& dir) {
    const std::wstring wdir = toWidePath(dir);
    if (wdir.empty()) return false;
    const DWORD attrs = GetFileAttributesW(wdir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return missingFile(GetLastError());
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return false;
    // 只删除白名单归档文件，绝不盲目递归删除未知子项
    removeDiskFile(dir + "\\meta.txt");
    removeDiskFile(dir + "\\items.gsv");
    removeDiskFile(dir + "\\items.wal");
    return RemoveDirectoryW(wdir.c_str()) != 0 || missingFile(GetLastError());
}

void pruneOldHistoryDirs(const std::string& keepId) {
    const std::string root = historyRootDir();
    if (root.empty()) return;
    const std::wstring wpat = toWidePath(root + "\\*");
    if (wpat.empty()) return;
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::string> dirs;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        const std::string name = wideToUtf8(fd.cFileName);
        if (isOwnedHistoryArchiveDir(root + "\\" + name, name, fd.dwFileAttributes)) {
            dirs.emplace_back(name);
        } else {
            logf("STORE 历史轮换跳过非归属目录（已保留）：%s", name.c_str());
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (dirs.size() <= kMaxHistoryEntries) return;
    std::sort(dirs.begin(), dirs.end()); // 按时间戳字典序升序，最旧在前
    size_t toDrop = dirs.size() - kMaxHistoryEntries;
    for (const auto& name : dirs) {
        if (toDrop == 0) break;
        if (!keepId.empty() && name == keepId) continue;
        if (!g_conflictState.report.historyArchiveId.empty() && name == g_conflictState.report.historyArchiveId)
            continue;
        if (removeOwnedHistoryArchiveDir(root + "\\" + name)) --toDrop;
    }
}

bool writeAndVerifyFile(const std::string& path, const std::vector<uint8_t>& bytes) {
    if (!writeDiskBytes(path, bytes.data(), static_cast<DWORD>(bytes.size()))) return false;
    std::vector<uint8_t> check;
    bool missing = false;
    return readDiskBytesAllowEmpty(path, check, missing) && !missing && check == bytes;
}

// 日志可能恰好丢失整帧甚至整个文件，逐帧校验无法识别这种截断。
std::string historyFileCheck(const std::vector<uint8_t>& main, const std::vector<uint8_t>& wal) {
    auto part = [](const std::vector<uint8_t>& raw) {
        return std::to_string(raw.size()) + "-" + std::to_string(crc32(raw.data(), raw.size()));
    };
    return part(main) + "/" + part(wal);
}

bool archiveHistorySnapshot(const std::string& reasonTag,
                            const std::string& reasonText,
                            const std::vector<uint8_t>& mainRaw,
                            const std::vector<uint8_t>& walRaw,
                            const StoreVaultSummary& summary,
                            std::string& outId) {
    outId.clear();
    if (g_storeDir.empty() || (mainRaw.empty() && walRaw.empty())) return false;
    const std::string root = historyRootDir();
    const std::wstring wroot = toWidePath(root);
    if (wroot.empty()) return false;
    CreateDirectoryW(wroot.c_str(), nullptr);
    const DWORD attrs = GetFileAttributesW(wroot.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return false;

    const uint64_t nowMs = currentWallTimeMs();
    char baseName[128] = {};
    snprintf(baseName, sizeof(baseName), "%s_%s_gen%llu_%08x",
             formatLocalStampCompact(nowMs).c_str(),
             reasonTag.c_str(),
             static_cast<unsigned long long>(summary.generation),
             static_cast<unsigned>(summary.snapshotId & 0xFFFFFFFFu));

    std::string chosenId = baseName;
    std::string dir = root + "\\" + chosenId;
    for (int suffix = 2; suffix <= 99; ++suffix) {
        const std::wstring wdir = toWidePath(dir);
        if (!wdir.empty() && GetFileAttributesW(wdir.c_str()) == INVALID_FILE_ATTRIBUTES &&
            missingFile(GetLastError())) break;
        char suf[16] = {};
        snprintf(suf, sizeof(suf), "_%02d", suffix);
        chosenId = std::string(baseName) + suf;
        dir = root + "\\" + chosenId;
    }
    const std::wstring wchosen = toWidePath(dir);
    if (wchosen.empty() || !CreateDirectoryW(wchosen.c_str(), nullptr)) return false;

    if (!mainRaw.empty() && !writeAndVerifyFile(dir + "\\items.gsv", mainRaw)) {
        removeDirectoryRecursive(dir);
        return false;
    }
    if (!walRaw.empty() && !writeAndVerifyFile(dir + "\\items.wal", walRaw)) {
        removeDirectoryRecursive(dir);
        return false;
    }

    // 写可读元数据（供「设置 → 存档历史备份」快速列举）
    std::string meta = "files_v1=" + historyFileCheck(mainRaw, walRaw) + "\n";
    meta += "reason=" + reasonText + "\n";
    meta += "archived_ms=" + std::to_string(nowMs) + "\n";
    meta += "label=" + summary.label + "\n";
    meta += "status=" + summary.status + "\n";
    meta += "total=" + std::to_string(summary.totalCount) + "\n";
    meta += "normal=" + std::to_string(summary.normalCount) + "\n";
    meta += "hardcore=" + std::to_string(summary.hardcoreCount) + "\n";
    meta += "vault_id=" + std::to_string(summary.vaultId) + "\n";
    meta += "generation=" + std::to_string(summary.generation) + "\n";
    meta += "snapshot_id=" + std::to_string(summary.snapshotId) + "\n";
    meta += "next_id=" + std::to_string(summary.nextId) + "\n";
    meta += "wal_count=" + std::to_string(summary.walRecordCount) + "\n";
    meta += "damaged=" + std::to_string(summary.damagedFrames) + "\n";
    meta += "last_time_ms=" + std::to_string(summary.lastItemTimeMs) + "\n";
    meta += "file_time_ms=" + std::to_string(summary.fileTimeMs) + "\n";
    if (!summary.lastItems.empty()) {
        const auto& top = summary.lastItems.front();
        meta += "last_item_id=" + std::to_string(top.id) + "\n";
        meta += "last_item_hc=" + std::string(top.hardcore ? "1" : "0") + "\n";
        meta += "last_item_time=" + std::to_string(top.timeMs) + "\n";
        meta += "last_item_base=" + top.baseRecord + "\n";
        meta += "last_item_prefix=" + top.prefixRecord + "\n";
        meta += "last_item_suffix=" + top.suffixRecord + "\n";
        meta += "last_item_name=" + top.displayName + "\n";
    }
    if (!writeAndVerifyFile(dir + "\\meta.txt", std::vector<uint8_t>(meta.begin(), meta.end()))) {
        removeDirectoryRecursive(dir);
        return false;
    }

    outId = chosenId;
    pruneOldHistoryDirs(chosenId);
    logf("STORE 已滚动归档历史备份：%s（%s，%zu 件，gen=%llu）",
         chosenId.c_str(), reasonText.c_str(), summary.totalCount,
         static_cast<unsigned long long>(summary.generation));
    return true;
}

bool parseHistoryMetaFile(const std::string& path, StoreHistoryEntry& entry, HistoryCheck* check) {
    std::vector<uint8_t> raw;
    bool missing = false;
    if (!readDiskBytesAllowEmpty(path, raw, missing) || missing || raw.empty()) return false;
    const std::string text(reinterpret_cast<const char*>(raw.data()), raw.size());
    StoreItemPreview top{};
    bool hasTop = false;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq != std::string::npos) {
            const std::string k = line.substr(0, eq);
            const std::string v = line.substr(eq + 1);
            if (k == "reason") entry.reason = v;
            else if (k == "archived_ms") entry.archivedTimeMs = std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "label") entry.summary.label = v;
            else if (k == "status") entry.summary.status = v;
            else if (k == "total") entry.summary.totalCount = static_cast<size_t>(std::strtoull(v.c_str(), nullptr, 10));
            else if (k == "normal") entry.summary.normalCount = static_cast<size_t>(std::strtoull(v.c_str(), nullptr, 10));
            else if (k == "hardcore") entry.summary.hardcoreCount = static_cast<size_t>(std::strtoull(v.c_str(), nullptr, 10));
            else if (k == "vault_id") entry.summary.vaultId = std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "generation") entry.summary.generation = std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "snapshot_id") entry.summary.snapshotId = std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "next_id") entry.summary.nextId = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
            else if (k == "files_v1" && check) check->files = v;
            else if (k == "wal_count") {
                entry.summary.walRecordCount = static_cast<size_t>(std::strtoull(v.c_str(), nullptr, 10));
                if (check) check->walCount = v;
            }
            else if (k == "damaged") entry.summary.damagedFrames = std::atoi(v.c_str());
            else if (k == "last_time_ms") entry.summary.lastItemTimeMs = std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "file_time_ms") entry.summary.fileTimeMs = std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "last_item_id") { top.id = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10)); hasTop = true; }
            else if (k == "last_item_hc") top.hardcore = (v == "1");
            else if (k == "last_item_time") top.timeMs = std::strtoull(v.c_str(), nullptr, 10);
            else if (k == "last_item_base") top.baseRecord = v;
            else if (k == "last_item_prefix") top.prefixRecord = v;
            else if (k == "last_item_suffix") top.suffixRecord = v;
            else if (k == "last_item_name") top.displayName = v;
        }
        pos = end + 1;
    }
    entry.summary.valid = true;
    if (hasTop) entry.summary.lastItems.push_back(std::move(top));
    return true;
}

void invalidateDescRowsForVaultChange(uint64_t oldVaultId, uint64_t newVaultId,
                                      const std::unordered_map<uint32_t, std::vector<uint8_t>>& oldPayloads,
                                      const std::unordered_map<uint32_t, std::vector<uint8_t>>& newPayloads);
std::vector<ItemRecord> decodeItemsFromPayloadMap(const std::unordered_map<uint32_t, std::vector<uint8_t>>& payloads);

bool publishResolvedInventory(const std::unordered_map<uint32_t, std::vector<uint8_t>>& targetPayloads,
                              uint64_t targetVaultId,
                              uint64_t targetGen,
                              uint32_t targetNextId,
                              bool writeCheckpointOnCurrentWal,
                              bool* outMainCommitted = nullptr) {
    if (outMainCommitted) *outMainCommitted = false;
    if (g_unsupportedVersion != 0 || g_walReadError) return false;
    if (g_steamMode) {
        if (!g_steamAvailable || g_steamReadOnly || !steam_cloud::enabled()) return false;
    } else if (g_file == INVALID_HANDLE_VALUE && g_storeLock == INVALID_HANDLE_VALUE) {
        return false;
    }

    std::unordered_map<uint32_t, std::vector<uint8_t>> prevPayloads;
    prevPayloads.reserve((g_mainPayloads.size() + g_walItems.size()) * 2 + 1);
    for (const auto& s : g_mainPayloads.slots) {
        if (!g_walRemoved.count(s.id) && !g_walItems.count(s.id)) {
            const uint8_t* p = g_mainPayloads.dataOf(s);
            prevPayloads.emplace(s.id, std::vector<uint8_t>(p, p + s.length));
        }
    }
    for (const auto& kv : g_walItems) prevPayloads[kv.first] = kv.second;
    const uint64_t prevVaultId = g_vaultId;

    CompactPayloadTable nextTable = tableFromMap(targetPayloads);
    const uint64_t vaultId = targetVaultId ? targetVaultId : generateRandom64();
    const uint64_t gen = targetGen > 0 ? targetGen : 1ULL;
    const uint64_t snapId = generateRandom64();
    uint64_t contentHash = 0;
    const std::vector<uint8_t> packed =
        buildGsv2SnapshotFromTable(nextTable, targetNextId, vaultId, gen, snapId, &contentHash);
    if (packed.size() > steam_cloud::kMaxBytes) {
        logf("STORE 发布目标主档超过 100 MiB 上限（%zu 字节），中止发布", packed.size());
        return false;
    }

    if (writeCheckpointOnCurrentWal && g_walFileInitialized && g_walRecordCount > 0 &&
        g_walSeq < (std::numeric_limits<uint32_t>::max)()) {
        WalCheckpointV2 cp{gen, snapId, contentHash};
        std::vector<uint8_t> cpPayload(sizeof(cp));
        memcpy(cpPayload.data(), &cp, sizeof(cp));
        if (!appendWalRecordV2(kWalOpCheckpoint, 0, cpPayload, "裁决合并标记")) {
            logf("STORE 裁决发布写检查点标记失败，维持原状态");
            return false;
        }
    }

    steam_cloud::WriteBatchGuard batch(g_steamMode);
    if (g_steamMode) {
        if (!steam_cloud::writeFile(steam_cloud::kMainFile, packed)) {
            logf("STEAM 裁决发布主档提交失败");
            return false;
        }
    } else {
        if (!replaceLocalMainSnapshot(packed)) {
            logf("STORE 裁决发布本地主档替换失败");
            return false;
        }
    }
    if (outMainCommitted) *outMainCommitted = true;

    g_vaultId = vaultId;
    g_generation = gen;
    g_snapshotId = snapId;
    g_contentHash = contentHash;
    g_mainPayloads = std::move(nextTable);
    g_mainItemCount = static_cast<uint32_t>(g_mainPayloads.size());
    g_nextId = targetNextId;
    g_mainBaseNextId = targetNextId;
    g_pendingTargetGen = 0;
    g_pendingTargetHash = 0;
    g_pendingTargetSnap = 0;
    g_walItems.clear();
    g_walRemoved.clear();

    if (g_steamMode) {
        g_steamBytes = packed;
        g_steamLoaded = true;
        g_steamMainCommitted = true;
        backupSteamSnapshot();
    }
    // P1-07：按变更差量失效或清空同号旧装备的 SQLite 描述缓存，防止切换版本后套用旧名称/旧图标
    invalidateDescRowsForVaultChange(prevVaultId, vaultId, prevPayloads, targetPayloads);

    const bool walResetOk = resetWalToEmpty(&batch);
    if (!walResetOk) {
        // P1-05：主档已提交但重置 WAL 失败 → 显式进入只读阻塞态，禁止继续写入并立刻提示用户
        g_damaged = 0;
        g_walDamaged = 0;
        g_rescue = {};
        g_walConflict = {};
        g_walMismatch = true;
        g_walFileInitialized = false;
        g_layoutVerified = false;
        g_blockReason = "新主存档已提交，但改动日志重置失败，已暂停写入以防主档与日志错配；请重试或重启游戏";

        g_conflictState = {};
        g_conflictState.rawMainA = packed;
        g_conflictState.rawWalA = g_steamMode ? g_walBytes : std::vector<uint8_t>{};
        g_conflictState.payloadsA = targetPayloads;
        g_conflictState.itemsA = decodeItemsFromPayloadMap(targetPayloads);
        g_conflictState.nextIdA = g_nextId;
        g_conflictState.initialNextIdA = g_nextId;
        g_conflictState.sideAClean = false;
        StoreVaultSummary& s = g_conflictState.report.sideA;
        s.valid = true;
        s.label = g_steamMode ? "存档 A：已提交的 Steam 新主档" : "存档 A：已提交的新主档";
        s.status = "主档已更新，日志尚未重置";
        s.vaultId = g_vaultId;
        s.generation = g_generation;
        s.snapshotId = g_snapshotId;
        s.nextId = g_nextId;
        s.fileTimeMs = currentWallTimeMs();
        fillVaultSummaryStats(g_conflictState.itemsA, s);
        g_conflictState.report.active = true;
        g_conflictState.report.blocking = true;
        g_conflictState.report.kind = StoreConflictKind::WalMismatch;
        g_conflictState.report.title = "新主存档已提交，但日志重置失败";
        g_conflictState.report.summary = "主存档已切换并提交，仅等待重置旧改动日志（切换前的原存档已完整归档至历史备份）。";
        g_conflictState.report.riskHint = "在日志成功重置前已锁定只读。解除文件占用后点击「采用存档 A」可完成收尾，或重启游戏后核对。";
        g_conflictState.report.canWaitForSync = g_steamMode;
        g_conflictState.report.canAdoptA = true;
        g_conflictState.report.canAdoptB = false;
        g_conflictState.report.canMergeUniqueAdds = false;
        logf("STORE 裁决发布主档成功但重置 WAL 失败（gen=%llu snap=%016llx），已锁定只读防止写入错配",
             static_cast<unsigned long long>(g_generation), static_cast<unsigned long long>(g_snapshotId));
        return false;
    }

    g_damaged = 0;
    g_walDamaged = 0;
    g_walMismatch = false;
    g_walReadError = false;
    g_repairPending = false;
    g_rescue = {};
    g_walConflict = {};
    g_blockReason.clear();
    if (!g_steamMode && g_file != INVALID_HANDLE_VALUE) g_localMainLoaded = true;
    g_layoutVerified = true;
    logf("STORE 裁决发布完成：%u 件（gen=%llu snap=%016llx nextId=%u）",
         g_mainItemCount, static_cast<unsigned long long>(g_generation),
         static_cast<unsigned long long>(g_snapshotId), g_nextId);
    return true;
}

std::vector<ItemRecord> decodeItemsFromPayloadMap(const std::unordered_map<uint32_t, std::vector<uint8_t>>& payloads) {
    std::vector<ItemRecord> out;
    out.reserve(payloads.size());
    for (const auto& kv : payloads) {
        ItemRecord r{};
        if (decodeCompactPayload(kv.second.data(), kv.second.size(), kv.first, r)) {
            out.push_back(std::move(r));
        }
    }
    std::sort(out.begin(), out.end(), [](const ItemRecord& a, const ItemRecord& b) { return a.id < b.id; });
    return out;
}

// ---------------------------------------------------------------- V1 只读解析与自动单向升级到 V2

struct V1LoadResult {
    bool valid = false;
    bool complete = false;
    int damagedSlots = 0;
    uint32_t nextIdHint = 1;
    uint64_t createTimeMs = 0;
    uint32_t rawMainCrc = 0;
    std::vector<ItemRecord> items;
    std::unordered_map<uint32_t, std::vector<uint8_t>> compactPayloads;
    std::unordered_map<uint32_t, uint32_t> v1SlotCrcs;
    uint32_t maxItemId = 0;
};

V1LoadResult parseV1Main(const std::vector<uint8_t>& bytes) {
    V1LoadResult res;
    if (bytes.size() < kV1HeaderSize) return res;
    V1Header hdr{};
    memcpy(&hdr, bytes.data(), kV1HeaderSize);
    const bool hdrOk = validV1Header(hdr);
    const size_t body = bytes.size() - kV1HeaderSize;
    const uint32_t slotsInFile = static_cast<uint32_t>(body / kV1BlockSize);
    const bool tailBad = (body % kV1BlockSize) != 0;
    res.valid = true;
    res.complete = hdrOk && hdr.slotCount == slotsInFile && !tailBad;
    res.createTimeMs = hdrOk ? hdr.createTimeMs : 0;
    res.nextIdHint = hdrOk ? hdr.nextId : 0;
    res.rawMainCrc = crc32(bytes.data(), bytes.size());

    std::unordered_map<uint32_t, size_t> outIndexOfId;
    uint8_t blk[kV1BlockSize];
    for (uint32_t i = 0; i < slotsInFile; ++i) {
        memcpy(blk, bytes.data() + kV1HeaderSize + static_cast<size_t>(i) * kV1BlockSize, kV1BlockSize);
        uint32_t state = 0, slotCrc = 0;
        memcpy(&state, blk, 4);
        memcpy(&slotCrc, blk + 8, 4);
        if (state != kV1SlotUsed) {
            uint32_t len = 0;
            memcpy(&len, blk + 4, 4);
            memset(blk + 8, 0, 4);
            if (state != kV1SlotFree || len != 0 || slotCrc != crc32(blk, kV1BlockSize)) {
                res.complete = false;
                ++res.damagedSlots;
            }
            continue;
        }
        ItemRecord item;
        if (decodeV1UsedSlot(blk, item) != nullptr) {
            res.complete = false;
            ++res.damagedSlots;
            continue;
        }
        std::vector<uint8_t> compact;
        if (!encodeCompactPayload(item, compact)) {
            res.complete = false;
            ++res.damagedSlots;
            continue;
        }
        auto existing = outIndexOfId.find(item.id);
        if (existing != outIndexOfId.end()) {
            res.complete = false;
            ++res.damagedSlots;
            res.items[existing->second] = item;
        } else {
            outIndexOfId.emplace(item.id, res.items.size());
            res.items.push_back(item);
        }
        res.compactPayloads[item.id] = std::move(compact);
        res.v1SlotCrcs[item.id] = slotCrc;
        res.maxItemId = std::max(res.maxItemId, item.id);
    }
    return res;
}

bool appendV1CheckpointRecord(std::vector<uint8_t>& walRaw, uint32_t maxSeq, uint32_t targetCrc) {
    std::vector<uint8_t> cpPayload(4);
    memcpy(cpPayload.data(), &targetCrc, 4);
    const auto frame = encodeWalRecordRaw(kWalV1RecordMagic, maxSeq + 1, kWalOpCheckpoint, 0, cpPayload, kV1BlockSize - 12);
    if (frame.empty()) return false;
    if (g_steamMode) {
        if (walRaw.size() + frame.size() > steam_cloud::kMaxBytes) return false;
        std::vector<uint8_t> nextWal = walRaw;
        nextWal.insert(nextWal.end(), frame.begin(), frame.end());
        return steam_cloud::writeFile(steam_cloud::kWalFile, nextWal);
    }
    closeLocalWalFile();
    std::vector<uint8_t> nextWal = walRaw;
    nextWal.insert(nextWal.end(), frame.begin(), frame.end());
    return writeDiskBytes(g_walFilePath, nextWal.data(), static_cast<DWORD>(nextWal.size()));
}

int loadAndUpgradeV1(const std::vector<uint8_t>& v1MainRaw, const std::vector<uint8_t>& v1WalRaw,
                     bool walPresent, bool walReadOk, std::vector<ItemRecord>& out) {
    V1LoadResult mainRes = parseV1Main(v1MainRaw);
    if (!mainRes.valid) return 0;

    // 1) v1 没有单调 generation，createTimeMs 仅是开机毫秒且增删不更新：
    //    云主档受损时绝不凭 createTimeMs 自动拿本机旧备份替代发布（否则可能复活已删装备/丢新增装备）。
    //    改为分别归档损坏云原件与候选本机镜像，进入只读抢救待确认。
    std::vector<uint8_t> effectiveMainRaw = v1MainRaw;
    if ((!mainRes.complete || mainRes.damagedSlots > 0) && g_steamMode) {
        std::string corruptArchived;
        if (archiveOriginalBytes(g_storeDir, "items.gsv.cloud", ".corrupt", v1MainRaw, &corruptArchived)) {
            logf("STORE v1 云主档损坏，已独立保全损坏云原件：%s", corruptArchived.c_str());
        }
        if (g_steamDiskBackupReadable && !g_steamDiskBackup.empty() && g_steamDiskBackup != v1MainRaw) {
            std::string bakArchived;
            if (archiveOriginalBytes(g_storeDir, "items.gsv.mirror", ".v1.bak", g_steamDiskBackup, &bakArchived)) {
                logf("STORE v1 存在不同的本机旧镜像，已独立保全以供人工核对（绝不自动替代发布）：%s",
                     bakArchived.c_str());
            }
        }
    }

    out = mainRes.items;
    std::unordered_map<uint32_t, size_t> outIndexOfId;
    for (size_t i = 0; i < out.size(); ++i) outIndexOfId[out[i].id] = i;
    auto upgradedPayloads = mainRes.compactPayloads;
    std::unordered_map<uint32_t, uint32_t> v1Crcs = mainRes.v1SlotCrcs;
    uint32_t maxId = mainRes.maxItemId;
    uint32_t nextIdUpper = std::max(maxId + 1, mainRes.nextIdHint);

    // 提前只读检查在途取回意图（绝不提前删除标记，防止冲突分支绕过取回锁定）
    const bool hasPendingReturnOnBase = g_steamMode && checkReturnIntent(v1Crcs, upgradedPayloads, false);

    bool hasV1WalBusiness = false;
    uint32_t v1WalMaxSeq = 0;
    std::vector<uint8_t> v1WalForCp = v1WalRaw;

    if (!walReadOk) {
        g_walReadError = true;
        g_walMismatch = true;
        g_blockReason = "无法读取改动日志（可能被其他程序占用），暂缓升级并锁定只读";
        logf("WAL v1 无法读取，暂缓升级到 v2 并暂停写入");
        return static_cast<int>(out.size());
    } else if (!g_steamMode && walPresent && v1WalRaw.empty()) {
        mainRes.complete = false;
        g_walDamaged += 1;
        logf("WAL v1 存在但为空（0 字节），无法确认删除记录是否丢失，暂缓自动升级并进入只读抢救");
    } else if (walPresent && !v1WalRaw.empty()) {
        // 先检查是否混配了 v2 WAL（例如云端回退到旧 v1 主档但保留了新 v2 WAL）：绝不允许丢弃 v2 WAL
        WalHeaderV2 wh2{};
        const bool isV2Wal = v1WalRaw.size() >= kWalHeaderSize &&
                             (memcpy(&wh2, v1WalRaw.data(), sizeof(wh2)), validWalHeaderV2(wh2));
        if (isV2Wal) {
            const WalParseResult p2 = parseWalRecords(v1WalRaw, kWalHeaderSize, true);
            if (p2.businessRecords > 0 || p2.damaged > 0 || p2.hasSeqGap) {
                g_mainPayloads = tableFromMap(upgradedPayloads);
                g_walMismatch = true;
                g_walConflict = {};
                g_walConflict.active = true;
                g_walConflict.rawWal = v1WalRaw;
                g_walConflict.rawMain = effectiveMainRaw;
                g_walConflict.sourceIsV1 = true;
                collectConflictRescueItems(out, p2.records, g_walConflict.rescueItems, g_walConflict.removeCount);
                g_nextId = std::max(nextIdUpper, p2.maxSeenItemId + 1);
                logf("STORE 检测到 v1 主档与含业务操作的 v2 WAL 混配，暂停升级并保留两份原文件");
                return static_cast<int>(out.size());
            }
        } else {
            WalHeaderV1 wh{};
            const bool whValid = v1WalRaw.size() >= kWalHeaderSize &&
                                 (memcpy(&wh, v1WalRaw.data(), sizeof(wh)), validWalHeaderV1(wh));
            const WalParseResult parsed = parseWalRecords(v1WalRaw, whValid ? kWalHeaderSize : 0, false);
            v1WalMaxSeq = parsed.maxSeq;
            if (parsed.hasSeqGap) mainRes.complete = false;  // 禁止自动升级顺序不明的旧日志

            if (whValid && parsed.businessRecords == 0 && parsed.damaged == 0) {
                // 空 v1 WAL，无业务数据
            } else if (whValid && (wh.baseCrc32 != mainRes.rawMainCrc || wh.baseCreateTimeMs != mainRes.createTimeMs)) {
                if (parsed.hasCheckpointV1 && !parsed.hasPostCheckpointV1Biz &&
                    parsed.checkpointV1Crc == mainRes.rawMainCrc) {
                    logf("WAL v1 已完成合并标记，升级时直接清理旧日志");
                } else {
                    // v1 WAL 存在分叉冲突：暂缓自动升级，进入冲突只读态，由用户确认后直接升级发布 v2
                    g_mainPayloads = tableFromMap(upgradedPayloads);
                    g_walMismatch = true;
                    g_walConflict = {};
                    g_walConflict.active = true;
                    g_walConflict.rawWal = v1WalRaw;
                    g_walConflict.rawMain = effectiveMainRaw;
                    g_walConflict.sourceIsV1 = true;
                    collectConflictRescueItems(out, parsed.records, g_walConflict.rescueItems, g_walConflict.removeCount);
                    g_nextId = nextIdUpper;
                    logf("WAL v1 与主档不匹配，暂缓升级到 v2（可抢救新增 %zu 件，待忽略删除 %zu 条），请在面板处理冲突",
                         g_walConflict.rescueItems.size(), g_walConflict.removeCount);
                    return static_cast<int>(out.size());
                }
            } else {
                if (!whValid) {
                    saveCorruptCopy(g_walFilePath, v1WalRaw, "WAL v1");
                    g_walDamaged += parsed.damaged + 1;
                } else {
                    nextIdUpper = std::max(nextIdUpper, wh.baseNextId);
                    g_walDamaged += parsed.damaged;
                    if (parsed.damaged > 0) saveCorruptCopy(g_walFilePath, v1WalRaw, "WAL v1");
                }
                if (!(parsed.hasCheckpointV1 && !parsed.hasPostCheckpointV1Biz &&
                      parsed.checkpointV1Crc == mainRes.rawMainCrc)) {
                    const bool requireNewId = !whValid;
                    std::unordered_set<uint32_t> removedIds;
                    for (const auto& rec : parsed.records) {
                        if (rec.op == kWalOpAdd) {
                            if (requireNewId && rec.item.id < nextIdUpper) continue;
                            maxId = std::max(maxId, rec.item.id);
                            removedIds.erase(rec.item.id);
                            upgradedPayloads[rec.item.id] = rec.payload;
                            v1Crcs[rec.item.id] = rec.payCrc;
                            auto it = outIndexOfId.find(rec.item.id);
                            if (it != outIndexOfId.end()) {
                                out[it->second] = rec.item;
                            } else {
                                outIndexOfId.emplace(rec.item.id, out.size());
                                out.push_back(rec.item);
                            }
                            hasV1WalBusiness = true;
                        } else if (rec.op == kWalOpRemove) {
                            if (requireNewId && upgradedPayloads.count(rec.itemId) && !removedIds.count(rec.itemId))
                                continue;
                            maxId = std::max(maxId, rec.itemId);
                            upgradedPayloads.erase(rec.itemId);
                            v1Crcs.erase(rec.itemId);
                            removedIds.insert(rec.itemId);
                            hasV1WalBusiness = true;
                        }
                    }
                    if (!removedIds.empty()) {
                        out.erase(std::remove_if(out.begin(), out.end(),
                                                 [&](const ItemRecord& x) { return removedIds.count(x.id) > 0; }),
                                  out.end());
                    }
                    nextIdUpper = std::max(nextIdUpper, parsed.maxSeenItemId + 1);
                }
            }
        }
    }

    g_mainPayloads = tableFromMap(upgradedPayloads);
    g_nextId = std::max(nextIdUpper, maxId + 1);
    g_damaged = mainRes.damagedSlots;

    // 2) 若 v1 主档本身不完整（含尾截断/头失信/损坏槽位），先只读抢救并保留原档，绝不清理在途取回标记
    if (!mainRes.complete || mainRes.damagedSlots > 0) {
        if (g_steamMode && !hasPendingReturnOnBase) checkReturnIntent(v1Crcs, upgradedPayloads, false);
        g_rescue = {};
        g_rescue.active = true;
        g_rescue.rescuedCount = out.size();
        g_rescue.damagedFrames = std::max(mainRes.damagedSlots, 1);
        g_rescue.anchorUnverified = !mainRes.complete;
        g_rescue.rawMain = effectiveMainRaw;
        g_rescue.rawWal = v1WalRaw;
        g_rescue.sourceIsV1 = true;

        // P2-04：同步构建统一阻塞报告，使游戏内统一面板提供可见的抢救确认入口并先保留原档
        g_conflictState = {};
        g_conflictState.rawMainA = effectiveMainRaw;
        g_conflictState.rawWalA = v1WalRaw;
        g_conflictState.itemsA = out;
        g_conflictState.payloadsA = upgradedPayloads;
        g_conflictState.nextIdA = g_nextId;
        g_conflictState.initialNextIdA = g_nextId;
        g_conflictState.sideAClean = false;
        StoreVaultSummary& s = g_conflictState.report.sideA;
        s.valid = true;
        s.label = g_steamMode ? "存档 A：旧版 v1 Steam 存档（只读抢救）" : "存档 A：旧版 v1 本地存档（只读抢救）";
        s.status = "旧版 v1 损坏（待确认抢救升级）";
        s.nextId = g_nextId;
        s.damagedFrames = g_rescue.damagedFrames;
        s.fileTimeMs = g_steamMode ? steamFileTimeMs(steam_cloud::kMainFile) : fileWriteTimeMs(g_storeFile);
        fillVaultSummaryStats(out, s);
        g_conflictState.report.active = true;
        g_conflictState.report.blocking = true;
        g_conflictState.report.kind = StoreConflictKind::DamagedRescue;
        g_conflictState.report.title = "旧版 v1 装备存档存在损坏，已只读抢救";
        char msg[256] = {};
        snprintf(msg, sizeof(msg),
                 "检测到旧版 v1 存档存在 %d 处损坏或截断，已只读救回 %zu 件并完整保留原文件。确认采用前会自动归档损坏原档，再升级发布为新版格式。",
                 g_rescue.damagedFrames, out.size());
        g_conflictState.report.summary = msg;
        g_conflictState.report.canWaitForSync = g_steamMode;
        g_conflictState.report.canAdoptA = true;
        g_conflictState.report.canAdoptB = false;
        g_conflictState.report.canMergeUniqueAdds = false;
        if (g_pendingReturnInfo.active) g_conflictState.report.pendingReturn = g_pendingReturnInfo;

        logf("STORE v1 主档不完整或存在损坏（damaged=%d complete=%d），已只读救回 %zu 件并保留原档，请确认后再升级发布",
             mainRes.damagedSlots, mainRes.complete ? 1 : 0, out.size());
        return static_cast<int>(out.size());
    }

    // 3) 在途取回前置护栏（评审 §2.4）：若存在未确认 return.pending，暂缓升级，锁定等待核对共享仓库
    if (hasPendingReturnOnBase || (g_steamMode && checkReturnIntent(v1Crcs, upgradedPayloads, false))) {
        logf("STORE 存在未确认的 v1 取回记录，暂缓自动升级至 v2");
        return static_cast<int>(out.size());
    }
    if (g_steamMode) checkReturnIntent(v1Crcs, upgradedPayloads, true);

    // 4) Steam 只读模式（云开关关闭）不写回，仅在内存展示
    if (g_steamMode && g_steamReadOnly) {
        logf("STORE Steam 只读模式载入 v1 主档（%zu 件），开启云同步后将自动升级至 v2", out.size());
        return static_cast<int>(out.size());
    }

    // 5) 自动单向升级至 GSV2（必须先成功留存 .v1.bak 备份，否则暂缓升级）
    const bool mainBakOk = saveV1UpgradeBackup(g_storeFile, effectiveMainRaw);
    const bool walBakOk = !hasV1WalBusiness || saveV1UpgradeBackup(g_walFilePath, v1WalRaw);
    if (!mainBakOk || !walBakOk) {
        logf("STORE v1 升级前备份失败，暂缓自动升级并维持只读");
        if (g_steamMode) g_steamReadOnly = true;
        else closeLocalMainFile();
        return static_cast<int>(out.size());
    }

    const uint64_t newVaultId = generateRandom64();
    const uint64_t newGen = 1;
    const uint64_t newSnapId = generateRandom64();
    uint64_t newContentHash = 0;
    const std::vector<uint8_t> v2Bytes = buildGsv2SnapshotFromTable(g_mainPayloads, g_nextId, newVaultId,
                                                                    newGen, newSnapId, &newContentHash);
    if (v2Bytes.size() > steam_cloud::kMaxBytes) {
        logf("STORE v1 自动升级为 v2 超出 100 MiB 上限（%zu 字节），本次维持只读", v2Bytes.size());
        if (g_steamMode) g_steamReadOnly = true;
        else closeLocalMainFile();
        return static_cast<int>(out.size());
    }

    // 三步原子升级：若有未合并 v1 WAL，先写基于独立 snapshotId+contentHash 的过渡标签 → 提交 v2 主档 → 重置 v2 空 WAL
    if (hasV1WalBusiness && !v1WalForCp.empty()) {
        const uint32_t transTag = v1TransitionTag(newSnapId, newContentHash);
        if (!appendV1CheckpointRecord(v1WalForCp, v1WalMaxSeq, transTag)) {
            logf("STORE v1 自动升级写入过渡检查点失败，本次暂停写入（下次启动自动重试）");
            if (g_steamMode) g_steamReadOnly = true;
            else closeLocalMainFile();
            return static_cast<int>(out.size());
        }
    }

    steam_cloud::WriteBatchGuard batch(g_steamMode);
    bool mainOk = false;
    if (g_steamMode) {
        mainOk = steam_cloud::writeFile(steam_cloud::kMainFile, v2Bytes);
    } else {
        mainOk = replaceLocalMainSnapshot(v2Bytes);
    }
    if (!mainOk) {
        logf("STORE v1 自动升级提交 v2 主档失败，原 v1 文件保留，本次暂停写入");
        if (g_steamMode) g_steamReadOnly = true;
        else closeLocalMainFile();
        return static_cast<int>(out.size());
    }

    g_vaultId = newVaultId;
    g_generation = newGen;
    g_snapshotId = newSnapId;
    g_contentHash = newContentHash;
    g_mainItemCount = static_cast<uint32_t>(g_mainPayloads.size());
    g_mainBaseNextId = g_nextId;

    if (g_steamMode) {
        g_steamBytes = v2Bytes;
        g_steamMainCommitted = true;
        backupSteamSnapshot();
    }
    if (!resetWalToEmpty(&batch)) {
        logf("STORE v1→v2 主档已升级提交，但重置 v2 WAL 失败（重启后将按过渡检查点自动清理）");
    }
    g_layoutVerified = true;
    if (!g_steamMode && g_file != INVALID_HANDLE_VALUE) g_localMainLoaded = true;
    logf("STORE 已自动完成 v1 → v2 单向升级：%u 件（%zu → %zu 字节，nextId=%u，vault=%016llx）",
         g_mainItemCount, effectiveMainRaw.size(), v2Bytes.size(), g_nextId,
         static_cast<unsigned long long>(g_vaultId));
    return static_cast<int>(out.size());
}

// ---------------------------------------------------------------- GDIA → GDIB 只读旧源解析、迁移与墓碑守护

enum class LegacySourceKind {
    Empty,
    Tombstone,
    FutureVersion,
    WalOnly,
    V1Healthy,
    V1DamagedOrConflict,
    Gsv2Healthy,
    Gsv2DamagedOrConflict,
    Unrecognized,
};

struct LegacyParseResult {
    LegacySourceKind kind = LegacySourceKind::Empty;
    uint32_t unsupportedVersion = 0;
    GdibTombstone tombstone{};
    std::vector<ItemRecord> items;
    std::unordered_map<uint32_t, std::vector<uint8_t>> payloads;
    std::unordered_map<uint32_t, uint32_t> v1SlotCrcs;
    uint32_t nextId = 1;
    bool sourceWasV1 = false;
    int damagedCount = 0;
    size_t conflictRemoveCount = 0;
    std::vector<ItemRecord> conflictRescueItems;
};

LegacyParseResult parseLegacySourceReadOnly(const std::vector<uint8_t>& mainRaw,
                                            const std::vector<uint8_t>& walRaw,
                                            bool walPresent, bool walReadOk) {
    LegacyParseResult res;
    if (!walReadOk) {
        res.kind = LegacySourceKind::Unrecognized;
        return res;
    }
    if (mainRaw.empty() && !walPresent) {
        res.kind = LegacySourceKind::Empty;
        return res;
    }
    if (!mainRaw.empty() && parseGdibTombstone(mainRaw, res.tombstone)) {
        res.kind = LegacySourceKind::Tombstone;
        return res;
    }
    if (!mainRaw.empty()) {
        if (const uint32_t ver = detectUnsupportedMainVersion(mainRaw)) {
            res.kind = LegacySourceKind::FutureVersion;
            res.unsupportedVersion = ver;
            return res;
        }
    }
    if (walPresent && !walRaw.empty()) {
        if (const uint32_t ver = detectUnsupportedWalVersion(walRaw)) {
            res.kind = LegacySourceKind::FutureVersion;
            res.unsupportedVersion = ver;
            return res;
        }
    }
    if (mainRaw.empty()) {
        res.kind = LegacySourceKind::WalOnly;
        return res;
    }

    if (isV1MainBytes(mainRaw)) {
        V1LoadResult v1 = parseV1Main(mainRaw);
        if (!v1.valid) {
            res.kind = LegacySourceKind::Unrecognized;
            return res;
        }
        res.sourceWasV1 = true;
        res.items = std::move(v1.items);
        res.payloads = std::move(v1.compactPayloads);
        res.v1SlotCrcs = std::move(v1.v1SlotCrcs);
        res.nextId = std::max(v1.maxItemId + 1, v1.nextIdHint);
        res.damagedCount = v1.damagedSlots;
        if (!v1.complete || v1.damagedSlots > 0) {
            res.kind = LegacySourceKind::V1DamagedOrConflict;
            return res;
        }

        if (walPresent && walRaw.empty()) {
            res.kind = LegacySourceKind::V1DamagedOrConflict;
            res.damagedCount += 1;
            return res;
        }
        if (walPresent && !walRaw.empty()) {
            WalHeaderV2 wh2{};
            const bool isV2Wal = walRaw.size() >= kWalHeaderSize &&
                                 (memcpy(&wh2, walRaw.data(), sizeof(wh2)), validWalHeaderV2(wh2));
            if (isV2Wal) {
                const WalParseResult p2 = parseWalRecords(walRaw, kWalHeaderSize, true);
                if (p2.businessRecords > 0 || p2.damaged > 0 || p2.hasSeqGap) {
                    res.kind = LegacySourceKind::V1DamagedOrConflict;
                    collectConflictRescueItems(res.items, p2.records, res.conflictRescueItems, res.conflictRemoveCount);
                    res.nextId = std::max(res.nextId, p2.maxSeenItemId + 1);
                    return res;
                }
            } else {
                WalHeaderV1 wh1{};
                const bool wh1Ok = walRaw.size() >= kWalHeaderSize &&
                                   (memcpy(&wh1, walRaw.data(), sizeof(wh1)), validWalHeaderV1(wh1));
                const WalParseResult p1 = parseWalRecords(walRaw, wh1Ok ? kWalHeaderSize : 0, false);
                if (!wh1Ok || p1.damaged > 0 || p1.hasSeqGap) {
                    res.kind = LegacySourceKind::V1DamagedOrConflict;
                    res.damagedCount += p1.damaged + (p1.hasSeqGap ? 1 : 0) + (wh1Ok ? 0 : 1);
                    collectConflictRescueItems(res.items, p1.records, res.conflictRescueItems, res.conflictRemoveCount);
                    return res;
                }
                if (p1.businessRecords > 0) {
                    const bool baseMatches = (wh1.baseCrc32 == v1.rawMainCrc && wh1.baseCreateTimeMs == v1.createTimeMs);
                    if (!baseMatches) {
                        if (p1.hasCheckpointV1 && !p1.hasPostCheckpointV1Biz && p1.checkpointV1Crc == v1.rawMainCrc) {
                            // 已合并完毕的旧 v1 WAL，忽略
                        } else {
                            res.kind = LegacySourceKind::V1DamagedOrConflict;
                            collectConflictRescueItems(res.items, p1.records, res.conflictRescueItems, res.conflictRemoveCount);
                            return res;
                        }
                    } else if (!(p1.hasCheckpointV1 && !p1.hasPostCheckpointV1Biz && p1.checkpointV1Crc == v1.rawMainCrc)) {
                        std::unordered_map<uint32_t, size_t> idx;
                        for (size_t i = 0; i < res.items.size(); ++i) idx[res.items[i].id] = i;
                        std::unordered_set<uint32_t> removed;
                        for (const auto& rec : p1.records) {
                            if (rec.op == kWalOpAdd) {
                                res.nextId = std::max(res.nextId, rec.item.id + 1);
                                removed.erase(rec.item.id);
                                res.payloads[rec.item.id] = rec.payload;
                                res.v1SlotCrcs[rec.item.id] = rec.payCrc;
                                auto it = idx.find(rec.item.id);
                                if (it != idx.end()) res.items[it->second] = rec.item;
                                else {
                                    idx.emplace(rec.item.id, res.items.size());
                                    res.items.push_back(rec.item);
                                }
                            } else if (rec.op == kWalOpRemove) {
                                res.nextId = std::max(res.nextId, rec.itemId + 1);
                                res.payloads.erase(rec.itemId);
                                res.v1SlotCrcs.erase(rec.itemId);
                                removed.insert(rec.itemId);
                            }
                        }
                        if (!removed.empty()) {
                            res.items.erase(std::remove_if(res.items.begin(), res.items.end(),
                                                           [&](const ItemRecord& x) { return removed.count(x.id) > 0; }),
                                            res.items.end());
                        }
                        res.nextId = std::max({res.nextId, wh1.baseNextId, p1.maxSeenItemId + 1});
                    }
                }
            }
        }
        res.kind = LegacySourceKind::V1Healthy;
        return res;
    }

    // 尝试解析旧目录/旧云键中的 GSV2 + WAL v2（例如开发期 7d21429 产物）
    Gsv2ParseResult g2 = parseGsv2File(mainRaw);
    if (!g2.exactComplete) {
        if (g2.headerValid || g2.footerValid || !g2.items.empty()) {
            res.kind = LegacySourceKind::Gsv2DamagedOrConflict;
            res.items = std::move(g2.items);
            res.payloads = g2.payloads.toMap();
            res.nextId = std::max(g2.maxItemId + 1, g2.anchorTrusted ? g2.anchor.nextId : 1u);
            res.damagedCount = std::max(g2.damagedFrames, 1);
        } else {
            res.kind = LegacySourceKind::Unrecognized;
        }
        return res;
    }

    res.items = std::move(g2.items);
    res.payloads = g2.payloads.toMap();
    res.nextId = std::max(g2.maxItemId + 1, g2.anchor.nextId);
    if (walPresent && walRaw.empty()) {
        res.kind = LegacySourceKind::Gsv2DamagedOrConflict;
        res.damagedCount += 1;
        return res;
    }
    if (walPresent && !walRaw.empty()) {
        WalHeaderV2 wh2{};
        const bool wh2Ok = walRaw.size() >= kWalHeaderSize &&
                           (memcpy(&wh2, walRaw.data(), sizeof(wh2)), validWalHeaderV2(wh2));
        if (!wh2Ok) {
            res.kind = LegacySourceKind::Gsv2DamagedOrConflict;
            res.damagedCount = 1;
            const WalParseResult pw = parseWalRecords(walRaw, 0, true);
            collectConflictRescueItems(res.items, pw.records, res.conflictRescueItems, res.conflictRemoveCount);
            return res;
        }
        const WalParseResult pw = parseWalRecords(walRaw, kWalHeaderSize, true);
        if (pw.damaged > 0 || pw.hasSeqGap) {
            res.kind = LegacySourceKind::Gsv2DamagedOrConflict;
            res.damagedCount = pw.damaged + (pw.hasSeqGap ? 1 : 0);
            collectConflictRescueItems(res.items, pw.records, res.conflictRescueItems, res.conflictRemoveCount);
            return res;
        }
        const bool baseMatches = (wh2.baseVaultId == g2.anchor.vaultId &&
                                  wh2.baseGeneration == g2.anchor.generation &&
                                  wh2.baseSnapshotId == g2.anchor.snapshotId &&
                                  wh2.baseContentHash == g2.anchor.contentHash);
        if (!baseMatches) {
            const bool doneCp = pw.hasCheckpointV2 && !pw.hasPostCheckpointV2Biz &&
                                pw.checkpointV2.targetGeneration == g2.anchor.generation &&
                                pw.checkpointV2.targetSnapshotId == g2.anchor.snapshotId &&
                                pw.checkpointV2.targetContentHash == g2.anchor.contentHash;
            if (!doneCp && pw.businessRecords > 0) {
                res.kind = LegacySourceKind::Gsv2DamagedOrConflict;
                collectConflictRescueItems(res.items, pw.records, res.conflictRescueItems, res.conflictRemoveCount);
                return res;
            }
        } else if (pw.businessRecords > 0) {
            std::unordered_map<uint32_t, size_t> idx;
            idx.reserve(res.items.size() * 2 + 1);
            for (size_t i = 0; i < res.items.size(); ++i) idx[res.items[i].id] = i;
            std::unordered_set<uint32_t> removed;
            for (const auto& rec : pw.records) {
                if (rec.op == kWalOpAdd) {
                    res.nextId = std::max(res.nextId, rec.item.id + 1);
                    removed.erase(rec.item.id);
                    res.payloads[rec.item.id] = rec.payload;
                    auto it = idx.find(rec.item.id);
                    if (it != idx.end()) res.items[it->second] = rec.item;
                    else {
                        idx.emplace(rec.item.id, res.items.size());
                        res.items.push_back(rec.item);
                    }
                } else if (rec.op == kWalOpRemove) {
                    res.nextId = std::max(res.nextId, rec.itemId + 1);
                    res.payloads.erase(rec.itemId);
                    removed.insert(rec.itemId);
                }
            }
            if (!removed.empty()) {
                res.items.erase(std::remove_if(res.items.begin(), res.items.end(),
                                               [&](const ItemRecord& x) { return removed.count(x.id) > 0; }),
                                res.items.end());
            }
            res.nextId = std::max({res.nextId, wh2.baseNextId, pw.maxSeenItemId + 1});
        }
    }
    res.kind = LegacySourceKind::Gsv2Healthy;
    return res;
}

// 检查迁移源与目标目录的 return.pending（只读不删旧文件，兼容 v1/v2）：
// 返回 true 表示发现不可读、损坏或未结案的取回凭据，必须暂缓自动迁移并锁定只读（S05）。
bool checkLegacyReturnIntentBlocks(const std::string& sourceDir, const LegacyParseResult& parsed) {
    auto inspectOne = [&](const std::string& path, const char* tag) -> bool {
        if (path.empty()) return false;
        std::vector<uint8_t> bytes;
        bool missing = false;
        if (!readDiskBytesAllowEmpty(path, bytes, missing)) {
            g_unreadableIntent = true;
            logf("STORE %s return.pending 无法读取（%s），暂缓迁移并锁定只读", tag, path.c_str());
            return true;
        }
        if (missing) return false;
        ParsedReturnIntent saved{};
        if (!parseReturnIntentBytes(bytes, saved)) {
            g_unreadableIntent = true;
            logf("STORE %s return.pending 格式异常（%zu 字节，%s），暂缓迁移并锁定只读",
                 tag, bytes.size(), path.c_str());
            return true;
        }

        bool matched = false;
        if (parsed.kind == LegacySourceKind::V1Healthy || parsed.kind == LegacySourceKind::Gsv2Healthy) {
            if (parsed.sourceWasV1) {
                const auto it = parsed.v1SlotCrcs.find(saved.id);
                matched = (it != parsed.v1SlotCrcs.end() && it->second == saved.slotCrc);
            } else {
                const auto it = parsed.payloads.find(saved.id);
                matched = (it != parsed.payloads.end() && computeFramePayCrc(saved.id, it->second) == saved.slotCrc);
            }
        }
        g_returnIntent = saved.id;
        g_pendingReturnSlotCrc = saved.slotCrc;
        g_crossBranchReturn = !matched;
        g_pendingReturnInfo = {};
        g_pendingReturnInfo.active = true;
        g_pendingReturnInfo.crossBranch = !matched;
        g_pendingReturnInfo.itemId = saved.id;
        g_pendingReturnInfo.hardcore = saved.hardcore;
        g_pendingReturnInfo.timeMs = saved.timeMs;
        g_pendingReturnInfo.baseRecord = saved.baseRecord;
        g_pendingReturnInfo.presentInCurrent = matched;
        ItemRecord fake{};
        fake.baseRecord = saved.baseRecord;
        g_pendingReturnInfo.displayName = text::displayName(fake);
        logf("STORE 检测到%s存在未确认取回凭据 id=%u（命中源库=%d，路径=%s），暂缓自动迁移并锁定只读",
             tag, saved.id, matched ? 1 : 0, path.c_str());
        return true;
    };

    const std::string srcPath = sourceDir.empty() ? std::string() : (sourceDir + "\\return.pending");
    if (inspectOne(srcPath, "迁移源目录")) return true;
    if (!g_returnFile.empty() && _stricmp(g_returnFile.c_str(), srcPath.c_str()) != 0) {
        if (inspectOne(g_returnFile, "目标目录")) return true;
    }
    return false;
}

void computeLegacyDiffStats(const std::vector<ItemRecord>& legacyItems, size_t& addedInLegacy, size_t& missingInLegacy) {
    addedInLegacy = 0;
    missingInLegacy = 0;
    std::unordered_map<std::string, size_t> gdibCounts;
    for (const auto& s : g_mainPayloads.slots) {
        if (g_walRemoved.count(s.id) || g_walItems.count(s.id)) continue;
        ++gdibCounts[std::string(reinterpret_cast<const char*>(g_mainPayloads.dataOf(s)), s.length)];
    }
    for (const auto& kv : g_walItems) {
        ++gdibCounts[std::string(reinterpret_cast<const char*>(kv.second.data()), kv.second.size())];
    }
    std::unordered_map<std::string, size_t> legacyCounts;
    std::vector<uint8_t> enc;
    for (const auto& it : legacyItems) {
        if (encodeCompactPayload(it, enc)) {
            ++legacyCounts[std::string(reinterpret_cast<const char*>(enc.data()), enc.size())];
        }
    }
    for (const auto& kv : legacyCounts) {
        const auto it = gdibCounts.find(kv.first);
        const size_t have = (it == gdibCounts.end()) ? 0 : it->second;
        if (kv.second > have) addedInLegacy += (kv.second - have);
    }
    for (const auto& kv : gdibCounts) {
        const auto it = legacyCounts.find(kv.first);
        const size_t have = (it == legacyCounts.end()) ? 0 : it->second;
        if (kv.second > have) missingInLegacy += (kv.second - have);
    }
}

void inspectAndHandleLegacyCloudKey() {
    g_legacyGuard = {};
    if (!g_steamMode || !g_steamMainCommitted || g_vaultId == 0) return;

    std::vector<uint8_t> legacyRaw;
    if (!steam_cloud::readFile(steam_cloud::kLegacyMainFile, legacyRaw)) {
        g_legacyGuard.active = true;
        g_legacyGuard.kind = LegacyGuardKind::UnknownSource;
        logf("STEAM 无法读取旧云键 gdia/items.gsv，标记来源待核对（GDIB 主档完好）");
        return;
    }

    const MigrationMeta* activeMeta = nullptr;
    if (g_hasCloudMigrationMeta && g_cloudMigrationMeta.steamAccount == g_steamAccount &&
        g_cloudMigrationMeta.targetVaultId == g_vaultId) {
        activeMeta = &g_cloudMigrationMeta;
    } else if (g_hasLocalReceipt && g_localReceipt.steamAccount == g_steamAccount &&
               g_localReceipt.targetVaultId == g_vaultId) {
        activeMeta = &g_localReceipt;
    }

    // 1) 有效 GDIBTOMB 且归属当前账号与目标库
    GdibTombstone tomb{};
    if (parseGdibTombstone(legacyRaw, tomb) &&
        tomb.steamAccount == g_steamAccount && tomb.targetVaultId == g_vaultId) {
        if (g_hasLocalReceipt && g_localReceipt.targetVaultId == g_vaultId &&
            g_localReceipt.stage != kMigStageCompleted) {
            g_localReceipt.stage = kMigStageCompleted;
            writeLocalReceipt(g_storeDir, g_localReceipt);
        }
        return;
    }

    // 2) 旧云键缺失：仅当有迁移凭据证明来源且可写时自动补写墓碑，否则标记「保护标记缺失」待用户核对
    if (legacyRaw.empty()) {
        if (activeMeta && !g_steamReadOnly && steam_cloud::enabled()) {
            const auto newTomb = makeGdibTombstone(g_steamAccount, g_vaultId, activeMeta->sourceMainHash,
                                                   activeMeta->sourceWalHash, activeMeta->sourceMainSize);
            std::vector<uint8_t> recheck;
            if (steam_cloud::readFile(steam_cloud::kLegacyMainFile, recheck) && recheck.empty() &&
                steam_cloud::writeFile(steam_cloud::kLegacyMainFile, newTomb)) {
                logf("STEAM 旧云键保护标记缺失，已按迁移凭据恢复 GDIBTOMB 墓碑");
                return;
            }
        }
        g_legacyGuard.active = true;
        g_legacyGuard.kind = LegacyGuardKind::TombstoneMissing;
        g_legacyGuard.observedHash1 = 0;
        g_legacyGuard.observedHash2 = 0;
        g_legacyGuard.observedSize = 0;
        logf("STEAM 旧云键 gdia/items.gsv 保护标记缺失（GDIB 主档完好），请核对并重新锁定");
        return;
    }

    // 3) 若旧云键仍逐字节匹配迁移凭据记录的原始源摘要（上次写完新库后在写墓碑前崩溃），先归档再幂等补写墓碑
    const Hash128 legacyHash = computeStrongHash128(legacyRaw);
    if (activeMeta && activeMeta->sourceMainSize > 0 &&
        legacyRaw.size() == activeMeta->sourceMainSize &&
        legacyHash.h1 == activeMeta->sourceMainHash &&
        legacyHash.h2 == activeMeta->sourceMainHash2) {
        std::string archived;
        if (archiveOriginalBytes(g_storeDir, "gdia_items", ".v1.bak", legacyRaw, &archived) &&
            !g_steamReadOnly && steam_cloud::enabled()) {
            std::vector<uint8_t> recheck;
            if (steam_cloud::readFile(steam_cloud::kLegacyMainFile, recheck) && recheck == legacyRaw) {
                const auto newTomb = makeGdibTombstone(g_steamAccount, g_vaultId, activeMeta->sourceMainHash,
                                                       activeMeta->sourceWalHash, activeMeta->sourceMainSize);
                if (steam_cloud::writeFile(steam_cloud::kLegacyMainFile, newTomb)) {
                    if (g_hasLocalReceipt && g_localReceipt.targetVaultId == g_vaultId) {
                        g_localReceipt.stage = kMigStageCompleted;
                        writeLocalReceipt(g_storeDir, g_localReceipt);
                    }
                    logf("STEAM 检测到上次迁移尚未写墓碑且旧云键未变更，已归档原件（%s）并幂等补写 GDIBTOMB 墓碑",
                         archived.c_str());
                    return;
                }
            }
        }
    }

    // 4) 旧云键发生变更（活跃旧版 v1 会话覆盖、离线回传、旧 GSV2 或其他未知内容）：按摘要保全多份副本，绝不触碰 GDIB 主档
    std::string conflictPath;
    if (!archiveOriginalBytes(g_storeDir, "gdia_items", ".conflict", legacyRaw, &conflictPath)) {
        logf("STEAM 旧云键变更副本归档失败，将拒绝重锁直到归档成功");
    }
    const LegacyParseResult lp = parseLegacySourceReadOnly(legacyRaw, {}, false, true);
    const bool parseable = (lp.kind == LegacySourceKind::V1Healthy || lp.kind == LegacySourceKind::V1DamagedOrConflict ||
                            lp.kind == LegacySourceKind::Gsv2Healthy || lp.kind == LegacySourceKind::Gsv2DamagedOrConflict);
    g_legacyGuard.active = true;
    g_legacyGuard.kind = parseable ? LegacyGuardKind::LegacyChanged : LegacyGuardKind::UnknownSource;
    g_legacyGuard.backupPath = conflictPath;
    g_legacyGuard.observedHash1 = legacyHash.h1;
    g_legacyGuard.observedHash2 = legacyHash.h2;
    g_legacyGuard.observedSize = legacyRaw.size();
    if (parseable) {
        computeLegacyDiffStats(lp.items, g_legacyGuard.addedCount, g_legacyGuard.missingCount);
    }
    logf("STEAM 检测到旧云键 gdia/items.gsv 发生变更（%zu 字节，旧档多出 %zu 件、缺少 %zu 件，副本=%s；GDIB 主档完好）",
         legacyRaw.size(), g_legacyGuard.addedCount, g_legacyGuard.missingCount,
         conflictPath.empty() ? "<归档失败>" : conflictPath.c_str());
}

int executeLegacyMigration(std::vector<ItemRecord>& out) {
    const std::vector<uint8_t> srcMain = std::move(g_pendingLegacyMain);
    const std::vector<uint8_t> srcWal = std::move(g_pendingLegacyWal);
    const bool srcWalPresent = g_pendingLegacyWalPresent;
    const bool srcWalReadOk = g_pendingLegacyWalReadOk;
    const bool fromLocal = g_pendingLegacyFromLocal;
    const std::string sourceDir = std::move(g_pendingLegacySourceDir);
    g_hasPendingLegacyMigration = false;
    g_pendingLegacyMain.clear();
    g_pendingLegacyWal.clear();
    g_pendingLegacyWalPresent = false;
    g_pendingLegacyWalReadOk = true;
    g_pendingLegacyFromLocal = false;
    g_pendingLegacySourceDir.clear();

    const LegacyParseResult parsed = parseLegacySourceReadOnly(srcMain, srcWal, srcWalPresent, srcWalReadOk);
    if (parsed.kind == LegacySourceKind::FutureVersion) {
        g_unsupportedVersion = parsed.unsupportedVersion;
        logf("STORE 旧源为更新版本（v%u > v%u），暂停迁移并保护原文件", parsed.unsupportedVersion, kGsv2Version);
        if (g_steamMode) g_steamReadOnly = true;
        return 0;
    }
    if (parsed.kind == LegacySourceKind::WalOnly || parsed.kind == LegacySourceKind::Unrecognized ||
        parsed.kind == LegacySourceKind::Empty || parsed.kind == LegacySourceKind::Tombstone) {
        if (!srcMain.empty()) archiveOriginalBytes(g_storeDir, "legacy_source_main", ".corrupt", srcMain);
        if (!srcWal.empty()) archiveOriginalBytes(g_storeDir, "legacy_source_wal", ".corrupt", srcWal);
        g_blockReason = "旧版存档无法辨认或缺少主档，已保留原件并暂停迁移";
        logf("STORE 旧源状态异常（kind=%d），已保全原件并暂停自动迁移", static_cast<int>(parsed.kind));
        if (g_steamMode) g_steamReadOnly = true;
        return 0;
    }

    // 分别保全受损云原件与不同的旧本机镜像（绝不凭 createTimeMs 自动替换发布）
    if (parsed.kind == LegacySourceKind::V1DamagedOrConflict || parsed.kind == LegacySourceKind::Gsv2DamagedOrConflict) {
        if (!srcMain.empty()) archiveOriginalBytes(g_storeDir, "legacy_source_main", ".corrupt", srcMain);
        if (!srcWal.empty()) archiveOriginalBytes(g_storeDir, "legacy_source_wal", ".corrupt", srcWal);
        if (g_steamMode && !fromLocal && !g_legacyStoreDir.empty()) {
            std::vector<uint8_t> legacyMirror;
            bool lmMissing = false;
            if (readDiskBytesAllowEmpty(g_legacyStoreDir + "\\items.gsv", legacyMirror, lmMissing) &&
                !lmMissing && !legacyMirror.empty() && legacyMirror != srcMain) {
                std::string mPath;
                if (archiveOriginalBytes(g_storeDir, "legacy_mirror", ".bak", legacyMirror, &mPath)) {
                    logf("STORE 旧云档受损，已另行保全本机旧镜像供人工核对（绝不自动替代发布）：%s", mPath.c_str());
                }
            }
        }
        out = parsed.items;
        g_mainPayloads = tableFromMap(parsed.payloads);
        g_nextId = parsed.nextId;
        g_damaged = parsed.damagedCount;
        if (!parsed.conflictRescueItems.empty() || parsed.conflictRemoveCount > 0) {
            g_walMismatch = true;
            g_walConflict = {};
            g_walConflict.active = true;
            g_walConflict.rescueItems = parsed.conflictRescueItems;
            g_walConflict.removeCount = parsed.conflictRemoveCount;
            g_walConflict.rawMain = srcMain;
            g_walConflict.rawWal = srcWal;
            g_walConflict.sourceIsV1 = parsed.sourceWasV1;
            logf("STORE 旧源主档与 WAL 存在冲突，已只读展示并保护原档（可抢救新增 %zu 件）",
                 g_walConflict.rescueItems.size());
        } else {
            g_rescue = {};
            g_rescue.active = true;
            g_rescue.rescuedCount = out.size();
            g_rescue.damagedFrames = std::max(parsed.damagedCount, 1);
            g_rescue.anchorUnverified = true;
            g_rescue.rawMain = srcMain;
            g_rescue.rawWal = srcWal;
            g_rescue.sourceIsV1 = parsed.sourceWasV1;

            g_conflictState = {};
            g_conflictState.rawMainA = srcMain;
            g_conflictState.rawWalA = srcWal;
            g_conflictState.itemsA = out;
            g_conflictState.payloadsA = parsed.payloads;
            g_conflictState.nextIdA = g_nextId;
            g_conflictState.initialNextIdA = g_nextId;
            g_conflictState.sideAClean = false;
            StoreVaultSummary& s = g_conflictState.report.sideA;
            s.valid = true;
            s.label = g_steamMode ? "存档 A：旧版 Steam 存档（只读抢救）" : "存档 A：旧版本地存档（只读抢救）";
            s.status = "旧版存档损坏（待确认抢救迁移）";
            s.nextId = g_nextId;
            s.damagedFrames = g_rescue.damagedFrames;
            fillVaultSummaryStats(out, s);
            g_conflictState.report.active = true;
            g_conflictState.report.blocking = true;
            g_conflictState.report.kind = StoreConflictKind::DamagedRescue;
            g_conflictState.report.title = "旧版装备存档存在损坏，已只读抢救";
            g_conflictState.report.canAdoptA = true;
            logf("STORE 旧源主档存在损坏，已只读救回 %zu 件并保留原档（待用户确认后发布到 GDIB）", out.size());
        }
        return static_cast<int>(out.size());
    }

    // 检查迁移源与目标目录在途 return.pending（覆盖本地→云、旧本地→新本地、旧云→新云，绝不静默放行，S05）
    const std::string checkDir = !sourceDir.empty() ? sourceDir : g_legacyStoreDir;
    if (checkLegacyReturnIntentBlocks(checkDir, parsed)) {
        out = parsed.items;
        g_mainPayloads = tableFromMap(parsed.payloads);
        g_nextId = parsed.nextId;
        g_blockReason = "检测到源目录存在未确认的取回记录，请先在源模式下核对共享仓库后再迁移";
        if (g_steamMode) g_steamReadOnly = true;
        return static_cast<int>(out.size());
    }

    // 1) 迁移前必须先严格归档原件（回读逐字节校验），失败则暂缓迁移
    std::string archivedMain, archivedWal;
    const bool mainBakOk = archiveOriginalBytes(g_storeDir, "items.gsv", parsed.sourceWasV1 ? ".v1.bak" : ".gdia.bak",
                                                srcMain, &archivedMain);
    const bool walBakOk = srcWal.empty() ||
                          archiveOriginalBytes(g_storeDir, "items.wal", parsed.sourceWasV1 ? ".v1.bak" : ".gdia.bak",
                                               srcWal, &archivedWal);
    if (!mainBakOk || !walBakOk) {
        out = parsed.items;
        g_mainPayloads = tableFromMap(parsed.payloads);
        g_nextId = parsed.nextId;
        g_blockReason = "迁移前留底原件失败（可能磁盘空间不足或备份路径异常），已暂停迁移";
        logf("STORE GDIA → GDIB 迁移前归档失败，暂缓迁移并维持只读");
        if (g_steamMode) g_steamReadOnly = true;
        return static_cast<int>(out.size());
    }

    // 2) 若本机已有同源中断凭据（migration.receipt），复用其目标身份；否则生成新身份并落盘凭据
    const Hash128 srcMainH = computeStrongHash128(srcMain);
    const Hash128 srcWalH = srcWal.empty() ? Hash128{} : computeStrongHash128(srcWal);
    uint64_t targetVaultId = 0;
    uint64_t targetSnapId = 0;
    const uint64_t targetGen = 1;
    uint64_t targetContentHash = computeContentHashFromMap(parsed.payloads);

    if (g_hasLocalReceipt &&
        g_localReceipt.steamAccount == (g_steamMode ? g_steamAccount : 0ULL) &&
        g_localReceipt.sourceMainSize == srcMain.size() &&
        g_localReceipt.sourceMainHash == srcMainH.h1 &&
        g_localReceipt.sourceMainHash2 == srcMainH.h2 &&
        g_localReceipt.sourceWalSize == srcWal.size() &&
        g_localReceipt.sourceWalHash == srcWalH.h1 &&
        g_localReceipt.sourceWalHash2 == srcWalH.h2 &&
        g_localReceipt.targetVaultId != 0 && g_localReceipt.targetSnapshotId != 0) {
        targetVaultId = g_localReceipt.targetVaultId;
        targetSnapId = g_localReceipt.targetSnapshotId;
        logf("STORE 复用上次中断的迁移目标身份（vault=%016llx snap=%016llx）",
             static_cast<unsigned long long>(targetVaultId), static_cast<unsigned long long>(targetSnapId));
    } else {
        targetVaultId = generateRandom64();
        targetSnapId = generateRandom64();
    }

    const std::vector<uint8_t> newMain = buildGsv2Snapshot(parsed.payloads, parsed.nextId, targetVaultId,
                                                           targetGen, targetSnapId, &targetContentHash);
    const std::vector<uint8_t> emptyWal = makeEmptyWalV2Bytes(targetVaultId, targetGen, targetSnapId, targetContentHash,
                                                              static_cast<uint32_t>(parsed.payloads.size()), parsed.nextId);
    if (newMain.size() > steam_cloud::kMaxBytes) {
        out = parsed.items;
        g_blockReason = "迁移后主存档超出 100 MiB 上限，已维持只读";
        if (g_steamMode) g_steamReadOnly = true;
        else closeLocalMainFile();
        return static_cast<int>(out.size());
    }

    MigrationMeta meta{};
    meta.steamAccount = g_steamMode ? g_steamAccount : 0ULL;
    meta.sourceMainHash = srcMainH.h1;
    meta.sourceMainHash2 = srcMainH.h2;
    meta.sourceWalHash = srcWalH.h1;
    meta.sourceWalHash2 = srcWalH.h2;
    meta.sourceMainSize = srcMain.size();
    meta.sourceWalSize = static_cast<uint32_t>(srcWal.size());
    meta.targetVaultId = targetVaultId;
    meta.targetGeneration = targetGen;
    meta.targetSnapshotId = targetSnapId;
    meta.targetContentHash = targetContentHash;
    meta.targetNextId = parsed.nextId;
    meta.stage = kMigStageArchived;
    meta.flags = (parsed.sourceWasV1 ? kMigFlagSourceWasV1 : 0u) | kMigFlagExpectEmptyWal |
                 (fromLocal ? kMigFlagFromLocalLegacy : 0u);
    if (!writeLocalReceipt(g_storeDir, meta)) {
        out = parsed.items;
        g_blockReason = "写入迁移凭据失败，已暂停迁移";
        if (g_steamMode) g_steamReadOnly = true;
        return static_cast<int>(out.size());
    }
    g_localReceipt = meta;
    g_hasLocalReceipt = true;

    // 3) 提交目标 GDIB 主档 + 64 B 有效空 WAL +（Steam）migration.meta，写后回读校验
    if (g_steamMode) {
        const auto metaBytes = makeMigrationMetaBytes(meta);
        steam_cloud::WriteBatchGuard batch(true);
        bool ok = steam_cloud::writeFile(steam_cloud::kMainFile, newMain);
        if (ok) ok = steam_cloud::writeFile(steam_cloud::kWalFile, emptyWal);
        if (ok) {
            MigrationMeta cloudMeta = meta;
            cloudMeta.stage = kMigStageTargetWritten;
            ok = steam_cloud::writeFile(steam_cloud::kMigrationMetaFile, makeMigrationMetaBytes(cloudMeta));
        }
        const bool batchEndOk = batch.finish();
        std::vector<uint8_t> rbMain, rbWal;
        if (!ok || !batchEndOk ||
            !steam_cloud::readFile(steam_cloud::kMainFile, rbMain) || rbMain != newMain ||
            !steam_cloud::readFile(steam_cloud::kWalFile, rbWal) || rbWal != emptyWal) {
            out = parsed.items;
            g_blockReason = "提交新版盒子云存档失败或回读校验不一致，已保留旧存档并暂停写入";
            logf("STEAM GDIA → GDIB 提交失败（ok=%d batchEnd=%d），旧云键未改动", ok ? 1 : 0, batchEndOk ? 1 : 0);
            g_steamReadOnly = true;
            return static_cast<int>(out.size());
        }

        meta.stage = kMigStageTargetWritten;
        writeLocalReceipt(g_storeDir, meta);
        g_localReceipt = meta;
        g_cloudMigrationMeta = meta;
        g_hasCloudMigrationMeta = true;

        g_steamBytes = newMain;
        g_walBytes = emptyWal;
        g_steamMainCommitted = true;
        g_walFileInitialized = true;
        backupSteamSnapshot();
        backupWalSnapshot();

        // 4) 仅在目标新库与归档全部校验通过、且复读旧云键仍等于原始源后，才写 128 B GDIBTOMB 墓碑
        if (!fromLocal) {
            std::vector<uint8_t> oldNow, oldWalNow;
            const bool oldWalMatch = steam_cloud::readFile(steam_cloud::kLegacyWalFile, oldWalNow) &&
                                     oldWalNow == srcWal;
            if (steam_cloud::readFile(steam_cloud::kLegacyMainFile, oldNow) && oldNow == srcMain && oldWalMatch) {
                const auto tomb = makeGdibTombstone(g_steamAccount, targetVaultId, srcMainH.h1, srcWalH.h1, srcMain.size());
                if (steam_cloud::writeFile(steam_cloud::kLegacyMainFile, tomb)) {
                    meta.stage = kMigStageCompleted;
                    writeLocalReceipt(g_storeDir, meta);
                    g_localReceipt = meta;
                    logf("STEAM 已对旧云键 gdia/items.gsv 写入 128 B GDIBTOMB 保护墓碑");
                } else {
                    logf("STEAM 写入旧云键 GDIBTOMB 墓碑失败（新 GDIB 主档已完好，下次启动将自动幂等补写）");
                }
            } else {
                logf("STEAM 写入墓碑前复读发现旧云主档或日志已变化，保留变更副本并交由冲突核对");
            }
        } else {
            // 从本地迁移上云：若旧云键仍为空，也写墓碑防其他电脑旧 GDIA 误建空库
            std::vector<uint8_t> oldNow;
            if (steam_cloud::readFile(steam_cloud::kLegacyMainFile, oldNow) && oldNow.empty()) {
                const auto tomb = makeGdibTombstone(g_steamAccount, targetVaultId, 0, 0, 0);
                if (steam_cloud::writeFile(steam_cloud::kLegacyMainFile, tomb)) {
                    meta.stage = kMigStageCompleted;
                    writeLocalReceipt(g_storeDir, meta);
                    g_localReceipt = meta;
                }
            }
        }
    } else {
        if (!writeDiskBytes(g_storeFile, newMain.data(), static_cast<DWORD>(newMain.size())) ||
            !writeDiskBytes(g_walFilePath, emptyWal.data(), static_cast<DWORD>(emptyWal.size()))) {
            out = parsed.items;
            g_blockReason = "写入本地新版盒子存档失败，旧版盒子存档保持完好";
            return static_cast<int>(out.size());
        }
        std::vector<uint8_t> rbMain, rbWal;
        bool mMiss = false, wMiss = false;
        if (!readDiskBytesAllowEmpty(g_storeFile, rbMain, mMiss) || mMiss || rbMain != newMain ||
            !readDiskBytesAllowEmpty(g_walFilePath, rbWal, wMiss) || wMiss || rbWal != emptyWal) {
            out = parsed.items;
            g_blockReason = "本地新版盒子存档回读校验失败，旧版盒子存档保持完好";
            return static_cast<int>(out.size());
        }
        g_file = openLocalMainFile(OPEN_EXISTING);
        g_walFile = openLocalWalFile(OPEN_EXISTING);
        g_walFileInitialized = (g_walFile != INVALID_HANDLE_VALUE);
        g_localMainLoaded = (g_file != INVALID_HANDLE_VALUE);
        meta.stage = kMigStageCompleted;
        writeLocalReceipt(g_storeDir, meta);
        g_localReceipt = meta;
    }

    // 5) 更新内存状态（绝不自动合入旧目录 pickup.pending，防止前两步崩溃时复制角色身上装备）
    out = parsed.items;
    g_mainPayloads = tableFromMap(parsed.payloads);
    g_vaultId = targetVaultId;
    g_generation = targetGen;
    g_snapshotId = targetSnapId;
    g_contentHash = targetContentHash;
    g_mainItemCount = static_cast<uint32_t>(g_mainPayloads.size());
    g_nextId = parsed.nextId;
    g_mainBaseNextId = parsed.nextId;
    g_layoutVerified = true;

    if (g_steamMode) {
        discardCloudCache();
        inspectAndHandleLegacyCloudKey();
    }
    logf("STORE 已自动完成 GDIA → GDIB 迁移：%u 件（%zu → %zu 字节，nextId=%u，vault=%016llx，原件归档=%s）",
         g_mainItemCount, srcMain.size(), newMain.size(), g_nextId,
         static_cast<unsigned long long>(g_vaultId), archivedMain.c_str());
    return static_cast<int>(out.size());
}

// ---------------------------------------------------------------- Steam 打开流程

bool openSteamStore(const std::string& dir) {
    g_steamDiskBackup.clear();
    g_walDiskBackup.clear();
    g_steamDiskBackupReadable = false;
    g_walDiskBackupReadable = false;
    g_steamMigratedLegacy = false;
    g_needFirstCommitTombstone = false;
    g_hasCloudMigrationMeta = false;
    g_cloudMigrationMeta = {};
    g_hasLocalReceipt = readLocalReceipt(dir, g_localReceipt);
    g_hasPendingLegacyMigration = false;
    g_pendingLegacyMain.clear();
    g_pendingLegacyWal.clear();
    g_pendingLegacyWalPresent = false;
    g_pendingLegacyWalReadOk = true;
    g_pendingLegacyFromLocal = false;
    g_pendingLegacySourceDir.clear();
    g_legacyGuard = {};

    std::vector<uint8_t> snapshot, walSnapshot, metaRaw;
    if (!steam_cloud::readFile(steam_cloud::kMainFile, snapshot)) {
        g_blockReason = "无法读取云端装备库，请检查 Steam 同步状态";
        logf("STEAM 读取装备库失败，本次暂停装备操作");
        return false;
    }
    if (!steam_cloud::readFile(steam_cloud::kWalFile, walSnapshot)) {
        g_blockReason = "无法读取云端装备库最近的改动，请检查 Steam 同步状态";
        logf("STEAM 读取 WAL 日志失败，本次暂停装备操作");
        return false;
    }
    if (steam_cloud::readFile(steam_cloud::kMigrationMetaFile, metaRaw) && !metaRaw.empty()) {
        g_hasCloudMigrationMeta = parseMigrationMetaBytes(metaRaw, g_cloudMigrationMeta);
    }

    // 1) 最高优先级：检测 Steam 主档或 WAL 是否为更新版本（v3+）
    if (const uint32_t ver = detectUnsupportedMainVersion(snapshot)) {
        g_unsupportedVersion = ver;
        logf("STEAM 检测到更新版本的主存档（v%u > v%u），已暂停操作，请升级 GDIB 工具", ver, kGsv2Version);
        return false;
    }
    if (const uint32_t ver = detectUnsupportedWalVersion(walSnapshot)) {
        g_unsupportedVersion = ver;
        logf("STEAM 检测到更新版本的 WAL 日志（v%u > v%u），已暂停操作，请升级 GDIB 工具", ver, kWalV2Version);
        return false;
    }

    bool mainBakMissing = false;
    g_steamDiskBackupReadable = readDiskBytesAllowEmpty(g_storeFile, g_steamDiskBackup, mainBakMissing);
    if (!g_steamDiskBackupReadable) {
        g_steamDiskBackup.clear();
        logf("STEAM 本地备份无法读取");
    }
    bool walBakMissing = false;
    g_walDiskBackupReadable = readDiskBytesAllowEmpty(g_walFilePath, g_walDiskBackup, walBakMissing) &&
                               (walBakMissing || !g_walDiskBackup.empty());
    if (!g_walDiskBackupReadable) {
        g_walDiskBackup.clear();
        logf("STEAM 本地 WAL 备份无法读取");
    }

    // 同样检查本机备份是否已由更新版本 GDIB 写过（防止降级运行旧工具覆盖）
    if (const uint32_t ver = detectUnsupportedMainVersion(g_steamDiskBackup)) {
        g_unsupportedVersion = ver;
        logf("STEAM 本机备份为更新版本主存档（v%u > v%u），已暂停操作，请升级 GDIB 工具", ver, kGsv2Version);
        return false;
    }
    if (const uint32_t ver = detectUnsupportedWalVersion(g_walDiskBackup)) {
        g_unsupportedVersion = ver;
        logf("STEAM 本机备份为更新版本 WAL（v%u > v%u），已暂停操作，请升级 GDIB 工具", ver, kWalV2Version);
        return false;
    }

    // 2) Steam Cloud 关闭时的只读模式：禁止静默回落共享本地库，优先展示已验证的本机云镜像
    if (g_steamReadOnly && snapshot.empty()) {
        if (g_steamDiskBackupReadable && !g_steamDiskBackup.empty()) {
            snapshot = g_steamDiskBackup;
            if (g_walDiskBackupReadable) walSnapshot = g_walDiskBackup;
            logf("STEAM 云同步已关闭，当前以只读模式展示 GDIB 本机账号镜像");
        } else if (!g_legacyStoreDir.empty()) {
            std::vector<uint8_t> legacyMirror;
            bool lmMissing = false;
            if (readDiskBytesAllowEmpty(g_legacyStoreDir + "\\items.gsv", legacyMirror, lmMissing) &&
                !lmMissing && !legacyMirror.empty()) {
                if (const uint32_t ver = detectUnsupportedMainVersion(legacyMirror)) {
                    g_unsupportedVersion = ver;
                    logf("STEAM 旧版账号镜像为更新版本（v%u > v%u），请升级 GDIB 工具", ver, kGsv2Version);
                    return false;
                }
                const LegacyParseResult check = parseLegacySourceReadOnly(legacyMirror, {}, false, true);
                if (check.kind == LegacySourceKind::V1Healthy || check.kind == LegacySourceKind::Gsv2Healthy) {
                    snapshot = std::move(legacyMirror);
                    logf("STEAM 云同步已关闭，当前以只读模式展示旧版 GDIA 本机镜像（开启云同步后将自动迁移至 GDIB）");
                } else {
                    g_blockReason = "Steam Cloud 已关闭且旧版账号镜像无法验证，无法确认装备库状态";
                    logf("STEAM %s", g_blockReason.c_str());
                    return false;
                }
            } else {
                g_blockReason = "Steam Cloud 已关闭且缺少或无法读取本机账号镜像，无法确认装备库状态";
                logf("STEAM %s", g_blockReason.c_str());
                return false;
            }
        } else {
            g_blockReason = "Steam Cloud 已关闭且缺少本机账号镜像，无法确认装备库状态";
            logf("STEAM %s", g_blockReason.c_str());
            return false;
        }
    }

    // 3) gdib/items.gsv 缺失时：检查保护护栏 → 云端旧 GDIA 迁移 → 旧账号镜像保护 → 本地库认领迁移
    if (snapshot.empty()) {
        if (!walSnapshot.empty()) {
            g_blockReason = "云端只找到最近的改动，缺少完整装备库。已暂停操作，请检查 Steam 同步状态";
            logf("STEAM 存在 WAL 日志但缺少主装备库，本次暂停装备操作");
            if (g_steamDiskBackupReadable && !g_steamDiskBackup.empty()) {
                g_conflictState = {};
                g_conflictState.cloudMainMissingMirror = true;
                g_conflictState.rawWalA = walSnapshot;
                g_conflictState.rawMainB = g_steamDiskBackup;
                g_conflictState.rawWalB = g_walDiskBackupReadable ? g_walDiskBackup : std::vector<uint8_t>{};
                const uint64_t bakTime = std::max(fileWriteTimeMs(g_storeFile), fileWriteTimeMs(g_walFilePath));
                reconstructMirrorB("存档 B：本机上次镜像备份", bakTime);
                g_conflictState.report.sideA.valid = false;
                g_conflictState.report.sideA.label = "存档 A：Steam 云端当前状态";
                g_conflictState.report.sideA.status = "缺少主存档，仅存在云端日志";
                g_conflictState.report.sideA.fileTimeMs = steamFileTimeMs(steam_cloud::kWalFile);
                g_conflictState.report.active = true;
                g_conflictState.report.blocking = true;
                g_conflictState.report.kind = StoreConflictKind::CloudMainMissing;
                g_conflictState.report.title = "Steam 云端缺少主存档（仅收到日志）";
                g_conflictState.report.summary = "云端尚未同步完整主存档，但本机保留了上次的镜像备份。推荐先退出游戏等待 Steam 同步完成；若确认云端已丢失，也可使用本机备份重新发布。";
                g_conflictState.report.canWaitForSync = true;
                g_conflictState.report.canAdoptA = false;
                g_conflictState.report.canAdoptB = canPublishSideB();
                g_conflictState.report.canMergeUniqueAdds = false;
            }
            return false;
        }
        if (!g_steamDiskBackupReadable || !g_steamDiskBackup.empty()) {
            g_blockReason = "Steam 云端主存档缺失，已保留本机盒子备份并暂停操作";
            logf("STEAM 装备库缺失，已保留本机备份，本次暂停装备操作");
            if (g_steamDiskBackupReadable && !g_steamDiskBackup.empty()) {
                g_conflictState = {};
                g_conflictState.cloudMainMissingMirror = true;
                g_conflictState.rawMainB = g_steamDiskBackup;
                g_conflictState.rawWalB = g_walDiskBackupReadable ? g_walDiskBackup : std::vector<uint8_t>{};
                const uint64_t bakTime = std::max(fileWriteTimeMs(g_storeFile), fileWriteTimeMs(g_walFilePath));
                reconstructMirrorB("存档 B：本机上次镜像备份", bakTime);
                g_conflictState.report.sideA.valid = false;
                g_conflictState.report.sideA.label = "存档 A：Steam 云端当前状态";
                g_conflictState.report.sideA.status = "云端存档缺失";
                g_conflictState.report.active = true;
                g_conflictState.report.blocking = true;
                g_conflictState.report.kind = StoreConflictKind::CloudMainMissing;
                g_conflictState.report.title = "Steam 云端主存档缺失";
                g_conflictState.report.summary = "未在 Steam 云端读到主存档，但本机保留了上次的备份。建议先退出等待 Steam 同步完成；若确认需要以本机备份恢复云端，可在下方确认发布。";
                g_conflictState.report.canWaitForSync = true;
                g_conflictState.report.canAdoptA = false;
                g_conflictState.report.canAdoptB = canPublishSideB();
                g_conflictState.report.canMergeUniqueAdds = false;
            }
            return false;
        }

        // 3a) 探测旧云键 gdia/items.gsv 与 gdia/items.wal
        std::vector<uint8_t> legacyCloudMain, legacyCloudWal;
        if (!steam_cloud::readFile(steam_cloud::kLegacyMainFile, legacyCloudMain)) {
            g_blockReason = "无法读取旧版盒子的云存档，已暂停迁移";
            logf("STEAM 读取旧云键 gdia/items.gsv 失败，本次暂停装备操作");
            return false;
        }
        const bool legacyWalReadOk = steam_cloud::readFile(steam_cloud::kLegacyWalFile, legacyCloudWal);
        if (isGdibTombstone(legacyCloudMain)) {
            g_blockReason = "旧版云存档已迁移，新装备库尚未同步到本机。请等待 Steam 同步完成后重试";
            logf("STEAM %s", g_blockReason.c_str());
            return false;
        }
        if (!legacyCloudMain.empty() || !legacyCloudWal.empty() || !legacyWalReadOk) {
            g_hasPendingLegacyMigration = true;
            g_pendingLegacyMain = std::move(legacyCloudMain);
            g_pendingLegacyWal = std::move(legacyCloudWal);
            g_pendingLegacyWalPresent = !g_pendingLegacyWal.empty();
            g_pendingLegacyWalReadOk = legacyWalReadOk;
            g_pendingLegacyFromLocal = false;
            g_pendingLegacySourceDir = g_legacyStoreDir;
            g_steamMigratedLegacy = true;
            g_steamLoaded = true;
            return true;
        }

        // 3b) 新旧云键均为空：若本机仍留有旧版 GDIA 账号镜像，必须保护之，绝不误导入 Windows 共享本地库
        if (!g_legacyStoreDir.empty()) {
            const std::wstring wold = toWidePath(g_legacyStoreDir + "\\items.gsv");
            const DWORD oldMirrorAttrs = wold.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wold.c_str());
            if (oldMirrorAttrs != INVALID_FILE_ATTRIBUTES || !missingFile(GetLastError())) {
                g_blockReason = "云端无存档但检测到旧版盒子账号镜像，已暂停操作以防误导入共享本地库";
                logf("STEAM %s（%s\\items.gsv）", g_blockReason.c_str(), g_legacyStoreDir.c_str());
                return false;
            }
        }

        // 3c) 检查本机 GDIB 与旧版 GDIA 共享本地库候选（同时比较主档与 WAL，两者内容不同时拒绝自动二选一）
        std::vector<uint8_t> localGdib, localGdia, localGdibWal, localGdiaWal;
        bool gdibMissing = true, gdiaMissing = true, gdibWalMissing = true, gdiaWalMissing = true;
        if (!readDiskBytesAllowEmpty(g_root + "\\items.gsv", localGdib, gdibMissing)) {
            g_blockReason = "本地盒子装备库无法读取，暂停自动上云";
            logf("STEAM 本地 GDIB 装备库无法读取，本次暂停装备操作");
            return false;
        }
        if (!readDiskBytesAllowEmpty(g_root + "\\items.wal", localGdibWal, gdibWalMissing)) {
            g_blockReason = "本地盒子改动日志无法读取，暂停自动上云";
            logf("STEAM 本地 GDIB WAL 无法读取，本次暂停装备操作");
            return false;
        }
        const bool hasLegacyRoot = !g_legacyRoot.empty() && g_legacyRoot != g_root;
        if (hasLegacyRoot && !readDiskBytesAllowEmpty(g_legacyRoot + "\\items.gsv", localGdia, gdiaMissing)) {
            g_blockReason = "旧版盒子本地装备库无法读取，暂停自动上云";
            logf("STEAM 旧版 GDIA 本地库无法读取，本次暂停装备操作");
            return false;
        }
        if (hasLegacyRoot && !readDiskBytesAllowEmpty(g_legacyRoot + "\\items.wal", localGdiaWal, gdiaWalMissing)) {
            g_blockReason = "旧版盒子本地改动日志无法读取，暂停自动上云";
            logf("STEAM 旧版 GDIA 本地 WAL 无法读取，本次暂停装备操作");
            return false;
        }
        const bool gdibHasAny = !localGdib.empty() || !gdibWalMissing;
        const bool gdiaHasAny = !localGdia.empty() || !gdiaWalMissing;
        if (gdibHasAny && gdiaHasAny &&
            (localGdib != localGdia || gdibWalMissing != gdiaWalMissing || localGdibWal != localGdiaWal)) {
            g_blockReason = "同时检测到内容不同的新版盒子与旧版盒子本地库，已暂停自动上云，请人工核对";
            logf("STEAM %s", g_blockReason.c_str());
            return false;
        }

        const bool useGdiaLocal = localGdib.empty() && !localGdia.empty();
        const std::string& chosenRoot = useGdiaLocal ? g_legacyRoot : g_root;
        std::vector<uint8_t>& chosenMain = useGdiaLocal ? localGdia : localGdib;
        std::vector<uint8_t>& chosenWal = useGdiaLocal ? localGdiaWal : localGdibWal;
        const bool chosenWalMissing = useGdiaLocal ? gdiaWalMissing : gdibWalMissing;
        if (!chosenMain.empty()) {
            if (const uint32_t ver = detectUnsupportedMainVersion(chosenMain)) {
                g_unsupportedVersion = ver;
                logf("STEAM 本地库为更新版本（v%u > v%u），请升级 GDIB 工具", ver, kGsv2Version);
                return false;
            }
            if (useGdiaLocal && isLegacyLibraryLocked(g_legacyRoot)) {
                g_blockReason = "旧版盒子正在运行并占用旧本地库，请先退出旧版后再启动盒子";
                logf("STEAM %s", g_blockReason.c_str());
                return false;
            }
            if (claimLegacyStore(useGdiaLocal)) {
                if (!chosenWal.empty()) {
                    if (const uint32_t wver = detectUnsupportedWalVersion(chosenWal)) {
                        g_unsupportedVersion = wver;
                        logf("STEAM 本地 WAL 为更新版本（v%u > v%u），请升级 GDIB 工具", wver, kWalV2Version);
                        return false;
                    }
                }
                g_hasPendingLegacyMigration = true;
                g_pendingLegacyMain = std::move(chosenMain);
                g_pendingLegacyWal = std::move(chosenWal);
                g_pendingLegacyWalPresent = !chosenWalMissing;
                g_pendingLegacyWalReadOk = true;
                g_pendingLegacyFromLocal = true;
                g_pendingLegacySourceDir = chosenRoot;
                g_steamMigratedLegacy = true;
                g_steamLoaded = true;
                return true;
            }
        }
    }

    if (snapshot.empty()) {
        g_vaultId = generateRandom64();
        g_generation = 1;
        g_snapshotId = generateRandom64();
        g_contentHash = computeContentHashFromMap({});
        g_mainItemCount = 0;
        g_nextId = 1;
        g_mainBaseNextId = 1;
        g_steamBytes = buildGsv2Snapshot({}, g_nextId, g_vaultId, g_generation, g_snapshotId, &g_contentHash);
        g_steamMainCommitted = false;
        g_needFirstCommitTombstone = true;
        g_steamBackupSynced = false;
        g_walBytes.clear();
        g_walBackupSynced = false;
        logf("STEAM 首次使用，GDIB 装备库为空（GSV2）");
    } else {
        g_steamBytes = std::move(snapshot);
        g_walBytes = std::move(walSnapshot);
        g_steamMainCommitted = true;
        g_steamBackupSynced = false;
        g_walBackupSynced = false;
    }
    g_steamLoaded = true;
    return true;
}

// ---------------------------------------------------------------- SQLite 小工具与 schema v2 查询引擎

constexpr const char* kDescSchemaVersion = "2";
constexpr const char* kDescStatsVersion = "2";
DescTypeResolver g_descTypeResolver = nullptr;

// 锁序约定：g_descFileMu -> g_queryExecMu -> g_queryHandleMu（descInterruptQuery 只取 g_queryHandleMu）
std::mutex g_descFileMu;
uint64_t g_descMutationEpoch = 0;  // 持 g_descFileMu 读写：阻止过时的后台整库替换覆盖较新的增量写入（C02）
std::mutex g_queryExecMu;
std::mutex g_queryHandleMu;
sqlite3* g_queryDb = nullptr;
std::string g_queryDbPath;
std::mutex g_pointExecMu;
sqlite3* g_pointDb = nullptr;  // 可见行和详情点查不排在整表搜索后面

void closeReadersLocked() {
    std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
    if (g_queryDb) sqlite3_close(g_queryDb);
    if (g_pointDb) sqlite3_close(g_pointDb);
    g_queryDb = g_pointDb = nullptr;
    g_queryDbPath.clear();
}

// 后台异步重建状态
struct DescAsyncRebuildState {
    std::mutex mu;
    std::thread worker;
    bool active = false;      // 已启动、尚未由调用方取走结果
    bool running = false;     // 后台线程仍在执行
    bool ok = false;
    double elapsedMs = 0.0;
};
DescAsyncRebuildState g_descAsync;

char descLowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

std::string descToLowerAscii(std::string_view sv) {
    std::string out;
    out.resize(sv.size());
    for (size_t i = 0; i < sv.size(); ++i) out[i] = descLowerAscii(sv[i]);
    return out;
}

std::string_view resolveDescTypeLabel(const ItemRecord& r) {
    return g_descTypeResolver ? g_descTypeResolver(r) : query::typeLabelOf(r);
}

uint32_t descItemFlags(const ItemRecord& r) {
    uint32_t f = 0;
    if (!r.materiaRecord.empty()) f |= 1u;
    if (!r.ascendant1.empty() || !r.ascendant2.empty()) f |= 2u;
    return f;
}

// 只有与主档同一件装备的缓存才可用作显示、搜索和删除确认。描述和图标不参与身份。
bool descIdentity(const ItemRecord& r, Hash128& key) {
    std::vector<uint8_t> payload;
    if (!encodeCompactPayload(r, payload)) return false;
    key = computeStrongHash128(payload);
    return true;
}

bool bindDescIdentity(sqlite3_stmt* st, int index, const ItemRecord& r) {
    Hash128 key;
    return descIdentity(r, key) &&
           sqlite3_bind_blob(st, index, &key, sizeof(key), SQLITE_TRANSIENT) == SQLITE_OK;
}

uint32_t descCountLabelLines(const std::string& dispName) {
    uint32_t lines = 1;
    text::GameText gt(dispName);
    while (const auto span = gt.next())
        if (span.text == "\n") ++lines;
    return lines;
}

inline void descAppendVarint(std::vector<uint8_t>& buf, uint32_t v) {
    while (v >= 0x80u) {
        buf.push_back(static_cast<uint8_t>((v & 0x7Fu) | 0x80u));
        v >>= 7;
    }
    buf.push_back(static_cast<uint8_t>(v));
}

inline bool descReadVarint(const uint8_t*& p, const uint8_t* end, uint32_t& out) {
    uint32_t res = 0;
    int shift = 0;
    while (p < end && shift < 35) {
        const uint8_t b = *p++;
        res |= static_cast<uint32_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            out = res;
            return true;
        }
        shift += 7;
    }
    return false;
}

void descEncodeLinesBlob(const std::vector<TextLine>& lines, std::vector<uint8_t>& buf) {
    buf.clear();
    descAppendVarint(buf, static_cast<uint32_t>(lines.size()));
    for (const auto& l : lines) {
        descAppendVarint(buf, l.cls);
        descAppendVarint(buf, static_cast<uint32_t>(l.text.size()));
        const auto* ptr = reinterpret_cast<const uint8_t*>(l.text.data());
        buf.insert(buf.end(), ptr, ptr + l.text.size());
    }
}

bool descDecodeLinesBlob(const uint8_t* data, size_t size, std::vector<TextLine>& out) {
    out.clear();
    if (!data || size == 0) return true;
    const uint8_t* p = data;
    const uint8_t* end = data + size;
    uint32_t count = 0;
    if (!descReadVarint(p, end, count)) return false;
    if (count > 2000) return false;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t cls = 0, len = 0;
        if (!descReadVarint(p, end, cls) || !descReadVarint(p, end, len)) return false;
        if (static_cast<size_t>(end - p) < len) return false;
        TextLine line;
        line.cls = cls;
        line.text.assign(reinterpret_cast<const char*>(p), len);
        out.push_back(std::move(line));
        p += len;
    }
    return p == end;
}

// 打包全部去色标非空属性行（含是否有数值、精确 double [lo, hi]、ASCII 小写文本），
// 保证无论是否启用数值上下限都与 panel_model::statMatches 100% 语义等价。
void descEncodeStatsBlob(const std::vector<TextLine>& lines, std::vector<uint8_t>& buf) {
    buf.clear();
    struct PackedStat {
        uint8_t hasVal = 0;
        double lo = 0.0;
        double hi = 0.0;
        std::string cleanLc;
    };
    std::vector<PackedStat> entries;
    entries.reserve(lines.size());
    for (const auto& l : lines) {
        std::string clean = text::stripColorCodes(l.text);
        if (clean.empty()) continue;
        PackedStat ps;
        double lo = 0.0, hi = 0.0;
        if (query::parseLineValue(clean, lo, hi)) {
            ps.hasVal = 1;
            ps.lo = lo;
            ps.hi = hi;
        }
        ps.cleanLc = descToLowerAscii(clean);
        entries.push_back(std::move(ps));
    }
    descAppendVarint(buf, static_cast<uint32_t>(entries.size()));
    for (const auto& e : entries) {
        buf.push_back(e.hasVal);
        if (e.hasVal) {
            const auto* pLo = reinterpret_cast<const uint8_t*>(&e.lo);
            const auto* pHi = reinterpret_cast<const uint8_t*>(&e.hi);
            buf.insert(buf.end(), pLo, pLo + sizeof(double));
            buf.insert(buf.end(), pHi, pHi + sizeof(double));
        }
        descAppendVarint(buf, static_cast<uint32_t>(e.cleanLc.size()));
        const auto* pTxt = reinterpret_cast<const uint8_t*>(e.cleanLc.data());
        buf.insert(buf.end(), pTxt, pTxt + e.cleanLc.size());
    }
}

// 与 panel_model::textMatches 100% 同构：displayName + base/prefix/suffix + 所有原始 lines.text（换行分隔，ASCII 小写）
void descBuildSearchText(const ItemRecord& r, const std::string& dispName, std::string& out) {
    out.clear();
    size_t est = dispName.size() + r.baseRecord.size() + r.prefixRecord.size() + r.suffixRecord.size() + 8;
    for (const auto& l : r.lines) est += l.text.size() + 1;
    out.reserve(est);
    auto appendLower = [&](const std::string& s) {
        for (char c : s) out.push_back(descLowerAscii(c));
        out.push_back('\n');
    };
    appendLower(dispName);
    appendLower(r.baseRecord);
    appendLower(r.prefixRecord);
    appendLower(r.suffixRecord);
    for (const auto& l : r.lines) appendLower(l.text);
}

// SQLite 标量函数：gdib_stat_match(stats_blob, stat_lc, range_active, min_val, max_val) -> 0/1
void sqliteStatMatchFn(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    if (argc != 5) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    const auto* blob = static_cast<const uint8_t*>(sqlite3_value_blob(argv[0]));
    const int blobLen = sqlite3_value_bytes(argv[0]);
    const auto* needle = reinterpret_cast<const char*>(sqlite3_value_text(argv[1]));
    const int needleLen = sqlite3_value_bytes(argv[1]);
    const int rangeActive = sqlite3_value_int(argv[2]);
    const double minV = sqlite3_value_double(argv[3]);
    const double maxV = sqlite3_value_double(argv[4]);
    if (!blob || blobLen <= 0 || !needle || needleLen <= 0) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    const uint8_t* p = blob;
    const uint8_t* end = blob + blobLen;
    uint32_t count = 0;
    if (!descReadVarint(p, end, count)) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (p >= end) break;
        const uint8_t hasVal = *p++;
        double lo = 0.0, hi = 0.0;
        if (hasVal) {
            if (static_cast<size_t>(end - p) < 2 * sizeof(double)) break;
            memcpy(&lo, p, sizeof(double));
            memcpy(&hi, p + sizeof(double), sizeof(double));
            p += 2 * sizeof(double);
        }
        uint32_t len = 0;
        if (!descReadVarint(p, end, len) || static_cast<size_t>(end - p) < len) break;
        const char* hay = reinterpret_cast<const char*>(p);
        p += len;
        if (len < static_cast<uint32_t>(needleLen)) continue;
        if (rangeActive && (!hasVal || !(lo <= maxV && hi >= minV))) continue;
        if (std::search(hay, hay + len, needle, needle + needleLen) != hay + len) {
            sqlite3_result_int(ctx, 1);
            return;
        }
    }
    sqlite3_result_int(ctx, 0);
}

bool exec(sqlite3* db, const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        logf("DESC SQL 失败：%s  [%s]", err ? err : "?", sql);
        sqlite3_free(err);
        return false;
    }
    return true;
}

bool execId(sqlite3* db, const char* sql, uint32_t id) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

int readDescSchemaVersion(sqlite3* db, int* rcOut = nullptr) {
    sqlite3_stmt* st = nullptr;
    const int prepRc = sqlite3_prepare_v2(db, "SELECT v FROM meta WHERE k='schema'", -1, &st, nullptr);
    if (prepRc != SQLITE_OK) {
        if (rcOut) *rcOut = prepRc;
        return 0;
    }
    int ver = 0;
    const int stepRc = sqlite3_step(st);
    if (rcOut) *rcOut = stepRc;
    if (stepRc == SQLITE_ROW) {
        if (const unsigned char* v = sqlite3_column_text(st, 0)) ver = atoi(reinterpret_cast<const char*>(v));
    }
    sqlite3_finalize(st);
    return ver;
}

bool createSchemaV2Tables(sqlite3* db) {
    return exec(db, "CREATE TABLE IF NOT EXISTS meta(k TEXT PRIMARY KEY, v TEXT)") &&
           exec(db, "CREATE TABLE IF NOT EXISTS item_desc("
                    "id INTEGER PRIMARY KEY, hardcore INTEGER NOT NULL, level_req INTEGER NOT NULL, "
                    "rarity_idx INTEGER NOT NULL, rarity_cls INTEGER NOT NULL, type_label TEXT NOT NULL, "
                    "flags INTEGER NOT NULL, name TEXT NOT NULL, name_lines INTEGER NOT NULL, "
                    "bitmap TEXT NOT NULL, search_text TEXT NOT NULL, content_key BLOB)") &&
           exec(db, "CREATE TABLE IF NOT EXISTS item_stats(id INTEGER PRIMARY KEY, stats_blob BLOB NOT NULL)") &&
           exec(db, "CREATE TABLE IF NOT EXISTS item_detail(id INTEGER PRIMARY KEY, lines_blob BLOB NOT NULL)");
}

bool createSchemaV2Indexes(sqlite3* db) {
    return exec(db, "CREATE INDEX IF NOT EXISTS idx_desc_hc_lv_id ON item_desc(hardcore, level_req DESC, id DESC)") &&
           exec(db, "CREATE INDEX IF NOT EXISTS idx_desc_hc_type ON item_desc(hardcore, type_label, level_req DESC, id DESC)") &&
           exec(db, "CREATE INDEX IF NOT EXISTS idx_desc_hc_rar ON item_desc(hardcore, rarity_idx, level_req DESC, id DESC)") &&
           exec(db, "CREATE INDEX IF NOT EXISTS idx_desc_hc_name ON item_desc(hardcore, name, id)");
}

void closeQueryConnLocked() {
    {
        std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
        if (g_queryDb) sqlite3_interrupt(g_queryDb);
    }
    std::scoped_lock execLock(g_queryExecMu, g_pointExecMu);
    closeReadersLocked();
}

void invalidateDescRowsForVaultChange(uint64_t oldVaultId, uint64_t newVaultId,
                                      const std::unordered_map<uint32_t, std::vector<uint8_t>>& oldPayloads,
                                      const std::unordered_map<uint32_t, std::vector<uint8_t>>& newPayloads) {
    if (g_descFile.empty()) return;
    std::lock_guard<std::mutex> fileLock(g_descFileMu);
    ++g_descMutationEpoch;
    closeQueryConnLocked();

    if (oldVaultId != 0 && newVaultId != 0 && oldVaultId != newVaultId) {
        removeDiskFile(g_descFile);
        return;
    }

    std::vector<uint32_t> staleIds;
    staleIds.reserve(oldPayloads.size() + newPayloads.size());
    bool anyNewOrChanged = false;
    for (const auto& kv : oldPayloads) {
        auto it = newPayloads.find(kv.first);
        if (it == newPayloads.end() || it->second != kv.second) {
            staleIds.push_back(kv.first);
            if (it != newPayloads.end()) anyNewOrChanged = true;
        }
    }
    for (const auto& kv : newPayloads) {
        auto it = oldPayloads.find(kv.first);
        if (it == oldPayloads.end()) {
            // 新版本中出现但旧内存快照没有的 ID：同样可能残留更早会话的 SQLite 描述行，必须一并清理
            staleIds.push_back(kv.first);
            anyNewOrChanged = true;
        }
    }
    if (staleIds.empty()) return;

    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READWRITE);
    if (!db) {
        removeDiskFile(g_descFile);
        return;
    }
    bool ok = exec(db, "BEGIN");
    sqlite3_stmt* sDesc = nullptr;
    sqlite3_stmt* sStat = nullptr;
    sqlite3_stmt* sDet = nullptr;
    if (ok) {
        ok = sqlite3_prepare_v2(db, "DELETE FROM item_desc WHERE id=?", -1, &sDesc, nullptr) == SQLITE_OK &&
             sqlite3_prepare_v2(db, "DELETE FROM item_stats WHERE id=?", -1, &sStat, nullptr) == SQLITE_OK &&
             sqlite3_prepare_v2(db, "DELETE FROM item_detail WHERE id=?", -1, &sDet, nullptr) == SQLITE_OK;
    }
    if (ok) {
        for (uint32_t id : staleIds) {
            sqlite3_bind_int64(sDesc, 1, id);
            if (sqlite3_step(sDesc) != SQLITE_DONE) { ok = false; break; }
            sqlite3_reset(sDesc);
            sqlite3_bind_int64(sStat, 1, id);
            if (sqlite3_step(sStat) != SQLITE_DONE) { ok = false; break; }
            sqlite3_reset(sStat);
            sqlite3_bind_int64(sDet, 1, id);
            if (sqlite3_step(sDet) != SQLITE_DONE) { ok = false; break; }
            sqlite3_reset(sDet);
        }
    }
    if (sDesc) sqlite3_finalize(sDesc);
    if (sStat) sqlite3_finalize(sStat);
    if (sDet) sqlite3_finalize(sDet);

    if (ok && (anyNewOrChanged || newVaultId != 0)) {
        sqlite3_stmt* sm = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(k,v) VALUES(?,?)", -1, &sm, nullptr) == SQLITE_OK) {
            if (anyNewOrChanged) {
                sqlite3_bind_text(sm, 1, "data_stamp", -1, SQLITE_STATIC);
                sqlite3_bind_text(sm, 2, "", -1, SQLITE_STATIC);
                if (sqlite3_step(sm) != SQLITE_DONE) ok = false;
                sqlite3_reset(sm);
            }
            if (ok && newVaultId != 0) {
                const std::string vs = std::to_string(newVaultId);
                sqlite3_bind_text(sm, 1, "vault_id", -1, SQLITE_STATIC);
                sqlite3_bind_text(sm, 2, vs.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(sm) != SQLITE_DONE) ok = false;
                sqlite3_reset(sm);
            }
            sqlite3_finalize(sm);
        } else {
            ok = false;
        }
    }
    if (ok) ok = exec(db, "COMMIT");
    else exec(db, "ROLLBACK");
    sqlite3_close(db);
    if (!ok) {
        removeDiskFile(g_descFile);
    }
}

void dropQueryConnLocked() {
    std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
    if (g_queryDb) {
        sqlite3_close(g_queryDb);
        g_queryDb = nullptr;
    }
    g_queryDbPath.clear();
}

// 调用方必须已持有 g_queryExecMu
sqlite3* ensureQueryConnLocked(DescQueryError* errOut = nullptr, int* rcOut = nullptr) {
    if (errOut) *errOut = DescQueryError::None;
    if (rcOut) *rcOut = SQLITE_OK;
    if (g_descIdentityBlocked.load()) {
        if (errOut) *errOut = DescQueryError::CorruptOrBad;
        return nullptr;
    }
    if (g_descFile.empty()) {
        if (errOut) *errOut = DescQueryError::Missing;
        return nullptr;
    }
    if (g_queryDb && g_queryDbPath == g_descFile) return g_queryDb;
    dropQueryConnLocked();
    int openRc = SQLITE_OK;
    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READONLY, &openRc);
    if (!db) {
        if (rcOut) *rcOut = openRc;
        if (errOut) *errOut = classifyDescSqliteError(openRc, g_descFile);
        return nullptr;
    }
    int schemaRc = SQLITE_OK;
    if (readDescSchemaVersion(db, &schemaRc) != 2) {
        sqlite3_close(db);
        if (rcOut) *rcOut = schemaRc;
        if (errOut) {
            const int primary = schemaRc & 0xFF;
            *errOut = (primary == SQLITE_BUSY || primary == SQLITE_LOCKED)
                          ? DescQueryError::BusyOrLocked
                          : DescQueryError::CorruptOrBad;
        }
        return nullptr;
    }
    sqlite3_create_function(db, "gdib_stat_match", 5, SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr,
                            sqliteStatMatchFn, nullptr, nullptr);
    sqlite3_create_function(db, "gdib_pinyin_match", 2, SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr,
                            [](sqlite3_context* ctx, int, sqlite3_value** values) {
                                const auto* name = reinterpret_cast<const char*>(sqlite3_value_text(values[0]));
                                const int nameLen = sqlite3_value_bytes(values[0]);
                                const auto* token = reinterpret_cast<const char*>(sqlite3_value_text(values[1]));
                                const int tokenLen = sqlite3_value_bytes(values[1]);
                                const bool hit = name && token && nameLen > 0 && tokenLen > 0 &&
                                                 py::matches(std::string_view(name, static_cast<size_t>(nameLen)),
                                                             std::string_view(token, static_cast<size_t>(tokenLen)));
                                sqlite3_result_int(ctx, hit ? 1 : 0);
                            }, nullptr, nullptr);
    {
        std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
        g_queryDb = db;
        g_queryDbPath = g_descFile;
    }
    return db;
}

bool pruneDescriptions(sqlite3* db) {
    if (!g_descNeedsPrune) return true;
    if (!g_layoutVerified) return false;
    const int schema = readDescSchemaVersion(db);
    if (schema != 1 && schema != 2) return true;

    // 先在 C++ 侧按当前有效装备表 O(1) 筛出孤儿 ID，无孤儿时零写事务、零临时表 INSERT。
    std::unordered_set<uint32_t> orphanSet;
    auto scanOrphans = [&](const char* sql) -> bool {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            const uint32_t id = static_cast<uint32_t>(sqlite3_column_int64(st, 0));
            if (!liveContains(id)) orphanSet.insert(id);
        }
        sqlite3_finalize(st);
        return rc == SQLITE_DONE;
    };
    if (!scanOrphans("SELECT id FROM item_desc")) return false;
    if (schema == 1) {
        if (!scanOrphans("SELECT DISTINCT item_id FROM item_line")) return false;
    } else {
        if (!scanOrphans("SELECT id FROM item_stats") || !scanOrphans("SELECT id FROM item_detail"))
            return false;
    }
    if (orphanSet.empty()) {
        g_descNeedsPrune = false;
        return true;
    }

    if (!exec(db, "BEGIN")) return false;
    bool ok = true;
    sqlite3_stmt* delDesc = nullptr;
    sqlite3_stmt* delAux1 = nullptr;
    sqlite3_stmt* delAux2 = nullptr;
    ok = sqlite3_prepare_v2(db, "DELETE FROM item_desc WHERE id=?", -1, &delDesc, nullptr) == SQLITE_OK;
    if (ok && schema == 1) {
        ok = sqlite3_prepare_v2(db, "DELETE FROM item_line WHERE item_id=?", -1, &delAux1, nullptr) == SQLITE_OK;
    } else if (ok && schema == 2) {
        ok = sqlite3_prepare_v2(db, "DELETE FROM item_stats WHERE id=?", -1, &delAux1, nullptr) == SQLITE_OK &&
             sqlite3_prepare_v2(db, "DELETE FROM item_detail WHERE id=?", -1, &delAux2, nullptr) == SQLITE_OK;
    }
    for (uint32_t id : orphanSet) {
        if (!ok) break;
        sqlite3_bind_int64(delDesc, 1, id);
        ok = sqlite3_step(delDesc) == SQLITE_DONE;
        sqlite3_reset(delDesc);
        if (ok && delAux1) {
            sqlite3_bind_int64(delAux1, 1, id);
            ok = sqlite3_step(delAux1) == SQLITE_DONE;
            sqlite3_reset(delAux1);
        }
        if (ok && delAux2) {
            sqlite3_bind_int64(delAux2, 1, id);
            ok = sqlite3_step(delAux2) == SQLITE_DONE;
            sqlite3_reset(delAux2);
        }
    }
    sqlite3_finalize(delDesc);
    sqlite3_finalize(delAux1);
    sqlite3_finalize(delAux2);
    ok = exec(db, ok ? "COMMIT" : "ROLLBACK") && ok;
    if (ok) g_descNeedsPrune = false;
    return ok;
}

void compactDescriptions(sqlite3* db) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT page_count, freelist_count "
                              "FROM pragma_page_count(), pragma_freelist_count()",
                           -1, &st, nullptr) != SQLITE_OK) return;
    bool compact = false;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const auto pages = sqlite3_column_int64(st, 0);
        const auto free = sqlite3_column_int64(st, 1);
        compact = free >= 16 && free >= pages - free;
    }
    sqlite3_finalize(st);
    if (compact && exec(db, "VACUUM")) logf("DESC 已回收描述缓存的空闲页");
}

template <typename ItemAccessor>
bool writeSchemaV2TempAndReplace(const std::string& targetPath, size_t count, ItemAccessor getItem,
                                 const std::string& stamp, bool keepUnrefreshed = false,
                                 const std::unordered_map<std::string, std::string_view>* precomputedTypes = nullptr,
                                 const uint64_t* expectedMutationEpoch = nullptr,
                                 uint64_t expectedVaultId = 0) {
    const auto started = PerfClock::now();
    const std::string tmp = targetPath + ".tmp";
    removeDiskFile(tmp);

    sqlite3* db = openDescDb(tmp, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) {
        logf("DESC 建库失败：%s", tmp.c_str());
        return false;
    }
    bool ok = exec(db, "PRAGMA page_size=8192") &&
              exec(db, "PRAGMA cache_size=-32768") &&
              exec(db, "PRAGMA temp_store=MEMORY") &&
              exec(db, "PRAGMA locking_mode=EXCLUSIVE") &&
              exec(db, "PRAGMA journal_mode=OFF") &&
              exec(db, "PRAGMA synchronous=OFF") &&
              createSchemaV2Tables(db) &&
              exec(db, "BEGIN");

    sqlite3_stmt* sDesc = nullptr;
    sqlite3_stmt* sStat = nullptr;
    sqlite3_stmt* sDet = nullptr;
    if (ok) {
        ok = sqlite3_prepare_v2(
                 db,
                 "INSERT INTO item_desc(id,hardcore,level_req,rarity_idx,rarity_cls,type_label,"
                 "flags,name,name_lines,bitmap,search_text,content_key) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
                 -1, &sDesc, nullptr) == SQLITE_OK &&
             sqlite3_prepare_v2(db, "INSERT INTO item_stats(id,stats_blob) VALUES(?,?)", -1, &sStat,
                                nullptr) == SQLITE_OK &&
             sqlite3_prepare_v2(db, "INSERT INTO item_detail(id,lines_blob) VALUES(?,?)", -1, &sDet,
                                nullptr) == SQLITE_OK;
    }
    const auto prepared = PerfClock::now();

    std::string searchText;
    searchText.reserve(2048);
    std::vector<uint8_t> statsBlob;
    statsBlob.reserve(2048);
    std::vector<uint8_t> linesBlob;
    linesBlob.reserve(2048);

    size_t written = 0;
    size_t totalLines = 0;
    // 部分刷新时复制旧缓存中的三张表，不按当前世界重新计算其他来源的属性；
    // 若旧缓存缺失或已损坏，优雅降级为从内存装备本体生成干净骨架，绝不因旧坏库拖死重建。
    sqlite3* old = nullptr;
    sqlite3_stmt* prior = nullptr;
    if (ok && keepUnrefreshed) {
        old = openDescDb(targetPath, SQLITE_OPEN_READONLY);
        if (old && sqlite3_prepare_v2(old,
            "SELECT d.id,d.hardcore,d.level_req,d.rarity_idx,d.rarity_cls,d.type_label,d.flags,"
            "d.name,d.name_lines,d.bitmap,d.search_text,s.stats_blob,t.lines_blob FROM item_desc d "
            "JOIN item_stats s ON s.id=d.id JOIN item_detail t ON t.id=d.id WHERE d.id=? AND d.content_key=?",
            -1, &prior, nullptr) != SQLITE_OK) {
            sqlite3_close(old);
            old = nullptr;
            prior = nullptr;
        }
        if (!prior) {
            logf("DESC 旧缓存缺失或已损坏，跳过旧表复用并从内存装备本体重建干净骨架");
        }
    }
    if (ok) {
        for (size_t i = 0; i < count && ok; ++i) {
            const ItemRecord* ptr = getItem(i);
            if (!ptr) continue;
            const ItemRecord& r = *ptr;
            if (!bindDescIdentity(sDesc, 12, r)) { ok = false; break; }
            if (prior && r.lines.empty()) {
                sqlite3_bind_int64(prior, 1, r.id);
                if (!bindDescIdentity(prior, 2, r)) { ok = false; break; }
                const int rc = sqlite3_step(prior);
                if (rc == SQLITE_ROW) {
                    for (int j = 0; j < 11; ++j) sqlite3_bind_value(sDesc, j + 1, sqlite3_column_value(prior, j));
                    sqlite3_bind_int64(sStat, 1, r.id);
                    sqlite3_bind_value(sStat, 2, sqlite3_column_value(prior, 11));
                    sqlite3_bind_int64(sDet, 1, r.id);
                    sqlite3_bind_value(sDet, 2, sqlite3_column_value(prior, 12));
                    for (auto* st : {sDesc, sStat, sDet}) {
                        if (sqlite3_step(st) != SQLITE_DONE) ok = false;
                        sqlite3_reset(st);
                    }
                    sqlite3_reset(prior);
                    ++written;
                    continue;
                }
                sqlite3_reset(prior);
                if (rc != SQLITE_DONE) {
                    // 旧缓存中途读坏：停止复用，当前与后续条目改从内存装备本体重新生成干净骨架
                    sqlite3_finalize(prior);
                    prior = nullptr;
                    if (old) { sqlite3_close(old); old = nullptr; }
                    logf("DESC 旧缓存读取异常 rc=%d，后续改从内存装备本体生成干净骨架", rc);
                }
            }
            const std::string dispName = text::displayName(r);
            const uint32_t rarCls = text::rarityOf(r);
            const int rarIdx = query::rarityIndex(r);
            std::string_view typeSv;
            if (precomputedTypes) {
                const auto tit = precomputedTypes->find(r.baseRecord);
                typeSv = (tit != precomputedTypes->end()) ? tit->second : query::typeLabelOf(r);
            } else {
                typeSv = resolveDescTypeLabel(r);
            }
            const uint32_t flags = descItemFlags(r);
            const uint32_t nameLines = descCountLabelLines(dispName);
            descBuildSearchText(r, dispName, searchText);
            descEncodeStatsBlob(r.lines, statsBlob);
            descEncodeLinesBlob(r.lines, linesBlob);
            totalLines += r.lines.size();

            sqlite3_bind_int64(sDesc, 1, r.id);
            sqlite3_bind_int(sDesc, 2, r.hardcore ? 1 : 0);
            sqlite3_bind_int64(sDesc, 3, r.level);
            sqlite3_bind_int(sDesc, 4, rarIdx);
            sqlite3_bind_int64(sDesc, 5, rarCls);
            sqlite3_bind_text(sDesc, 6, typeSv.data(), static_cast<int>(typeSv.size()), SQLITE_STATIC);
            sqlite3_bind_int64(sDesc, 7, flags);
            sqlite3_bind_text(sDesc, 8, dispName.data(), static_cast<int>(dispName.size()), SQLITE_STATIC);
            sqlite3_bind_int64(sDesc, 9, nameLines);
            sqlite3_bind_text(sDesc, 10, r.bitmapName.data(), static_cast<int>(r.bitmapName.size()), SQLITE_STATIC);
            sqlite3_bind_text(sDesc, 11, searchText.data(), static_cast<int>(searchText.size()), SQLITE_STATIC);
            if (sqlite3_step(sDesc) != SQLITE_DONE) ok = false;
            sqlite3_reset(sDesc);

            if (ok) {
                sqlite3_bind_int64(sStat, 1, r.id);
                sqlite3_bind_blob(sStat, 2, statsBlob.data(), static_cast<int>(statsBlob.size()), SQLITE_STATIC);
                if (sqlite3_step(sStat) != SQLITE_DONE) ok = false;
                sqlite3_reset(sStat);
            }
            if (ok) {
                sqlite3_bind_int64(sDet, 1, r.id);
                sqlite3_bind_blob(sDet, 2, linesBlob.data(), static_cast<int>(linesBlob.size()), SQLITE_STATIC);
                if (sqlite3_step(sDet) != SQLITE_DONE) ok = false;
                sqlite3_reset(sDet);
            }
            ++written;
        }
    }
    sqlite3_finalize(prior);
    if (old) sqlite3_close(old);
    sqlite3_finalize(sDesc);
    sqlite3_finalize(sStat);
    sqlite3_finalize(sDet);
    if (ok && !stamp.empty() && written > 0 && totalLines == 0) {
        logf("DESC 拒绝用无属性文本的描述缓存覆盖旧库");
        ok = false;
    }
    const auto inserted = PerfClock::now();
    if (ok) ok = exec(db, "COMMIT");
    else exec(db, "ROLLBACK");

    const auto indexing = PerfClock::now();
    if (ok) ok = createSchemaV2Indexes(db);
    if (ok) {
        sqlite3_stmt* sm = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(k,v) VALUES(?,?)", -1, &sm, nullptr) == SQLITE_OK) {
            const uint64_t metaVaultId = expectedMutationEpoch ? expectedVaultId : g_vaultId;
            const std::string vaultStr = metaVaultId ? std::to_string(metaVaultId) : std::string();
            const char* kv[4][2] = {{"schema", kDescSchemaVersion},
                                    {"stats_ver", kDescStatsVersion},
                                    {"data_stamp", stamp.c_str()},
                                    {"vault_id", vaultStr.c_str()}};
            for (auto& p : kv) {
                sqlite3_bind_text(sm, 1, p[0], -1, SQLITE_STATIC);
                sqlite3_bind_text(sm, 2, p[1], -1, SQLITE_TRANSIENT);
                if (sqlite3_step(sm) != SQLITE_DONE) ok = false;
                sqlite3_reset(sm);
            }
            sqlite3_finalize(sm);
        } else {
            ok = false;
        }
    }
    sqlite3_close(db);
    const auto closed = PerfClock::now();
    logf("PERF DESC v2重建写入 件数=%zu 行=%zu 建库准备=%.3fms 写行=%.3fms 索引和关闭=%.3fms",
         written, totalLines, perfMs(prepared - started), perfMs(inserted - prepared), perfMs(closed - indexing));

    if (!ok) {
        removeDiskFile(tmp);
        logf("DESC v2 重建失败，保留旧缓存");
        return false;
    }

    const auto replacing = PerfClock::now();
    bool moved = false;
    bool staleRejected = false;
    {
        std::lock_guard<std::mutex> fileLock(g_descFileMu);
        // C02：异步重建期间若已有增量写/删除/换库，拒绝用旧快照覆盖较新的描述库
        if (expectedMutationEpoch &&
            (g_descMutationEpoch != *expectedMutationEpoch || g_descFile != targetPath || g_vaultId != expectedVaultId)) {
            staleRejected = true;
        } else {
            // 替换目标文件期间必须同时持 g_queryExecMu 关闭并阻止并发只读线程重开连接，避免 Windows ERROR_SHARING_VIOLATION
            {
                std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
                if (g_queryDb) sqlite3_interrupt(g_queryDb);
            }
            std::scoped_lock execLock(g_queryExecMu, g_pointExecMu);
            closeReadersLocked();
            const std::wstring wtmp = toWidePath(tmp);
            const std::wstring wdst = toWidePath(targetPath);
            moved = !wtmp.empty() && !wdst.empty() &&
                    MoveFileExW(wtmp.c_str(), wdst.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
            if (moved) {
                ++g_descMutationEpoch;
                g_descNeedsPrune = false;
                g_descIdentityBlocked.store(false);
            }
        }
    }
    if (staleRejected) {
        removeDiskFile(tmp);
        logf("DESC v2 异步重建快照已过期（期间发生增量写入或切库），已丢弃旧临时库以防覆盖新数据");
        return false;
    }
    if (!moved) {
        const DWORD error = GetLastError();
        logf("DESC v2 替换失败 err=%lu 用时=%.3fms", error, perfMs(PerfClock::now() - replacing));
        removeDiskFile(tmp);
        return false;
    }
    logf("DESC v2 已重建：%zu 件，替换=%.3fms", written, perfMs(PerfClock::now() - replacing));
    return true;
}

}  // namespace

// ---------------------------------------------------------------- 对外接口

const std::string& storePath() { return g_storeFile; }
const std::string& walPath() { return g_walFilePath; }
const std::string& descPath() { return g_descFile; }
size_t storeWalRecordCount() { return g_walRecordCount; }
uint32_t storeUnsupportedVersion() { return g_unsupportedVersion; }

bool storeNeedsCheckpoint() {
    return canCheckpointStore() &&
           (g_repairPending || g_walNeedsCheckpoint || g_walRecordCount >= kWalSoftThreshold);
}
bool storeCheckpointIfNeeded() { return storeNeedsCheckpoint() ? checkpointStore(false) : true; }
bool storeCheckpointNow() { return checkpointStore(true); }

std::unordered_map<uint32_t, std::vector<uint8_t>> currentLivePayloadMap() {
    std::unordered_map<uint32_t, std::vector<uint8_t>> m;
    m.reserve((g_mainPayloads.size() + g_walItems.size()) * 2 + 1);
    for (const auto& s : g_mainPayloads.slots) {
        if (!g_walRemoved.count(s.id) && !g_walItems.count(s.id)) {
            const uint8_t* p = g_mainPayloads.dataOf(s);
            m.emplace(s.id, std::vector<uint8_t>(p, p + s.length));
        }
    }
    for (const auto& kv : g_walItems) m[kv.first] = kv.second;
    return m;
}

// S06：切回历史或刷新活跃侧原件前，完整读取并重放当前原件，严格核对与内存活跃库完全一致后才允许归档
bool snapshotLiveRawFilesForBackup(std::vector<uint8_t>& outMain, std::vector<uint8_t>& outWal,
                                   const std::unordered_map<uint32_t, std::vector<uint8_t>>& expectedPayloads) {
    outMain.clear();
    outWal.clear();
    if (g_steamMode) {
        outMain = g_steamBytes;
        outWal = g_walBytes;
    } else {
        bool mainMiss = true, walMiss = true;
        if (!readDiskBytesAllowEmpty(g_storeFile, outMain, mainMiss) || mainMiss || outMain.empty()) {
            logf("STORE 备份当前存档失败：无法完整读取本地主存档");
            return false;
        }
        if (!readDiskBytesAllowEmpty(g_walFilePath, outWal, walMiss)) {
            logf("STORE 备份当前存档失败：无法读取本地改动日志（可能被占用）");
            return false;
        }
        if (!walMiss && outWal.empty()) {
            logf("STORE 备份当前存档失败：本地改动日志为空（0 字节）");
            return false;
        }
        if (g_walRecordCount > 0 && (walMiss || outWal.empty())) {
            logf("STORE 备份当前存档失败：活跃日志含 %zu 条记录但磁盘日志缺失", g_walRecordCount);
            return false;
        }
    }
    std::vector<ItemRecord> checkItems;
    std::unordered_map<uint32_t, std::vector<uint8_t>> checkPayloads;
    uint32_t checkNextId = 1;
    StoreVaultSummary checkSummary{};
    bool checkClean = false;
    if (!reconstructVaultReadOnly(outMain, outWal, true, "备份一致性校验", 0,
                                  checkItems, checkPayloads, checkNextId, checkSummary, checkClean) ||
        !checkClean || checkPayloads != expectedPayloads ||
        checkSummary.walRecordCount != g_walRecordCount || checkNextId != g_nextId) {
        logf("STORE 备份当前存档一致性校验失败（clean=%d items=%zu/%zu wal=%zu/%zu nextId=%u/%u）",
             checkClean ? 1 : 0, checkPayloads.size(), expectedPayloads.size(),
             checkSummary.walRecordCount, g_walRecordCount, checkNextId, g_nextId);
        return false;
    }
    return true;
}

// P0-02：非阻塞 VersionSwitched 提示期间允许正常存取或启动导入；
// 只要活跃库版本/WAL 序号/nextId 发生变化，就在查询报告或执行切换/合并前实时刷新 A 侧与归档原件。
bool syncLiveSideAIfStale() {
    if (!g_conflictState.report.active || g_conflictState.report.blocking ||
        g_conflictState.report.kind != StoreConflictKind::VersionSwitched) {
        return false;
    }
    if (g_generation == g_conflictState.liveGen && g_snapshotId == g_conflictState.liveSnap &&
        g_walSeq == g_conflictState.liveWalSeq && g_nextId == g_conflictState.liveNextId &&
        g_walRecordCount == g_conflictState.liveWalCount) {
        return false;
    }

    auto livePayloads = currentLivePayloadMap();
    std::vector<uint8_t> rawMainA, rawWalA;
    const bool rawOk = snapshotLiveRawFilesForBackup(rawMainA, rawWalA, livePayloads);
    g_conflictState.payloadsA = std::move(livePayloads);
    g_conflictState.itemsA = decodeItemsFromPayloadMap(g_conflictState.payloadsA);
    g_conflictState.nextIdA = g_nextId;
    g_conflictState.sideAClean = rawOk;
    if (rawOk) {
        g_conflictState.rawMainA = std::move(rawMainA);
        g_conflictState.rawWalA = std::move(rawWalA);
    } else {
        g_conflictState.rawMainA.clear();
        g_conflictState.rawWalA.clear();
    }

    StoreVaultSummary& s = g_conflictState.report.sideA;
    const std::string label = s.label;
    s = {};
    s.valid = true;
    s.label = label.empty() ? (g_steamMode ? "存档 A：Steam 当前版本" : "存档 A：当前本地存档") : label;
    s.vaultId = g_vaultId;
    s.generation = g_generation;
    s.snapshotId = g_snapshotId;
    s.nextId = g_nextId;
    s.walRecordCount = g_walRecordCount;
    s.damagedFrames = g_damaged + g_walDamaged;
    s.fileTimeMs = g_steamMode ? std::max(steamFileTimeMs(steam_cloud::kMainFile),
                                          steamFileTimeMs(steam_cloud::kWalFile))
                               : std::max(fileWriteTimeMs(g_storeFile), fileWriteTimeMs(g_walFilePath));
    s.status = buildVaultStatusText(g_generation, g_walRecordCount, s.damagedFrames, true);
    fillVaultSummaryStats(g_conflictState.itemsA, s);

    if (g_conflictState.report.sideB.valid) {
        const uint32_t branchNextIdA =
            g_conflictState.initialNextIdA ? g_conflictState.initialNextIdA : g_conflictState.nextIdA;
        computeVaultDiff(g_conflictState.itemsA, g_conflictState.payloadsA, branchNextIdA,
                         g_conflictState.itemsB, g_conflictState.payloadsB, g_conflictState.nextIdB,
                         g_conflictState.report.diff, g_nextId);
        char msg[256] = {};
        snprintf(msg, sizeof(msg),
                 "当前使用 Steam 交付版本（最新 %zu 件），本机上次镜像（%zu 件）已自动留存到历史备份。如在 Steam 冲突窗口选错，可在此对比或切回。",
                 g_conflictState.report.sideA.totalCount, g_conflictState.report.sideB.totalCount);
        g_conflictState.report.summary = msg;
        if (g_conflictState.report.diff.removedInACount > 0) {
            char hint[192] = {};
            snprintf(hint, sizeof(hint),
                     "提示：本机旧备份中有 %zu 件在当前版本已不存在（可能已在另一台电脑或本次会话取回/删除）。",
                     g_conflictState.report.diff.removedInACount);
            g_conflictState.report.riskHint = hint;
        } else {
            g_conflictState.report.riskHint.clear();
        }
        g_conflictState.report.canMergeUniqueAdds =
            canPublishSideB() && g_conflictState.report.diff.mergeableCount > 0 &&
            g_conflictState.report.sideA.vaultId != 0 &&
            g_conflictState.report.sideA.vaultId == g_conflictState.report.sideB.vaultId;
    }

    g_conflictState.liveGen = g_generation;
    g_conflictState.liveSnap = g_snapshotId;
    g_conflictState.liveWalSeq = g_walSeq;
    g_conflictState.liveNextId = g_nextId;
    g_conflictState.liveWalCount = g_walRecordCount;
    return true;
}

StoreConflictReport storeConflictReport() {
    syncLiveSideAIfStale();
    return g_conflictState.report;
}

void storeDismissVersionNotice() {
    if (g_conflictState.report.active && !g_conflictState.report.blocking) {
        g_conflictState = {};
    }
}

void storeShutdown() {
    {
        std::lock_guard<std::mutex> fileLock(g_descFileMu);
        ++g_descMutationEpoch;
        closeQueryConnLocked();
    }
    closeLocalWalFile();
    closeLocalMainFile();
    if (g_storeLock != INVALID_HANDLE_VALUE) {
        CloseHandle(g_storeLock);
        g_storeLock = INVALID_HANDLE_VALUE;
    }
    g_steamLoaded = false;
    g_steamAvailable = false;
    g_localMainLoaded = false;
    g_walReadError = false;
    g_repairPending = false;
    g_vaultId = 0;
    g_conflictState = {};
    g_pendingReturnInfo = {};
    g_pendingReturnSlotCrc = 0;
    g_returnIntent = 0;
    g_unreadableIntent = false;
    g_crossBranchReturn = false;
}

bool storeResolveConflict(StoreConflictAction action, std::vector<ItemRecord>& outItems) {
    outItems.clear();
    if (!g_conflictState.report.active) return false;
    syncLiveSideAIfStale();

    // 1) 未决取回核对结案（优先级最高：必须先明确装备归属，再解除阻塞）
    if (action == StoreConflictAction::ResolvePendingRemove ||
        action == StoreConflictAction::ResolvePendingKeep) {
        if (!g_pendingReturnInfo.active) return false;
        const uint32_t id = g_pendingReturnInfo.itemId;
        const bool isRemove = (action == StoreConflictAction::ResolvePendingRemove);
        if (g_pendingReturnInfo.cleanupOnly && !isRemove) return false;
        const bool coexistingBlocking =
            g_conflictState.report.kind != StoreConflictKind::PendingReturnUnresolved &&
            (g_walMismatch || g_rescue.active || g_conflictState.cloudMainMissingMirror || !storeWritable());

        if (coexistingBlocking) {
            // P1-06：与阻塞型冲突并存时，暂存核对决定并解锁下方候选存档按钮，
            // 保留磁盘 return.pending 直至所选存档完成受保护发布后再原子落实并清理
            uint32_t targetId = id, targetCrc = g_pendingReturnSlotCrc;
            if (g_conflictState.pendingRescueId) {
                targetId = g_conflictState.pendingRescueId;
                const auto it = g_conflictState.payloadsB.find(targetId);
                if (it == g_conflictState.payloadsB.end()) return false;
                targetCrc = computeFramePayCrc(targetId, it->second);
            }
            g_conflictState.stagedPendingDecision = isRemove ? -1 : 1;
            g_conflictState.stagedPendingItemId = targetId;
            g_conflictState.stagedPendingSlotCrc = targetCrc;
            g_pendingReturnInfo.active = false;
            g_conflictState.report.pendingReturn.active = false;
            g_conflictState.report.pendingReturn.stagedDecision = g_conflictState.stagedPendingDecision;
            outItems = g_conflictState.cloudMainMissingMirror
                           ? g_conflictState.itemsB
                           : decodeItemsFromPayloadMap(currentLivePayloadMap());
            logf("STORE 已登记未决取回核对结果 id=%u（%s），待下方冲突裁决时一并落实",
                 id, isRemove ? "随裁决从盒子移除" : "随裁决保留在盒子中");
            return true;
        }

        if (isRemove && g_pendingReturnInfo.presentInCurrent) {
            if (!storeRemove(id)) {
                logf("STORE 未决取回结案移除失败 id=%u", id);
                return false;
            }
            // WAL 删除已经提交。此后只能清理凭据，重试不得重复删除或改选保留。
            g_pendingReturnInfo.presentInCurrent = false;
            g_pendingReturnInfo.cleanupOnly = true;
        }
        if (!removeDiskFile(g_returnFile)) {
            if (g_pendingReturnInfo.cleanupOnly) {
                outItems = decodeItemsFromPayloadMap(currentLivePayloadMap());
                auto& report = g_conflictState.report;
                report.pendingReturn = g_pendingReturnInfo;
                report.title = "装备已移除，取回凭据尚未清理";
                report.summary = "请解除文件占用后重试清理。已保存的移除操作不会重复执行。";
                report.sideA.walRecordCount = g_walRecordCount;
                fillVaultSummaryStats(outItems, report.sideA);
            }
            logf("STORE 清理未决取回文件失败 id=%u", id);
            return false;
        }
        g_returnIntent = 0;
        g_pendingReturnSlotCrc = 0;
        g_crossBranchReturn = false;
        g_pendingReturnInfo = {};
        g_conflictState.report.pendingReturn = {};
        if (g_conflictState.report.kind == StoreConflictKind::PendingReturnUnresolved) {
            g_conflictState = {};
        }
        outItems = decodeItemsFromPayloadMap(currentLivePayloadMap());
        logf("STORE 已结案未决取回记录 id=%u（方式=%s）", id, isRemove ? "从盒子移除" : "保留在盒子中");
        return true;
    }

    if (g_walReadError) {
        logf("STORE 改动日志此前无法读取，拒绝执行任何覆盖型裁决，请解除文件占用后重启或重读");
        return false;
    }
    if (g_pendingReturnInfo.active || g_unreadableIntent) {
        logf("STORE 存在未核对或无法读取的取回记录 id=%u，请先核对取回归属再处理冲突", g_pendingReturnInfo.itemId);
        return false;
    }

    // P0-03 防御兜底：若磁盘存在未核对的 return.pending 且未登记决定，禁止绕过直接发布
    if (g_conflictState.stagedPendingDecision == 0 && !g_returnFile.empty()) {
        std::vector<uint8_t> retBytes;
        if (!readDiskBytes(g_returnFile, retBytes) || !retBytes.empty()) {
            logf("STORE 检测到磁盘仍存在未核对的 return.pending，拒绝绕过直接裁决");
            return false;
        }
    }

    auto stagedRemovalMatches = [&](uint32_t id, const std::vector<uint8_t>& payload) {
        return g_conflictState.stagedPendingDecision == -1 &&
               id == g_conflictState.stagedPendingItemId &&
               computeFramePayCrc(id, payload) == g_conflictState.stagedPendingSlotCrc;
    };
    auto applyStagedPendingRemoval = [&](std::unordered_map<uint32_t, std::vector<uint8_t>>& payloads) -> bool {
        const uint32_t pid = g_conflictState.stagedPendingItemId;
        auto it = payloads.find(pid);
        if (it == payloads.end() || !stagedRemovalMatches(pid, it->second)) return false;
        payloads.erase(it);
        logf("STORE 冲突裁决同步移除已交付游戏的未决装备 id=%u", pid);
        return true;
    };

    auto finalizeStagedPendingReturn = [&]() {
        if (g_conflictState.stagedPendingDecision == 0) return;
        if (!removeDiskFile(g_returnFile)) {
            g_unreadableIntent = true;
            logf("STORE 冲突裁决完成，但清理 return.pending 失败 id=%u", g_conflictState.stagedPendingItemId);
        }
        g_returnIntent = 0;
        g_pendingReturnSlotCrc = 0;
        g_crossBranchReturn = false;
        g_pendingReturnInfo = {};
    };

    // 2) 非阻塞版本切换提示：选 A 直接关闭提示（0 写入）
    if (action == StoreConflictAction::AdoptA && !g_conflictState.report.blocking &&
        g_conflictState.report.kind == StoreConflictKind::VersionSwitched) {
        g_conflictState = {};
        outItems = decodeItemsFromPayloadMap(currentLivePayloadMap());
        return true;
    }

    // 3) 阻塞或历史切回前的统一归档（先验证归档成功，绝不覆写唯一原件）
    if (action == StoreConflictAction::AdoptA) {
        if (!g_conflictState.report.canAdoptA) return false;
        if (!g_conflictState.rawMainB.empty() || !g_conflictState.rawWalB.empty()) {
            std::string archId;
            if (!archiveHistorySnapshot("adopt_a_bak_b", "采用存档 A 前自动备份存档 B",
                                        g_conflictState.rawMainB, g_conflictState.rawWalB,
                                        g_conflictState.report.sideB, archId)) {
                logf("STORE 采用存档 A 前归档 B 失败，中止操作");
                return false;
            }
        }
        if (g_conflictState.report.kind == StoreConflictKind::CloudWalMissing) {
            auto targetA = g_conflictState.payloadsA;
            const bool removedPending = applyStagedPendingRemoval(targetA);
            if (removedPending) {
                const uint32_t nextId = std::max(g_nextId, g_conflictState.nextIdA);
                if (!publishResolvedInventory(targetA, g_vaultId, g_generation + 1, nextId, false))
                    return false;
            } else {
                if (!resetWalToEmpty()) return false;
                if (g_steamMode) backupSteamSnapshot();
                g_walMismatch = false;
                g_walNeedsCheckpoint = false;
                g_walConflict = {};
                g_layoutVerified = true;
            }
            finalizeStagedPendingReturn();
            g_conflictState = {};
            outItems = decodeItemsFromPayloadMap(currentLivePayloadMap());
            return true;
        }
        if (g_conflictState.report.kind == StoreConflictKind::DamagedRescue || g_rescue.active) {
            if (!g_rescue.rawMain.empty() || !g_rescue.rawWal.empty()) {
                std::string archId;
                if (!archiveHistorySnapshot("rescue_src", "损坏抢救原件归档",
                                       g_rescue.rawMain, g_rescue.rawWal,
                                       g_conflictState.report.sideA, archId)) {
                    logf("STORE 现场归档失败，保留原主档和日志");
                    return false;
                }
            }
            auto targetA = g_conflictState.payloadsA;
            const bool removedPending = applyStagedPendingRemoval(targetA);
            const uint32_t nextId = std::max(g_nextId, g_conflictState.nextIdA);
            if (!publishResolvedInventory(targetA, g_vaultId, g_generation + 1, nextId,
                                          !g_rescue.sourceIsV1 && !removedPending))
                return false;
            finalizeStagedPendingReturn();
            g_conflictState = {};
            outItems = decodeItemsFromPayloadMap(currentLivePayloadMap());
            return true;
        }
        if (g_conflictState.report.kind == StoreConflictKind::WalNewerThanMain) {
            // WAL 代数更新但用户明确要按当前旧主档 A 继续：推进新代数覆盖旧 WAL
            if (!g_conflictState.rawWalA.empty()) {
                std::string archId;
                if (!archiveHistorySnapshot("wal_newer_src", "旧主档配新日志现场归档",
                                       g_conflictState.rawMainA, g_conflictState.rawWalA,
                                       g_conflictState.report.sideA, archId)) {
                    logf("STORE 现场归档失败，保留原主档和日志");
                    return false;
                }
            }
            uint64_t walGen = g_generation;
            if (g_conflictState.rawWalA.size() >= kWalHeaderSize) {
                WalHeaderV2 wh{};
                memcpy(&wh, g_conflictState.rawWalA.data(), sizeof(wh));
                if (validWalHeaderV2(wh)) walGen = std::max(walGen, wh.baseGeneration);
            }
            auto targetA = g_conflictState.payloadsA;
            applyStagedPendingRemoval(targetA);
            const uint32_t nextId = std::max({g_nextId, g_conflictState.nextIdA, g_conflictState.nextIdB});
            if (!publishResolvedInventory(targetA, g_vaultId, walGen + 1, nextId, false))
                return false;
            finalizeStagedPendingReturn();
            g_conflictState = {};
            outItems = decodeItemsFromPayloadMap(currentLivePayloadMap());
            return true;
        }
        // 其余 WalMismatch：保留主档 A 并重置空 WAL
        if (!g_conflictState.rawWalA.empty()) {
            std::string archId;
            if (!archiveHistorySnapshot("wal_mismatch_src", "冲突日志现场归档",
                                   g_conflictState.rawMainA, g_conflictState.rawWalA,
                                   g_conflictState.report.sideA, archId)) {
                logf("STORE 现场归档失败，保留原主档和日志");
                return false;
            }
        }
        auto targetA = g_conflictState.payloadsA;
        const bool removedPending = applyStagedPendingRemoval(targetA);
        if (g_walConflict.sourceIsV1 || removedPending) {
            if (!publishResolvedInventory(targetA, g_vaultId, g_generation + 1,
                                          std::max(g_nextId, g_conflictState.nextIdA), false))
                return false;
        } else {
            if (!resetWalToEmpty()) return false;
            if (g_steamMode) backupSteamSnapshot();
            g_walMismatch = false;
            g_walNeedsCheckpoint = false;
            g_walConflict = {};
            g_blockReason.clear();
            if (g_damaged == 0 && !g_rescue.active) g_layoutVerified = true;
        }
        finalizeStagedPendingReturn();
        g_conflictState = {};
        outItems = decodeItemsFromPayloadMap(currentLivePayloadMap());
        return true;
    }

    if (action == StoreConflictAction::AdoptB) {
        if (!g_conflictState.report.canAdoptB || !canPublishSideB()) return false;
        // S06：若当前处于非阻塞在用状态切回 B，必须先核验当前 A 原件可读且与在用库存一致，防止生成少件备份
        if (!g_conflictState.report.blocking &&
            !snapshotLiveRawFilesForBackup(g_conflictState.rawMainA, g_conflictState.rawWalA,
                                           g_conflictState.payloadsA)) {
            logf("STORE 切回存档 B 前未能完整读取当前存档 A 原件，中止切换以保护当前数据");
            return false;
        }
        if (!g_conflictState.rawMainA.empty() || !g_conflictState.rawWalA.empty()) {
            std::string archId;
            if (!archiveHistorySnapshot("adopt_b_bak_a", "切回存档 B 前自动备份当前存档 A",
                                        g_conflictState.rawMainA, g_conflictState.rawWalA,
                                        g_conflictState.report.sideA, archId)) {
                logf("STORE 切回存档 B 前归档 A 失败，中止操作");
                return false;
            }
        }
        auto targetB = g_conflictState.payloadsB;
        applyStagedPendingRemoval(targetB);
        const uint64_t targetVaultId = g_conflictState.report.sideB.vaultId
                                           ? g_conflictState.report.sideB.vaultId
                                           : g_vaultId;
        const uint64_t targetGen = std::max({g_generation, g_conflictState.report.sideA.generation,
                                             g_conflictState.report.sideB.generation}) + 1;
        const uint32_t targetNextId = std::max({g_nextId, g_conflictState.nextIdA, g_conflictState.nextIdB});
        if (!publishResolvedInventory(targetB, targetVaultId, targetGen, targetNextId, false))
            return false;
        finalizeStagedPendingReturn();
        g_conflictState = {};
        outItems = decodeItemsFromPayloadMap(currentLivePayloadMap());
        return true;
    }

    if (action == StoreConflictAction::MergeUniqueAdds) {
        if (!g_conflictState.report.canMergeUniqueAdds || !canPublishSideB()) return false;
        if (!g_conflictState.report.blocking &&
            !snapshotLiveRawFilesForBackup(g_conflictState.rawMainA, g_conflictState.rawWalA,
                                           g_conflictState.payloadsA)) {
            logf("STORE 合并前未能完整读取当前存档 A 原件，中止合并以保护当前数据");
            return false;
        }
        if (!g_conflictState.rawMainA.empty() || !g_conflictState.rawWalA.empty()) {
            std::string archIdA;
            if (!archiveHistorySnapshot("merge_bak_a", "合并前自动备份存档 A",
                                        g_conflictState.rawMainA, g_conflictState.rawWalA,
                                        g_conflictState.report.sideA, archIdA))
                return false;
        }
        if (g_conflictState.report.historyArchiveId.empty() &&
            (!g_conflictState.rawMainB.empty() || !g_conflictState.rawWalB.empty())) {
            std::string archIdB;
            if (!archiveHistorySnapshot("merge_bak_b", "合并前自动备份存档 B",
                                        g_conflictState.rawMainB, g_conflictState.rawWalB,
                                        g_conflictState.report.sideB, archIdB))
                return false;
        }

        auto merged = g_conflictState.payloadsA;
        const uint32_t branchNextIdA =
            g_conflictState.initialNextIdA ? g_conflictState.initialNextIdA : g_conflictState.nextIdA;
        uint32_t nextId = std::max({g_nextId, g_conflictState.nextIdA, g_conflictState.nextIdB});
        StoreDiffSummary plan;
        std::vector<uint32_t> ids;
        computeVaultDiff(g_conflictState.itemsA, g_conflictState.payloadsA, branchNextIdA,
                         g_conflictState.itemsB, g_conflictState.payloadsB, g_conflictState.nextIdB,
                         plan, nextId, &ids);
        if (ids.empty() || ids.size() != g_conflictState.report.diff.mergeableCount) return false;
        // 凭据校验包含原编号。必须分别在 A、B 原编号空间核对，换号后已不能识别。
        applyStagedPendingRemoval(merged);
        size_t addedCount = 0;
        for (uint32_t id : ids) {
            const auto& payload = g_conflictState.payloadsB.at(id);
            if (stagedRemovalMatches(id, payload)) continue;
            merged.emplace(nextId++, payload);
            ++addedCount;
        }
        const uint64_t targetVaultId = g_vaultId ? g_vaultId : g_conflictState.report.sideB.vaultId;
        const uint64_t targetGen = std::max({g_generation, g_conflictState.report.sideA.generation,
                                             g_conflictState.report.sideB.generation}) + 1;
        if (!publishResolvedInventory(merged, targetVaultId, targetGen, nextId, false)) return false;
        finalizeStagedPendingReturn();
        logf("STORE 冲突合并完成：以存档 A 为基线并入存档 B 独有新增 %zu 件（总计 %zu 件）",
             addedCount, merged.size());
        g_conflictState = {};
        outItems = decodeItemsFromPayloadMap(currentLivePayloadMap());
        return true;
    }

    return false;
}

std::vector<StoreHistoryEntry> storeListHistory() {
    std::vector<StoreHistoryEntry> list;
    const std::string root = historyRootDir();
    if (root.empty()) return list;
    const std::wstring wpat = toWidePath(root + "\\*");
    if (wpat.empty()) return list;
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return list;
    std::vector<std::string> names;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        const std::string name = wideToUtf8(fd.cFileName);
        if (isSafeHistoryId(name)) names.emplace_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(names.begin(), names.end(), std::greater<std::string>());
    for (const auto& id : names) {
        const std::string dir = root + "\\" + id;
        StoreHistoryEntry entry;
        entry.id = id;
        if (!parseHistoryMetaFile(dir + "\\meta.txt", entry)) {
            std::vector<uint8_t> mRaw, wRaw;
            bool mMiss = true, wMiss = true;
            readDiskBytesAllowEmpty(dir + "\\items.gsv", mRaw, mMiss);
            readDiskBytesAllowEmpty(dir + "\\items.wal", wRaw, wMiss);
            if (mRaw.empty()) continue;
            std::vector<ItemRecord> tmpItems;
            std::unordered_map<uint32_t, std::vector<uint8_t>> tmpPayloads;
            uint32_t tmpNext = 1;
            bool tmpClean = false;
            const uint64_t ftime = std::max(fileWriteTimeMs(dir + "\\items.gsv"),
                                            fileWriteTimeMs(dir + "\\items.wal"));
            if (!reconstructVaultReadOnly(mRaw, wRaw, true, "历史备份", ftime,
                                          tmpItems, tmpPayloads, tmpNext, entry.summary, tmpClean))
                continue;
            entry.archivedTimeMs = ftime;
            entry.reason = "历史备份";
        }
        list.push_back(std::move(entry));
    }
    return list;
}

static bool buildHistoryCompare(const std::string& historyId, StoreConflictReport& outReport,
                                UnifiedConflictState* validated) {
    outReport = {};
    if (!isSafeHistoryId(historyId)) return false;
    const std::string dir = historyRootDir() + "\\" + historyId;
    std::vector<uint8_t> rawMainB, rawWalB;
    bool mMiss = true, wMiss = true;
    if (!readDiskBytesAllowEmpty(dir + "\\items.gsv", rawMainB, mMiss) || mMiss || rawMainB.empty())
        return false;
    const bool walReadOk = readDiskBytesAllowEmpty(dir + "\\items.wal", rawWalB, wMiss);

    StoreHistoryEntry metaEntry;
    metaEntry.id = historyId;
    HistoryCheck check;
    const bool hasMeta = parseHistoryMetaFile(dir + "\\meta.txt", metaEntry, &check);

    std::vector<ItemRecord> itemsB;
    std::unordered_map<uint32_t, std::vector<uint8_t>> payloadsB;
    uint32_t nextIdB = 1;
    bool cleanB = false;
    const uint64_t ftimeB = hasMeta && metaEntry.summary.fileTimeMs
                                ? metaEntry.summary.fileTimeMs
                                : std::max(fileWriteTimeMs(dir + "\\items.gsv"),
                                           fileWriteTimeMs(dir + "\\items.wal"));
    const std::string labelB = std::string("存档 B：历史备份（") +
                               (hasMeta && !metaEntry.reason.empty() ? metaEntry.reason : historyId) + "）";
    if (!reconstructVaultReadOnly(rawMainB, walReadOk ? rawWalB : std::vector<uint8_t>{}, true, labelB, ftimeB,
                                  itemsB, payloadsB, nextIdB, outReport.sideB, cleanB))
        return false;
    // 新归档核对完整文件，且无论新旧归档均核对元数据声明的 wal_count 与 total 与实测重放结果一致（S06）
    const bool metaCountsOk =
        check.walCount == std::to_string(outReport.sideB.walRecordCount) &&
        metaEntry.summary.totalCount == outReport.sideB.totalCount;
    const bool filesOk = hasMeta && !check.walCount.empty() && metaCountsOk &&
                         (check.files.empty() ||
                          (wMiss == rawWalB.empty() && check.files == historyFileCheck(rawMainB, rawWalB)));
    if (!walReadOk || !filesOk) {
        cleanB = false;
        outReport.sideB.damagedFrames += 1;
        outReport.sideB.status = "归档文件与元数据缺失或不符，无法完整恢复";
    } else if (!cleanB && outReport.sideB.damagedFrames > 0) {
        outReport.sideB.status = "历史日志截断或损坏，无法完整恢复";
    }

    auto payloadsA = currentLivePayloadMap();
    auto itemsA = decodeItemsFromPayloadMap(payloadsA);
    outReport.sideA.valid = true;
    outReport.sideA.label = g_steamMode ? "存档 A：当前 Steam 存档" : "存档 A：当前本地存档";
    outReport.sideA.vaultId = g_vaultId;
    outReport.sideA.generation = g_generation;
    outReport.sideA.snapshotId = g_snapshotId;
    outReport.sideA.nextId = g_nextId;
    outReport.sideA.walRecordCount = g_walRecordCount;
    outReport.sideA.damagedFrames = g_damaged + g_walDamaged;
    outReport.sideA.fileTimeMs = g_steamMode
                                     ? std::max(steamFileTimeMs(steam_cloud::kMainFile),
                                                steamFileTimeMs(steam_cloud::kWalFile))
                                     : std::max(fileWriteTimeMs(g_storeFile), fileWriteTimeMs(g_walFilePath));
    outReport.sideA.status = buildVaultStatusText(g_generation, g_walRecordCount, outReport.sideA.damagedFrames, true);
    fillVaultSummaryStats(itemsA, outReport.sideA);

    computeVaultDiff(itemsA, payloadsA, g_nextId, itemsB, payloadsB, nextIdB, outReport.diff);
    outReport.active = true;
    outReport.blocking = false;
    outReport.kind = StoreConflictKind::VersionSwitched;
    outReport.historyArchiveId = historyId;
    outReport.title = "历史备份对比与恢复";
    outReport.summary = "当前正在只读对比活跃存档与历史备份。恢复前会自动将当前存档另存一份到历史目录，可随时反悔。";
    if (!cleanB || !walReadOk) {
        outReport.riskHint = "警告：该历史备份的文件不完整、元数据校验失败或日志与主档不匹配，缺少的变更无法还原；已禁用常规恢复入口以防静默丢件。";
    } else if (outReport.diff.removedInACount > 0) {
        char hint[192] = {};
        snprintf(hint, sizeof(hint),
                 "提示：该历史备份中有 %zu 件在当前存档已不存在（可能之后已取回或删除）。",
                 outReport.diff.removedInACount);
        outReport.riskHint = hint;
    }
    outReport.canWaitForSync = false;
    outReport.canAdoptA = true;
    outReport.canAdoptB = outReport.sideB.valid && cleanB && walReadOk && storeWritable();
    outReport.canMergeUniqueAdds = storeWritable() && outReport.sideB.valid && cleanB && walReadOk &&
                                   outReport.diff.mergeableCount > 0 &&
                                   (g_vaultId == 0 || g_vaultId == outReport.sideB.vaultId);
    if (validated) {
        // 发布复用本次校验过的字节与重放结果，避免校验和执行分别读取不同文件。
        validated->rawMainB = std::move(rawMainB);
        validated->rawWalB = std::move(rawWalB);
        validated->itemsB = std::move(itemsB);
        validated->payloadsB = std::move(payloadsB);
        validated->nextIdB = nextIdB;
        validated->sideBClean = cleanB;
        validated->itemsA = std::move(itemsA);
        validated->payloadsA = std::move(payloadsA);
    }
    return true;
}

bool storeBuildHistoryCompare(const std::string& historyId, StoreConflictReport& outReport) {
    return buildHistoryCompare(historyId, outReport, nullptr);
}

bool storeApplyHistoryAction(const std::string& historyId, StoreConflictAction action,
                             std::vector<ItemRecord>& outItems) {
    outItems.clear();
    if (!storeWritable() || g_pendingReturnInfo.active) return false;
    if (action == StoreConflictAction::AdoptA) {
        outItems = decodeItemsFromPayloadMap(currentLivePayloadMap());
        return true;
    }
    if (action != StoreConflictAction::AdoptB && action != StoreConflictAction::MergeUniqueAdds)
        return false;
    // 临时构造一次完整的冲突上下文，复用 storeResolveConflict 的归档与发布逻辑
    UnifiedConflictState saved = std::move(g_conflictState);
    g_conflictState = {};
    if (!buildHistoryCompare(historyId, g_conflictState.report, &g_conflictState) ||
        !g_conflictState.sideBClean) {
        g_conflictState = std::move(saved);
        return false;
    }
    g_conflictState.nextIdA = g_nextId;
    g_conflictState.initialNextIdA = g_nextId;
    g_conflictState.liveGen = g_generation;
    g_conflictState.liveSnap = g_snapshotId;
    g_conflictState.liveWalSeq = g_walSeq;
    g_conflictState.liveNextId = g_nextId;
    g_conflictState.liveWalCount = g_walRecordCount;
    if (!snapshotLiveRawFilesForBackup(g_conflictState.rawMainA, g_conflictState.rawWalA,
                                       g_conflictState.payloadsA)) {
        g_conflictState = std::move(saved);
        return false;
    }

    const bool ok = storeResolveConflict(action, outItems);
    if (!ok && !g_walMismatch) g_conflictState = std::move(saved);
    return ok;
}

LegacyGuardInfo storeLegacyGuardInfo() {
    LegacyGuardInfo info;
    info.active = g_legacyGuard.active;
    info.kind = g_legacyGuard.kind;
    info.addedCount = g_legacyGuard.addedCount;
    info.missingCount = g_legacyGuard.missingCount;
    info.backupPath = g_legacyGuard.backupPath;
    return info;
}

const char* storeBlockReason() {
    return g_blockReason.empty() ? nullptr : g_blockReason.c_str();
}

bool storeRelockLegacyTombstone() {
    if (!g_steamMode || !g_steamLoaded || g_steamReadOnly || !steam_cloud::enabled() || g_vaultId == 0)
        return false;
    if (!g_legacyGuard.active) return true;

    // 写回前必须重新读取旧云键，确保与用户刚核对的版本完全一致（防止并发/新同步竞态）
    std::vector<uint8_t> currentLegacy;
    if (!steam_cloud::readFile(steam_cloud::kLegacyMainFile, currentLegacy)) {
        logf("STEAM 重锁旧云键前复读失败，中止写回");
        return false;
    }
    const Hash128 curHash = currentLegacy.empty() ? Hash128{} : computeStrongHash128(currentLegacy);
    if (currentLegacy.size() != g_legacyGuard.observedSize ||
        curHash.h1 != g_legacyGuard.observedHash1 ||
        curHash.h2 != g_legacyGuard.observedHash2) {
        // 期间旧云键再次变化：保全新版本并刷新冲突状态，要求重新核对
        logf("STEAM 重锁旧云键前复读发现内容已再次变化（原=%zu 字节，现=%zu 字节），中止写回并重新保全",
             g_legacyGuard.observedSize, currentLegacy.size());
        inspectAndHandleLegacyCloudKey();
        return false;
    }

    // 若旧云键非空，先确保本次版本已被严格归档并可读回
    if (!currentLegacy.empty()) {
        std::string verifiedPath;
        if (!archiveOriginalBytes(g_storeDir, "gdia_items", ".conflict", currentLegacy, &verifiedPath)) {
            logf("STEAM 重锁前校验/归档旧云键副本失败，中止写回");
            return false;
        }
        g_legacyGuard.backupPath = verifiedPath;
    }

    const uint64_t srcH = g_hasCloudMigrationMeta ? g_cloudMigrationMeta.sourceMainHash
                          : (g_hasLocalReceipt ? g_localReceipt.sourceMainHash : 0ULL);
    const uint64_t srcWH = g_hasCloudMigrationMeta ? g_cloudMigrationMeta.sourceWalHash
                           : (g_hasLocalReceipt ? g_localReceipt.sourceWalHash : 0ULL);
    const uint64_t srcSz = g_hasCloudMigrationMeta ? g_cloudMigrationMeta.sourceMainSize
                           : (g_hasLocalReceipt ? g_localReceipt.sourceMainSize : 0ULL);
    const auto tomb = makeGdibTombstone(g_steamAccount, g_vaultId, srcH, srcWH, srcSz);
    if (!steam_cloud::writeFile(steam_cloud::kLegacyMainFile, tomb)) {
        logf("STEAM 写回旧云键 GDIBTOMB 墓碑失败");
        return false;
    }
    std::vector<uint8_t> rb;
    if (!steam_cloud::readFile(steam_cloud::kLegacyMainFile, rb) || rb != tomb) {
        logf("STEAM 写回旧云键 GDIBTOMB 墓碑回读校验失败");
        return false;
    }
    g_legacyGuard = {};
    if (g_hasLocalReceipt && g_localReceipt.targetVaultId == g_vaultId) {
        g_localReceipt.stage = kMigStageCompleted;
        writeLocalReceipt(g_storeDir, g_localReceipt);
    }
    logf("STEAM 已确认并重新锁定旧云键 gdia/items.gsv（128 B GDIBTOMB 墓碑）");
    return true;
}

std::string prepareStore(const std::string& root, GameCloudState gameCloudState,
                         const std::string& legacyRoot) {
    closeLocalMainFile();
    closeLocalWalFile();
    if (g_storeLock != INVALID_HANDLE_VALUE) CloseHandle(g_storeLock);
    g_storeLock = INVALID_HANDLE_VALUE;
    g_root = root;
    g_importMode = gameCloudState;
    g_steamAccount = 0;
    g_checkImport = true;
    g_importMessage.clear();
    g_legacyRoot = legacyRoot;
    g_storeDir = root;
    g_legacyStoreDir = legacyRoot;
    g_storeModeUnknown = false;
    g_blockReason.clear();
    g_steamMode = false;
    g_steamAvailable = false;
    g_steamLoaded = false;
    g_steamMainCommitted = false;
    g_steamReadOnly = false;
    g_walMismatch = false;
    g_walReadError = false;
    g_localMainLoaded = false;
    g_repairPending = false;
    g_unsupportedVersion = 0;
    g_steamBytes.clear();
    g_walBytes.clear();
    g_steamDiskBackup.clear();
    g_walDiskBackup.clear();
    g_steamDiskBackupReadable = false;
    g_walDiskBackupReadable = false;
    g_steamBackupSynced = false;
    g_walBackupSynced = false;
    g_walFileInitialized = false;
    g_steamMigratedLegacy = false;
    g_needFirstCommitTombstone = false;
    g_hasCloudMigrationMeta = false;
    g_cloudMigrationMeta = {};
    g_hasLocalReceipt = false;
    g_localReceipt = {};
    g_hasPendingLegacyMigration = false;
    g_pendingLegacyMain.clear();
    g_pendingLegacyWal.clear();
    g_pendingLegacyWalPresent = false;
    g_pendingLegacyWalReadOk = true;
    g_pendingLegacyFromLocal = false;
    g_pendingLegacySourceDir.clear();
    g_legacyGuard = {};
    g_vaultId = 0;
    g_generation = 0;
    g_snapshotId = 0;
    g_contentHash = 0;
    g_mainItemCount = 0;
    g_mainBaseNextId = 1;
    g_pendingTargetGen = 0;
    g_pendingTargetHash = 0;
    g_pendingTargetSnap = 0;
    g_mainPayloads.clear();
    g_walSeq = 0;
    g_walRecordCount = 0;
    g_walDamaged = 0;
    g_walNeedsCheckpoint = false;
    g_walItems.clear();
    g_walRemoved.clear();
    g_walConflict = {};
    g_rescue = {};
    g_conflictState = {};
    g_pendingReturnInfo = {};
    g_crossBranchReturn = false;
    g_returnIntent = 0;
    g_unreadableIntent = false;

    if (gameCloudState == GameCloudState::Unknown) {
        g_storeModeUnknown = true;
        g_blockReason = "无法读取游戏云存档开关接口，已暂停装备操作以防误切存储模式";
        logf("STEAM %s", g_blockReason.c_str());
        return root;
    }

    if (gameCloudState == GameCloudState::Disabled) {
        logf("STEAM 装备库模式：本地（游戏内云存档已关闭）");
        return root;
    }

    const auto status = steam_cloud::connect(g_steamAccount);
    if (status == steam_cloud::Status::Unavailable) {
        g_steamMode = true;
        g_blockReason = "Steam 会话或云接口不可用，本次暂停装备操作";
        logf("STEAM 会话或接口不可用，本次暂停装备操作");
        return root;
    }

    const std::string steamDir = root + "\\steam";
    const std::string dir = steamDir + "\\" + std::to_string(g_steamAccount);
    const std::string legacyAccDir =
        (!legacyRoot.empty() && legacyRoot != root)
            ? (legacyRoot + "\\steam\\" + std::to_string(g_steamAccount))
            : std::string();
    if (status == steam_cloud::Status::Disabled) {
        const std::wstring wgdib = toWidePath(dir + "\\items.gsv");
        const auto gdibAttrs = wgdib.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wgdib.c_str());
        const bool hasGdibMirror = !(gdibAttrs == INVALID_FILE_ATTRIBUTES && missingFile(GetLastError()));
        bool hasLegacyMirror = false;
        if (!legacyAccDir.empty()) {
            const std::wstring wold = toWidePath(legacyAccDir + "\\items.gsv");
            const auto oldAttrs = wold.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wold.c_str());
            hasLegacyMirror = !(oldAttrs == INVALID_FILE_ATTRIBUTES && missingFile(GetLastError()));
        }
        if (!hasGdibMirror && !hasLegacyMirror) {
            logf("STEAM 装备库模式：本地（Steam Cloud 开关关闭且无本机云库记录）");
            return root;
        }
        g_steamReadOnly = true;
    }
    g_steamMode = true;
    g_storeDir = dir;
    g_legacyStoreDir = legacyAccDir;
    const std::wstring wsteamDir = toWidePath(steamDir);
    const std::wstring wdir = toWidePath(dir);
    if (!wsteamDir.empty()) CreateDirectoryW(wsteamDir.c_str(), nullptr);
    if (!wdir.empty()) CreateDirectoryW(wdir.c_str(), nullptr);
    const std::wstring wlock = toWidePath(dir + "\\library.lock");
    g_storeLock = wlock.empty()
                      ? INVALID_HANDLE_VALUE
                      : CreateFileW(wlock.c_str(), GENERIC_READ | GENERIC_WRITE,
                                    0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    g_steamAvailable = g_storeLock != INVALID_HANDLE_VALUE;
    if (!g_steamAvailable) {
        g_blockReason = "无法锁定 Steam 装备库（可能已有另一实例运行）";
        logf("STEAM 无法锁定装备库（err=%lu），本次暂停装备操作", GetLastError());
    } else {
        logf("STEAM 装备库模式：云端%s（AppID=219990，文件=gdib/items.gsv）",
             g_steamReadOnly ? "只读，Steam Cloud 开关关闭" : "");
    }
    return dir;
}

bool storeUsesSteam() { return g_steamMode; }

uint64_t storeVaultId() { return g_vaultId; }

bool storeWritable() {
    return canCheckpointStore() && !g_repairPending;
}

bool storeBeginReturn(uint32_t id) {
    if (!storeWritable()) return false;
    if (g_steamMode && !steam_cloud::enabled()) {
        logf("STEAM Cloud 已关闭，装备留在库里 id=%u", id);
        return false;
    }
    ReturnIntentV2 intent{};
    memcpy(intent.magic, kReturnIntentV2Magic, 8);
    intent.version = kReturnIntentV2Version;
    intent.id = id;
    if (!livePayCrc(id, intent.slotCrc)) {
        logf("STORE 写取回记录失败（找不到装备）id=%u，装备留在库里", id);
        return false;
    }
    ItemRecord live{};
    if (liveDecodeItem(id, live)) {
        intent.flags = live.hardcore ? 1u : 0u;
        snprintf(intent.baseRecord, sizeof(intent.baseRecord), "%s", live.baseRecord.c_str());
    }
    intent.vaultId = g_vaultId;
    intent.generation = g_generation;
    intent.snapshotId = g_snapshotId;
    intent.timeMs = currentWallTimeMs();
    intent.crc32 = 0;
    intent.crc32 = crc32(reinterpret_cast<const uint8_t*>(&intent), sizeof(intent));
    if (!writeDiskBytes(g_returnFile, &intent, sizeof(intent))) {
        logf("STORE 写取回记录失败 id=%u，装备留在库里", id);
        return false;
    }
    g_returnIntent = id;
    return true;
}

void storeFinishReturn() {
    if (!g_returnIntent) return;
    if (removeDiskFile(g_returnFile)) {
        g_returnIntent = 0;
        if (liveIsEmpty() && g_walRecordCount > 0)
            checkpointStore(true);
        else if (g_walRecordCount >= kWalHardThreshold)
            checkpointStore(true);
    } else {
        logf("STORE 清理取回记录失败 id=%u，本次暂停装备操作", g_returnIntent);
    }
}

uint32_t storeInterruptedReturn() { return g_returnIntent; }

bool storeInit(const std::string& dir) {
    const auto started = PerfClock::now();
    descCloseQueryConn();
    closeLocalMainFile();
    closeLocalWalFile();
    g_storeDir = dir;
    g_storeFile = dir + "\\items.gsv";
    g_walFilePath = dir + "\\items.wal";
    {
        std::scoped_lock lock(g_descFileMu, g_queryExecMu, g_pointExecMu);
        ++g_descMutationEpoch;
        closeReadersLocked();
        g_descFile = dir + "\\items.desc.db";
        g_descIdentityBlocked.store(false);
    }
    g_returnFile = dir + "\\return.pending";
    g_nextId = 1;
    g_mainBaseNextId = 1;
    g_layoutVerified = false;
    g_walMismatch = false;
    g_walReadError = false;
    g_localMainLoaded = false;
    g_repairPending = false;
    g_unsupportedVersion = 0;
    g_walFileInitialized = false;
    g_walNeedsCheckpoint = false;
    g_rescue = {};
    g_walConflict = {};
    g_conflictState = {};
    g_pendingReturnInfo = {};
    g_crossBranchReturn = false;
    g_descNeedsPrune = true;

    if (g_storeModeUnknown) return false;
    if (g_steamMode) {
        const bool ok = g_steamAvailable && openSteamStore(dir);
        char extra[160] = {};
        snprintf(extra, sizeof(extra), "mode=Steam ok=%d steamBytes=%zu walBytes=%zu",
                 ok ? 1 : 0, g_steamBytes.size(), g_walBytes.size());
        logPerfMem("store.init", perfMs(PerfClock::now() - started), extra);
        return ok;
    }

    const std::wstring wlock = toWidePath(dir + "\\library.lock");
    g_storeLock = wlock.empty()
                      ? INVALID_HANDLE_VALUE
                      : CreateFileW(wlock.c_str(), GENERIC_READ | GENERIC_WRITE,
                                    0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_storeLock == INVALID_HANDLE_VALUE) {
        g_blockReason = "无法锁定本地装备库（可能已有另一实例运行）";
        logf("STORE 无法锁定 %s（err=%lu），本次只用内存", g_storeFile.c_str(), GetLastError());
        return false;
    }

    // 先只读探查既有文件（绝不先覆盖，确保 v3+ 高版本文件完好保护）
    std::vector<uint8_t> existingMain, existingWal;
    bool mainMissing = false, walMissing = false;
    if (!readDiskBytesAllowEmpty(g_storeFile, existingMain, mainMissing)) {
        g_blockReason = "无法读取本地装备库，请检查存档是否可用";
        logf("STORE 无法读取 %s（err=%lu），本次只用内存", g_storeFile.c_str(), GetLastError());
        CloseHandle(g_storeLock);
        g_storeLock = INVALID_HANDLE_VALUE;
        return false;
    }
    const bool walReadOk = readDiskBytesAllowEmpty(g_walFilePath, existingWal, walMissing);
    if (walReadOk) {
        if (const uint32_t ver = detectUnsupportedWalVersion(existingWal)) {
            g_unsupportedVersion = ver;
            logf("STORE 检测到更新版本的 WAL 日志（v%u > v%u），已暂停操作，请升级 GDIB 工具", ver, kWalV2Version);
            return false;
        }
    }
    if (!mainMissing) {
        if (const uint32_t ver = detectUnsupportedMainVersion(existingMain)) {
            g_unsupportedVersion = ver;
            logf("STORE 检测到更新版本的主存档（v%u > v%u），已暂停操作，请升级 GDIB 工具", ver, kGsv2Version);
            return false;
        }
    }

    // 本地 GDIA → GDIB 自动迁移：GDIB 尚无主档与 WAL，但只读旧目录存在存档
    if (mainMissing && walReadOk && walMissing && !g_legacyRoot.empty() && g_legacyRoot != dir) {
        std::vector<uint8_t> legacyMain, legacyWal;
        bool lmMissing = true, lwMissing = true;
        const bool lmReadOk = readDiskBytesAllowEmpty(g_legacyRoot + "\\items.gsv", legacyMain, lmMissing);
        const bool lwReadOk = readDiskBytesAllowEmpty(g_legacyRoot + "\\items.wal", legacyWal, lwMissing);
        if (!lmReadOk) {
            g_blockReason = "无法读取旧版盒子本地存档，已暂停迁移";
            logf("STORE %s", g_blockReason.c_str());
            return false;
        }
        if (!lmMissing || !lwMissing) {
            if (isLegacyLibraryLocked(g_legacyRoot)) {
                g_blockReason = "检测到旧版盒子正在运行并占用旧库，请先退出旧版后再启动盒子";
                logf("STORE %s", g_blockReason.c_str());
                return false;
            }
            g_hasLocalReceipt = readLocalReceipt(dir, g_localReceipt);
            g_hasPendingLegacyMigration = true;
            g_pendingLegacyMain = std::move(legacyMain);
            g_pendingLegacyWal = std::move(legacyWal);
            g_pendingLegacyWalPresent = !lwMissing;
            g_pendingLegacyWalReadOk = lwReadOk;
            g_pendingLegacyFromLocal = true;
            g_pendingLegacySourceDir = g_legacyRoot;
            return true;
        }
    }

    if (mainMissing) {
        if (!walReadOk || !walMissing) {
            g_blockReason = !walReadOk
                                ? "无法读取本地改动日志且缺少主存档，为保护装备已暂停写入"
                                : "本机只找到最近的改动，缺少完整装备库。为保护装备，已暂停写入";
            logf("STORE %s", g_blockReason.c_str());
            return false;
        }
        // 全新空库：直接创建 128 B 的 GSV2 空主档
        g_vaultId = generateRandom64();
        g_generation = 1;
        g_snapshotId = generateRandom64();
        g_contentHash = computeContentHashFromMap({});
        g_mainItemCount = 0;
        const std::vector<uint8_t> emptyGsv2 = buildGsv2Snapshot({}, 1, g_vaultId, g_generation,
                                                                 g_snapshotId, &g_contentHash);
        if (!writeDiskBytes(g_storeFile, emptyGsv2.data(), static_cast<DWORD>(emptyGsv2.size()))) {
            logf("STORE 创建 GSV2 主档失败（err=%lu）", GetLastError());
            CloseHandle(g_storeLock);
            g_storeLock = INVALID_HANDLE_VALUE;
            return false;
        }
        logf("STORE 已创建 GSV2 主档：%s", g_storeFile.c_str());
    }

    g_file = openLocalMainFile(OPEN_EXISTING);
    if (g_file == INVALID_HANDLE_VALUE) {
        logf("STORE 打不开 %s（err=%lu），本次只用内存", g_storeFile.c_str(), GetLastError());
        CloseHandle(g_storeLock);
        g_storeLock = INVALID_HANDLE_VALUE;
        return false;
    }
    return true;
}

static int loadStoreRecords(std::vector<ItemRecord>& out) {
    const auto loadStarted = PerfClock::now();
    out.clear();
    g_mainPayloads.clear();
    g_walItems.clear();
    g_walRemoved.clear();
    g_walConflict = {};
    g_rescue = {};
    g_damaged = 0;
    g_walDamaged = 0;
    g_walRecordCount = 0;
    g_walSeq = 0;
    g_walMismatch = false;
    g_walReadError = false;
    g_localMainLoaded = false;
    g_repairPending = false;
    g_walFileInitialized = false;
    g_walNeedsCheckpoint = false;
    g_layoutVerified = false;
    g_pendingTargetGen = 0;
    g_pendingTargetHash = 0;
    g_pendingTargetSnap = 0;

    if (g_unsupportedVersion != 0) return 0;
    if (g_hasPendingLegacyMigration) {
        return executeLegacyMigration(out);
    }
    if (g_steamMode && !g_steamLoaded) {
        // 若 openSteamStore 已识别出 CloudMainMissing 且本机有备份，保留 g_conflictState 供游戏内恢复，
        // 同时必须检查磁盘上的 return.pending（P0-03），禁止绕过未决取回直接恢复
        if (g_conflictState.cloudMainMissingMirror && !g_conflictState.itemsB.empty()) {
            checkReturnIntentOnCandidateMap(g_conflictState.payloadsB, g_conflictState.report.sideB);
            if (g_pendingReturnInfo.active) {
                g_conflictState.report.pendingReturn = g_pendingReturnInfo;
            }
            if (g_unreadableIntent) {
                g_conflictState.report.canAdoptB = false;
                g_conflictState.report.riskHint = "检测到损坏或无法读取的 return.pending，请先核对共享仓库后再处理。";
            }
            out = g_conflictState.itemsB;
            return static_cast<int>(out.size());
        }
        return 0;
    }
    g_conflictState = {};
    g_pendingReturnInfo = {};
    g_crossBranchReturn = false;

    std::vector<uint8_t> localMainRaw, walRaw;
    const std::vector<uint8_t>* mainRawPtr = &localMainRaw;
    bool walPresent = false;
    bool walReadOk = true;
    if (g_steamMode) {
        mainRawPtr = &g_steamBytes;
        walRaw = g_walBytes;
        walPresent = !walRaw.empty();
    } else {
        if (g_file == INVALID_HANDLE_VALUE) return 0;
        bool mainMissing = false;
        if (!readDiskBytesAllowEmpty(g_storeFile, localMainRaw, mainMissing) || mainMissing) {
            g_localMainLoaded = false;
            g_blockReason = "无法读取本地装备库主存档，已暂停装备操作";
            closeLocalMainFile();
            return 0;
        }
        bool walMissing = false;
        walReadOk = readDiskBytesAllowEmpty(g_walFilePath, walRaw, walMissing);
        walPresent = !walMissing;
    }

    // 再次兜底高版本检查
    if (const uint32_t ver = detectUnsupportedMainVersion(*mainRawPtr)) {
        g_unsupportedVersion = ver;
        logf("STORE 检测到更新版本主存档（v%u > v%u），暂停操作并保护原文件", ver, kGsv2Version);
        return 0;
    }
    if (walReadOk) {
        if (const uint32_t ver = detectUnsupportedWalVersion(walRaw)) {
            g_unsupportedVersion = ver;
            logf("STORE 检测到更新版本 WAL（v%u > v%u），暂停操作并保护原文件", ver, kWalV2Version);
            return 0;
        }
    }

    // 1) 若主档为 v1 格式：自动单向升级至 v2
    if (isV1MainBytes(*mainRawPtr)) {
        return loadAndUpgradeV1(*mainRawPtr, walRaw, walPresent, walReadOk, out);
    }

    // 2) 解析 GSV2 主档
    const auto tParse = PerfClock::now();
    Gsv2ParseResult parsed = parseGsv2File(*mainRawPtr);
    {
        char extra[192] = {};
        snprintf(extra, sizeof(extra), "mainBytes=%zu parsedItems=%zu payloads=%zu arenaBytes=%zu",
                 mainRawPtr->size(), parsed.items.size(), parsed.payloads.size(), parsed.payloads.arena.size());
        logPerfMem("store.load.parseGsv2", perfMs(PerfClock::now() - tParse), extra);
    }
    bool restoredFromBackup = false;

    // 档位 2：主档存在缺帧/坏帧（非单端可修），但本机留有同一快照的健康备份 → 优先从备份还原（0 丢件）
    bool cloudRollback = false;
    if (!parsed.exactComplete && !parsed.singleEndRepairable && g_steamMode &&
        g_steamDiskBackupReadable && !g_steamDiskBackup.empty() && !isV1MainBytes(g_steamDiskBackup)) {
        Gsv2ParseResult bak = parseGsv2File(g_steamDiskBackup);
        if (bak.exactComplete) {
            bool sameSnapshot = parsed.anchorTrusted &&
                                bak.anchor.vaultId == parsed.anchor.vaultId &&
                                bak.anchor.generation == parsed.anchor.generation &&
                                bak.anchor.snapshotId == parsed.anchor.snapshotId;
            if (!sameSnapshot && !parsed.anchorTrusted && walPresent && walRaw.size() >= kWalHeaderSize) {
                WalHeaderV2 wh{};
                memcpy(&wh, walRaw.data(), sizeof(wh));
                if (validWalHeaderV2(wh) && wh.baseVaultId == bak.anchor.vaultId &&
                    wh.baseGeneration == bak.anchor.generation &&
                    wh.baseSnapshotId == bak.anchor.snapshotId) {
                    sameSnapshot = true;
                }
            }
            if (sameSnapshot) {
                logf("STEAM 云主档受损，从本机同快照健康备份完整还原（%zu 件 gen=%llu snap=%016llx）",
                     bak.items.size(), static_cast<unsigned long long>(bak.anchor.generation),
                     static_cast<unsigned long long>(bak.anchor.snapshotId));
                saveCorruptCopy(g_storeFile, *mainRawPtr, "STEAM 云主档");
                parsed = std::move(bak);
                g_steamBytes = g_steamDiskBackup;
                mainRawPtr = &g_steamBytes;
                restoredFromBackup = true;
            }
        }
    }

    // 检测本机上次镜像与本次 Steam 交付版本的差异（P0-3：对齐 Steam 冲突选择，先归档旧镜像再采用健康新/旧版本）
    bool mirrorHasVersionDiff = false;
    std::string mirrorDiffReasonTag;
    std::string mirrorDiffReasonText;
    if (!restoredFromBackup && g_steamMode && parsed.anchorTrusted &&
        g_steamDiskBackupReadable && g_steamDiskBackup.size() >= kGsv2AnchorSize &&
        !isV1MainBytes(g_steamDiskBackup) && g_steamDiskBackup != *mainRawPtr) {
        Gsv2Anchor bakHdr{};
        memcpy(&bakHdr, g_steamDiskBackup.data(), kGsv2AnchorSize);
        if (validAnchor(bakHdr, kGsv2HeaderMagic)) {
            if (bakHdr.vaultId == parsed.anchor.vaultId && bakHdr.generation > parsed.anchor.generation) {
                Gsv2ParseResult bak = parseGsv2File(g_steamDiskBackup);
                if (bak.exactComplete && bak.anchor.vaultId == parsed.anchor.vaultId &&
                    bak.anchor.generation > parsed.anchor.generation) {
                    mirrorHasVersionDiff = true;
                    mirrorDiffReasonTag = "steam_rollback";
                    mirrorDiffReasonText = "Steam 切换至较早版本，自动归档本机较新备份";
                    logf("STEAM 检测到云主档代数低于本机备份（云端 gen=%llu < 本机备份 gen=%llu），将在核验当前版本完整后自动归档旧备份",
                         static_cast<unsigned long long>(parsed.anchor.generation),
                         static_cast<unsigned long long>(bak.anchor.generation));
                }
            } else if (bakHdr.vaultId != parsed.anchor.vaultId) {
                mirrorHasVersionDiff = true;
                mirrorDiffReasonTag = "vault_switch";
                mirrorDiffReasonText = "Steam 切换至不同装备库，自动归档本机上次镜像";
            } else if (bakHdr.generation == parsed.anchor.generation &&
                       (bakHdr.snapshotId != parsed.anchor.snapshotId || bakHdr.contentHash != parsed.anchor.contentHash)) {
                mirrorHasVersionDiff = true;
                mirrorDiffReasonTag = "same_gen_switch";
                mirrorDiffReasonText = "Steam 交付了同代不同快照，自动归档本机上次镜像";
            } else if (bakHdr.generation < parsed.anchor.generation && g_walDiskBackupReadable &&
                       g_walDiskBackup.size() > kWalHeaderSize) {
                // 本机上次停留在更旧代数且有未合并日志，顺手留档防止独有操作未留痕
                mirrorHasVersionDiff = true;
                mirrorDiffReasonTag = "mirror_with_wal";
                mirrorDiffReasonText = "Steam 推进到新版本，自动归档本机含未合并日志的旧镜像";
            }
        }
    }

    out = std::move(parsed.items);
    g_mainPayloads = std::move(parsed.payloads);
    g_damaged = parsed.damagedFrames;

    uint32_t maxId = parsed.maxItemId;
    if (parsed.anchorTrusted) {
        g_vaultId = parsed.anchor.vaultId;
        g_generation = parsed.anchor.generation;
        g_snapshotId = parsed.anchor.snapshotId;
        g_contentHash = parsed.anchor.contentHash;
        g_mainItemCount = parsed.anchor.itemCount;
        g_mainBaseNextId = std::max(maxId + 1, parsed.anchor.nextId);
    } else {
        g_vaultId = 0;
        g_generation = 0;
        g_snapshotId = 0;
        g_contentHash = computeContentHashTable(g_mainPayloads);
        g_mainItemCount = static_cast<uint32_t>(g_mainPayloads.size());
        g_mainBaseNextId = maxId + 1;
    }

    // 档位 3 判定：有未补齐缺帧/坏帧、或头尾矛盾、或双端锚点均坏无法证明历史 nextId 上界 → 只读抢救态
    const bool needReadOnlyRescue = !parsed.exactComplete && !parsed.singleEndRepairable && !restoredFromBackup;
    if (needReadOnlyRescue) {
        g_rescue.active = true;
        g_rescue.rescuedCount = out.size();
        g_rescue.damagedFrames = parsed.damagedFrames;
        g_rescue.anchorUnverified = !parsed.anchorTrusted;
        g_rescue.rawMain = *mainRawPtr;
        g_rescue.rawWal = walRaw;
    }

    // 3) 处理 WAL（兼容检测升级中断遗留的 v1 WAL 与常规 v2 WAL）
    bool walCleanAfterCheckpoint = false;
    bool walRestoredFromBackup = false;
    bool walReplayed = false;
    bool cloudWalMissingWithLocalWal = false;
    bool walNewerThanMain = false;
    uint64_t mismatchWalGen = 0;
    uint32_t nextIdUpper = g_mainBaseNextId;

    if (!walReadOk) {
        g_walReadError = true;
        g_walMismatch = true;
        g_blockReason = "无法读取改动日志（可能被其他程序占用），已锁定只读以防覆盖数据；请解除占用后重启游戏";
        logf("WAL 无法读取 %s，本次暂停装备操作并禁止覆盖裁决", g_walFilePath.c_str());
    } else if (!g_steamMode && walPresent && walRaw.empty()) {
        // S04：已存在的 0 字节 WAL 文件没有合法 64 B 文件头，不能当作无操作放行，防止已删装备复活
        ++g_walDamaged;
        g_rescue.active = true;
        g_rescue.rescuedCount = out.size();
        g_rescue.damagedFrames += 1;
        g_rescue.rawMain = *mainRawPtr;
        g_rescue.rawWal = walRaw;
        logf("WAL 存在但为 0 字节（%s），无法确认删除记录是否丢失，已锁定只读抢救", g_walFilePath.c_str());
    } else if (g_steamMode && (!walPresent || walRaw.empty()) &&
               (parsed.exactComplete || parsed.singleEndRepairable || restoredFromBackup) &&
               g_walDiskBackupReadable && !g_walDiskBackup.empty() && g_walDiskBackup.size() >= kWalHeaderSize) {
        // P0-1 / S03：云端主档有效（含单端可自修复）但云 WAL 缺失，且本机镜像持有绑定该主档的非空/异常 WAL → 绝不静默删本机 WAL
        WalHeaderV2 bakWh{};
        memcpy(&bakWh, g_walDiskBackup.data(), sizeof(bakWh));
        if (validWalHeaderV2(bakWh) && parsed.anchorTrusted &&
            bakWh.baseVaultId == g_vaultId && bakWh.baseGeneration == g_generation &&
            bakWh.baseSnapshotId == g_snapshotId && bakWh.baseContentHash == g_contentHash) {
            const WalParseResult bakW = parseWalRecords(g_walDiskBackup, kWalHeaderSize, true);
            if (bakW.businessRecords > 0 || bakW.damaged > 0 || bakW.hasSeqGap) {
                cloudWalMissingWithLocalWal = true;
                g_walMismatch = true;
                g_walConflict = {};
                g_walConflict.active = true;
                g_walConflict.rawMain = *mainRawPtr;
                g_walConflict.rawWal = g_walDiskBackup;
                collectConflictRescueItems(out, bakW.records, g_walConflict.rescueItems, g_walConflict.removeCount);
                nextIdUpper = std::max(nextIdUpper, bakW.maxSeenItemId + 1);
                logf("STEAM 检测到云端 WAL 缺失，但本机留有绑定当前主档的未合并日志（条数=%zu 损坏=%d），已保护本机备份并暂停写入",
                     bakW.businessRecords, bakW.damaged);
            }
        }
    } else if (walPresent && !walRaw.empty()) {
        // 3a) 处理升级 Step2→Step3 中断留下的旧 v1 WAL（或跨端冲突带来的旧 v1 WAL）
        WalHeaderV1 wh1{};
        const bool isV1Wal = walRaw.size() >= kWalHeaderSize &&
                             (memcpy(&wh1, walRaw.data(), sizeof(wh1)), validWalHeaderV1(wh1));
        if (isV1Wal) {
            const WalParseResult p1 = parseWalRecords(walRaw, kWalHeaderSize, false);
            const uint32_t expectedTag = parsed.anchorTrusted ? v1TransitionTag(g_snapshotId, g_contentHash) : 0u;
            if (!p1.hasSeqGap && ((p1.businessRecords == 0 && p1.damaged == 0) ||
                (parsed.anchorTrusted && p1.hasCheckpointV1 && !p1.hasPostCheckpointV1Biz &&
                 p1.checkpointV1Crc == expectedTag))) {
                logf("WAL 检测到 v1→v2 升级过渡检查点已完成，直接重置为 v2 空日志");
                walCleanAfterCheckpoint = true;
            } else {
                g_walMismatch = true;
                g_walConflict = {};
                g_walConflict.active = true;
                g_walConflict.rawWal = walRaw;
                g_walConflict.rawMain = *mainRawPtr;
                collectConflictRescueItems(out, p1.records, g_walConflict.rescueItems, g_walConflict.removeCount);
                logf("WAL 检测到未升级的旧 v1 WAL 与当前 v2 主档冲突（可抢救新增 %zu 件，待忽略删除 %zu 条）",
                     g_walConflict.rescueItems.size(), g_walConflict.removeCount);
            }
        } else {
            // 3b) 常规 WAL v2 解析与校验
            WalHeaderV2 wh2{};
            const bool wh2Valid = walRaw.size() >= kWalHeaderSize &&
                                  (memcpy(&wh2, walRaw.data(), sizeof(wh2)), validWalHeaderV2(wh2));
            WalParseResult parsedWal = parseWalRecords(walRaw, wh2Valid ? kWalHeaderSize : 0, true);

            const bool matchesMain = parsed.anchorTrusted && wh2Valid &&
                                     wh2.baseVaultId == g_vaultId &&
                                     wh2.baseGeneration == g_generation &&
                                     wh2.baseSnapshotId == g_snapshotId &&
                                     wh2.baseContentHash == g_contentHash;

            // 同基线 WAL 比较（W02/W03/W04 + P0-3/P0-5）：
            // - 云端合法扩展本机前缀 → 正常采用云端（W02）
            // - 云端 WAL 0 损坏但比本机短或分叉 → 对齐 Steam 选择：先归档本机旧镜像，再采用云端并提示可切回
            // - 云端 WAL 局部损坏且本机留有不短于云端的同基线健康备份 → 0 丢件还原（W04 + P0-5）
            bool sameBaseForkDamaged = false;
            WalParseResult localBakWalParsed;
            if (matchesMain && !cloudRollback && g_steamMode && g_walDiskBackupReadable &&
                !g_walDiskBackup.empty() && g_walDiskBackup != walRaw && g_walDiskBackup.size() >= kWalHeaderSize) {
                WalHeaderV2 bakWh{};
                memcpy(&bakWh, g_walDiskBackup.data(), sizeof(bakWh));
                if (validWalHeaderV2(bakWh) &&
                    bakWh.baseVaultId == g_vaultId && bakWh.baseGeneration == g_generation &&
                    bakWh.baseSnapshotId == g_snapshotId && bakWh.baseContentHash == g_contentHash) {
                    localBakWalParsed = parseWalRecords(g_walDiskBackup, kWalHeaderSize, true);
                    if (localBakWalParsed.damaged == 0 && !localBakWalParsed.hasSeqGap) {
                        if (parsedWal.damaged == 0 && !parsedWal.hasSeqGap) {
                            if (!walOpsIsPrefixOf(localBakWalParsed.records, parsedWal.records)) {
                                mirrorHasVersionDiff = true;
                                mirrorDiffReasonTag = "steam_wal_switch";
                                mirrorDiffReasonText = "Steam 交付了不同分支的同基线日志，自动归档本机上次镜像";
                                logf("STEAM 检测到同基线 WAL 变更（云端 %zu 条 vs 本机备份 %zu 条），将先归档本机备份并采用 Steam 当前版本",
                                     parsedWal.businessRecords, localBakWalParsed.businessRecords);
                            }
                        } else if (!parsedWal.invalidOrder && g_walDiskBackup.size() >= walRaw.size() &&
                                   walOpsIsSubsequenceOf(parsedWal.records, localBakWalParsed.records)) {
                            logf("STEAM 云 WAL 受损（损坏 %d 条），从同基线本机健康 WAL 备份完整还原（%zu 条）",
                                 parsedWal.damaged, localBakWalParsed.businessRecords);
                            saveCorruptCopy(g_walFilePath, walRaw, "STEAM 云 WAL");
                            parsedWal = std::move(localBakWalParsed);
                            walRaw = g_walDiskBackup;
                            g_walBytes = walRaw;
                            walRestoredFromBackup = true;
                            g_walNeedsCheckpoint = true;
                        } else {
                            sameBaseForkDamaged = true;
                        }
                    }
                }
            }

            auto applyWalRecords = [&](bool requireNewAddId) {
                // 不为少量 WAL 记录构建 50 万项 outIndexOfId 哈希表：
                // 主档 out 正常升序时直接二分定位；仅主档无序且大量记录时才退化为扫描/索引。
                bool outSorted = true;
                for (size_t i = 1; i < out.size(); ++i) {
                    if (out[i].id <= out[i - 1].id) {
                        outSorted = false;
                        break;
                    }
                }
                std::unordered_map<uint32_t, size_t> walAddedPos;
                std::unordered_map<uint32_t, size_t> fallbackIdx;
                if (!outSorted) {
                    fallbackIdx.reserve(out.size() * 2 + 1);
                    for (size_t i = 0; i < out.size(); ++i) fallbackIdx[out[i].id] = i;
                }
                const size_t baseOutCount = out.size();
                std::unordered_set<uint32_t> removedOutIds;
                for (const auto& rec : parsedWal.records) {
                    if (rec.op == kWalOpAdd) {
                        if (requireNewAddId && rec.item.id < g_mainBaseNextId) {
                            logf("WAL 忽略可能过期的入库记录 id=%u（< 主库 nextId=%u）", rec.item.id, g_mainBaseNextId);
                            continue;
                        }
                        maxId = std::max(maxId, rec.item.id);
                        g_walRemoved.erase(rec.item.id);
                        removedOutIds.erase(rec.item.id);
                        g_walItems[rec.item.id] = rec.payload;
                        if (outSorted) {
                            auto wit = walAddedPos.find(rec.item.id);
                            if (wit != walAddedPos.end()) {
                                out[wit->second] = rec.item;
                            } else {
                                auto it = std::lower_bound(
                                    out.begin(), out.begin() + static_cast<ptrdiff_t>(baseOutCount), rec.item.id,
                                    [](const ItemRecord& x, uint32_t k) { return x.id < k; });
                                if (it != out.begin() + static_cast<ptrdiff_t>(baseOutCount) && it->id == rec.item.id) {
                                    *it = rec.item;
                                } else {
                                    walAddedPos.emplace(rec.item.id, out.size());
                                    out.push_back(rec.item);
                                }
                            }
                        } else {
                            auto it = fallbackIdx.find(rec.item.id);
                            if (it != fallbackIdx.end()) {
                                out[it->second] = rec.item;
                            } else {
                                fallbackIdx.emplace(rec.item.id, out.size());
                                out.push_back(rec.item);
                            }
                        }
                        ++g_walRecordCount;
                    } else if (rec.op == kWalOpRemove) {
                        maxId = std::max(maxId, rec.itemId);
                        const bool wasLive = liveContains(rec.itemId);
                        g_walItems.erase(rec.itemId);
                        if (g_mainPayloads.contains(rec.itemId)) g_walRemoved.insert(rec.itemId);
                        if (wasLive) removedOutIds.insert(rec.itemId);
                        ++g_walRecordCount;
                    }
                }
                if (!removedOutIds.empty()) {
                    out.erase(std::remove_if(out.begin(), out.end(),
                                             [&](const ItemRecord& x) { return removedOutIds.count(x.id) > 0; }),
                              out.end());
                }
                g_walSeq = parsedWal.maxSeq;
                g_walDamaged += parsedWal.damaged;
                nextIdUpper = std::max(nextIdUpper, parsedWal.maxSeenItemId + 1);
                walReplayed = g_walRecordCount > 0 || parsedWal.damaged > 0;
            };

            if (sameBaseForkDamaged) {
                // 云 WAL 存在无法由本机备份覆盖的损坏尾部：保护本机备份不覆写，进入冲突只读态
                g_walMismatch = true;
                g_walConflict = {};
                g_walConflict.active = true;
                g_walConflict.rawWal = walRaw;
                g_walConflict.rawMain = *mainRawPtr;
                collectConflictRescueItems(out, parsedWal.records, g_walConflict.rescueItems, g_walConflict.removeCount);
                collectConflictRescueItems(out, localBakWalParsed.records, g_walConflict.rescueItems, g_walConflict.removeCount);
                nextIdUpper = std::max({nextIdUpper, parsedWal.maxSeenItemId + 1, localBakWalParsed.maxSeenItemId + 1});
                logf("WAL 检测到云端日志尾部损坏且无法由本机备份解释（gen=%llu snap=%016llx），已保留本机备份并进入冲突保护",
                     static_cast<unsigned long long>(g_generation), static_cast<unsigned long long>(g_snapshotId));
            } else if (wh2Valid && matchesMain && parsedWal.businessRecords == 0 && parsedWal.damaged == 0) {
                g_walFileInitialized = true;
            } else if (wh2Valid && !matchesMain) {
                const bool staleOlderEmptyWal = parsed.anchorTrusted &&
                                                parsedWal.businessRecords == 0 && parsedWal.damaged == 0 &&
                                                wh2.baseVaultId == g_vaultId && wh2.baseGeneration < g_generation;
                const bool doneCheckpoint = !parsedWal.hasSeqGap && parsed.anchorTrusted && parsedWal.hasCheckpointV2 &&
                                            !parsedWal.hasPostCheckpointV2Biz &&
                                            parsedWal.checkpointV2.targetGeneration == g_generation &&
                                            parsedWal.checkpointV2.targetSnapshotId == g_snapshotId &&
                                            parsedWal.checkpointV2.targetContentHash == g_contentHash;
                if (doneCheckpoint || staleOlderEmptyWal) {
                    logf("WAL 检测到%s（gen=%llu snap=%016llx），直接清理旧日志",
                         doneCheckpoint ? "上次合并已完成主库提交" : "残留的旧代空日志头",
                         static_cast<unsigned long long>(g_generation), static_cast<unsigned long long>(g_snapshotId));
                    walCleanAfterCheckpoint = true;
                } else {
                    // P0-2：包括 64 B 空头在内的更新代数 WAL，证明新主档可能尚未同步到达，绝不放行写入
                    walNewerThanMain = parsed.anchorTrusted &&
                                       wh2.baseVaultId == g_vaultId &&
                                       wh2.baseGeneration > g_generation;
                    mismatchWalGen = wh2.baseGeneration;
                    g_walMismatch = true;
                    g_walConflict = {};
                    g_walConflict.active = true;
                    g_walConflict.rawWal = walRaw;
                    g_walConflict.rawMain = *mainRawPtr;
                    collectConflictRescueItems(out, parsedWal.records, g_walConflict.rescueItems, g_walConflict.removeCount);
                    logf("WAL 与主装备库不匹配（walGen=%llu mainGen=%llu%s），已只读载入主库 %zu 件"
                         "（可抢救新增 %zu 件，待忽略删除 %zu 条），请在面板处理冲突",
                         static_cast<unsigned long long>(wh2.baseGeneration),
                         static_cast<unsigned long long>(g_generation),
                         walNewerThanMain ? "，疑为半同步" : "",
                         out.size(), g_walConflict.rescueItems.size(), g_walConflict.removeCount);
                }
            } else if (wh2Valid) {
                nextIdUpper = std::max(nextIdUpper, wh2.baseNextId);
                applyWalRecords(false);
                g_walFileInitialized = true;
                // W01：重启后恢复上次未提交成功的检查点目标，确保重试继续复用同一 targetSnapshotId
                if (!walRestoredFromBackup && parsedWal.damaged == 0 && !parsedWal.hasSeqGap &&
                    parsedWal.hasCheckpointV2 && !parsedWal.hasPostCheckpointV2Biz) {
                    g_pendingTargetGen = parsedWal.checkpointV2.targetGeneration;
                    g_pendingTargetSnap = parsedWal.checkpointV2.targetSnapshotId;
                    g_pendingTargetHash = parsedWal.checkpointV2.targetContentHash;
                }
                const bool hasLiveItemsBeforeDamage = !g_mainPayloads.empty() || !g_walItems.empty();
                const bool uncertainDamage = parsedWal.hasUncertainOrRemovedDamage ||
                                             (hasLiveItemsBeforeDamage && parsedWal.hasUnknownHeaderDamage);
                if (g_walDamaged > 0 || parsedWal.hasSeqGap) {
                    saveCorruptCopy(g_walFilePath, walRaw, "WAL");
                    if (uncertainDamage) {
                        // W07 + P0-4：删除/取回记录被截断、序号断档或非空主档下出现未知帧头损坏，锁定只读防复活
                        g_rescue.active = true;
                        g_rescue.rescuedCount = out.size();
                        g_rescue.damagedFrames += std::max(1, parsedWal.damaged);
                        g_rescue.rawMain = *mainRawPtr;
                        g_rescue.rawWal = walRaw;
                        logf("WAL 检测到取回/删除记录截断、序号断档或未知损坏，已保留诊断副本并锁定只读");
                    } else {
                        g_walNeedsCheckpoint = true;
                    }
                }
                if (g_walRecordCount >= kWalSoftThreshold) g_walNeedsCheckpoint = true;
                logf("WAL 已重放 %zu 条记录（损坏 %d 条，当前累计 %zu 条）",
                     g_walRecordCount, g_walDamaged, g_walRecordCount);
            } else {
                // WAL 头损坏：保留诊断副本，检查是否有已提交检查点；无基线时禁止对主档既有装备执行 OP_REMOVE（W05）
                saveCorruptCopy(g_walFilePath, walRaw, "WAL");
                ++g_walDamaged;
                logf("WAL 文件头损坏（%zu 字节），尝试按同步标记恢复有效记录", walRaw.size());
                const bool doneCheckpoint = !parsedWal.hasSeqGap && parsed.anchorTrusted && parsedWal.hasCheckpointV2 &&
                                            !parsedWal.hasPostCheckpointV2Biz &&
                                            parsedWal.checkpointV2.targetGeneration == g_generation &&
                                            parsedWal.checkpointV2.targetSnapshotId == g_snapshotId &&
                                            parsedWal.checkpointV2.targetContentHash == g_contentHash;
                if (doneCheckpoint) {
                    logf("WAL 虽头损坏但发现已提交主库的合并标记，直接重置日志");
                    walCleanAfterCheckpoint = true;
                } else {
                    std::unordered_set<uint32_t> addedInWal;
                    bool hasMainRemove = false;
                    for (const auto& rec : parsedWal.records) {
                        if (rec.op == kWalOpAdd) addedInWal.insert(rec.itemId);
                        else if (rec.op == kWalOpRemove && !addedInWal.count(rec.itemId) &&
                                 g_mainPayloads.contains(rec.itemId)) {
                            hasMainRemove = true;
                        }
                    }
                    if (hasMainRemove || parsedWal.hasUncertainOrRemovedDamage) {
                        g_walMismatch = true;
                        g_walConflict = {};
                        g_walConflict.active = true;
                        g_walConflict.rawWal = walRaw;
                        g_walConflict.rawMain = *mainRawPtr;
                        collectConflictRescueItems(out, parsedWal.records, g_walConflict.rescueItems, g_walConflict.removeCount);
                        logf("WAL 文件头损坏且包含针对主档的删除/不确定记录，已拒绝执行并进入冲突只读保护");
                    } else {
                        applyWalRecords(true);
                        g_walFileInitialized = false;
                        g_walNeedsCheckpoint = true;
                        g_repairPending = true;
                        logf("WAL 头损坏恢复完成：救回 %zu 条记录，丢弃损坏 %d 处（落盘前暂停新写入）",
                             g_walRecordCount, g_walDamaged);
                    }
                }
            }
        }
    }

    // 综合计算历史已分配 ID 上界（评审 §2.3）
    g_nextId = std::max(nextIdUpper, maxId + 1);
    if (g_rescue.active) g_rescue.rescuedCount = out.size();

    // W12：仅在库存完整可信、非抢救/非冲突/非回滚时允许清理未命中的 return.pending
    const bool allowCleanReturn = !g_rescue.active && !g_walMismatch && !cloudRollback &&
                                  g_damaged == 0 && g_walDamaged == 0 &&
                                  (parsed.exactComplete || parsed.singleEndRepairable || restoredFromBackup);
    checkReturnIntentLive(allowCleanReturn);

    // 4) Steam 版本切换自动归档（P0-3）与备份/缓存更新（严格晚于损坏、抢救、冲突与未决取回判定）
    const uint64_t sideAFileTime = g_steamMode
                                       ? std::max(steamFileTimeMs(steam_cloud::kMainFile),
                                                  steamFileTimeMs(steam_cloud::kWalFile))
                                       : std::max(fileWriteTimeMs(g_storeFile), fileWriteTimeMs(g_walFilePath));
    const uint64_t localMirrorTime = std::max(fileWriteTimeMs(g_storeFile), fileWriteTimeMs(g_walFilePath));

    auto buildSideAState = [&](const std::string& label) {
        g_conflictState.rawMainA = *mainRawPtr;
        g_conflictState.rawWalA = walRaw;
        g_conflictState.itemsA = out;
        g_conflictState.payloadsA.clear();
        for (const auto& s : g_mainPayloads.slots) {
            if (!g_walRemoved.count(s.id) && !g_walItems.count(s.id)) {
                const uint8_t* p = g_mainPayloads.dataOf(s);
                g_conflictState.payloadsA.emplace(s.id, std::vector<uint8_t>(p, p + s.length));
            }
        }
        for (const auto& kv : g_walItems) g_conflictState.payloadsA[kv.first] = kv.second;
        g_conflictState.nextIdA = g_nextId;
        g_conflictState.initialNextIdA = g_nextId;
        g_conflictState.liveGen = g_generation;
        g_conflictState.liveSnap = g_snapshotId;
        g_conflictState.liveWalSeq = g_walSeq;
        g_conflictState.liveNextId = g_nextId;
        g_conflictState.liveWalCount = g_walRecordCount;
        g_conflictState.sideAClean = !g_walMismatch && !g_rescue.active && g_damaged == 0 && g_walDamaged == 0;
        StoreVaultSummary& s = g_conflictState.report.sideA;
        s = {};
        s.valid = true;
        s.label = label;
        s.vaultId = g_vaultId;
        s.generation = g_generation;
        s.snapshotId = g_snapshotId;
        s.nextId = g_nextId;
        s.walRecordCount = g_walRecordCount;
        s.damagedFrames = g_damaged + g_walDamaged;
        s.fileTimeMs = sideAFileTime;
        s.status = buildVaultStatusText(g_generation, g_walRecordCount, s.damagedFrames, parsed.anchorTrusted);
        fillVaultSummaryStats(g_conflictState.itemsA, s);
    };

    if (g_steamMode && mirrorHasVersionDiff && !g_walMismatch && !g_rescue.active && !cloudRollback &&
        g_steamMainCommitted && g_damaged == 0 && g_walDamaged == 0 &&
        (parsed.exactComplete || parsed.singleEndRepairable || restoredFromBackup) &&
        g_steamDiskBackupReadable && !g_steamDiskBackup.empty()) {
        buildSideAState("存档 A：Steam 当前版本");
        g_conflictState.rawMainB = g_steamDiskBackup;
        g_conflictState.rawWalB = g_walDiskBackupReadable ? g_walDiskBackup : std::vector<uint8_t>{};
        reconstructMirrorB("存档 B：本机上次镜像（已自动备份）", localMirrorTime);
        computeVaultDiff(g_conflictState.itemsA, g_conflictState.payloadsA, g_conflictState.nextIdA,
                         g_conflictState.itemsB, g_conflictState.payloadsB, g_conflictState.nextIdB,
                         g_conflictState.report.diff);
        std::string archivedId;
        if (!g_walDiskBackupReadable || !archiveHistorySnapshot(mirrorDiffReasonTag.empty() ? "steam_switch" : mirrorDiffReasonTag,
                                    mirrorDiffReasonText.empty() ? "Steam 版本切换自动归档" : mirrorDiffReasonText,
                                    g_conflictState.rawMainB, g_conflictState.rawWalB,
                                    g_conflictState.report.sideB, archivedId)) {
            // 归档失败绝不能覆盖本机唯一备份：退回只读保护
            cloudRollback = true;
            g_steamReadOnly = true;
            logf("STEAM 归档本机旧镜像失败，已退回只读保护以避免覆盖唯一副本");
        } else {
            g_conflictState.report.active = true;
            g_conflictState.report.blocking = false;
            g_conflictState.report.kind = StoreConflictKind::VersionSwitched;
            g_conflictState.report.historyArchiveId = archivedId;
            g_conflictState.report.title = "已按 Steam 当前存档加载";
            char msg[256] = {};
            snprintf(msg, sizeof(msg),
                     "当前使用 Steam 交付版本（%zu 件），本机上次镜像（%zu 件）已自动留存到历史备份。如在 Steam 冲突窗口选错，可在此对比或切回。",
                     g_conflictState.report.sideA.totalCount, g_conflictState.report.sideB.totalCount);
            g_conflictState.report.summary = msg;
            if (g_conflictState.report.diff.removedInACount > 0) {
                char hint[192] = {};
                snprintf(hint, sizeof(hint),
                         "提示：本机旧备份中有 %zu 件在当前版本已不存在（可能已在另一台电脑取回或删除）。",
                         g_conflictState.report.diff.removedInACount);
                g_conflictState.report.riskHint = hint;
            }
            g_conflictState.report.canWaitForSync = false;
            g_conflictState.report.canAdoptA = true;
            g_conflictState.report.canAdoptB = canPublishSideB();
            g_conflictState.report.canMergeUniqueAdds =
                canPublishSideB() && g_conflictState.report.diff.mergeableCount > 0 &&
                g_conflictState.report.sideA.vaultId != 0 &&
                g_conflictState.report.sideA.vaultId == g_conflictState.report.sideB.vaultId;
        }
    }

    if (g_steamMode && !g_walMismatch && !g_rescue.active && !cloudRollback && g_steamMainCommitted) {
        const bool mainChanged = (g_steamBytes != g_steamDiskBackup);
        const bool walChanged = (g_walBytes != g_walDiskBackup);
        if ((mainChanged || walChanged) && !discardCloudCache()) {
            logf("STEAM 清理旧描述缓存失败，本次暂停装备操作");
            g_steamReadOnly = true;
        } else {
            // S03：单端可修复主档先保留健康本机镜像，待后续自修复写出完好双端主档后再更新镜像
            if (mainChanged && !parsed.singleEndRepairable) {
                backupSteamSnapshot();
            } else if (!mainChanged) {
                g_steamBackupSynced = true;
                // 校验一致后立即释放本机磁盘备份缓冲（省 ~38.5 MiB）
                std::vector<uint8_t>().swap(g_steamDiskBackup);
            }
            if (walChanged && !parsed.singleEndRepairable) backupWalSnapshot();
            else if (!walChanged) g_walBackupSynced = !g_walBytes.empty();
        }
    }

    // 4b) 为所有阻塞型冲突/损坏/未决取回构建统一只读报告供游戏内决策弹窗展示
    if (cloudWalMissingWithLocalWal || g_walMismatch || g_rescue.active || cloudRollback || g_pendingReturnInfo.active) {
        buildSideAState(g_steamMode ? "存档 A：Steam 当前版本" : "存档 A：当前主存档");
        const bool hasLocalMirror = g_steamMode && g_steamDiskBackupReadable && !g_steamDiskBackup.empty();
        if (cloudWalMissingWithLocalWal) {
            g_conflictState.rawMainB = hasLocalMirror ? g_steamDiskBackup : *mainRawPtr;
            g_conflictState.rawWalB = g_walDiskBackup;
            reconstructMirrorB("存档 B：本机镜像（含未合并日志）", localMirrorTime);
            computeVaultDiff(g_conflictState.itemsA, g_conflictState.payloadsA, g_conflictState.nextIdA,
                             g_conflictState.itemsB, g_conflictState.payloadsB, g_conflictState.nextIdB,
                             g_conflictState.report.diff);
            g_conflictState.report.active = true;
            g_conflictState.report.blocking = true;
            g_conflictState.report.kind = StoreConflictKind::CloudWalMissing;
            g_conflictState.report.title = "云端缺少未合并的改动日志";
            g_conflictState.report.summary = "Steam 当前交付了完整主存档，但缺少对应的改动日志；本机仍保留上次未合并的改动。建议先核对两份存档差异后再决定。";
            g_conflictState.report.canWaitForSync = true;
            g_conflictState.report.canAdoptA = true;
            g_conflictState.report.canAdoptB = canPublishSideB();
            g_conflictState.report.canMergeUniqueAdds = false;
        } else if (walNewerThanMain) {
            g_conflictState.report.active = true;
            g_conflictState.report.blocking = true;
            g_conflictState.report.kind = StoreConflictKind::WalNewerThanMain;
            g_conflictState.report.title = "检测到更新代数日志但主存档未同步到位";
            char msg[256] = {};
            snprintf(msg, sizeof(msg),
                     "当前日志绑定主档 gen=%llu，但收到的主档仍是 gen=%llu，很可能是 Steam 只同步了一半文件。强烈建议先退出游戏等待 Steam 同步完成再重开。",
                     static_cast<unsigned long long>(mismatchWalGen),
                     static_cast<unsigned long long>(g_generation));
            g_conflictState.report.summary = msg;
            g_conflictState.report.riskHint = "若此时强行按旧主档继续，可能会覆写云端更新进度。";
            if (hasLocalMirror) {
                g_conflictState.rawMainB = g_steamDiskBackup;
                g_conflictState.rawWalB = g_walDiskBackupReadable ? g_walDiskBackup : std::vector<uint8_t>{};
                reconstructMirrorB("存档 B：本机上次镜像", localMirrorTime);
                computeVaultDiff(g_conflictState.itemsA, g_conflictState.payloadsA, g_conflictState.nextIdA,
                                 g_conflictState.itemsB, g_conflictState.payloadsB, g_conflictState.nextIdB,
                                 g_conflictState.report.diff);
            }
            g_conflictState.report.canWaitForSync = true;
            g_conflictState.report.canAdoptA = true;
            g_conflictState.report.canAdoptB = canPublishSideB();
            g_conflictState.report.canMergeUniqueAdds = false;
        } else if (g_rescue.active && !cloudRollback &&
                   (!g_walMismatch || !parsed.anchorTrusted || g_walConflict.rescueItems.empty())) {
            g_conflictState.report.active = true;
            g_conflictState.report.blocking = true;
            g_conflictState.report.kind = StoreConflictKind::DamagedRescue;
            g_conflictState.report.title = "装备存档存在损坏，已只读抢救";
            char msg[256] = {};
            snprintf(msg, sizeof(msg),
                     "检测到 %d 处损坏或序号断档，已抢救完好装备 %zu 件并保护原文件。确认前会先滚动归档损坏现场。",
                     g_rescue.damagedFrames, g_rescue.rescuedCount);
            g_conflictState.report.summary = msg;
            if (hasLocalMirror) {
                g_conflictState.rawMainB = g_steamDiskBackup;
                g_conflictState.rawWalB = g_walDiskBackupReadable ? g_walDiskBackup : std::vector<uint8_t>{};
                reconstructMirrorB("存档 B：本机上次健康镜像", localMirrorTime);
                if (g_conflictState.report.sideB.valid) {
                    computeVaultDiff(g_conflictState.itemsA, g_conflictState.payloadsA, g_conflictState.nextIdA,
                                     g_conflictState.itemsB, g_conflictState.payloadsB, g_conflictState.nextIdB,
                                     g_conflictState.report.diff);
                }
            }
            g_conflictState.report.canWaitForSync = false;
            g_conflictState.report.canAdoptA = true;
            g_conflictState.report.canAdoptB = canPublishSideB();
            g_conflictState.report.canMergeUniqueAdds = false;
        } else if (g_walReadError) {
            // S01：日志读取失败（常见为临时占用），内容尚未知，只允许解除占用后重试/重启，禁止覆盖
            g_conflictState.report.active = true;
            g_conflictState.report.blocking = true;
            g_conflictState.report.kind = StoreConflictKind::WalMismatch;
            g_conflictState.report.title = "无法读取改动日志，已锁定只读";
            g_conflictState.report.summary =
                "改动日志暂时无法读取（可能正被备份或安全软件占用），尚未确认其中是否包含最新改动。已锁定只读并禁用覆盖操作，请解除占用后重启游戏。";
            g_conflictState.report.riskHint = "在完整读取改动日志前，不允许执行采用或重置操作，避免覆盖尚未同步的装备记录。";
            g_conflictState.report.canWaitForSync = true;
            g_conflictState.report.canAdoptA = false;
            g_conflictState.report.canAdoptB = false;
            g_conflictState.report.canMergeUniqueAdds = false;
        } else if (g_walMismatch || cloudRollback) {
            g_conflictState.report.active = true;
            g_conflictState.report.blocking = true;
            g_conflictState.report.kind = StoreConflictKind::WalMismatch;
            g_conflictState.report.title = cloudRollback ? "本机旧镜像归档受阻，已暂停保护" : "主存档与改动日志不匹配";
            g_conflictState.report.summary =
                cloudRollback ? "检测到 Steam 切换了版本但本机无法写入历史归档目录，已锁定只读保护原备份。"
                              : "当前主存档与改动日志来自不同版本或存在冲突，已锁定只读。请对比下方两份版本后决定处理方式。";
            bool mirrorHasDiff = false;
            if (hasLocalMirror) {
                g_conflictState.rawMainB = g_steamDiskBackup;
                g_conflictState.rawWalB = g_walDiskBackupReadable ? g_walDiskBackup : std::vector<uint8_t>{};
                reconstructMirrorB("存档 B：本机上次镜像", localMirrorTime);
                mirrorHasDiff = g_conflictState.report.sideB.valid &&
                                g_conflictState.payloadsB != g_conflictState.payloadsA;
            }
            if (!mirrorHasDiff && !g_walConflict.rescueItems.empty()) {
                // 纯本地 WAL 不匹配、无独立本机镜像、或本机镜像与当前主档完全相同时，
                // 以“当前主档 + 冲突 WAL 候选新增”作为 B 侧预览，避免冲突 WAL 独有新增无法合并。
                g_conflictState.rawMainB.clear();
                g_conflictState.rawWalB.clear();
                g_conflictState.itemsB = g_conflictState.itemsA;
                g_conflictState.payloadsB = g_conflictState.payloadsA;
                g_conflictState.report.sideB = {};
                uint32_t nextId = g_nextId;
                for (auto cand : g_walConflict.rescueItems) {
                    if (nextId == (std::numeric_limits<uint32_t>::max)()) break;
                    const uint32_t sourceId = cand.id;
                    cand.id = nextId++;
                    std::vector<uint8_t> enc;
                    if (encodeCompactPayload(cand, enc)) {
                        if (g_pendingReturnInfo.active && sourceId == g_pendingReturnInfo.itemId &&
                            computeFramePayCrc(sourceId, enc) == g_pendingReturnSlotCrc)
                            g_conflictState.pendingRescueId = cand.id;
                        g_conflictState.payloadsB[cand.id] = std::move(enc);
                        g_conflictState.itemsB.push_back(std::move(cand));
                    }
                }
                g_conflictState.nextIdB = nextId;
                g_conflictState.report.sideB.valid = true;
                g_conflictState.walRescuePreview = true;
                g_conflictState.report.sideB.label = "存档 B：主存档 + 冲突日志可找回新增";
                g_conflictState.report.sideB.status = "合并候选预览";
                g_conflictState.report.sideB.vaultId = g_vaultId;
                g_conflictState.report.sideB.generation = g_generation;
                g_conflictState.report.sideB.nextId = nextId;
                g_conflictState.report.sideB.fileTimeMs = sideAFileTime;
                fillVaultSummaryStats(g_conflictState.itemsB, g_conflictState.report.sideB);
            }
            if (g_conflictState.report.sideB.valid) {
                computeVaultDiff(g_conflictState.itemsA, g_conflictState.payloadsA, g_conflictState.nextIdA,
                                 g_conflictState.itemsB, g_conflictState.payloadsB, g_conflictState.nextIdB,
                                 g_conflictState.report.diff);
            }
            if (g_walConflict.removeCount > 0) {
                char hint[192] = {};
                snprintf(hint, sizeof(hint),
                         "冲突日志中另有 %zu 条删除/取回记录，若这些装备已取回游戏，找回新增不会自动移除它们。",
                         g_walConflict.removeCount);
                g_conflictState.report.riskHint = hint;
            }
            g_conflictState.report.canWaitForSync = g_steamMode;
            g_conflictState.report.canAdoptA = !cloudRollback;
            g_conflictState.report.canAdoptB = canPublishSideB() && !cloudRollback;
            g_conflictState.report.canMergeUniqueAdds =
                !cloudRollback && canPublishSideB() &&
                g_conflictState.report.diff.mergeableCount > 0 &&
                (g_conflictState.report.sideA.vaultId == 0 ||
                 g_conflictState.report.sideA.vaultId == g_conflictState.report.sideB.vaultId);
        }
        if (g_pendingReturnInfo.active) {
            g_conflictState.report.pendingReturn = g_pendingReturnInfo;
            if (!g_conflictState.report.active || !g_conflictState.report.blocking) {
                g_conflictState.report.active = true;
                g_conflictState.report.blocking = true;
                g_conflictState.report.kind = StoreConflictKind::PendingReturnUnresolved;
                g_conflictState.report.title = g_pendingReturnInfo.crossBranch ? "切换存档后存在未核对的取回记录"
                                                                                : "上次取回装备未确认完成";
                g_conflictState.report.summary = "请先在游戏内检查角色背包、装备栏和共享仓库倒数第二页，确认该装备是否已回到游戏，再选择结案方式。";
            }
        }
    }

    // 档位 1（单端头/尾损坏但流 100% 完整）或档位 2（健康备份还原）：安排自动提交修复
    const bool needAutoSelfHeal = (parsed.singleEndRepairable || restoredFromBackup || walRestoredFromBackup) &&
                                  !g_walMismatch && !g_walReadError && !g_rescue.active && !cloudRollback;
    if (needAutoSelfHeal) {
        g_walNeedsCheckpoint = true;
        g_repairPending = true;
        logf("STORE 检测到%s，准备自动重建完好主档并提交",
             walRestoredFromBackup ? "云 WAL 已从本机健康备份还原"
                                   : (restoredFromBackup ? "云主档已从本机健康备份还原"
                                                         : "主档单端锚点损坏但流内容完整"));
    }

    if (!g_steamMode && g_file != INVALID_HANDLE_VALUE) g_localMainLoaded = true;
    g_layoutVerified = !g_walMismatch && !g_walReadError && !g_rescue.active && !cloudRollback &&
                       !g_repairPending && !g_damaged && !g_walDamaged &&
                       (parsed.exactComplete || restoredFromBackup);
    logf("STORE 载入 %zu 件（GSV2 gen=%llu 损坏=%d WAL=%zu/损坏=%d nextId=%u%s）",
         out.size(), static_cast<unsigned long long>(g_generation), g_damaged,
         g_walRecordCount, g_walDamaged, g_nextId,
         cloudRollback ? " [云端旧版回退只读]"
                       : (g_rescue.active ? " [只读抢救待确认]"
                                          : (g_walReadError ? " [WAL读取失败只读]"
                                                            : (g_walMismatch ? " [WAL冲突只读]" : ""))));

    if (walCleanAfterCheckpoint && canCheckpointStore()) {
        if (!resetWalToEmpty()) g_repairPending = true;
        g_layoutVerified = !g_damaged && !g_walMismatch && !g_walReadError && !g_rescue.active && !g_repairPending;
    } else if (canCheckpointStore()) {
        if (g_repairPending || needAutoSelfHeal || g_walNeedsCheckpoint || (g_walRecordCount > 0 && liveIsEmpty())) {
            checkpointStore(true);
        } else if (!walPresent && parsed.exactComplete && !cloudRollback) {
            // 迁移半途崩溃恢复：若迁移凭据证明本次应写 64 B 空 WAL 且无后续业务，则补写空 WAL 头
            const MigrationMeta* m = nullptr;
            if (g_hasCloudMigrationMeta && g_cloudMigrationMeta.targetVaultId == g_vaultId &&
                g_cloudMigrationMeta.targetGeneration == g_generation &&
                g_cloudMigrationMeta.targetSnapshotId == g_snapshotId &&
                g_cloudMigrationMeta.targetContentHash == g_contentHash &&
                (g_cloudMigrationMeta.flags & kMigFlagExpectEmptyWal)) {
                m = &g_cloudMigrationMeta;
            } else if (g_hasLocalReceipt && g_localReceipt.targetVaultId == g_vaultId &&
                       g_localReceipt.targetGeneration == g_generation &&
                       g_localReceipt.targetSnapshotId == g_snapshotId &&
                       g_localReceipt.targetContentHash == g_contentHash &&
                       (g_localReceipt.flags & kMigFlagExpectEmptyWal)) {
                m = &g_localReceipt;
            }
            if (m && resetWalToEmpty()) {
                logf("STORE 按迁移凭据补写了 64 B 有效空 WAL 头（vault=%016llx gen=%llu）",
                     static_cast<unsigned long long>(g_vaultId), static_cast<unsigned long long>(g_generation));
            }
        }
    }

    if (g_steamMode && !g_walMismatch && !g_rescue.active && !cloudRollback) {
        inspectAndHandleLegacyCloudKey();
    }
    {
        char extra[192] = {};
        snprintf(extra, sizeof(extra), "out=%zu mainPayloads=%zu arenaBytes=%zu steamBuf=%zu",
                 out.size(), g_mainPayloads.size(), g_mainPayloads.arena.size(), g_steamBytes.size());
        logPerfMem("store.load.total", perfMs(PerfClock::now() - loadStarted), extra);
    }
    return static_cast<int>(out.size());
}

namespace {

// Helper 使用与旧版直接迁移相同的 IAGD TLV。逐件抵扣，保留同一堆叠的实际数量。
std::string iagdIdentity(const ItemRecord& r) {
    CompactRd rd{r.unknownExt.data(), r.unknownExt.size()};
    while (rd.left) {
        const auto tag = rd.varU32();
        const auto len = rd.varU32();
        if (!rd.ok || len > rd.left) return {};
        if (tag == 0x49414744 && len == 36) return std::string(reinterpret_cast<const char*>(rd.p), 32);
        rd.p += len;
        rd.left -= len;
    }
    return {};
}

const char* importIagd(const std::vector<uint8_t>& bytes, std::vector<ItemRecord>& out, size_t& skipped) {
    constexpr auto invalid = "导入失败。文件损坏或版本不兼容，请退出游戏，按使用说明移走导入文件后重新生成。";
    if (bytes.size() < kWalHeaderSize) return invalid;
    WalHeaderV2 h{};
    memcpy(&h, bytes.data(), sizeof(h));
    const auto saved = h.headerCrc;
    h.headerCrc = 0;
    if (memcmp(h.magic, kWalV2HeaderMagic, 8) || h.version != kWalV2Version ||
        memcmp(h.reserved, "IAGDIMP1", 8) || h.baseVaultId || h.baseGeneration || h.baseSnapshotId ||
        h.baseContentHash || h.baseNextId || !h.baseItemCount || h.baseItemCount > lib::kMaxItems ||
        crc32(reinterpret_cast<const uint8_t*>(&h), sizeof(h)) != saved) return invalid;

    std::unordered_map<std::string, size_t> existing;
    for (const auto& item : out) {
        auto key = iagdIdentity(item);
        if (!key.empty()) ++existing[std::move(key)];
    }
    size_t mainSize = 2 * kGsv2AnchorSize;
    for (const auto& slot : g_mainPayloads.slots)
        if (!g_walRemoved.count(slot.id) && !g_walItems.count(slot.id)) mainSize += kFrameOverhead + slot.length;
    for (const auto& entry : g_walItems) mainSize += kFrameOverhead + entry.second.size();

    // 整批校验，不使用正式 WAL 的容错抢救路径。包内 ID 只用于检查顺序，绝不用于寻址。
    std::vector<ParsedWalRecord> adds;
    std::vector<uint8_t> frames;
    size_t pos = kWalHeaderSize;
    for (uint32_t i = 1; i <= h.baseItemCount; ++i) {
        WalRecordHeader hdr{};
        if (!validWalRecordHeaderAt(bytes, pos, true, hdr) || hdr.seq != i || hdr.itemId != i ||
            hdr.op != kWalOpAdd) return invalid;
        pos += kWalRecordHeaderSize;
        const auto* p = bytes.data() + pos;
        pos += hdr.payloadLen;
        ParsedWalRecord rec;
        if (pos > bytes.size() || crc32(p, hdr.payloadLen) != hdr.payloadCrc ||
            !decodeCompactPayload(p, hdr.payloadLen, i, rec.item) || rec.item.stackSize != 1) return invalid;
        const auto key = iagdIdentity(rec.item);
        if (key.empty()) return invalid;
        auto it = existing.find(key);
        if (it != existing.end() && it->second) {
            --it->second;
            ++skipped;
            continue;
        }
        if (out.size() + adds.size() >= lib::kMaxItems) return "导入暂缓。导入后将超过 50 万件上限，请腾出空间后重启游戏。";
        const auto limit = (std::numeric_limits<uint32_t>::max)();
        if (g_nextId + adds.size() >= limit || g_walSeq + adds.size() + 1 >= limit)
            return "导入失败。当前装备库无法再添加装备。已保留导入文件，请联系维护者。";
        const auto offset = static_cast<uint32_t>(adds.size());
        rec.item.id = g_nextId + offset;
        rec.payload.assign(p, p + hdr.payloadLen);
        mainSize += kFrameOverhead + rec.payload.size();
        const auto frame = encodeWalRecordRaw(kWalV2RecordMagic, g_walSeq + offset + 1, kWalOpAdd,
                                               rec.item.id, rec.payload, kMaxPayloadLen);
        if (frame.empty()) return invalid;
        frames.insert(frames.end(), frame.begin(), frame.end());
        adds.push_back(std::move(rec));
    }
    if (pos != bytes.size()) return invalid;
    if (adds.empty()) return nullptr;
    const size_t walSize = g_steamMode && g_walFileInitialized ? g_walBytes.size() : kWalHeaderSize;
    if (mainSize > steam_cloud::kMaxBytes ||
        walSize + frames.size() + kWalRecordHeaderSize + sizeof(WalCheckpointV2) > steam_cloud::kMaxBytes)
        return "导入失败。导入后存档会过大，请减少本次导入的装备数量。";

    const auto count = static_cast<uint32_t>(adds.size());
    if (!commitWalFrames(frames, count, kWalOpAdd, g_nextId, "IAGD 导入", true))
        return "导入失败。未能保存装备，已保留导入文件，重启游戏后会自动重试。";
    g_nextId += count;
    g_walRecordCount += count;
    out.reserve(out.size() + count);
    for (auto& rec : adds) {
        g_walItems.emplace(rec.item.id, std::move(rec.payload));
        out.push_back(std::move(rec.item));
    }
    if (g_walRecordCount >= kWalSoftThreshold) {
        g_walNeedsCheckpoint = true;
        checkpointStore(true);
    }
    return nullptr;
}

void checkIagdImport(std::vector<ItemRecord>& out) {
    const auto dir = g_root + "\\import";
    const std::wstring wdir = toWidePath(dir);
    const DWORD attrs = wdir.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wdir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return;
    const auto source = dir + "\\iagd.wal";
    const std::wstring wsource = toWidePath(source);
    const bool cloud = g_importMode == GameCloudState::Enabled;
    if (g_importMode == GameCloudState::Unknown || (cloud && !g_steamAccount)) {
        if (!wsource.empty() && GetFileAttributesW(wsource.c_str()) != INVALID_FILE_ATTRIBUTES)
            g_importMessage = "导入暂缓。无法确定要导入的装备库，请确认当前账号和存档设置后重启游戏。";
        return;
    }

    // 在同一目录原子认领，重试不跨本地/云库或 Steam 账号。Steam 临时回退本地时不投递。
    const auto pending = dir + "\\iagd." + (cloud ? std::to_string(g_steamAccount) : "local") + ".wal";
    const std::wstring wpending = toWidePath(pending);
    if (wpending.empty()) return;
    if (GetFileAttributesW(wpending.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (wsource.empty() || !MoveFileExW(wsource.c_str(), wpending.c_str(), MOVEFILE_WRITE_THROUGH)) {
            if (!missingFile(GetLastError()))
                g_importMessage = "导入失败。无法接收导入文件，请检查文件是否被占用或受写入限制，然后重启游戏。";
            return;
        }
    }
    if (cloud != g_steamMode || !storeWritable() || !g_layoutVerified || g_legacyGuard.active ||
        g_walNeedsCheckpoint || g_walDamaged || g_damaged || (cloud && !steam_cloud::enabled())) {
        g_importMessage = "导入暂缓。当前装备库还不能接收装备，请检查存档状态后重启游戏。";
        return;
    }
    {
        const std::wstring wpath = toWidePath(g_storeDir + "\\return.pending");
        if (wpath.empty() || GetFileAttributesW(wpath.c_str()) != INVALID_FILE_ATTRIBUTES ||
            !missingFile(GetLastError())) {
            g_importMessage = "导入暂缓。请先处理上次未完成的取回，再重启游戏。";
            return;
        }
    }

    // 独占读并预先取得删除权限，提交后只清理已验证的同一个文件。
    HANDLE file = CreateFileW(wpending.c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        g_importMessage = "导入失败。无法打开导入文件，请关闭占用文件的程序并检查文件权限，然后重启游戏。";
        return;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    DWORD got = 0;
    std::vector<uint8_t> bytes;
    if (GetFileInformationByHandle(file, &info) && info.nNumberOfLinks == 1 &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY)) &&
        !info.nFileSizeHigh && info.nFileSizeLow <= steam_cloud::kMaxBytes) {
        bytes.resize(info.nFileSizeLow);
    }
    const auto before = out.size();
    size_t skipped = 0;
    if (bytes.empty() || !ReadFile(file, bytes.data(), info.nFileSizeLow, &got, nullptr) || got != bytes.size()) {
        g_importMessage = "导入失败。无法读取导入文件，原文件已保留。请检查文件是否完整、可读写。";
    } else if (const char* error = importIagd(bytes, out, skipped)) {
        g_importMessage = error;
    } else {
        FILE_DISPOSITION_INFO done{TRUE};
        const size_t added = out.size() - before;
        g_importMessage = cloud ? "云端装备库导入完成。" : "本地装备库导入完成。";
        if (added == 0) {
            g_importMessage += "这批装备共 " + std::to_string(skipped) + " 件，库中都已存在，未重复添加。";
        } else {
            g_importMessage += "新增 " + std::to_string(added) + " 件，跳过已有装备 " + std::to_string(skipped) + " 件。";
            if (cloud) g_importMessage += "请等待 Steam 同步完成。";
        }
        if (!SetFileInformationByHandle(file, FileDispositionInfo, &done, sizeof(done)))
            g_importMessage += "导入文件未能自动清理，请退出游戏后按盒子使用说明移走该文件。";
    }
    CloseHandle(file);
}

}  // namespace

int storeLoadAll(std::vector<ItemRecord>& out) {
    loadStoreRecords(out);
    if (g_checkImport) {
        g_checkImport = false;
        checkIagdImport(out);
        if (!g_importMessage.empty()) logf("STORE %s", g_importMessage.c_str());
    }
    return static_cast<int>(out.size());
}

const std::string& storeImportMessage() { return g_importMessage; }

uint32_t storeAppend(ItemRecord& r) {
    if (!storeWritable() || g_nextId == (std::numeric_limits<uint32_t>::max)()) return 0;
    if (g_walSeq == (std::numeric_limits<uint32_t>::max)()) {
        if (!checkpointStore(true) || g_walSeq == (std::numeric_limits<uint32_t>::max)()) {
            logf("STORE WAL 序号已满且重建基线失败，拒绝回绕写入");
            return 0;
        }
    }
    const uint32_t assigned = g_nextId;
    r.id = assigned;
    const auto started = PerfClock::now();
    std::vector<uint8_t> payload;
    if (!encodeCompactPayload(r, payload) || !fitsNextSnapshot(payload.size())) return 0;
    const auto encoded = PerfClock::now();

    if (!appendWalRecordV2(kWalOpAdd, assigned, payload, "入库")) {
        logf("STORE WAL 入库失败 id=%u，本次不入库", r.id);
        return 0;
    }
    const auto committed = PerfClock::now();

    g_nextId = assigned + 1;
    g_walItems[assigned] = std::move(payload);
    g_walRemoved.erase(assigned);
    ++g_walRecordCount;
    if (g_walRecordCount >= kWalSoftThreshold) g_walNeedsCheckpoint = true;
    if (g_walRecordCount >= kWalHardThreshold) checkpointStore(true);

    logf("PERF STORE 入库 id=%u 模式=%s WAL条数=%zu 编码=%.3fms WAL提交=%.3fms",
         r.id, g_steamMode ? "Steam" : "本地", g_walRecordCount,
         perfMs(encoded - started), perfMs(committed - encoded));
    return r.id;
}

bool storeRemove(uint32_t id) {
    if (g_unsupportedVersion != 0 || g_walMismatch || g_walReadError || g_repairPending ||
        g_rescue.active || g_unreadableIntent ||
        (g_returnIntent && g_returnIntent != id)) return false;
    if (g_steamMode) {
        if (!g_steamLoaded || g_steamReadOnly) return false;
    } else if (g_file == INVALID_HANDLE_VALUE || !g_localMainLoaded) {
        return false;
    }
    if (!liveContains(id)) return false;
    if (g_walSeq == (std::numeric_limits<uint32_t>::max)()) {
        if (g_returnIntent || !checkpointStore(true) || g_walSeq == (std::numeric_limits<uint32_t>::max)()) {
            logf("STORE WAL 序号已满且无法重建基线，拒绝回绕清除 id=%u", id);
            return false;
        }
    }

    const std::vector<uint8_t> empty;
    if (!appendWalRecordV2(kWalOpRemove, id, empty, g_returnIntent ? "取回" : "删除")) {
        logf("STORE WAL 清除失败 id=%u", id);
        return false;
    }

    g_walItems.erase(id);
    if (g_mainPayloads.contains(id)) g_walRemoved.insert(id);
    ++g_walRecordCount;
    if (g_walRecordCount >= kWalSoftThreshold) g_walNeedsCheckpoint = true;

    if (!g_returnIntent) {
        if (liveIsEmpty() || g_walRecordCount >= kWalHardThreshold)
            checkpointStore(true);
    }
    return true;
}

// ---------------------------------------------------------------- 描述缓存与全 SQLite 查询

void descSetTypeResolver(DescTypeResolver resolver) { g_descTypeResolver = resolver; }

void descInterruptQuery() {
    std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
    if (g_queryDb) sqlite3_interrupt(g_queryDb);
}

void descCloseQueryConn() {
    std::lock_guard<std::mutex> fileLock(g_descFileMu);
    closeQueryConnLocked();
}

bool descFill(std::vector<ItemRecord>& items, std::string& stamp) {
    const auto fillStarted = PerfClock::now();
    stamp.clear();
    descCloseQueryConn();

    if (g_layoutVerified) {
        const auto tPrune = PerfClock::now();
        if (sqlite3* writable = openDescDb(g_descFile, SQLITE_OPEN_READWRITE)) {
            if (pruneDescriptions(writable)) compactDescriptions(writable);
            sqlite3_close(writable);
        }
        logPerfMem("desc.prune", perfMs(PerfClock::now() - tPrune));
    }
    if (items.empty()) {
        // 全新用户首次启动或空库重启：主动确保存在干净的空 schema=2 items.desc.db，
        // 避免面板首帧查询因缓存文件尚未创建而误报「索引查询失败（缓存文件可能被占用或损坏）」。
        bool ready = false;
        if (!g_descFile.empty()) {
            if (sqlite3* existing = openDescDb(g_descFile, SQLITE_OPEN_READONLY)) {
                ready = (readDescSchemaVersion(existing) == 2);
                sqlite3_close(existing);
            }
            if (!ready) {
                ready = writeSchemaV2TempAndReplace(
                    g_descFile, 0, [](size_t) -> const ItemRecord* { return nullptr; }, "");
            }
        }
        g_descIdentityBlocked.store(false);
        return ready;
    }
    g_descIdentityBlocked.store(true);

    // items 由 lib::init 按 id 升序传入，正常直接二分定位（零 50 万项哈希表开销）；无序时回退哈希表
    const auto tIdx = PerfClock::now();
    bool sortedById = true;
    for (size_t i = 1; i < items.size(); ++i) {
        if (items[i].id < items[i - 1].id) {
            sortedById = false;
            break;
        }
    }
    std::unordered_map<uint32_t, size_t> idxMap;
    if (!sortedById) {
        idxMap.reserve(items.size() * 2);
        for (size_t i = 0; i < items.size(); ++i) idxMap[items[i].id] = i;
    }
    auto findIndexById = [&](uint32_t id) -> size_t {
        if (sortedById) {
            auto it = std::lower_bound(items.begin(), items.end(), id,
                                       [](const ItemRecord& x, uint32_t k) { return x.id < k; });
            return (it != items.end() && it->id == id) ? static_cast<size_t>(it - items.begin()) : items.size();
        }
        auto it = idxMap.find(id);
        return (it != idxMap.end()) ? it->second : items.size();
    };
    logPerfMem("desc.buildIndex", perfMs(PerfClock::now() - tIdx));

    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READONLY);
    int schemaVer = db ? readDescSchemaVersion(db) : 0;

    // 路径 1：已是 schema=2 —— 仅把轻量元数据（name/level/bitmap）回填给内存骨架，
    // 只检查属性块长度，不把文本或属性解析进内存；同时补齐缺失或元数据漂移的行。
    if (db && schemaVer == 2) {
        bool ok = true;
        std::string statsVer;
        {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT k,v FROM meta WHERE k IN ('data_stamp','vault_id','stats_ver')", -1, &st, nullptr) ==
                SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const char* k = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
                    const char* v = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                    if (!k || !v) continue;
                    if (strcmp(k, "data_stamp") == 0) {
                        stamp = v;
                    } else if (strcmp(k, "stats_ver") == 0) {
                        statsVer = v;
                    } else if (strcmp(k, "vault_id") == 0 && v[0] != '\0') {
                        const uint64_t dbVault = std::strtoull(v, nullptr, 10);
                        if (dbVault != 0 && g_vaultId != 0 && dbVault != g_vaultId) {
                            logf("DESC 检测到描述缓存属于不同库（db=%llu cur=%llu），将重建干净骨架",
                                 static_cast<unsigned long long>(dbVault),
                                 static_cast<unsigned long long>(g_vaultId));
                            ok = false;
                        }
                    }
                }
                sqlite3_finalize(st);
            } else {
                ok = false;
            }
        }
        std::vector<uint8_t> seen(items.size(), 0);
        std::vector<size_t> drifted;
        size_t descRows = 0;
        size_t withoutDetails = 0;
        const auto tDesc = PerfClock::now();
        if (ok) {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db,
                                   "SELECT d.id,d.name,d.level_req,d.bitmap,d.hardcore,d.flags,d.type_label,"
                                   "length(t.lines_blob),d.content_key FROM item_desc d LEFT JOIN item_detail t ON t.id=d.id",
                                   -1, &st, nullptr) == SQLITE_OK) {
                int rc = SQLITE_OK;
                while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
                    const size_t pos = findIndexById(static_cast<uint32_t>(sqlite3_column_int64(st, 0)));
                    if (pos >= items.size()) continue;
                    ItemRecord& r = items[pos];
                    Hash128 key;
                    if (!descIdentity(r, key) || sqlite3_column_bytes(st, 8) != sizeof(key) ||
                        !sqlite3_column_blob(st, 8) ||
                        memcmp(sqlite3_column_blob(st, 8), &key, sizeof(key)) != 0) {
                        // 按缺行处理，同时替换检索文本、属性和详情，不能只更正名称。
                        r.name.clear();
                        r.level = 0;
                        r.bitmapName.clear();
                        r.lines.clear();
                        continue;
                    }
                    if (const unsigned char* nm = sqlite3_column_text(st, 1))
                        r.name = reinterpret_cast<const char*>(nm);
                    r.level = static_cast<uint32_t>(sqlite3_column_int64(st, 2));
                    if (const unsigned char* bm = sqlite3_column_text(st, 3))
                        r.bitmapName = reinterpret_cast<const char*>(bm);
                    const int dbHc = sqlite3_column_int(st, 4);
                    const uint32_t dbFlags = static_cast<uint32_t>(sqlite3_column_int64(st, 5));
                    const char* dbType = reinterpret_cast<const char*>(sqlite3_column_text(st, 6));
                    const std::string_view curType = resolveDescTypeLabel(r);
                    if (dbHc != (r.hardcore ? 1 : 0) || dbFlags != descItemFlags(r) ||
                        !dbType || curType != dbType) {
                        drifted.push_back(pos);
                    }
                    seen[pos] = 1;
                    ++descRows;
                    // 空描述只编码一个值为 0 的行数。缺行或 NULL 的长度也按 0 处理。
                    if (sqlite3_column_int(st, 7) <= 1) ++withoutDetails;
                }
                ok = (rc == SQLITE_DONE);
                sqlite3_finalize(st);
            } else {
                ok = false;
            }
        }
        sqlite3_close(db);
        db = nullptr;

        if (ok) {
            {
                char extra[128] = {};
                snprintf(extra, sizeof(extra), "schema=2 rows=%zu drifted=%zu", descRows, drifted.size());
                logPerfMem("desc.itemDesc", perfMs(PerfClock::now() - tDesc), extra);
            }
            std::vector<size_t> missing;
            for (size_t i = 0; i < items.size(); ++i) {
                if (!seen[i]) {
                    items[i].name = text::displayName(items[i]);
                    missing.push_back(i);
                } else if (items[i].name.empty()) {
                    items[i].name = text::displayName(items[i]);
                }
            }
            const bool needReindexStats = (statsVer != kDescStatsVersion);
            bool synced = missing.empty() && drifted.empty() && !needReindexStats;
            if (!missing.empty() || !drifted.empty() || needReindexStats) {
                const auto tSync = PerfClock::now();
                std::lock_guard<std::mutex> fileLock(g_descFileMu);
                closeQueryConnLocked();
                if (sqlite3* wdb = openDescDb(g_descFile, SQLITE_OPEN_READWRITE)) {
                    bool syncOk = exec(wdb, "BEGIN");
                    if (syncOk && !drifted.empty()) {
                        sqlite3_stmt* su = nullptr;
                        syncOk = sqlite3_prepare_v2(
                                     wdb, "UPDATE item_desc SET hardcore=?,flags=?,type_label=? WHERE id=?", -1,
                                     &su, nullptr) == SQLITE_OK;
                        for (size_t pos : drifted) {
                            if (!syncOk) break;
                            const ItemRecord& r = items[pos];
                            const std::string_view typeSv = resolveDescTypeLabel(r);
                            sqlite3_bind_int(su, 1, r.hardcore ? 1 : 0);
                            sqlite3_bind_int64(su, 2, descItemFlags(r));
                            sqlite3_bind_text(su, 3, typeSv.data(), static_cast<int>(typeSv.size()), SQLITE_STATIC);
                            sqlite3_bind_int64(su, 4, r.id);
                            if (sqlite3_step(su) != SQLITE_DONE) syncOk = false;
                            sqlite3_reset(su);
                        }
                        sqlite3_finalize(su);
                    }
                    if (syncOk && !missing.empty()) {
                        sqlite3_stmt* sDesc = nullptr;
                        sqlite3_stmt* sStat = nullptr;
                        sqlite3_stmt* sDet = nullptr;
                        syncOk = sqlite3_prepare_v2(
                                     wdb,
                                     "INSERT OR REPLACE INTO item_desc(id,hardcore,level_req,rarity_idx,rarity_cls,"
                                     "type_label,flags,name,name_lines,bitmap,search_text,content_key) "
                                     "VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
                                     -1, &sDesc, nullptr) == SQLITE_OK &&
                                 sqlite3_prepare_v2(wdb, "INSERT OR REPLACE INTO item_stats(id,stats_blob) VALUES(?,?)",
                                                    -1, &sStat, nullptr) == SQLITE_OK &&
                                 sqlite3_prepare_v2(wdb, "INSERT OR REPLACE INTO item_detail(id,lines_blob) VALUES(?,?)",
                                                    -1, &sDet, nullptr) == SQLITE_OK;
                        std::string searchText;
                        std::vector<uint8_t> emptyBlob;
                        descEncodeLinesBlob({}, emptyBlob);
                        for (size_t pos : missing) {
                            if (!syncOk) break;
                            const ItemRecord& r = items[pos];
                            const std::string dispName = text::displayName(r);
                            const std::string_view typeSv = resolveDescTypeLabel(r);
                            descBuildSearchText(r, dispName, searchText);
                            sqlite3_bind_int64(sDesc, 1, r.id);
                            sqlite3_bind_int(sDesc, 2, r.hardcore ? 1 : 0);
                            sqlite3_bind_int64(sDesc, 3, r.level);
                            sqlite3_bind_int(sDesc, 4, query::rarityIndex(r));
                            sqlite3_bind_int64(sDesc, 5, text::rarityOf(r));
                            sqlite3_bind_text(sDesc, 6, typeSv.data(), static_cast<int>(typeSv.size()), SQLITE_STATIC);
                            sqlite3_bind_int64(sDesc, 7, descItemFlags(r));
                            sqlite3_bind_text(sDesc, 8, dispName.data(), static_cast<int>(dispName.size()),
                                              SQLITE_STATIC);
                            sqlite3_bind_int64(sDesc, 9, descCountLabelLines(dispName));
                            sqlite3_bind_text(sDesc, 10, r.bitmapName.data(),
                                              static_cast<int>(r.bitmapName.size()), SQLITE_STATIC);
                            sqlite3_bind_text(sDesc, 11, searchText.data(), static_cast<int>(searchText.size()),
                                              SQLITE_STATIC);
                            if (!bindDescIdentity(sDesc, 12, r) || sqlite3_step(sDesc) != SQLITE_DONE) syncOk = false;
                            sqlite3_reset(sDesc);
                            if (syncOk) {
                                sqlite3_bind_int64(sStat, 1, r.id);
                                sqlite3_bind_blob(sStat, 2, emptyBlob.data(), static_cast<int>(emptyBlob.size()),
                                                  SQLITE_STATIC);
                                if (sqlite3_step(sStat) != SQLITE_DONE) syncOk = false;
                                sqlite3_reset(sStat);
                            }
                            if (syncOk) {
                                sqlite3_bind_int64(sDet, 1, r.id);
                                sqlite3_bind_blob(sDet, 2, emptyBlob.data(), static_cast<int>(emptyBlob.size()),
                                                  SQLITE_STATIC);
                                if (sqlite3_step(sDet) != SQLITE_DONE) syncOk = false;
                                sqlite3_reset(sDet);
                            }
                        }
                        sqlite3_finalize(sDesc);
                        sqlite3_finalize(sStat);
                        sqlite3_finalize(sDet);
                    }
                    if (syncOk && needReindexStats) {
                        // C04：数字/区间解析规则升级后，直接用库内已有 lines_blob 本地重算 item_stats，无需进游戏重刷
                        sqlite3_stmt* sRead = nullptr;
                        sqlite3_stmt* sUpd = nullptr;
                        if (sqlite3_prepare_v2(wdb, "SELECT id,lines_blob FROM item_detail", -1, &sRead, nullptr) == SQLITE_OK &&
                            sqlite3_prepare_v2(wdb, "INSERT OR REPLACE INTO item_stats(id,stats_blob) VALUES(?,?)", -1, &sUpd, nullptr) == SQLITE_OK) {
                            std::vector<TextLine> decodedLines;
                            std::vector<uint8_t> newStatsBlob;
                            int rc = SQLITE_OK;
                            while (syncOk && (rc = sqlite3_step(sRead)) == SQLITE_ROW) {
                                const sqlite3_int64 rowId = sqlite3_column_int64(sRead, 0);
                                const auto* blobPtr = static_cast<const uint8_t*>(sqlite3_column_blob(sRead, 1));
                                const int blobLen = sqlite3_column_bytes(sRead, 1);
                                decodedLines.clear();
                                if (blobPtr && blobLen > 0) descDecodeLinesBlob(blobPtr, static_cast<size_t>(blobLen), decodedLines);
                                descEncodeStatsBlob(decodedLines, newStatsBlob);
                                sqlite3_bind_int64(sUpd, 1, rowId);
                                sqlite3_bind_blob(sUpd, 2, newStatsBlob.data(), static_cast<int>(newStatsBlob.size()), SQLITE_STATIC);
                                if (sqlite3_step(sUpd) != SQLITE_DONE) syncOk = false;
                                sqlite3_reset(sUpd);
                            }
                            if (rc != SQLITE_DONE && syncOk) syncOk = false;
                        } else {
                            syncOk = false;
                        }
                        sqlite3_finalize(sRead);
                        sqlite3_finalize(sUpd);
                        if (syncOk) {
                            sqlite3_stmt* sm = nullptr;
                            if (sqlite3_prepare_v2(wdb, "INSERT OR REPLACE INTO meta(k,v) VALUES('stats_ver',?)", -1, &sm, nullptr) == SQLITE_OK) {
                                sqlite3_bind_text(sm, 1, kDescStatsVersion, -1, SQLITE_STATIC);
                                if (sqlite3_step(sm) != SQLITE_DONE) syncOk = false;
                                sqlite3_finalize(sm);
                            } else {
                                syncOk = false;
                            }
                        }
                    }
                    synced = exec(wdb, syncOk ? "COMMIT" : "ROLLBACK") && syncOk;
                    if (synced) ++g_descMutationEpoch;
                    sqlite3_close(wdb);
                    logf("DESC v2 同步完成：补齐 %zu 件，校正 %zu 件，重算数值索引=%d，用时=%.3fms",
                         missing.size(), drifted.size(), needReindexStats ? 1 : 0, perfMs(PerfClock::now() - tSync));
                }
            }
            if (!synced) {
                stamp.clear();
                logf("DESC 缓存身份同步失败，暂停读取旧索引，请刷新缓存");
                return false;
            }
            g_descIdentityBlocked.store(false);
            char extra[128] = {};
            snprintf(extra, sizeof(extra), "schema=2 matched=%zu/%zu missing=%zu",
                     descRows, items.size(), missing.size());
            logPerfMem("desc.total", perfMs(PerfClock::now() - fillStarted), extra);
            if (withoutDetails || !missing.empty()) {
                stamp.clear();
                logf("DESC v2 有 %zu/%zu 件缺少属性文本，保留列表索引并提示刷新缓存",
                     withoutDetails + missing.size(), items.size());
            } else {
                logf("DESC v2 已就绪：%zu/%zu 件（内存免常驻属性行）", descRows, items.size());
            }
            return !stamp.empty();
        }
        // schema=2 读取异常则落入下方重建骨架
        schemaVer = 0;
        stamp.clear();
    }

    // 路径 2：旧版 schema=1（item_desc + item_line）—— 读取并自动原子升级为 schema=2，然后释放内存 lines
    if (db && schemaVer == 1) {
        bool ok = true;
        {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT k,v FROM meta WHERE k IN ('data_stamp','vault_id')", -1, &st, nullptr) ==
                SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const char* k = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
                    const char* v = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                    if (!k || !v) continue;
                    if (strcmp(k, "data_stamp") == 0) {
                        stamp = v;
                    } else if (strcmp(k, "vault_id") == 0 && v[0] != '\0') {
                        const uint64_t dbVault = std::strtoull(v, nullptr, 10);
                        if (dbVault != 0 && g_vaultId != 0 && dbVault != g_vaultId) {
                            logf("DESC 检测到描述缓存属于不同库（db=%llu cur=%llu），将重建干净骨架",
                                 static_cast<unsigned long long>(dbVault),
                                 static_cast<unsigned long long>(g_vaultId));
                            ok = false;
                        }
                    }
                }
                sqlite3_finalize(st);
            } else {
                ok = false;
            }
        }
        if (ok) {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT id,name,level_req,bitmap FROM item_desc", -1, &st, nullptr) ==
                SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const size_t pos = findIndexById(static_cast<uint32_t>(sqlite3_column_int64(st, 0)));
                    if (pos >= items.size()) continue;
                    ItemRecord& r = items[pos];
                    if (const unsigned char* nm = sqlite3_column_text(st, 1))
                        r.name = reinterpret_cast<const char*>(nm);
                    r.level = static_cast<uint32_t>(sqlite3_column_int64(st, 2));
                    if (const unsigned char* bm = sqlite3_column_text(st, 3))
                        r.bitmapName = reinterpret_cast<const char*>(bm);
                }
                sqlite3_finalize(st);
            } else {
                ok = false;
            }
        }
        if (ok) {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT item_id,cls,text FROM item_line ORDER BY item_id,ord", -1, &st,
                                   nullptr) == SQLITE_OK) {
                uint32_t lastId = 0;
                ItemRecord* lastItem = nullptr;
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const uint32_t itemId = static_cast<uint32_t>(sqlite3_column_int64(st, 0));
                    if (itemId != lastId) {
                        lastId = itemId;
                        const size_t pos = findIndexById(itemId);
                        lastItem = (pos < items.size()) ? &items[pos] : nullptr;
                    }
                    if (!lastItem) continue;
                    TextLine l;
                    l.cls = static_cast<uint32_t>(sqlite3_column_int64(st, 1));
                    if (const unsigned char* t = sqlite3_column_text(st, 2))
                        l.text = reinterpret_cast<const char*>(t);
                    lastItem->lines.push_back(std::move(l));
                }
                sqlite3_finalize(st);
            } else {
                ok = false;
            }
        }
        sqlite3_close(db);
        db = nullptr;

        if (ok) {
            for (auto& r : items) r.name = text::displayName(r);
            const auto tUpgrade = PerfClock::now();
            const bool upgraded = writeSchemaV2TempAndReplace(
                g_descFile, items.size(), [&](size_t i) { return &items[i]; }, stamp);
            // 升级落盘后释放全部 lines 内存，只保留轻量元数据
            for (auto& r : items) {
                std::vector<TextLine>().swap(r.lines);
            }
            logf("DESC 自动升级 schema=1 → schema=2：%zu 件 成功=%d 用时=%.3fms",
                 items.size(), upgraded ? 1 : 0, perfMs(PerfClock::now() - tUpgrade));
            logPerfMem("desc.total", perfMs(PerfClock::now() - fillStarted), "upgraded=1->2");
            if (!upgraded) stamp.clear();
            return !stamp.empty();
        }
        stamp.clear();
    }

    if (db) {
        sqlite3_close(db);
        db = nullptr;
    }

    // 路径 3：缓存缺失或损坏 —— 用主档骨架立建 schema=2 索引库（stamp 为空，面板仍会提示刷新缓存，但所有装备立刻可查）
    logf("DESC 缓存缺失或不可用，按主档骨架建立 schema=2 索引（%zu 件，面板会提示刷新缓存）", items.size());
    for (auto& r : items) {
        std::vector<TextLine>().swap(r.lines);
        r.level = 0;
        r.name.clear();
        r.name = text::displayName(r);
        r.bitmapName.clear();
    }
    stamp.clear();
    if (!g_descFile.empty()) {
        writeSchemaV2TempAndReplace(
            g_descFile, items.size(), [&](size_t i) { return &items[i]; }, "");
    }
    logPerfMem("desc.total", perfMs(PerfClock::now() - fillStarted), "skeleton=1");
    return false;
}

bool descRebuild(const ItemList& items, const std::string& stamp, bool keepUnrefreshed) {
    if (g_descFile.empty()) return false;
    return writeSchemaV2TempAndReplace(
        g_descFile, items.size(), [&](size_t i) { return items[i].get(); }, stamp, keepUnrefreshed);
}

bool descRebuildStartAsync(std::shared_ptr<const ItemList> items, const std::string& stamp, bool keepUnrefreshed) {
    if (g_descFile.empty() || !items) return false;
    std::thread oldWorker;
    {
        std::lock_guard<std::mutex> lk(g_descAsync.mu);
        if (g_descAsync.running) return false;
        if (g_descAsync.worker.joinable()) oldWorker = std::move(g_descAsync.worker);
        g_descAsync.active = true;
        g_descAsync.running = true;
        g_descAsync.ok = false;
        g_descAsync.elapsedMs = 0.0;
    }
    if (oldWorker.joinable()) oldWorker.join();

    // C01：在主线程一次性按去重 baseRecord 冻结类型标签，后台线程零访问可变 ARZ 全局状态
    std::unordered_map<std::string, std::string_view> frozenTypes;
    frozenTypes.reserve((std::min)(items->size(), static_cast<size_t>(16384)) * 2 + 16);
    for (const auto& ptr : *items) {
        if (!ptr) continue;
        if (frozenTypes.find(ptr->baseRecord) == frozenTypes.end()) {
            frozenTypes.emplace(ptr->baseRecord, resolveDescTypeLabel(*ptr));
        }
    }

    // C02：记录当前描述库路径、库 ID 与变更代次，若后台写盘期间发生增量写/切库则拒绝旧快照覆盖
    std::string targetPath;
    uint64_t startEpoch = 0;
    uint64_t startVaultId = 0;
    {
        std::lock_guard<std::mutex> fileLock(g_descFileMu);
        targetPath = g_descFile;
        startEpoch = g_descMutationEpoch;
        startVaultId = g_vaultId;
    }

    std::thread t([items = std::move(items), frozenTypes = std::move(frozenTypes), targetPath = std::move(targetPath),
                   stamp, keepUnrefreshed, startEpoch, startVaultId]() {
        const auto started = PerfClock::now();
        const bool ok = writeSchemaV2TempAndReplace(
            targetPath, items->size(), [&](size_t i) { return (*items)[i].get(); }, stamp, keepUnrefreshed,
            &frozenTypes, &startEpoch, startVaultId);
        const double ms = perfMs(PerfClock::now() - started);
        std::lock_guard<std::mutex> lk(g_descAsync.mu);
        g_descAsync.ok = ok;
        g_descAsync.elapsedMs = ms;
        g_descAsync.running = false;
    });
    {
        std::lock_guard<std::mutex> lk(g_descAsync.mu);
        g_descAsync.worker = std::move(t);
    }
    return true;
}

bool descRebuildPoll(bool& running, bool& ok, double* elapsedMs) {
    std::thread toJoin;
    bool finished = false;
    {
        std::lock_guard<std::mutex> lk(g_descAsync.mu);
        if (!g_descAsync.active) {
            running = false;
            ok = false;
            return false;
        }
        if (g_descAsync.running) {
            running = true;
            ok = false;
            return true;
        }
        running = false;
        ok = g_descAsync.ok;
        if (elapsedMs) *elapsedMs = g_descAsync.elapsedMs;
        g_descAsync.active = false;
        if (g_descAsync.worker.joinable()) toJoin = std::move(g_descAsync.worker);
        finished = true;
    }
    if (finished && toJoin.joinable()) toJoin.join();
    return true;
}

bool descUpsert(const ItemRecord& r, const std::string& stamp) {
    if (g_descFile.empty()) return false;
    const auto started = PerfClock::now();
    std::lock_guard<std::mutex> fileLock(g_descFileMu);
    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) {
        logf("DESC 增量写打不开：%s", g_descFile.c_str());
        return false;
    }
    int schema = readDescSchemaVersion(db);
    bool ok = true;
    if (schema == 0) {
        exec(db, "PRAGMA page_size=8192");
        ok = createSchemaV2Tables(db) && createSchemaV2Indexes(db);
        if (ok) {
            sqlite3_stmt* sm = nullptr;
            if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(k,v) VALUES(?,?)", -1, &sm, nullptr) ==
                SQLITE_OK) {
                const char* initMeta[2][2] = {{"schema", kDescSchemaVersion}, {"stats_ver", kDescStatsVersion}};
                for (auto& p : initMeta) {
                    sqlite3_bind_text(sm, 1, p[0], -1, SQLITE_STATIC);
                    sqlite3_bind_text(sm, 2, p[1], -1, SQLITE_STATIC);
                    if (sqlite3_step(sm) != SQLITE_DONE) ok = false;
                    sqlite3_reset(sm);
                }
                sqlite3_finalize(sm);
            } else {
                ok = false;
            }
        }
        schema = 2;
    }

    // 空库存启动会跳过 descFill，旧版空表首次增量写时仍需补列。
    if (ok && schema == 2 &&
        sqlite3_table_column_metadata(db, nullptr, "item_desc", "content_key", nullptr, nullptr, nullptr,
                                      nullptr, nullptr) != SQLITE_OK)
        ok = exec(db, "ALTER TABLE item_desc ADD COLUMN content_key BLOB");
    const auto schemaReady = PerfClock::now();
    if (ok) ok = pruneDescriptions(db);
    const auto pruned = PerfClock::now();
    if (ok) ok = exec(db, "BEGIN");

    if (ok && schema == 2) {
        const std::string dispName = text::displayName(r);
        const uint32_t rarCls = text::rarityOf(r);
        const int rarIdx = query::rarityIndex(r);
        const std::string_view typeSv = resolveDescTypeLabel(r);
        const uint32_t flags = descItemFlags(r);
        const uint32_t nameLines = descCountLabelLines(dispName);
        std::string searchText;
        std::vector<uint8_t> statsBlob;
        std::vector<uint8_t> linesBlob;
        descBuildSearchText(r, dispName, searchText);
        descEncodeStatsBlob(r.lines, statsBlob);
        descEncodeLinesBlob(r.lines, linesBlob);

        sqlite3_stmt* sDesc = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "INSERT OR REPLACE INTO item_desc(id,hardcore,level_req,rarity_idx,rarity_cls,type_label,"
                "flags,name,name_lines,bitmap,search_text,content_key) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
                -1, &sDesc, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(sDesc, 1, r.id);
            sqlite3_bind_int(sDesc, 2, r.hardcore ? 1 : 0);
            sqlite3_bind_int64(sDesc, 3, r.level);
            sqlite3_bind_int(sDesc, 4, rarIdx);
            sqlite3_bind_int64(sDesc, 5, rarCls);
            sqlite3_bind_text(sDesc, 6, typeSv.data(), static_cast<int>(typeSv.size()), SQLITE_STATIC);
            sqlite3_bind_int64(sDesc, 7, flags);
            sqlite3_bind_text(sDesc, 8, dispName.data(), static_cast<int>(dispName.size()), SQLITE_STATIC);
            sqlite3_bind_int64(sDesc, 9, nameLines);
            sqlite3_bind_text(sDesc, 10, r.bitmapName.data(), static_cast<int>(r.bitmapName.size()), SQLITE_STATIC);
            sqlite3_bind_text(sDesc, 11, searchText.data(), static_cast<int>(searchText.size()), SQLITE_STATIC);
            ok = bindDescIdentity(sDesc, 12, r) && sqlite3_step(sDesc) == SQLITE_DONE;
            sqlite3_finalize(sDesc);
        } else {
            ok = false;
        }
        if (ok) {
            sqlite3_stmt* sStat = nullptr;
            if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO item_stats(id,stats_blob) VALUES(?,?)", -1, &sStat,
                                   nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(sStat, 1, r.id);
                sqlite3_bind_blob(sStat, 2, statsBlob.data(), static_cast<int>(statsBlob.size()), SQLITE_STATIC);
                ok = sqlite3_step(sStat) == SQLITE_DONE;
                sqlite3_finalize(sStat);
            } else {
                ok = false;
            }
        }
        if (ok) {
            sqlite3_stmt* sDet = nullptr;
            if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO item_detail(id,lines_blob) VALUES(?,?)", -1, &sDet,
                                   nullptr) == SQLITE_OK) {
                sqlite3_bind_int64(sDet, 1, r.id);
                sqlite3_bind_blob(sDet, 2, linesBlob.data(), static_cast<int>(linesBlob.size()), SQLITE_STATIC);
                ok = sqlite3_step(sDet) == SQLITE_DONE;
                sqlite3_finalize(sDet);
            } else {
                ok = false;
            }
        }
    } else if (ok && schema == 1) {
        // 极端兜底：兼容未升级的 schema=1 旧库
        ok = execId(db, "DELETE FROM item_desc WHERE id=?", r.id) &&
             execId(db, "DELETE FROM item_line WHERE item_id=?", r.id);
        if (ok) {
            sqlite3_stmt* si = nullptr;
            ok = sqlite3_prepare_v2(db, "INSERT INTO item_desc(id,name,rarity,level_req,bitmap) VALUES(?,?,?,?,?)",
                                    -1, &si, nullptr) == SQLITE_OK;
            if (ok) {
                sqlite3_bind_int64(si, 1, r.id);
                sqlite3_bind_text(si, 2, r.name.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(si, 3, 0);
                sqlite3_bind_int64(si, 4, r.level);
                sqlite3_bind_text(si, 5, r.bitmapName.c_str(), -1, SQLITE_TRANSIENT);
                ok = sqlite3_step(si) == SQLITE_DONE;
            }
            sqlite3_finalize(si);
        }
        if (ok) {
            sqlite3_stmt* sl = nullptr;
            ok = sqlite3_prepare_v2(db, "INSERT INTO item_line(item_id,ord,cls,text) VALUES(?,?,?,?)", -1, &sl,
                                    nullptr) == SQLITE_OK;
            if (ok) {
                for (size_t i = 0; i < r.lines.size() && ok; ++i) {
                    sqlite3_bind_int64(sl, 1, r.id);
                    sqlite3_bind_int64(sl, 2, static_cast<sqlite3_int64>(i));
                    sqlite3_bind_int64(sl, 3, r.lines[i].cls);
                    sqlite3_bind_text(sl, 4, r.lines[i].text.c_str(), -1, SQLITE_TRANSIENT);
                    ok = sqlite3_step(sl) == SQLITE_DONE;
                    sqlite3_reset(sl);
                }
            }
            sqlite3_finalize(sl);
        }
    }

    if (ok) {
        // C03：单件增量更新绝不覆盖已有其他旧装备的全库 data_stamp；仅当库内没有其他行时才写入全局指纹
        bool hasOtherRows = false;
        sqlite3_stmt* sChk = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT EXISTS(SELECT 1 FROM item_desc WHERE id != ?)", -1, &sChk, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(sChk, 1, r.id);
            if (sqlite3_step(sChk) == SQLITE_ROW) hasOtherRows = (sqlite3_column_int(sChk, 0) != 0);
            else ok = false;
            sqlite3_finalize(sChk);
        } else {
            ok = false;
        }
        if (ok && !hasOtherRows) {
            sqlite3_stmt* sm = nullptr;
            ok = sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(k,v) VALUES(?,?)", -1, &sm, nullptr) == SQLITE_OK;
            if (ok) {
                const std::string vaultStr = g_vaultId ? std::to_string(g_vaultId) : std::string();
                const char* kv[2][2] = {{"data_stamp", stamp.c_str()}, {"vault_id", vaultStr.c_str()}};
                for (auto& p : kv) {
                    sqlite3_bind_text(sm, 1, p[0], -1, SQLITE_STATIC);
                    sqlite3_bind_text(sm, 2, p[1], -1, SQLITE_TRANSIENT);
                    if (sqlite3_step(sm) != SQLITE_DONE) ok = false;
                    sqlite3_reset(sm);
                }
            }
            sqlite3_finalize(sm);
        }
    }

    const auto rowsWritten = PerfClock::now();
    if (sqlite3_get_autocommit(db) == 0) ok = exec(db, ok ? "COMMIT" : "ROLLBACK") && ok;
    if (ok) ++g_descMutationEpoch;
    sqlite3_close(db);
    logf("PERF DESC 增量写 id=%u 行=%zu 成功=%d 打开和建表=%.3fms 清理检查=%.3fms "
         "写行=%.3fms 事务和关闭=%.3fms",
         r.id, r.lines.size(), ok, perfMs(schemaReady - started), perfMs(pruned - schemaReady),
         perfMs(rowsWritten - pruned), perfMs(PerfClock::now() - rowsWritten));
    if (!ok) logf("DESC 增量写失败 id=%u（装备本体已存，刷新缓存可重建）", r.id);
    return ok;
}

bool descDelete(uint32_t id) {
    if (g_descFile.empty()) return true;
    std::lock_guard<std::mutex> fileLock(g_descFileMu);
    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READWRITE);
    if (!db) {
        const std::wstring wdesc = toWidePath(g_descFile);
        const DWORD attrs = wdesc.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wdesc.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES && missingFile(GetLastError())) return true;
        g_descNeedsPrune = true;
        return false;
    }
    const int schema = readDescSchemaVersion(db);
    bool ok = exec(db, "BEGIN");
    if (ok) ok = execId(db, "DELETE FROM item_desc WHERE id=?", id);
    if (ok && schema == 1) {
        ok = execId(db, "DELETE FROM item_line WHERE item_id=?", id);
    } else if (ok && schema == 2) {
        ok = execId(db, "DELETE FROM item_stats WHERE id=?", id) &&
             execId(db, "DELETE FROM item_detail WHERE id=?", id);
    }
    if (sqlite3_get_autocommit(db) == 0) ok = exec(db, ok ? "COMMIT" : "ROLLBACK") && ok;
    if (ok) ++g_descMutationEpoch;
    if (ok && pruneDescriptions(db)) {
        // 如即将 VACUUM，先释放常驻只读查询连接避免 Windows 锁冲突
        sqlite3_stmt* chk = nullptr;
        bool needVacuum = false;
        if (sqlite3_prepare_v2(db, "SELECT page_count, freelist_count FROM pragma_page_count(), pragma_freelist_count()",
                               -1, &chk, nullptr) == SQLITE_OK) {
            if (sqlite3_step(chk) == SQLITE_ROW) {
                const auto pages = sqlite3_column_int64(chk, 0);
                const auto free = sqlite3_column_int64(chk, 1);
                needVacuum = free >= 16 && free >= pages - free;
            }
            sqlite3_finalize(chk);
        }
        if (needVacuum) {
            {
                std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
                if (g_queryDb) sqlite3_interrupt(g_queryDb);
            }
            std::scoped_lock execLock(g_queryExecMu, g_pointExecMu);
            closeReadersLocked();
            compactDescriptions(db);
        }
    }
    sqlite3_close(db);
    if (!ok) {
        g_descNeedsPrune = true;
        logf("DESC 删除失败 id=%u，下次打开缓存时补清", id);
    }
    return ok;
}

bool descListTypes(bool hardcore, std::vector<std::string>& outTypes, size_t* modeCount) {
    outTypes.clear();
    if (modeCount) *modeCount = 0;
    std::lock_guard<std::mutex> execLock(g_queryExecMu);
    sqlite3* db = ensureQueryConnLocked();
    if (!db) return false;

    bool ok = true;
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT DISTINCT type_label FROM item_desc WHERE hardcore=? ORDER BY type_label",
                               -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(st, 1, hardcore ? 1 : 0);
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
                if (const unsigned char* s = sqlite3_column_text(st, 0))
                    outTypes.emplace_back(reinterpret_cast<const char*>(s));
            }
            if (rc != SQLITE_DONE) ok = false;
            sqlite3_finalize(st);
        } else {
            ok = false;
        }
    }
    if (ok && modeCount) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT count(*) FROM item_desc WHERE hardcore=?", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(st, 1, hardcore ? 1 : 0);
            if (sqlite3_step(st) == SQLITE_ROW)
                *modeCount = static_cast<size_t>(sqlite3_column_int64(st, 0));
            else
                ok = false;
            sqlite3_finalize(st);
        } else {
            ok = false;
        }
    }
    return ok;
}

bool descQueryIds(const DescQueryParams& params, DescQueryIdsResult& out) {
    out = {};
    std::lock_guard<std::mutex> execLock(g_queryExecMu);
    sqlite3* db = ensureQueryConnLocked(&out.error, &out.sqliteRc);
    if (!db) return false;

    auto failQuery = [&](int rc, const char* stage) {
        out.ids.clear();
        out.sqliteRc = rc;
        out.error = classifyDescSqliteError(rc, g_descFile);
        logf("DESC 查询%s失败 rc=%d err=%d：%s", stage, rc, static_cast<int>(out.error), sqlite3_errmsg(db));
        dropQueryConnLocked();
        return false;
    };

    // 统计当前模式总件数（走 idx_hc_* 覆盖索引，极快）
    {
        sqlite3_stmt* st = nullptr;
        const int prepRc = sqlite3_prepare_v2(db, "SELECT count(*) FROM item_desc WHERE hardcore=?", -1, &st, nullptr);
        if (prepRc == SQLITE_OK) {
            sqlite3_bind_int(st, 1, params.hardcore ? 1 : 0);
            const int rc = sqlite3_step(st);
            if (rc == SQLITE_ROW) {
                out.modeCount = static_cast<size_t>(sqlite3_column_int64(st, 0));
            } else if (rc == SQLITE_INTERRUPT) {
                out.interrupted = true;
                sqlite3_finalize(st);
                return false;
            } else {
                sqlite3_finalize(st);
                return failQuery(rc, "计数");
            }
            sqlite3_finalize(st);
        } else {
            return failQuery(prepRc, "计数prepare");
        }
    }

    // 稀有度掩码与等级短路
    bool allRar = true;
    int rarCount = 0;
    for (int i = 0; i < 5; ++i) {
        if (params.rar[i]) ++rarCount;
        else allRar = false;
    }
    if (rarCount == 0 || params.levelMin > params.levelMax) {
        out.ok = true;
        return true;
    }

    // 解析空格分词（与 panel_model::textMatches 完全一致）
    std::vector<std::string> tokens;
    {
        const char* s = params.search.data();
        const char* end = s + params.search.size();
        while (s < end) {
            while (s < end && *s == ' ') ++s;
            if (s >= end) break;
            const char* e = s;
            while (e < end && *e != ' ') ++e;
            tokens.push_back(descToLowerAscii(std::string_view(s, static_cast<size_t>(e - s))));
            s = e;
        }
    }
    const std::string statLc = descToLowerAscii(params.statName);
    const bool hasStat = !statLc.empty();
    const bool rangeActive = (params.statMin != -999999) || (params.statMax != 999999);
    const bool hasTextScan = !tokens.empty() || hasStat;

    // 只要涉及文本/属性扫描，始终用 +d.hardcore 走主键顺序扫描，避免二级索引按 level_req 随机回表拖慢 3~4 倍
    const bool forceSeqScan = hasTextScan;

    std::string sql = "SELECT d.id FROM item_desc d";
    if (hasStat) sql += " JOIN item_stats s ON s.id = d.id";
    sql += forceSeqScan ? " WHERE +d.hardcore = ? AND d.level_req >= ? AND d.level_req <= ?"
                        : " WHERE d.hardcore = ? AND d.level_req >= ? AND d.level_req <= ?";

    if (!allRar) {
        sql += " AND d.rarity_idx IN (";
        bool first = true;
        for (int i = 0; i < 5; ++i) {
            if (!params.rar[i]) continue;
            if (!first) sql += ",";
            sql += std::to_string(i);
            first = false;
        }
        sql += ")";
    }
    if (!params.typeLabel.empty()) sql += " AND d.type_label = ?";
    if (params.socketedOnly) {
        sql += (params.pinnedId != 0) ? " AND ((d.flags & 1) != 0 OR d.id = ?)" : " AND (d.flags & 1) != 0";
    }
    if (params.ascendedOnly) {
        sql += (params.pinnedId != 0) ? " AND ((d.flags & 2) != 0 OR d.id = ?)" : " AND (d.flags & 2) != 0";
    }
    for (const auto& token : tokens) {
        if (py::canMatch(token)) {
            sql += " AND (instr(d.search_text, ?) > 0 OR gdib_pinyin_match(d.name, ?))";
        } else {
            sql += " AND instr(d.search_text, ?) > 0";
        }
    }
    if (hasStat) sql += " AND gdib_stat_match(s.stats_blob, ?, ?, ?, ?) = 1";

    switch (params.sort) {
        case 0: case 4: sql += " ORDER BY d.level_req DESC, d.id DESC"; break;
        case 1: sql += " ORDER BY d.level_req ASC, d.id DESC"; break;
        case 2: sql += " ORDER BY d.name ASC, d.id ASC"; break;
        default: sql += " ORDER BY d.id DESC"; break;
    }

    sqlite3_stmt* st = nullptr;
    const int prepRc = sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr);
    if (prepRc != SQLITE_OK) {
        return failQuery(prepRc, "prepare");
    }

    int b = 1;
    sqlite3_bind_int(st, b++, params.hardcore ? 1 : 0);
    sqlite3_bind_int(st, b++, params.levelMin);
    sqlite3_bind_int(st, b++, params.levelMax);
    if (!params.typeLabel.empty())
        sqlite3_bind_text(st, b++, params.typeLabel.data(), static_cast<int>(params.typeLabel.size()), SQLITE_STATIC);
    if (params.socketedOnly && params.pinnedId != 0)
        sqlite3_bind_int64(st, b++, params.pinnedId);
    if (params.ascendedOnly && params.pinnedId != 0)
        sqlite3_bind_int64(st, b++, params.pinnedId);
    for (const auto& tok : tokens) {
        sqlite3_bind_text(st, b++, tok.data(), static_cast<int>(tok.size()), SQLITE_STATIC);
        if (py::canMatch(tok))
            sqlite3_bind_text(st, b++, tok.data(), static_cast<int>(tok.size()), SQLITE_STATIC);
    }
    if (hasStat) {
        sqlite3_bind_text(st, b++, statLc.data(), static_cast<int>(statLc.size()), SQLITE_STATIC);
        sqlite3_bind_int(st, b++, rangeActive ? 1 : 0);
        sqlite3_bind_double(st, b++, static_cast<double>(params.statMin));
        sqlite3_bind_double(st, b++, static_cast<double>(params.statMax));
    }

    out.ids.reserve(hasTextScan ? 256 : (out.modeCount < 65536 ? out.modeCount : 65536));
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        out.ids.push_back(static_cast<uint32_t>(sqlite3_column_int64(st, 0)));
    }
    sqlite3_finalize(st);
    if (rc == SQLITE_INTERRUPT) {
        out.ids.clear();
        out.interrupted = true;
        return false;
    }
    if (rc != SQLITE_DONE) {
        return failQuery(rc, "执行");
    }
    out.ok = true;
    return true;
}

bool descFetchRows(const std::vector<uint32_t>& ids, std::vector<DescQueryRow>& outRows) {
    outRows.clear();
    if (ids.empty()) return true;
    std::lock_guard<std::mutex> execLock(g_pointExecMu);
    if (g_descIdentityBlocked.load()) return false;
    if (!g_pointDb && !g_descFile.empty()) g_pointDb = openDescDb(g_descFile, SQLITE_OPEN_READONLY);
    sqlite3* db = g_pointDb;
    if (!db) return false;

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT level_req,rarity_cls,name_lines,name FROM item_desc WHERE id=?", -1, &st,
                           nullptr) != SQLITE_OK) {
        return false;
    }
    outRows.reserve(ids.size());
    for (uint32_t id : ids) {
        sqlite3_bind_int64(st, 1, id);
        if (sqlite3_step(st) == SQLITE_ROW) {
            DescQueryRow row;
            row.id = id;
            row.level = static_cast<uint32_t>(sqlite3_column_int64(st, 0));
            row.rarityClass = static_cast<uint32_t>(sqlite3_column_int64(st, 1));
            row.labelLines = static_cast<uint32_t>(sqlite3_column_int64(st, 2));
            if (const unsigned char* nm = sqlite3_column_text(st, 3))
                row.name = reinterpret_cast<const char*>(nm);
            outRows.push_back(std::move(row));
        }
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    return true;
}

bool descLoadLines(uint32_t id, std::vector<TextLine>& outLines) {
    outLines.clear();
    if (id == 0) return false;
    std::lock_guard<std::mutex> execLock(g_pointExecMu);
    if (g_descIdentityBlocked.load()) return false;
    if (!g_pointDb && !g_descFile.empty()) g_pointDb = openDescDb(g_descFile, SQLITE_OPEN_READONLY);
    sqlite3* db = g_pointDb;
    if (!db) return false;

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT lines_blob FROM item_detail WHERE id=?", -1, &st, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int64(st, 1, id);
    bool ok = false;
    if (sqlite3_step(st) == SQLITE_ROW) {
        const auto* data = static_cast<const uint8_t*>(sqlite3_column_blob(st, 0));
        const int len = sqlite3_column_bytes(st, 0);
        ok = descDecodeLinesBlob(data, len > 0 ? static_cast<size_t>(len) : 0, outLines);
    }
    sqlite3_finalize(st);
    return ok;
}

}  // namespace gdia
