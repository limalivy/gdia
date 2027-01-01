#pragma once
// 平台存储子系统内部契约：仅由 store_codec.cpp / store_backend.cpp / store_vault.cpp / store_desc.cpp 及离线测试使用。
// 业务层与 UI 层严禁 include 本文件。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/item.h"
#include "core/store_port.h"
#include "core/store_types.h"

namespace gdia::store_detail {

// ---------------------------------------------------------------- 格式常量与二进制头

inline constexpr size_t kMaxVaultFileBytes = 100u * 1024u * 1024u;

inline constexpr uint8_t kGsv2HeaderMagic[8] = {0x89, 'G', 'D', 'S', 'V', 0x00, 0x0D, 0x0A};
inline constexpr uint8_t kGsv2FooterMagic[8] = {0x89, 'G', 'D', 'E', 'N', 'D', 0x0D, 0x0A};
inline constexpr uint16_t kGsv2Version = 2;
inline constexpr uint16_t kGsv2UpgradeStubVersion = 3;
inline constexpr uint16_t kGsv2UpgradeStubFlags = 0x5550u;   // 'UP'：老版 items.gsv 一次性升级占位标记
inline constexpr size_t kGsv2AnchorSize = 64;

inline constexpr uint8_t kFrameSync[4] = {0x89, 'G', 'I', 0x0A};
inline constexpr uint8_t kFrameVersion = 1;
inline constexpr size_t kFrameHeaderSize = 16;
inline constexpr size_t kFrameTailSize = 4;
inline constexpr size_t kFrameOverhead = kFrameHeaderSize + kFrameTailSize;
inline constexpr size_t kMinPayloadLen = 8;
inline constexpr size_t kMaxPayloadLen = 4096;
inline constexpr size_t kMaxStrV2 = 255;

inline constexpr char kWalV2HeaderMagic[8] = {'G', 'D', 'I', 'A', 'W', 'H', '0', '2'};
inline constexpr char kWalV2RecordMagic[8] = {'G', 'D', 'I', 'A', 'W', 'R', '0', '2'};
inline constexpr uint32_t kWalV2Version = 2;
inline constexpr size_t kWalHeaderSize = 64;
inline constexpr size_t kWalRecordHeaderSize = 28;
inline constexpr size_t kWalSoftThreshold = 500;
inline constexpr size_t kWalHardThreshold = 600;

inline constexpr const char* kGsvKeys[2] = {"vault_1.gsv", "vault_2.gsv"};
inline constexpr const char* kWalKeys[2][2] = {
    {"vault_1a.wal", "vault_1b.wal"},
    {"vault_2a.wal", "vault_2b.wal"},
};
inline constexpr const char* kLegacyGsvKey = "items.gsv";
inline constexpr const char* kLegacyWalKey = "items.wal";

enum WalOp : uint8_t {
    kWalOpAdd = 1,
    kWalOpRemove = 2,
    kWalOpCheckpoint = 3,   // 仅用于一次性升级解析旧版 items.wal，新引擎永不写出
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

struct WalCheckpointV2 {   // 24 字节（仅旧版 items.wal 升级解析用）
    uint64_t targetGeneration;
    uint64_t targetSnapshotId;
    uint64_t targetContentHash;
};
static_assert(sizeof(WalCheckpointV2) == 24, "WAL v2 检查点载荷必须是 24 字节");

#pragma pack(push, 1)
struct WalRecordHeader {   // 28 字节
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

// ---------------------------------------------------------------- 紧凑载荷池与摘要

struct Hash128 {
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    bool operator==(const Hash128& o) const { return h1 == o.h1 && h2 == o.h2; }
    bool operator!=(const Hash128& o) const { return !(*this == o); }
};

// GSV2 主档紧凑载荷池：把全部装备的 Compact Payload 连续存放在单一 arena 中，
// 按 itemId 升序维护 16B 索引槽（50 万件约占 ~38 MiB）。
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

    const Slot* find(uint32_t id) const;
    bool contains(uint32_t id) const { return find(id) != nullptr; }
    const uint8_t* dataOf(const Slot& s) const { return arena.data() + s.offset; }

    void appendRaw(uint32_t id, const uint8_t* data, uint16_t len, uint32_t payCrc) {
        const uint32_t off = static_cast<uint32_t>(arena.size());
        if (len > 0) arena.insert(arena.end(), data, data + len);
        slots.push_back(Slot{id, off, len, 0, payCrc});
    }

    bool finalizeSortedRejectDuplicates();
    void finalizeSorted();
};

// ---------------------------------------------------------------- 编解码接口（store_codec.cpp）

uint32_t crc32Update(uint32_t state, const uint8_t* p, size_t n);
uint32_t crc32(const uint8_t* p, size_t n);
uint64_t splitMix64(uint64_t x);
uint64_t generateRandom64();
Hash128 computeStrongHash128(const std::vector<uint8_t>& bytes);

uint64_t emptyContentHash();
uint64_t computeContentHash(const std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>>& ordered);
uint64_t computeContentHashFromMap(const std::unordered_map<uint32_t, std::vector<uint8_t>>& items);
uint64_t computeContentHashTable(const CompactPayloadTable& table);

bool validUnknownExtBytes(const std::vector<uint8_t>& ext);
bool encodeCompactPayload(const ItemRecord& r, std::vector<uint8_t>& out);
bool decodeCompactPayload(const uint8_t* p, size_t len, uint32_t itemId, ItemRecord& out);
std::string extractIagdIdentity(const ItemRecord& r);

uint32_t computeFramePayCrc(uint32_t itemId, const uint8_t* data, size_t len);
uint32_t computeFramePayCrc(uint32_t itemId, const std::vector<uint8_t>& payload);

CompactPayloadTable tableFromMap(const std::unordered_map<uint32_t, std::vector<uint8_t>>& map);
CompactPayloadTable mergeTableWithWal(const CompactPayloadTable& base,
                                      const std::unordered_set<uint32_t>& removed,
                                      const std::unordered_map<uint32_t, std::vector<uint8_t>>& added);

std::vector<uint8_t> buildGsv2SnapshotFromTable(const CompactPayloadTable& table,
                                                uint32_t nextId, uint64_t vaultId, uint64_t generation,
                                                uint64_t snapshotId, uint64_t* contentHashOut = nullptr);
std::vector<uint8_t> buildGsv2Snapshot(const std::unordered_map<uint32_t, std::vector<uint8_t>>& items,
                                       uint32_t nextId, uint64_t vaultId, uint64_t generation,
                                       uint64_t snapshotId, uint64_t* contentHashOut = nullptr);
std::vector<uint8_t> makePlaceholderGsv2Bytes();
std::vector<uint8_t> makeUpgradeStubGsv2Bytes();
bool isUpgradeStubGsv2(const std::vector<uint8_t>& bytes);

uint32_t detectUnsupportedMainVersion(const std::vector<uint8_t>& bytes);
uint32_t detectUnsupportedWalVersion(const std::vector<uint8_t>& bytes);

enum class Gsv2Kind : uint8_t { Invalid, Placeholder, Valid };

struct Gsv2StrictResult {
    Gsv2Kind kind = Gsv2Kind::Invalid;
    Gsv2Anchor anchor{};
    std::vector<ItemRecord> items;
    CompactPayloadTable payloads;
    uint32_t maxItemId = 0;
};

Gsv2StrictResult parseGsv2Strict(const std::vector<uint8_t>& bytes);

WalHeaderV2 makeWalHeaderV2(uint64_t vaultId, uint64_t generation, uint64_t snapshotId,
                            uint64_t contentHash, uint32_t itemCount, uint32_t nextId);
std::vector<uint8_t> makeEmptyWalV2Bytes(uint64_t vaultId, uint64_t generation, uint64_t snapshotId,
                                         uint64_t contentHash, uint32_t itemCount, uint32_t nextId);
std::vector<uint8_t> makePlaceholderWalV2Bytes();
std::vector<uint8_t> encodeWalRecordV2(uint32_t seq, WalOp op, uint32_t itemId,
                                       const std::vector<uint8_t>& payload);
bool validWalRecordHeaderAtV2(const std::vector<uint8_t>& bytes, size_t pos, WalRecordHeader& hdr,
                              bool allowCheckpoint = false);

struct ParsedWalRecord {
    uint32_t seq = 0;
    WalOp op = kWalOpAdd;
    uint32_t itemId = 0;
    std::vector<uint8_t> payload;
    ItemRecord item;
};

enum class WalKind : uint8_t { InvalidHeader, Placeholder, Valid };

struct WalPrefixResult {
    WalKind kind = WalKind::InvalidHeader;
    WalHeaderV2 header{};
    bool complete = false;
    std::vector<ParsedWalRecord> records;
    uint32_t maxSeq = 0;
    size_t validPrefixBytes = 0;
    size_t businessRecords = 0;
    uint32_t maxSeenItemId = 0;
};

WalPrefixResult parseWalV2Prefix(const std::vector<uint8_t>& bytes, bool allowLegacyCheckpoint = false);

// ---------------------------------------------------------------- 后端抽象与工厂（store_backend.cpp）

enum class ReadStatus : uint8_t { Ok, Missing, IoError };

struct BackendMeta {
    const char* displayName = "";     // "本地库" / "Steam 云库"
    std::string cacheDir;             // 本机派生目录（items.desc.db + library.lock）
    std::string importTag;            // "local" / "<SteamID>"
    const char* readErrMsg = "";      // [E208] 本地读失败 / [E212] Steam 读失败
    const char* halfSyncHint = "";    // [E301] 情形 B 提示（含重试与次级逃生说明）
    const char* stubSyncHint = "";    // [E301] 情形 A 提示（仅等待同步，禁强开/重置）
    const char* syncNotice = nullptr; // 可选非阻塞弱提示（如 [W113]，本地恒为 nullptr）
};

struct IVaultBackend {
    virtual ~IVaultBackend() = default;
    virtual const BackendMeta& meta() const = 0;
    virtual std::string describeKey(const char* key) const = 0;
    virtual ReadStatus readKey(const char* key, std::vector<uint8_t>& out) = 0;
    virtual bool writeKey(const char* key, const std::vector<uint8_t>& bytes) = 0;
    virtual bool beginBatch() { return true; }
    virtual bool endBatch() { return true; }
};

class BackendBatchGuard {
public:
    explicit BackendBatchGuard(IVaultBackend& backend) : backend_(backend), active_(backend.beginBatch()) {}
    ~BackendBatchGuard() { finish(); }

    BackendBatchGuard(const BackendBatchGuard&) = delete;
    BackendBatchGuard& operator=(const BackendBatchGuard&) = delete;

    bool finish() {
        if (!active_) return true;
        active_ = false;
        return backend_.endBatch();
    }

private:
    IVaultBackend& backend_;
    bool active_ = false;
};

struct BackendOpenResult {
    std::unique_ptr<IVaultBackend> backend;
    std::string cacheDir;
    std::string modeLabel;
    std::string blockReason;
    StoreRecoveryAction primaryAction = StoreRecoveryAction::None;
    const char* primaryLabel = nullptr;
};

BackendOpenResult createVaultBackend(const std::string& root, GameCloudState cloudState);
std::unique_ptr<IVaultBackend> createLocalBackendNoLockForDir(const std::string& dir);

// 平台文件小工具（供 store_backend.cpp 与 store_desc.cpp 共享）
std::wstring toWidePath(const std::string& s);
std::string toUtf8Path(const std::string& s);
bool isMissingWinError(unsigned long error);
bool clearReadOnlyAttr(const std::wstring& wpath);
bool removeDiskFile(const std::string& path);

// ---------------------------------------------------------------- 核心双槽引擎（store_vault.cpp）

class VaultEngine {
public:
    void reset();
    void attachFailedOpen(const std::string& root, GameCloudState cloudState,
                          std::string modeLabel, std::string blockReason,
                          StoreRecoveryAction primaryAction, const char* primaryLabel);
    void attachBackend(std::unique_ptr<IVaultBackend> backend, const std::string& root,
                       GameCloudState cloudState, bool customTestBackend = false);

    int loadAll(std::vector<ItemRecord>& out, bool checkIagdImport);
    uint32_t append(ItemRecord& r);
    bool remove(uint32_t id);
    bool checkpoint(bool force);
    StoreRecoveryResult runRecovery(StoreRecoveryAction action, std::vector<ItemRecord>& outItems,
                                    std::string* errOut = nullptr);

    StoreStatus status() const;
    void dismissNotice();
    bool writable() const { return writable_; }
    bool loadedCleanly() const { return loadedCleanly_; }
    uint64_t vaultId() const { return vaultId_; }
    uint64_t generation() const { return generation_; }
    uint32_t nextId() const { return nextId_; }
    size_t walRecordCount() const { return walRecordCount_; }
    bool needsCheckpoint() const { return walNeedsCheckpoint_; }
    bool liveContains(uint32_t id) const;
    size_t liveCount() const;
    bool liveIsEmpty() const { return liveCount() == 0; }
    bool fitsNextSnapshot(size_t payloadSize) const;
    const std::string& activeDisplayPath() const { return activePath_; }
    const std::string& importMessage() const { return importMessage_; }
    bool hasBackend() const { return backend_ != nullptr; }
    const std::string& lastRoot() const { return lastRoot_; }
    GameCloudState lastCloudState() const { return lastCloudState_; }
    bool isCustomTestBackend() const { return customTestBackend_; }

    // 仅供离线测试核对槽位状态与边界体积，不进入业务接口
    int activeSetForTest() const { return activeSet_; }
    int activeWalSlotForTest() const { return activeWalSlot_; }
    bool committedForTest() const { return vaultCommitted_; }
    void injectWalItemForTest(uint32_t id, std::vector<uint8_t> payload) {
        walItems_[id] = std::move(payload);
        if (id >= nextId_) nextId_ = id + 1;
    }
    void setNextIdForTest(uint32_t nextId) { nextId_ = nextId; }

private:
    enum class LegacyUpgradeOutcome { NoLegacy, Upgraded, Blocked };

    void clearVaultMemory();
    void updateActiveDisplayPath();
    void setBlocked(std::string reason, StoreRecoveryAction primary = StoreRecoveryAction::None,
                    const char* primaryLabel = nullptr,
                    StoreRecoveryAction secondary = StoreRecoveryAction::None,
                    const char* secondaryLabel = nullptr,
                    const char* secondaryConfirmText = nullptr);
    void setReadErrorBlocked();
    void setUnsupportedVersionBlocked(uint32_t ver);
    void setStubSyncBlocked();
    void setLegacyMainMissingBlocked();
    void setDualGsvBlocked();
    void setLegacyUpgradeFailedBlocked();

    struct ObservedKeyDigest {
        ReadStatus status = ReadStatus::Missing;
        size_t size = 0;
        Hash128 hash{};
        bool operator==(const ObservedKeyDigest& o) const {
            return status == o.status && size == o.size && hash == o.hash;
        }
        bool operator!=(const ObservedKeyDigest& o) const { return !(*this == o); }
    };
    struct DestructiveGuardSnapshot {
        bool valid = false;
        bool includeLegacyMain = false;
        ObservedKeyDigest gsv[2];
        ObservedKeyDigest wal[2][2];
        ObservedKeyDigest legacyMain;
    };
    static ObservedKeyDigest makeObservedDigest(ReadStatus status, const std::vector<uint8_t>& bytes);
    void captureDestructiveGuard(const ReadStatus gsvStatus[2], const std::vector<uint8_t> gsvRaw[2],
                                 const ReadStatus walStatus[2][2], const std::vector<uint8_t> walRaw[2][2],
                                 bool includeLegacyMain = false,
                                 ReadStatus legacyStatus = ReadStatus::Missing,
                                 const std::vector<uint8_t>* legacyBytes = nullptr);
    bool destructiveGuardMatchesBackend(bool& ioErrorOut) const;
    StoreRecoveryResult reloadAfterDestructiveStateChange(std::vector<ItemRecord>& out, std::string* errOut);

    struct PickedWal {
        int slot = -1;
        bool complete = false;
        bool dualCorrupt = false;
        const WalPrefixResult* parsed = nullptr;
        const std::vector<uint8_t>* raw = nullptr;
    };
    PickedWal pickBestBoundWal(int setIdx, const Gsv2Anchor& anchor,
                               const ReadStatus walStatus[2][2],
                               const std::vector<uint8_t> walRaw[2][2],
                               const WalPrefixResult walParsed[2][2]) const;

    void initFreshEmptyVault();
    LegacyUpgradeOutcome tryUpgradeLegacySingleGsv(std::vector<ItemRecord>& out);
    StoreRecoveryResult doResetEmptyVault(std::vector<ItemRecord>& out, std::string* errOut);
    StoreRecoveryResult doForceContinueOldBase(std::vector<ItemRecord>& out, std::string* errOut);
    void checkIagdImport(std::vector<ItemRecord>& out);
    const char* importIagdBytes(const std::vector<uint8_t>& bytes, std::vector<ItemRecord>& out, size_t& skipped);

    std::unique_ptr<IVaultBackend> backend_;
    std::string lastRoot_;
    GameCloudState lastCloudState_ = GameCloudState::Unknown;
    bool customTestBackend_ = false;

    bool writable_ = false;
    bool loadedCleanly_ = false;
    bool hasDisplaySnapshot_ = false;
    bool vaultCommitted_ = false;
    std::string modeLabel_ = "未知模式";
    std::string blockReason_;
    std::string notice_;
    bool noticeDismissed_ = false;
    StoreRecoveryAction primaryAction_ = StoreRecoveryAction::None;
    StoreRecoveryAction secondaryAction_ = StoreRecoveryAction::None;
    const char* primaryLabel_ = nullptr;
    const char* secondaryLabel_ = nullptr;
    const char* secondaryConfirmText_ = nullptr;
    std::string activePath_;
    std::string importMessage_;

    int activeSet_ = 0;       // 0 -> vault_1, 1 -> vault_2
    int activeWalSlot_ = 1;   // 上次写成功的槽（0=a, 1=b）；初始 1 使第 1 笔写 0 (a)
    uint64_t vaultId_ = 0;
    uint64_t generation_ = 0;
    uint64_t snapshotId_ = 0;
    uint64_t contentHash_ = 0;
    uint32_t mainItemCount_ = 0;
    uint32_t nextId_ = 1;
    uint32_t mainBaseNextId_ = 1;
    CompactPayloadTable mainPayloads_;

    std::vector<uint8_t> walBytes_;
    uint32_t walSeq_ = 0;
    size_t walRecordCount_ = 0;
    bool walNeedsCheckpoint_ = false;
    std::unordered_map<uint32_t, std::vector<uint8_t>> walItems_;
    std::unordered_set<uint32_t> walRemoved_;

    // [E301] 情形 B 次级逃生状态（仅在存在完好旧主档且有不可重建更新代 WAL 时填充）
    bool hasE301ContinueState_ = false;
    int e301TargetSet_ = 0;
    uint64_t e301TargetGen_ = 0;
    uint64_t e301VaultId_ = 0;
    uint32_t e301NextId_ = 1;
    CompactPayloadTable e301BasePayloads_;
    // 破坏性恢复动作前复核的底层文件快照（仅进入可提供破坏性按钮的阻断态时记录）
    DestructiveGuardSnapshot destructiveGuard_;
};

// 供全局存储门面与离线测试共享的全局引擎访问与测试专用入口
VaultEngine& globalVaultEngine();
bool openLocalNoLockForTest(const std::string& dir);
size_t storeWalRecordCountForTest();
bool storeCheckpointNowForTest();

// ---------------------------------------------------------------- 描述缓存内部协作（store_desc.cpp）

void descSetDbPath(const std::string& path);
void descOnVaultOpened(bool dropExistingDb = false);
void descMarkNeedsPrune();

bool vaultLiveContainsForDesc(uint32_t id);
bool vaultCanPruneForDesc();
uint64_t vaultIdForDesc();

}  // namespace gdia::store_detail
