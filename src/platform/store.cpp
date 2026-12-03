// 装备存储实现：items.gsv（定长块 + 每块 CRC）+ items.wal（变长帧预写日志 + 双重 CRC）+ items.desc.db（SQLite 描述缓存）。
// 规范见 docs/store-format.md，改格式前先读那一份。
#include "core/store_port.h"
#include "core/text.h"

#include <windows.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "gdia.h"
#include "platform/steam_cloud.h"
#include "platform/store_control.h"

namespace gdia {

namespace {

const char kMagic[8] = {'G', 'D', 'I', 'A', 'S', 'V', '0', '1'};
const uint32_t kVersion = 1;
const uint32_t kBlockSize = 2048;
const uint32_t kHeaderSize = 64;
const uint32_t kSlotFree = 0;
const uint32_t kSlotUsed = 1;
const uint32_t kMaxStr = 128;

const char kWalHeaderMagic[8] = {'G', 'D', 'I', 'A', 'W', 'H', '0', '1'};
const char kWalRecordMagic[8] = {'G', 'D', 'I', 'A', 'W', 'R', '0', '1'};
const uint32_t kWalVersion = 1;
const size_t kWalHeaderSize = 64;
const size_t kWalRecordHeaderSize = 28;
const size_t kWalSoftThreshold = 1000;
const size_t kWalHardThreshold = 1200;

enum WalOp : uint8_t {
    kWalOpAdd = 1,
    kWalOpRemove = 2,
    kWalOpCheckpoint = 3,
};

struct Header {   // 必须是 64 字节
    char magic[8];
    uint32_t version;
    uint32_t blockSize;
    uint32_t slotCount;
    uint32_t headerCrc;   // 只覆盖 [0,20)：magic/version/blockSize/slotCount
    uint64_t createTimeMs;
    // id 计数器提示：让「删掉最高号 + 重启」也不复用 id（图标文件按 id 命名）。
    // 不在 headerCrc 覆盖内，所以读到 0 或落后于现存最大 id 都按 max(提示, 最大 id+1) 兜底。
    uint32_t nextId;
    uint8_t reserved[28];
};
static_assert(sizeof(Header) == 64, "文件头必须是 64 字节");

struct WalHeader {   // 必须是 64 字节
    char magic[8];
    uint32_t version;
    uint32_t headerCrc;   // 覆盖全部 64 字节（计算时本字段按 0 处理）
    uint64_t baseCreateTimeMs;
    uint32_t baseCrc32;
    uint32_t baseSlotCount;
    uint32_t baseNextId;
    uint8_t reserved[28];
};
static_assert(sizeof(WalHeader) == 64, "WAL 文件头必须是 64 字节");

#pragma pack(push, 1)
struct WalRecordHeader {   // 必须是 28 字节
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

HANDLE g_file = INVALID_HANDLE_VALUE;
HANDLE g_walFile = INVALID_HANDLE_VALUE;
HANDLE g_storeLock = INVALID_HANDLE_VALUE;
bool g_steamMode = false;
bool g_steamAvailable = false;
bool g_steamLoaded = false;
bool g_steamMainCommitted = false;
bool g_steamReadOnly = false;
bool g_walMismatch = false;
uint64_t g_steamAccount = 0;
std::string g_root;
std::vector<uint8_t> g_steamBytes;
bool g_steamBackupSynced = false;
std::vector<uint8_t> g_walBytes;
bool g_walBackupSynced = false;
bool g_walFileInitialized = false;
uint32_t g_mainBaseCrc = 0;
uint32_t g_mainBaseNextId = 1;
uint32_t g_walSeq = 0;
size_t g_walRecordCount = 0;
int g_walDamaged = 0;
bool g_walNeedsCheckpoint = false;
std::unordered_map<uint32_t, std::vector<uint8_t>> g_walItems;   // WAL 中尚未合并进主库的装备 payload
std::unordered_set<uint32_t> g_walRemoved;                       // WAL 中删除的主库装备 ID
std::unordered_map<uint32_t, uint32_t> g_itemCrcOfId;            // 所有当前在库装备的校验值（主库块 CRC 或 WAL 载荷 CRC）
struct WalConflictState {
    bool active = false;
    size_t removeCount = 0;
    std::vector<ItemRecord> rescueItems;
    std::vector<uint8_t> rawWal;
};
WalConflictState g_walConflict;
std::string g_returnFile;
std::string g_pickupFile;
uint32_t g_returnIntent = 0;
bool g_unreadableIntent = false;
uint32_t g_slotCount = 0;
uint32_t g_nextId = 1;
uint32_t g_nextIdHint = 0;   // 磁盘上那份头里的 nextId（0 = 未知）
uint64_t g_createTimeMs = 0;
std::vector<uint32_t> g_freeSlots;
std::unordered_map<uint32_t, uint32_t> g_slotOfId;
std::string g_storeFile;
std::string g_walFilePath;
std::string g_descFile;
int g_damaged = 0;
bool g_layoutVerified = false;
bool g_descNeedsPrune = false;
std::atomic<uint64_t> g_iconPruneRequested{0};
std::atomic<uint64_t> g_iconPruneCompleted{0};

// getenv 拿到的是 ANSI（中文系统上是 GBK）路径，SQLite 的 open_v2 只认 UTF-8。
// 直接传 ANSI 字节会让非 ASCII 用户目录下的描述库全部打不开。
std::string ansiPathToUtf8(const std::string& s) {
    if (s.empty()) return s;
    const int wlen = MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (wlen <= 0) return s;
    std::wstring w((size_t)wlen, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), (int)s.size(), &w[0], wlen);
    const int ulen = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), wlen, nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return s;
    std::string u((size_t)ulen, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), wlen, &u[0], ulen, nullptr, nullptr);
    return u;
}

sqlite3* openDescDb(const std::string& ansiPath, int flags) {
    const std::string utf8 = ansiPathToUtf8(ansiPath);
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(utf8.c_str(), &db, flags, nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        return nullptr;
    }
    return db;
}

// ---------------------------------------------------------------- 基础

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

bool readAt(uint64_t off, void* buf, DWORD len) {
    if (g_steamMode) {
        if (off > g_steamBytes.size() || len > g_steamBytes.size() - off) return false;
        memcpy(buf, g_steamBytes.data() + off, len);
        return true;
    }
    if (g_file == INVALID_HANDLE_VALUE) return false;
    OVERLAPPED ov = {};
    ov.Offset = (DWORD)(off & 0xFFFFFFFFull);
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return ReadFile(g_file, buf, len, &got, &ov) && got == len;
}

bool writeAt(uint64_t off, const void* buf, DWORD len) {
    if (g_file == INVALID_HANDLE_VALUE) return false;
    OVERLAPPED ov = {};
    ov.Offset = (DWORD)(off & 0xFFFFFFFFull);
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD put = 0;
    return WriteFile(g_file, buf, len, &put, &ov) && put == len;
}

Header makeHeader(uint32_t slots, uint32_t nextId) {
    Header h = {};
    memcpy(h.magic, kMagic, 8);
    h.version = kVersion;
    h.blockSize = kBlockSize;
    h.slotCount = slots;
    h.createTimeMs = g_createTimeMs;
    h.nextId = nextId;
    h.headerCrc = crc32((const uint8_t*)&h, 20);
    return h;
}

bool writeHeader() {
    Header h = makeHeader(g_slotCount, g_nextId);
    if (!writeAt(0, &h, sizeof(h))) return false;
    g_nextIdHint = g_nextId;   // 磁盘上那份头里的值
    return true;
}

// 落盘。入库/取回之后必须刷一次：不刷的话最后一次写只躺在系统缓存里，
// 断电/蓝屏时可能丢——丢了「取回」那一块，就会出现游戏里有一件、库里还留着同一件。
void flushStore() {
    if (g_file == INVALID_HANDLE_VALUE) return;
    if (!FlushFileBuffers(g_file)) logf("STORE 刷盘失败（err=%lu）", GetLastError());
}

// ---------------------------------------------------------------- payload 编解码

void put32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back((uint8_t)(x & 0xFF));
    v.push_back((uint8_t)((x >> 8) & 0xFF));
    v.push_back((uint8_t)((x >> 16) & 0xFF));
    v.push_back((uint8_t)((x >> 24) & 0xFF));
}

void put64(std::vector<uint8_t>& v, uint64_t x) {
    put32(v, (uint32_t)(x & 0xFFFFFFFFu));
    put32(v, (uint32_t)(x >> 32));
}

bool putStr(std::vector<uint8_t>& v, const std::string& s) {
    if (s.size() > kMaxStr) {
        logf("STORE 字段超长（%zu > %u）：%s", s.size(), kMaxStr, s.substr(0, 40).c_str());
        return false;
    }
    v.push_back((uint8_t)s.size());
    v.insert(v.end(), s.begin(), s.end());
    return true;
}

struct Rd {
    const uint8_t* p;
    size_t left;
    bool ok = true;

    uint32_t u32() {
        if (left < 4) { ok = false; return 0; }
        uint32_t x;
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
        if (n > kMaxStr || left < n) { ok = false; return {}; }
        std::string s((const char*)p, n);
        p += n;
        left -= n;
        return s;
    }
};

bool encode(const ItemRecord& r, std::vector<uint8_t>& v) {
    v.clear();
    v.reserve(320);
    put32(v, r.id);
    put32(v, r.hardcore ? 1u : 0u);   // bit0 = hardcore，其余保留
    put32(v, r.seed);
    put32(v, r.seedRerolls);
    put32(v, r.affixRerolls);
    put32(v, r.relicSeed);
    put32(v, r.enchantmentSeed);
    put32(v, r.enchantmentLevel);
    put32(v, r.var1);
    put32(v, r.stackSize);
    put32(v, r.materiaCombines);
    put32(v, r.prefixRarity);
    put64(v, r.timeMs);
    put32(v, 0);   // reserved0
    put32(v, 0);   // reserved1
    for (const std::string* s : {&r.baseRecord, &r.prefixRecord, &r.suffixRecord, &r.modifierRecord,
                                 &r.materiaRecord, &r.relicBonus, &r.enchantmentRecord,
                                 &r.transmuteRecord, &r.ascendant1, &r.ascendant2, &r.mod, &r.cloudId}) {
        if (!putStr(v, *s)) return false;
    }
    return true;
}

bool decode(const uint8_t* p, uint32_t len, ItemRecord& r) {
    Rd rd{p, len};
    r.id = rd.u32();
    const uint32_t flags = rd.u32();
    r.hardcore = (flags & 1) != 0;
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
    rd.u32();
    rd.u32();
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

std::vector<uint8_t> makeSlot(uint32_t state, const std::vector<uint8_t>& payload) {
    if (payload.size() > kBlockSize - 12) {
        logf("STORE 块溢出：payload %zu > %u", payload.size(), kBlockSize - 12);
        return {};
    }
    std::vector<uint8_t> blk(kBlockSize, 0);
    memcpy(&blk[0], &state, 4);
    const uint32_t len = (uint32_t)payload.size();
    memcpy(&blk[4], &len, 4);
    if (len) memcpy(&blk[12], payload.data(), len);
    const uint32_t crc = crc32(blk.data(), kBlockSize);   // crc 字段此时为 0
    memcpy(&blk[8], &crc, 4);
    return blk;
}

const char* decodeUsedSlot(uint8_t* block, ItemRecord& item) {
    uint32_t len, crc;
    memcpy(&len, block + 4, 4);
    memcpy(&crc, block + 8, 4);
    if (len > kBlockSize - 12) return "长度非法";
    memset(block + 8, 0, 4);
    if (crc32(block, kBlockSize) != crc) return "校验失败";
    if (!decode(block + 12, len, item) || item.id == 0 ||
        item.id == (std::numeric_limits<uint32_t>::max)()) return "内容解析失败";
    return nullptr;
}

bool validHeader(const Header& h) {
    return memcmp(h.magic, kMagic, 8) == 0 && h.version == kVersion &&
           h.blockSize == kBlockSize && h.headerCrc == crc32(reinterpret_cast<const uint8_t*>(&h), 20);
}

bool validSteamSnapshot(const std::vector<uint8_t>& bytes) {
    if (bytes.size() < kHeaderSize || bytes.size() > steam_cloud::kMaxBytes ||
        (bytes.size() - kHeaderSize) % kBlockSize != 0) return false;
    Header header;
    memcpy(&header, bytes.data(), sizeof(header));
    if (!validHeader(header) || header.slotCount != (bytes.size() - kHeaderSize) / kBlockSize) return false;

    std::unordered_set<uint32_t> ids;
    uint8_t block[kBlockSize];
    for (size_t off = kHeaderSize; off < bytes.size(); off += kBlockSize) {
        uint32_t state, len, crc;
        memcpy(&state, bytes.data() + off, 4);
        memcpy(&len, bytes.data() + off + 4, 4);
        memcpy(&crc, bytes.data() + off + 8, 4);
        memcpy(block, bytes.data() + off, kBlockSize);
        if (state == kSlotFree) {
            memset(block + 8, 0, 4);
            if (len != 0 || crc32(block, kBlockSize) != crc) return false;
        } else if (state == kSlotUsed) {
            ItemRecord item;
            if (decodeUsedSlot(block, item) || !ids.insert(item.id).second) return false;
        } else {
            return false;
        }
    }
    return true;
}

bool missingFile(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool readDiskBytes(const std::string& path, std::vector<uint8_t>& bytes) {
    bytes.clear();
    const HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return missingFile(GetLastError());
    LARGE_INTEGER size;
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0 &&
              static_cast<uint64_t>(size.QuadPart) <= steam_cloud::kMaxBytes;
    if (ok) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) &&
             got == bytes.size();
    }
    CloseHandle(file);
    return ok;
}

// 读取本地 WAL（允许 0 字节文件以便识别为损坏头并自愈；区分「不存在」和「读失败」）。
bool readLocalWalBytes(const std::string& path, std::vector<uint8_t>& bytes, bool& missing) {
    bytes.clear();
    missing = false;
    const HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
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

bool writeDiskFile(const std::string& path, const void* bytes, DWORD size) {
    const HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    const bool ok = WriteFile(file, bytes, size, &put, nullptr) && put == size && FlushFileBuffers(file);
    CloseHandle(file);
    return ok;
}

bool writeDiskBytes(const std::string& path, const void* bytes, DWORD size) {
    const std::string tmp = path + ".tmp";
    if (writeDiskFile(tmp, bytes, size) &&
        MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileA(tmp.c_str());
    return false;
}

bool removeDiskFile(const std::string& path) {
    return DeleteFileA(path.c_str()) || missingFile(GetLastError());
}

bool pruneIconFiles(const std::string& dir, bool keepLive) {
    const auto root = dir + "\\icons\\";
    for (const char* ext : {".icon", ".ovl"}) {
        WIN32_FIND_DATAA data;
        const HANDLE search = FindFirstFileA((root + "*" + ext).c_str(), &data);
        if (search == INVALID_HANDLE_VALUE) {
            if (!missingFile(GetLastError())) return false;
            continue;
        }
        bool ok = true;
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (keepLive) {
                const char* name = data.cFileName;
                const size_t nameLen = strlen(name);
                const size_t extLen = strlen(ext);
                if (nameLen <= extLen) continue;
                const char* end = name + nameLen - extLen;
                if (_stricmp(end, ext) != 0) continue;
                uint32_t id = 0;
                const auto parsed = std::from_chars(name, end, id);
                if (parsed.ec != std::errc{} || parsed.ptr != end || g_itemCrcOfId.count(id)) continue;
            }
            if (!removeDiskFile(root + data.cFileName)) ok = false;
        } while (FindNextFileA(search, &data));
        const DWORD error = GetLastError();
        FindClose(search);
        if (!ok || error != ERROR_NO_MORE_FILES) return false;
    }
    return true;
}

bool discardCloudCache(const std::string& dir) {
    return removeDiskFile(g_descFile) && removeDiskFile(g_descFile + "-journal") &&
           pruneIconFiles(dir, false);
}

void retryIconPrune() {
    const auto requested = g_iconPruneRequested.load();
    if (!g_layoutVerified || requested == g_iconPruneCompleted.load()) return;
    const auto dir = g_storeFile.substr(0, g_storeFile.find_last_of('\\'));
    if (pruneIconFiles(dir, true))
        g_iconPruneCompleted.store(requested);
    else
        logf("ICON 孤儿图标清理失败，本次暂停新增磁盘图标");
}

bool claimLegacyStore() {
    // 旧库按 Windows 用户共享，只允许首个迁移它的 Steam 账号自动导入。
    const std::string path = g_root + "\\steam\\legacy-owner";
    const HANDLE file = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD put = 0;
        const bool ok = WriteFile(file, &g_steamAccount, sizeof(g_steamAccount), &put, nullptr) &&
                        put == sizeof(g_steamAccount) && FlushFileBuffers(file);
        CloseHandle(file);
        return ok;
    }
    std::vector<uint8_t> saved;
    return readDiskBytes(path, saved) && saved.size() == sizeof(g_steamAccount) &&
           memcmp(saved.data(), &g_steamAccount, sizeof(g_steamAccount)) == 0;
}

bool backupSteamSnapshot() {
    const bool ok = writeDiskBytes(g_storeFile, g_steamBytes.data(), static_cast<DWORD>(g_steamBytes.size()));
    if (!ok) logf("STEAM 装备库本地备份写入失败");
    g_steamBackupSynced = ok;
    return ok;
}

bool backupWalSnapshot() {
    if (g_walBytes.empty()) {
        g_walBackupSynced = false;
        return removeDiskFile(g_walFilePath);
    }
    const bool ok = writeDiskBytes(g_walFilePath, g_walBytes.data(), static_cast<DWORD>(g_walBytes.size()));
    if (!ok) logf("STEAM WAL 本地备份写入失败");
    g_walBackupSynced = ok;
    return ok;
}

bool appendWalBackup(uint64_t oldSize, const void* frame, DWORD frameLen, bool& incremental) {
    incremental = false;
    if (!g_walBackupSynced) return backupWalSnapshot();
    const HANDLE file = CreateFileA(g_walFilePath.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES,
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
        return true;
    }
    g_walBackupSynced = false;
    return backupWalSnapshot();
}

// ---------------------------------------------------------------- WAL 编解码与单条容错解析

WalHeader makeWalHeader(uint64_t baseCreateTimeMs, uint32_t baseCrc, uint32_t baseSlots, uint32_t baseNextId) {
    WalHeader h = {};
    memcpy(h.magic, kWalHeaderMagic, 8);
    h.version = kWalVersion;
    h.baseCreateTimeMs = baseCreateTimeMs;
    h.baseCrc32 = baseCrc;
    h.baseSlotCount = baseSlots;
    h.baseNextId = baseNextId;
    h.headerCrc = crc32(reinterpret_cast<const uint8_t*>(&h), sizeof(h));
    return h;
}

bool validWalHeader(const WalHeader& raw) {
    if (memcmp(raw.magic, kWalHeaderMagic, 8) != 0 || raw.version != kWalVersion) return false;
    WalHeader copy = raw;
    const uint32_t saved = copy.headerCrc;
    copy.headerCrc = 0;
    return crc32(reinterpret_cast<const uint8_t*>(&copy), sizeof(copy)) == saved;
}

std::vector<uint8_t> makeEmptyWalBytes(uint64_t baseCreateTimeMs, uint32_t baseCrc,
                                       uint32_t baseSlots, uint32_t baseNextId) {
    const WalHeader h = makeWalHeader(baseCreateTimeMs, baseCrc, baseSlots, baseNextId);
    std::vector<uint8_t> bytes(kWalHeaderSize);
    memcpy(bytes.data(), &h, sizeof(h));
    return bytes;
}

std::vector<uint8_t> encodeWalRecord(uint32_t seq, WalOp op, uint32_t itemId,
                                     const std::vector<uint8_t>& payload, uint32_t* payloadCrcOut = nullptr) {
    if (payload.size() > kBlockSize - 12) return {};
    WalRecordHeader hdr = {};
    memcpy(hdr.sync, kWalRecordMagic, 8);
    hdr.seq = seq;
    hdr.op = static_cast<uint8_t>(op);
    hdr.flags = 0;
    hdr.payloadLen = static_cast<uint16_t>(payload.size());
    hdr.itemId = itemId;
    hdr.headerCrc = crc32(reinterpret_cast<const uint8_t*>(&hdr), 20);
    hdr.payloadCrc = payload.empty() ? 0u : crc32(payload.data(), payload.size());
    if (payloadCrcOut) *payloadCrcOut = hdr.payloadCrc;

    std::vector<uint8_t> frame(kWalRecordHeaderSize + payload.size());
    memcpy(frame.data(), &hdr, sizeof(hdr));
    if (!payload.empty()) memcpy(frame.data() + kWalRecordHeaderSize, payload.data(), payload.size());
    return frame;
}

struct ParsedWalRecord {
    uint32_t seq = 0;
    WalOp op = kWalOpAdd;
    uint32_t itemId = 0;
    uint32_t payloadCrc = 0;
    uint32_t targetMainCrc = 0;
    std::vector<uint8_t> payload;
    ItemRecord item;
};

struct WalParseResult {
    std::vector<ParsedWalRecord> records;
    uint32_t maxSeq = 0;
    size_t businessRecords = 0;
    int damaged = 0;
    bool hasCheckpointTarget = false;
    uint32_t checkpointTargetCrc = 0;
};

bool validWalRecordHeaderAt(const std::vector<uint8_t>& bytes, size_t pos, WalRecordHeader& hdr) {
    if (pos + kWalRecordHeaderSize > bytes.size()) return false;
    if (memcmp(bytes.data() + pos, kWalRecordMagic, 8) != 0) return false;
    memcpy(&hdr, bytes.data() + pos, sizeof(hdr));
    if (hdr.flags != 0 || hdr.payloadLen > kBlockSize - 12) return false;
    if (crc32(reinterpret_cast<const uint8_t*>(&hdr), 20) != hdr.headerCrc) return false;
    if (hdr.op == kWalOpAdd) {
        return hdr.payloadLen > 0 && hdr.itemId != 0 &&
               hdr.itemId != (std::numeric_limits<uint32_t>::max)();
    }
    if (hdr.op == kWalOpRemove) {
        return hdr.payloadLen == 0 && hdr.itemId != 0 &&
               hdr.itemId != (std::numeric_limits<uint32_t>::max)();
    }
    if (hdr.op == kWalOpCheckpoint) {
        return hdr.payloadLen == 4 && hdr.itemId == 0;
    }
    return false;
}

WalParseResult parseWalRecords(const std::vector<uint8_t>& bytes, size_t startOffset) {
    WalParseResult res;
    size_t pos = startOffset;
    while (pos < bytes.size()) {
        WalRecordHeader hdr = {};
        if (!validWalRecordHeaderAt(bytes, pos, hdr)) {
            ++res.damaged;
            logf("WAL 帧头损坏（offset=%zu），扫描下一个同步标记", pos);
            size_t next = bytes.size();
            for (size_t scan = pos + 1; scan + kWalRecordHeaderSize <= bytes.size(); ++scan) {
                WalRecordHeader candidate = {};
                if (validWalRecordHeaderAt(bytes, scan, candidate)) {
                    next = scan;
                    break;
                }
            }
            pos = next;
            continue;
        }
        const size_t frameSize = kWalRecordHeaderSize + hdr.payloadLen;
        if (pos + frameSize > bytes.size()) {
            ++res.damaged;
            logf("WAL 尾部记录截断（offset=%zu seq=%u op=%u 需要=%zu 剩余=%zu），已丢弃",
                 pos, hdr.seq, static_cast<unsigned>(hdr.op), frameSize, bytes.size() - pos);
            break;
        }
        const uint8_t* payloadPtr = bytes.data() + pos + kWalRecordHeaderSize;
        const uint32_t actualCrc = hdr.payloadLen ? crc32(payloadPtr, hdr.payloadLen) : 0u;
        if (actualCrc != hdr.payloadCrc) {
            ++res.damaged;
            logf("WAL 记录载荷校验失败（seq=%u op=%u id=%u），跳过该条",
                 hdr.seq, static_cast<unsigned>(hdr.op), hdr.itemId);
            pos += frameSize;
            continue;
        }

        ParsedWalRecord rec;
        rec.seq = hdr.seq;
        rec.op = static_cast<WalOp>(hdr.op);
        rec.itemId = hdr.itemId;
        rec.payloadCrc = hdr.payloadCrc;
        if (rec.op == kWalOpAdd) {
            if (!decode(payloadPtr, hdr.payloadLen, rec.item) || rec.item.id != hdr.itemId) {
                ++res.damaged;
                logf("WAL 入库记录解析失败（seq=%u id=%u），跳过该条", hdr.seq, hdr.itemId);
                pos += frameSize;
                continue;
            }
            rec.payload.assign(payloadPtr, payloadPtr + hdr.payloadLen);
            ++res.businessRecords;
        } else if (rec.op == kWalOpRemove) {
            ++res.businessRecords;
        } else if (rec.op == kWalOpCheckpoint) {
            memcpy(&rec.targetMainCrc, payloadPtr, 4);
            res.hasCheckpointTarget = true;
            res.checkpointTargetCrc = rec.targetMainCrc;
        }
        if (hdr.seq > res.maxSeq) res.maxSeq = hdr.seq;
        res.records.push_back(std::move(rec));
        pos += frameSize;
    }
    return res;
}

void saveCorruptWalCopy(const std::vector<uint8_t>& bytes) {
    if (g_walFilePath.empty() || bytes.empty()) return;
    const std::string copyPath = g_walFilePath + ".corrupt";
    if (writeDiskBytes(copyPath, bytes.data(), static_cast<DWORD>(bytes.size())))
        logf("WAL 已保留损坏日志诊断副本：%s（%zu 字节）", copyPath.c_str(), bytes.size());
}

void closeLocalWalFile() {
    if (g_walFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_walFile);
        g_walFile = INVALID_HANDLE_VALUE;
    }
}

HANDLE openLocalWalFile(DWORD disposition) {
    return CreateFileA(g_walFilePath.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                       disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool openSteamStore(const std::string& dir) {
    std::vector<uint8_t> snapshot, walSnapshot, backup, walBackup;
    if (!steam_cloud::readFile(steam_cloud::kMainFile, snapshot)) {
        logf("STEAM 读取装备库失败，本次暂停装备操作");
        return false;
    }
    if (!steam_cloud::readFile(steam_cloud::kWalFile, walSnapshot)) {
        logf("STEAM 读取 WAL 日志失败，本次暂停装备操作");
        return false;
    }
    const bool backupReadable = readDiskBytes(g_storeFile, backup);
    if (!backupReadable) {
        backup.clear();
        logf("STEAM 本地备份无法读取");
    }
    bool walBackupMissing = false;
    const bool walBackupReadable = readLocalWalBytes(g_walFilePath, walBackup, walBackupMissing);
    if (!walBackupReadable) {
        walBackup.clear();
        logf("STEAM 本地 WAL 备份无法读取");
    }

    bool migrate = false;
    if (snapshot.empty()) {
        if (!walSnapshot.empty()) {
            logf("STEAM 存在 WAL 日志但缺少主装备库，本次暂停装备操作");
            return false;
        }
        if (!backupReadable || !backup.empty() || g_steamReadOnly) {
            logf("STEAM 装备库缺失，已保留本机备份，本次暂停装备操作");
            return false;
        }
        std::vector<uint8_t> legacy;
        if (!readDiskBytes(g_root + "\\items.gsv", legacy)) {
            logf("STEAM 旧装备库无法读取，本次暂停装备操作");
            return false;
        }
        if (!legacy.empty() && claimLegacyStore()) {
            snapshot = std::move(legacy);
            bool legacyWalMissing = false;
            std::vector<uint8_t> legacyWal;
            if (readLocalWalBytes(g_root + "\\items.wal", legacyWal, legacyWalMissing) && !legacyWal.empty())
                walSnapshot = std::move(legacyWal);
            migrate = true;
        }
    }

    if (!snapshot.empty() && !validSteamSnapshot(snapshot)) {
        logf("STEAM 装备库格式或校验失败，本次暂停装备操作（来源=%s）", migrate ? "旧本地库" : "Steam");
        return false;
    }
    bool steamWalDiverged = false;
    if (!snapshot.empty() && !walSnapshot.empty() && walSnapshot.size() >= kWalHeaderSize) {
        WalHeader wh = {};
        memcpy(&wh, walSnapshot.data(), sizeof(wh));
        Header mh = {};
        memcpy(&mh, snapshot.data(), sizeof(mh));
        const uint32_t snapCrc = crc32(snapshot.data(), snapshot.size());
        if (validWalHeader(wh) && (wh.baseCrc32 != snapCrc || wh.baseCreateTimeMs != mh.createTimeMs)) {
            const WalParseResult check = parseWalRecords(walSnapshot, kWalHeaderSize);
            const bool emptyWal = check.businessRecords == 0 && check.damaged == 0;
            const bool doneCheckpoint = check.hasCheckpointTarget && check.checkpointTargetCrc == snapCrc;
            if (!emptyWal && !doneCheckpoint) {
                steamWalDiverged = true;
                logf("STEAM 主装备库与 WAL 不匹配（walBase=%08x main=%08x），已只读载入主库并保留本机备份，请在面板处理冲突",
                     wh.baseCrc32, snapCrc);
            }
        }
    }
    const bool mainChanged = (snapshot != backup);
    const bool changed = mainChanged || (walSnapshot != walBackup);
    if ((steamWalDiverged ? mainChanged : changed) && !discardCloudCache(dir)) {
        logf("STEAM 清理旧描述或图标缓存失败，本次暂停装备操作");
        return false;
    }
    if (migrate) {
        steam_cloud::beginBatch();
        const bool okMain = steam_cloud::writeFile(steam_cloud::kMainFile, snapshot);
        const bool okWal = okMain && (walSnapshot.empty() || steam_cloud::writeFile(steam_cloud::kWalFile, walSnapshot));
        steam_cloud::endBatch();
        if (!okWal) {
            logf("STEAM 旧装备库提交失败，旧本地库保留");
            return false;
        }
    }

    if (snapshot.empty()) {
        g_createTimeMs = GetTickCount64();
        const Header blank = makeHeader(0, 1);
        g_steamBytes.resize(sizeof(blank));
        memcpy(g_steamBytes.data(), &blank, sizeof(blank));
        g_mainBaseCrc = crc32(g_steamBytes.data(), g_steamBytes.size());
        g_steamMainCommitted = false;
        g_steamBackupSynced = false;
        g_walBytes.clear();
        g_walBackupSynced = false;
        logf("STEAM 首次使用，装备库为空");
    } else {
        g_steamBytes = std::move(snapshot);
        g_walBytes = std::move(walSnapshot);
        g_mainBaseCrc = crc32(g_steamBytes.data(), g_steamBytes.size());
        g_steamMainCommitted = true;
        if (steamWalDiverged) {
            // 冲突状态绝不覆盖本机既有备份，等玩家在面板确认处理方式后再同步。
            g_steamBackupSynced = false;
            g_walBackupSynced = false;
        } else if (changed) {
            backupSteamSnapshot();
            backupWalSnapshot();
        } else {
            g_steamBackupSynced = true;
            g_walBackupSynced = !g_walBytes.empty();
        }
        logf("STEAM %s：%zu 字节 crc=%08x（WAL %zu 字节）%s", migrate ? "旧库已提交" : "已采用 Steam 副本",
             g_steamBytes.size(), g_mainBaseCrc, g_walBytes.size(),
             steamWalDiverged ? "，存在 WAL 冲突（只读等待处理）"
                              : (changed ? "，描述和图标将在本机重建" : ""));
    }
    g_steamLoaded = true;
    return true;
}

HANDLE openLocalStoreFile(DWORD disposition) {
    return CreateFileA(g_storeFile.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                       disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool replaceLocalSnapshot(const std::vector<uint8_t>& packed) {
    const std::string tmp = g_storeFile + ".tmp";
    if (!writeDiskFile(tmp, packed.data(), static_cast<DWORD>(packed.size()))) {
        removeDiskFile(tmp);
        return false;
    }
    // 独立锁仍持有，释放旧文件句柄后可在同一目录原子替换。
    CloseHandle(g_file);
    const bool replaced = MoveFileExA(tmp.c_str(), g_storeFile.c_str(),
                                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    g_file = openLocalStoreFile(OPEN_EXISTING);
    if (g_file == INVALID_HANDLE_VALUE) logf("STORE 替换主库后无法重新打开，本次暂停装备操作");
    if (!replaced) removeDiskFile(tmp);
    return replaced;
}

bool resetWalToEmpty(uint32_t baseCrc, uint32_t baseSlots, uint32_t baseNextId, bool inSteamBatch) {
    auto emptyWal = makeEmptyWalBytes(g_createTimeMs, baseCrc, baseSlots, baseNextId);
    if (g_steamMode) {
        const bool ok = steam_cloud::writeFile(steam_cloud::kWalFile, emptyWal);
        if (inSteamBatch) steam_cloud::endBatch();
        if (!ok) {
            g_walFileInitialized = false;
            return false;
        }
        g_walBytes = std::move(emptyWal);
        backupWalSnapshot();
        g_walFileInitialized = true;
        g_walSeq = 0;
        g_walRecordCount = 0;
        g_walDamaged = 0;
        g_walNeedsCheckpoint = false;
        return true;
    }
    closeLocalWalFile();
    if (!writeDiskBytes(g_walFilePath, emptyWal.data(), static_cast<DWORD>(emptyWal.size()))) {
        g_walFileInitialized = false;
        return false;
    }
    g_walFile = openLocalWalFile(OPEN_EXISTING);
    g_walFileInitialized = (g_walFile != INVALID_HANDLE_VALUE);
    g_walSeq = 0;
    g_walRecordCount = 0;
    g_walDamaged = 0;
    g_walNeedsCheckpoint = false;
    return g_walFileInitialized;
}

bool appendWalRecord(WalOp op, uint32_t itemId, const std::vector<uint8_t>& payload,
                     const char* action, uint32_t* payloadCrcOut = nullptr) {
    const auto started = PerfClock::now();
    if (g_steamMode) {
        if (!g_steamLoaded) return false;
        if (!g_steamMainCommitted) {
            if (!steam_cloud::writeFile(steam_cloud::kMainFile, g_steamBytes)) {
                logf("STEAM 首次提交主装备库头失败，放弃本次%s", action);
                return false;
            }
            backupSteamSnapshot();
            g_steamMainCommitted = true;
        }
        const auto frame = encodeWalRecord(g_walSeq + 1, op, itemId, payload, payloadCrcOut);
        if (frame.empty()) return false;

        const size_t oldSize = g_walBytes.size();
        const bool needHeader = !g_walFileInitialized || g_walBytes.size() < kWalHeaderSize;
        if (needHeader) {
            g_walBytes = makeEmptyWalBytes(g_createTimeMs, g_mainBaseCrc, g_slotCount, g_mainBaseNextId);
            g_walBackupSynced = false;
        }
        if (g_walBytes.size() + frame.size() > steam_cloud::kMaxBytes) {
            g_walBytes.resize(oldSize);
            return false;
        }
        const size_t appendOffset = g_walBytes.size();
        g_walBytes.insert(g_walBytes.end(), frame.begin(), frame.end());
        const auto prepared = PerfClock::now();

        const bool ok = steam_cloud::writeFile(steam_cloud::kWalFile, g_walBytes);
        const auto written = PerfClock::now();
        if (!ok) {
            g_walBytes.resize(oldSize);
            logf("STEAM WAL %s提交失败（%zu 字节） 准备=%.3fms Steam写入=%.3fms",
                 action, appendOffset + frame.size(), perfMs(prepared - started), perfMs(written - prepared));
            return false;
        }
        bool incremental = false;
        if (!needHeader && g_walBackupSynced)
            appendWalBackup(appendOffset, frame.data(), static_cast<DWORD>(frame.size()), incremental);
        else
            backupWalSnapshot();
        const auto backedUp = PerfClock::now();
        g_walFileInitialized = true;
        ++g_walSeq;
        if (op != kWalOpCheckpoint) {
            logf("STEAM WAL %s已提交：wal=%zu 字节 条数=%zu seq=%u id=%u（等待 Steam 同步） "
                 "准备=%.3fms Steam写入=%.3fms 本机备份(%s)=%.3fms",
                 action, g_walBytes.size(), g_walRecordCount + 1, g_walSeq, itemId,
                 perfMs(prepared - started), perfMs(written - prepared),
                 incremental ? "增量" : "全量", perfMs(backedUp - written));
        }
        return true;
    }

    if (g_file == INVALID_HANDLE_VALUE) return false;
    const auto frame = encodeWalRecord(g_walSeq + 1, op, itemId, payload, payloadCrcOut);
    if (frame.empty()) return false;
    if (!g_walFileInitialized) {
        closeLocalWalFile();
        auto initial = makeEmptyWalBytes(g_createTimeMs, g_mainBaseCrc, g_slotCount, g_mainBaseNextId);
        initial.insert(initial.end(), frame.begin(), frame.end());
        if (!writeDiskBytes(g_walFilePath, initial.data(), static_cast<DWORD>(initial.size())))
            return false;
        g_walFile = openLocalWalFile(OPEN_EXISTING);
        if (g_walFile == INVALID_HANDLE_VALUE) return false;
        g_walFileInitialized = true;
        ++g_walSeq;
        return true;
    }
    if (g_walFile == INVALID_HANDLE_VALUE) {
        g_walFile = openLocalWalFile(OPEN_EXISTING);
        if (g_walFile == INVALID_HANDLE_VALUE) return false;
    }
    LARGE_INTEGER oldSize{};
    if (!GetFileSizeEx(g_walFile, &oldSize)) return false;
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(static_cast<uint64_t>(oldSize.QuadPart) & 0xFFFFFFFFull);
    ov.OffsetHigh = static_cast<DWORD>(static_cast<uint64_t>(oldSize.QuadPart) >> 32);
    DWORD put = 0;
    const bool ok = WriteFile(g_walFile, frame.data(), static_cast<DWORD>(frame.size()), &put, &ov) &&
                    put == frame.size() && FlushFileBuffers(g_walFile) != 0;
    if (!ok) {
        SetFilePointerEx(g_walFile, oldSize, nullptr, FILE_BEGIN);
        SetEndOfFile(g_walFile);
        return false;
    }
    ++g_walSeq;
    return true;
}

bool shouldCompactMain() {
    const size_t used = g_slotOfId.size();
    const size_t free = g_freeSlots.size();
    return g_layoutVerified && free > 0 && (used == 0 || (free >= 16 && free >= used));
}

bool checkpointStore(bool force) {
    if (!storeWritable() || g_returnIntent) return false;
    const bool hasWalWork = g_walRecordCount > 0 || g_walDamaged > 0 || !g_walItems.empty() || !g_walRemoved.empty();
    if (!hasWalWork && !shouldCompactMain()) return true;
    if (!force && g_walRecordCount < kWalSoftThreshold && !g_walNeedsCheckpoint && !shouldCompactMain())
        return true;

    const auto started = PerfClock::now();
    std::vector<uint8_t> nextMain;
    if (g_steamMode) {
        nextMain = g_steamBytes;
    } else {
        const size_t mainSize = kHeaderSize + static_cast<size_t>(g_slotCount) * kBlockSize;
        nextMain.resize(mainSize);
        if (mainSize > 0 && !readAt(0, nextMain.data(), static_cast<DWORD>(mainSize))) {
            logf("WAL 合并读取本地主库失败，保留 WAL 稍后重试");
            return false;
        }
    }
    if (nextMain.size() < kHeaderSize) {
        nextMain.resize(kHeaderSize, 0);
    }

    auto nextSlotOfId = g_slotOfId;
    auto nextFreeSlots = g_freeSlots;
    uint32_t nextSlotCount = g_slotCount;

    // 1) 应用 WAL 中的删除记录（释放主库槽位）
    const auto freeBlock = makeSlot(kSlotFree, {});
    for (uint32_t removedId : g_walRemoved) {
        auto it = nextSlotOfId.find(removedId);
        if (it == nextSlotOfId.end()) continue;
        const size_t off = kHeaderSize + static_cast<size_t>(it->second) * kBlockSize;
        if (off + kBlockSize <= nextMain.size()) memcpy(nextMain.data() + off, freeBlock.data(), kBlockSize);
        nextFreeSlots.push_back(it->second);
        nextSlotOfId.erase(it);
    }

    // 2) 应用 WAL 中的新增记录（按 id 升序写入空闲槽或尾槽）
    std::vector<uint32_t> addIds;
    addIds.reserve(g_walItems.size());
    for (const auto& entry : g_walItems) addIds.push_back(entry.first);
    std::sort(addIds.begin(), addIds.end());
    for (uint32_t id : addIds) {
        const auto block = makeSlot(kSlotUsed, g_walItems.at(id));
        if (block.empty()) return false;
        uint32_t slot = 0;
        if (!nextFreeSlots.empty()) {
            slot = nextFreeSlots.back();
            nextFreeSlots.pop_back();
        } else {
            if (nextSlotCount == (std::numeric_limits<uint32_t>::max)()) return false;
            slot = nextSlotCount++;
        }
        const size_t off = kHeaderSize + static_cast<size_t>(slot) * kBlockSize;
        if (nextMain.size() < off + kBlockSize) nextMain.resize(off + kBlockSize, 0);
        memcpy(nextMain.data() + off, block.data(), kBlockSize);
        nextSlotOfId[id] = slot;
    }

    // 3) 若满足空槽回收条件（或 Steam 超过 100 MiB 需要先压缩腾空间），在内存中顺手压缩
    const size_t used = nextSlotOfId.size();
    const size_t free = nextFreeSlots.size();
    const bool compactForSize = g_steamMode && nextMain.size() > steam_cloud::kMaxBytes && free > 0;
    const bool compactForFree = free > 0 && (used == 0 || (free >= 16 && free >= used)) &&
                                (g_layoutVerified || g_damaged == 0);
    if (compactForSize || compactForFree) {
        std::vector<std::pair<uint32_t, uint32_t>> slots;
        slots.reserve(used);
        for (const auto& entry : nextSlotOfId) slots.emplace_back(entry.second, entry.first);
        std::sort(slots.begin(), slots.end());
        const size_t packedSize = kHeaderSize + used * kBlockSize;
        std::vector<uint8_t> packed(packedSize, 0);
        for (size_t i = 0; i < slots.size(); ++i) {
            const size_t oldOff = kHeaderSize + static_cast<size_t>(slots[i].first) * kBlockSize;
            memcpy(packed.data() + kHeaderSize + i * kBlockSize, nextMain.data() + oldOff, kBlockSize);
            nextSlotOfId[slots[i].second] = static_cast<uint32_t>(i);
        }
        nextMain = std::move(packed);
        nextSlotCount = static_cast<uint32_t>(used);
        nextFreeSlots.clear();
    }

    const Header header = makeHeader(nextSlotCount, g_nextId);
    memcpy(nextMain.data(), &header, sizeof(header));
    if (g_steamMode && nextMain.size() > steam_cloud::kMaxBytes) {
        logf("STEAM WAL 合并后主库超过 100 MiB 上限（%zu 字节），取消合并并保留 WAL", nextMain.size());
        return false;
    }

    const uint32_t targetMainCrc = crc32(nextMain.data(), nextMain.size());
    const auto built = PerfClock::now();

    // 三步原子协议：Step 1 写 OP_CHECKPOINT(targetMainCrc) → Step 2 提交主库 → Step 3 清空 WAL。
    if (hasWalWork && g_walFileInitialized) {
        std::vector<uint8_t> cpPayload(4);
        memcpy(cpPayload.data(), &targetMainCrc, 4);
        if (!appendWalRecord(kWalOpCheckpoint, 0, cpPayload, "合并标记")) {
            logf("WAL 写入合并准备标记失败，保留现有 WAL");
            return false;
        }
    }
    const auto marked = PerfClock::now();

    const size_t mergedRecords = g_walRecordCount;
    const size_t oldSlots = g_slotCount;
    if (g_steamMode) {
        steam_cloud::beginBatch();
        if (!steam_cloud::writeFile(steam_cloud::kMainFile, nextMain)) {
            steam_cloud::endBatch();
            logf("STEAM WAL 合并主库提交失败，保留现有主库与 WAL");
            return false;
        }
    } else {
        if (!replaceLocalSnapshot(nextMain)) {
            logf("STORE WAL 合并主库替换失败，保留现有主库与 WAL");
            return false;
        }
    }
    const auto mainWritten = PerfClock::now();

    // 主库已持久化：更新内存主库状态并刷新在库校验表。
    g_slotOfId = std::move(nextSlotOfId);
    g_freeSlots = std::move(nextFreeSlots);
    g_slotCount = nextSlotCount;
    g_nextIdHint = g_nextId;
    g_mainBaseCrc = targetMainCrc;
    g_mainBaseNextId = g_nextId;
    g_walItems.clear();
    g_walRemoved.clear();
    g_itemCrcOfId.clear();
    g_itemCrcOfId.reserve(g_slotOfId.size() * 2 + 1);
    for (const auto& entry : g_slotOfId) {
        const size_t off = kHeaderSize + static_cast<size_t>(entry.second) * kBlockSize;
        uint32_t slotCrc = 0;
        memcpy(&slotCrc, nextMain.data() + off + 8, sizeof(slotCrc));
        g_itemCrcOfId[entry.first] = slotCrc;
    }
    if (g_steamMode) {
        g_steamBytes = std::move(nextMain);
        g_steamMainCommitted = true;
        backupSteamSnapshot();
    }
    const bool walCleared = resetWalToEmpty(targetMainCrc, g_slotCount, g_nextId, g_steamMode);
    if (!walCleared) {
        logf("WAL 合并主库已提交，但清空 WAL 失败（重启后将按检查点自动清理）");
    }
    if (g_damaged == 0 && !g_walMismatch) g_layoutVerified = true;
    logf("WAL 合并完成：合并 %zu 条记录，槽位 %zu → %u（主库 %zu 字节 crc=%08x） "
         "合成=%.3fms 标记=%.3fms 主库=%.3fms 清WAL=%.3fms",
         mergedRecords, oldSlots, g_slotCount,
         g_steamMode ? g_steamBytes.size() : (kHeaderSize + static_cast<size_t>(g_slotCount) * kBlockSize),
         targetMainCrc, perfMs(built - started), perfMs(marked - built),
         perfMs(mainWritten - marked), perfMs(PerfClock::now() - mainWritten));
    return true;
}

struct ReturnIntent {
    uint32_t id;
    uint32_t slotCrc;
};

bool returnIntent(uint32_t id, ReturnIntent& intent) {
    const auto it = g_itemCrcOfId.find(id);
    if (it == g_itemCrcOfId.end()) return false;
    intent.id = id;
    intent.slotCrc = it->second;
    return true;
}

void loadReturnIntent() {
    std::vector<uint8_t> bytes;
    if (!readDiskBytes(g_returnFile, bytes) || (!bytes.empty() && bytes.size() != sizeof(ReturnIntent))) {
        g_unreadableIntent = true;
        logf("STEAM 取回记录无法校验，本次暂停装备操作");
        return;
    }
    if (bytes.empty()) return;
    ReturnIntent saved, current;
    memcpy(&saved, bytes.data(), sizeof(saved));
    if (returnIntent(saved.id, current) && current.slotCrc == saved.slotCrc) {
        g_returnIntent = saved.id;
        logf("STEAM 上次取回未确认 id=%u，已禁止重复取回，需核对共享仓库", saved.id);
    } else if (!removeDiskFile(g_returnFile)) {
        g_unreadableIntent = true;
        logf("STEAM 已采用的库不含待确认条目，但无法清理取回记录");
    }
}

// ---------------------------------------------------------------- SQLite 小工具

bool exec(sqlite3* db, const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        logf("DESC SQL 失败：%s  [%s]", err ? err : "?", sql);
        sqlite3_free(err);
        return false;
    }
    return true;
}

// 单参数（id）的 DELETE/UPDATE，省掉每处重复的 prepare/bind/step
bool execId(sqlite3* db, const char* sql, uint32_t id) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

bool pruneDescriptions(sqlite3* db) {
    if (!g_descNeedsPrune) return true;
    if (!g_layoutVerified) return false;
    if (!exec(db, "BEGIN")) return false;
    bool ok = exec(db, "CREATE TEMP TABLE live_items(id INTEGER PRIMARY KEY)");
    sqlite3_stmt* st = nullptr;
    if (ok) ok = sqlite3_prepare_v2(db, "INSERT INTO live_items VALUES(?)", -1, &st, nullptr) == SQLITE_OK;
    for (auto it = g_itemCrcOfId.begin(); ok && it != g_itemCrcOfId.end(); ++it) {
        sqlite3_bind_int64(st, 1, it->first);
        ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    if (ok) ok = exec(db, "DELETE FROM item_line WHERE NOT EXISTS (SELECT 1 FROM live_items WHERE id=item_id)") &&
                 exec(db, "DELETE FROM item_desc WHERE id NOT IN (SELECT id FROM live_items)") &&
                 exec(db, "DROP TABLE live_items");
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

}  // namespace

// ---------------------------------------------------------------- 对外接口

const std::string& storePath() { return g_storeFile; }
const std::string& walPath() { return g_walFilePath; }
const std::string& descPath() { return g_descFile; }
size_t storeWalRecordCount() { return g_walRecordCount; }
bool storeNeedsCheckpoint() {
    return storeWritable() && !g_returnIntent &&
           (g_walNeedsCheckpoint || g_walRecordCount >= kWalSoftThreshold);
}
bool storeCheckpointIfNeeded() { return storeNeedsCheckpoint() ? checkpointStore(false) : true; }
bool storeCheckpointNow() { return checkpointStore(true); }
WalConflictInfo storeWalConflict() {
    WalConflictInfo info;
    info.active = g_walConflict.active;
    info.addCount = g_walConflict.rescueItems.size();
    info.removeCount = g_walConflict.removeCount;
    return info;
}

bool storeResolveWalConflict(bool rescueAdds, std::vector<ItemRecord>& rescued) {
    rescued.clear();
    if (!g_walMismatch || !g_walConflict.active) return false;
    if (g_steamMode) {
        if (!g_steamLoaded || g_steamReadOnly || g_unreadableIntent || g_returnIntent || !steam_cloud::enabled())
            return false;
    } else if (g_file == INVALID_HANDLE_VALUE) {
        return false;
    }

    // 执行任何修改前，在本机保存一份冲突现场备份（.conflict），防止误点不可逆。
    if (!g_walConflict.rawWal.empty()) {
        writeDiskBytes(g_walFilePath + ".conflict", g_walConflict.rawWal.data(),
                       static_cast<DWORD>(g_walConflict.rawWal.size()));
    }
    if (g_steamMode) {
        writeDiskBytes(g_storeFile + ".conflict", g_steamBytes.data(), static_cast<DWORD>(g_steamBytes.size()));
    } else {
        const size_t mainSize = kHeaderSize + static_cast<size_t>(g_slotCount) * kBlockSize;
        std::vector<uint8_t> mainCopy(mainSize);
        if (mainSize > 0 && readAt(0, mainCopy.data(), static_cast<DWORD>(mainSize)))
            writeDiskBytes(g_storeFile + ".conflict", mainCopy.data(), static_cast<DWORD>(mainCopy.size()));
    }

    if (!rescueAdds || g_walConflict.rescueItems.empty()) {
        if (!resetWalToEmpty(g_mainBaseCrc, g_slotCount, g_nextId, false)) {
            logf("WAL 冲突解决失败：重置 WAL 未成功，仍维持只读");
            return false;
        }
        if (g_steamMode) backupSteamSnapshot();
        g_walMismatch = false;
        g_walNeedsCheckpoint = false;
        g_walConflict = {};
        if (g_damaged == 0) g_layoutVerified = true;
        logf("WAL 冲突已解决：保留主存档并重置空 WAL（%s）",
             rescueAdds ? "冲突 WAL 无新增装备" : "用户选择放弃冲突 WAL");
        return true;
    }

    // 抢救模式：给可抢救的 OP_ADD 装备分配全新单调 ID，忽略来源不明的 OP_REMOVE，直接合并进主库并清空 WAL。
    const uint32_t savedNextId = g_nextId;
    std::vector<uint32_t> addedIds;
    addedIds.reserve(g_walConflict.rescueItems.size());
    for (ItemRecord item : g_walConflict.rescueItems) {
        if (g_nextId == (std::numeric_limits<uint32_t>::max)()) break;
        item.id = g_nextId++;
        std::vector<uint8_t> payload;
        if (!encode(item, payload)) {
            --g_nextId;
            continue;
        }
        const uint32_t payloadCrc = crc32(payload.data(), payload.size());
        g_walItems[item.id] = std::move(payload);
        g_itemCrcOfId[item.id] = payloadCrc;
        addedIds.push_back(item.id);
        rescued.push_back(std::move(item));
    }

    g_walFileInitialized = false;   // 不往旧冲突 WAL 追加标记，直接提交合并主库并重置为新空 WAL
    g_walRecordCount = addedIds.size();
    g_walMismatch = false;
    if (!checkpointStore(true)) {
        for (uint32_t id : addedIds) {
            g_walItems.erase(id);
            g_itemCrcOfId.erase(id);
        }
        g_nextId = savedNextId;
        g_walRecordCount = 0;
        g_walMismatch = true;
        rescued.clear();
        logf("WAL 冲突抢救合并失败，仍维持只读并保留冲突备份");
        return false;
    }
    g_walConflict = {};
    logf("WAL 冲突已解决：已抢救 %zu 件新增装备合并入主库并重置 WAL", rescued.size());
    return true;
}

void requestIconCachePrune() { ++g_iconPruneRequested; }
bool iconCacheWritable() { return g_iconPruneRequested.load() == g_iconPruneCompleted.load(); }

std::string prepareStore(const std::string& root, bool gameCloudEnabled) {
    if (g_file != INVALID_HANDLE_VALUE) CloseHandle(g_file);
    closeLocalWalFile();
    if (g_storeLock != INVALID_HANDLE_VALUE) CloseHandle(g_storeLock);
    g_file = g_storeLock = INVALID_HANDLE_VALUE;
    g_root = root;
    g_steamMode = false;
    g_steamAvailable = false;
    g_steamLoaded = false;
    g_steamMainCommitted = false;
    g_steamReadOnly = false;
    g_walMismatch = false;
    g_steamBytes.clear();
    g_steamBackupSynced = false;
    g_walBytes.clear();
    g_walBackupSynced = false;
    g_walFileInitialized = false;
    g_mainBaseCrc = 0;
    g_mainBaseNextId = 1;
    g_walSeq = 0;
    g_walRecordCount = 0;
    g_walDamaged = 0;
    g_walNeedsCheckpoint = false;
    g_walItems.clear();
    g_walRemoved.clear();
    g_itemCrcOfId.clear();
    g_walConflict = {};
    g_returnIntent = 0;
    g_unreadableIntent = false;
    if (!gameCloudEnabled) {
        logf("STEAM 装备库模式：本地（游戏内云存档关闭或接口不可用）");
        return root;
    }

    const auto status = steam_cloud::connect(g_steamAccount);
    if (status == steam_cloud::Status::Unavailable) {
        g_steamMode = true;
        logf("STEAM 会话或接口不可用，本次暂停装备操作");
        return root;
    }

    const std::string steamDir = root + "\\steam";
    const std::string dir = steamDir + "\\" + std::to_string(g_steamAccount);
    if (status == steam_cloud::Status::Disabled) {
        // 有云库历史时，原版仍在用 Steam 仓库。切回旧本地库可能复活已取回的装备。
        const auto attrs = GetFileAttributesA((dir + "\\items.gsv").c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES && missingFile(GetLastError())) {
            logf("STEAM 装备库模式：本地（Steam Cloud 开关关闭且无本机云库记录）");
            return root;
        }
        g_steamReadOnly = true;
    }
    g_steamMode = true;
    CreateDirectoryA(steamDir.c_str(), nullptr);
    CreateDirectoryA(dir.c_str(), nullptr);
    g_storeLock = CreateFileA((dir + "\\library.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
                              0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    g_steamAvailable = g_storeLock != INVALID_HANDLE_VALUE;
    if (!g_steamAvailable)
        logf("STEAM 无法锁定装备库（err=%lu），本次暂停装备操作", GetLastError());
    else
        logf("STEAM 装备库模式：云端%s（AppID=219990，文件=gdia/items.gsv）",
             g_steamReadOnly ? "只读，Steam Cloud 开关关闭" : "");
    g_returnFile = dir + "\\return.pending";
    return dir;
}

bool storeUsesSteam() { return g_steamMode; }

bool storeWritable() {
    return g_steamMode ? g_steamLoaded && !g_steamReadOnly && !g_returnIntent && !g_unreadableIntent && !g_walMismatch :
                         g_file != INVALID_HANDLE_VALUE && !g_walMismatch;
}

bool storeBeginReturn(uint32_t id) {
    if (!storeWritable()) return false;
    if (!g_steamMode) return true;
    if (!steam_cloud::enabled()) {
        logf("STEAM Cloud 已关闭，装备留在库里 id=%u", id);
        return false;
    }
    ReturnIntent intent;
    if (!returnIntent(id, intent) || !writeDiskBytes(g_returnFile, &intent, sizeof(intent))) {
        logf("STEAM 写取回记录失败 id=%u，装备留在库里", id);
        return false;
    }
    g_returnIntent = id;
    return true;
}

void storeFinishReturn() {
    if (!g_steamMode || !g_returnIntent) return;
    if (removeDiskFile(g_returnFile)) {
        g_returnIntent = 0;
        if (g_itemCrcOfId.empty() && (g_walRecordCount > 0 || shouldCompactMain()))
            checkpointStore(true);
        else if (g_walRecordCount >= kWalHardThreshold)
            checkpointStore(true);
    } else {
        logf("STEAM 清理取回记录失败 id=%u，本次暂停装备操作", g_returnIntent);
    }
}

uint32_t storeInterruptedReturn() { return g_returnIntent; }

bool storeStagePickup(const ItemRecord& item) {
    if (!storeWritable() || g_pickupFile.empty() || item.cloudId.rfind("pickup:", 0) != 0 ||
        (g_steamMode && !steam_cloud::enabled())) return false;
    if (GetFileAttributesA(g_pickupFile.c_str()) != INVALID_FILE_ATTRIBUTES || !missingFile(GetLastError()))
        return false;
    // 独立恢复副本复用装备块的格式和 CRC。id=1 只占位，提交正式库时重新分配。
    ItemRecord staged = item;
    staged.id = 1;
    std::vector<uint8_t> payload;
    if (!encode(staged, payload)) return false;
    const auto block = makeSlot(kSlotUsed, payload);
    return !block.empty() && writeDiskBytes(g_pickupFile, block.data(), static_cast<DWORD>(block.size()));
}

PickupFile storeReadPickup(ItemRecord& item) {
    std::vector<uint8_t> block;
    if (g_pickupFile.empty() || !readDiskBytes(g_pickupFile, block)) return PickupFile::Unreadable;
    if (block.empty()) return PickupFile::Missing;
    if (block.size() != kBlockSize) return PickupFile::Unreadable;
    uint32_t state = 0;
    memcpy(&state, block.data(), sizeof(state));
    if (state != kSlotUsed || decodeUsedSlot(block.data(), item) || item.id != 1 ||
        item.baseRecord.empty() || item.cloudId.rfind("pickup:", 0) != 0) return PickupFile::Unreadable;
    item.id = 0;
    return PickupFile::Readable;
}

bool storeClearPickup() {
    // 清理副本前确认本地库与 WAL 已刷盘，云库由 Steam 接口确认写入。
    const bool localFlushed = g_steamMode ||
                              ((g_walFile == INVALID_HANDLE_VALUE || FlushFileBuffers(g_walFile) != 0) &&
                               (g_file == INVALID_HANDLE_VALUE || FlushFileBuffers(g_file) != 0));
    return !g_pickupFile.empty() && localFlushed && removeDiskFile(g_pickupFile);
}

bool storeInit(const std::string& dir) {
    closeLocalWalFile();
    g_storeFile = dir + "\\items.gsv";
    g_walFilePath = dir + "\\items.wal";
    g_descFile = dir + "\\items.desc.db";
    g_pickupFile = dir + "\\pickup.pending";
    g_slotCount = g_nextIdHint = 0;
    g_nextId = 1;
    g_mainBaseNextId = 1;
    g_createTimeMs = 0;
    g_layoutVerified = false;
    g_walMismatch = false;
    g_walFileInitialized = false;
    g_walNeedsCheckpoint = false;
    g_descNeedsPrune = true;
    g_iconPruneCompleted.store(g_iconPruneRequested.load());
    uint64_t size;
    if (g_steamMode) {
        if (!g_steamAvailable || !openSteamStore(dir)) return false;
        size = g_steamBytes.size();
    } else {
        g_storeLock = CreateFileA((dir + "\\library.lock").c_str(), GENERIC_READ | GENERIC_WRITE,
                                  0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_storeLock != INVALID_HANDLE_VALUE) g_file = openLocalStoreFile(OPEN_ALWAYS);
        if (g_file == INVALID_HANDLE_VALUE) {
            if (g_storeLock != INVALID_HANDLE_VALUE) {
                CloseHandle(g_storeLock);
                g_storeLock = INVALID_HANDLE_VALUE;
            }
            logf("STORE 打不开 %s（err=%lu），本次只用内存", g_storeFile.c_str(), GetLastError());
            return false;
        }
        LARGE_INTEGER localSize;
        if (!GetFileSizeEx(g_file, &localSize)) {
            CloseHandle(g_file);
            g_file = INVALID_HANDLE_VALUE;
            CloseHandle(g_storeLock);
            g_storeLock = INVALID_HANDLE_VALUE;
            return false;
        }
        size = static_cast<uint64_t>(localSize.QuadPart);
    }

    if (size >= sizeof(Header)) {
        Header h;
        if (readAt(0, &h, sizeof(h)) && validHeader(h)) {
            g_slotCount = h.slotCount;
            g_createTimeMs = h.createTimeMs;
            g_nextIdHint = h.nextId;   // 老文件这里是 0，交给 storeLoadAll 兜底
            logf("STORE 已打开：%u 槽位 / %.2f MB", g_slotCount, (double)size / 1048576.0);
            return true;
        }
        // 头坏了：按文件长度推算槽位数，能救回来的块照常读；载入完成后重写头并刷盘
        g_slotCount = (uint32_t)((size - kHeaderSize) / kBlockSize);
        logf("STORE 警告：文件头不合法，按文件长度推算 %u 槽位（载入后重写头）", g_slotCount);
        return true;
    }

    if (size > 0) {
        logf("STORE 警告：文件过短（%llu 字节 < 64），重建空文件头", static_cast<unsigned long long>(size));
    }
    g_createTimeMs = GetTickCount64();
    if (!g_steamMode) {
        if (!writeHeader()) {
            logf("STORE 创建文件头失败（err=%lu）", GetLastError());
            CloseHandle(g_file);
            g_file = INVALID_HANDLE_VALUE;
            CloseHandle(g_storeLock);
            g_storeLock = INVALID_HANDLE_VALUE;
            return false;
        }
        flushStore();
    }
    logf("STORE 已创建：%s", g_storeFile.c_str());
    return true;
}

int storeLoadAll(std::vector<ItemRecord>& out) {
    out.clear();
    g_freeSlots.clear();
    g_slotOfId.clear();
    g_walItems.clear();
    g_walRemoved.clear();
    g_itemCrcOfId.clear();
    g_walConflict = {};
    g_damaged = 0;
    g_walDamaged = 0;
    g_walRecordCount = 0;
    g_walSeq = 0;
    g_walMismatch = false;
    g_walFileInitialized = false;
    g_walNeedsCheckpoint = false;
    g_layoutVerified = false;
    uint64_t size;
    if (g_steamMode) {
        if (!g_steamLoaded) return 0;
        size = g_steamBytes.size();
    } else {
        LARGE_INTEGER localSize;
        if (g_file == INVALID_HANDLE_VALUE || !GetFileSizeEx(g_file, &localSize)) return 0;
        size = static_cast<uint64_t>(localSize.QuadPart);
    }
    const uint64_t body = size > kHeaderSize ? size - kHeaderSize : 0;
    if (body / kBlockSize > (std::numeric_limits<uint32_t>::max)()) {
        logf("STORE 文件超过可寻址槽位，本次暂停装备操作");
        if (!g_steamMode) {
            CloseHandle(g_file);
            g_file = INVALID_HANDLE_VALUE;
        }
        return 0;
    }
    const uint32_t slotsInFile = static_cast<uint32_t>(body / kBlockSize);
    Header header = {};
    const bool headerRead = size >= kHeaderSize && readAt(0, &header, sizeof(header));
    const bool headerValid = headerRead && validHeader(header);
    const bool mainHeaderBad = !headerValid || header.slotCount != slotsInFile;
    const bool mainTailBad = (body % kBlockSize) != 0;
    bool complete = !mainHeaderBad && !mainTailBad;
    g_slotCount = slotsInFile;   // 可读范围以文件为准，避免按错误的头写出稀疏空洞

    // 同步流式计算磁盘主库原始字节的 CRC32，供 WAL 绑定校验使用。
    uint32_t rawMainCrcState = 0xFFFFFFFFu;
    if (headerRead) {
        rawMainCrcState = crc32Update(rawMainCrcState, reinterpret_cast<const uint8_t*>(&header), sizeof(header));
    } else if (size > 0) {
        std::vector<uint8_t> headBuf(static_cast<size_t>(size));
        if (readAt(0, headBuf.data(), static_cast<DWORD>(headBuf.size())))
            rawMainCrcState = crc32Update(rawMainCrcState, headBuf.data(), headBuf.size());
    }

    std::unordered_map<uint32_t, size_t> outIndexOfId;
    std::vector<uint8_t> blk(kBlockSize);
    uint32_t maxId = 0;
    for (uint32_t i = 0; i < g_slotCount; ++i) {
        if (!readAt(kHeaderSize + (uint64_t)i * kBlockSize, blk.data(), kBlockSize)) {
            complete = false;
            break;
        }
        rawMainCrcState = crc32Update(rawMainCrcState, blk.data(), kBlockSize);
        uint32_t state, slotCrc;
        memcpy(&state, &blk[0], 4);
        memcpy(&slotCrc, &blk[8], 4);
        if (state != kSlotUsed) {
            uint32_t len;
            memcpy(&len, blk.data() + 4, 4);
            memset(blk.data() + 8, 0, 4);
            if (state != kSlotFree || len != 0 || slotCrc != crc32(blk.data(), kBlockSize)) {
                complete = false;
                ++g_damaged;
                logf("STORE 槽位 %u：状态或校验异常（state=%u len=%u），按损坏槽回收", i, state, len);
            }
            g_freeSlots.push_back(i);
            continue;
        }
        ItemRecord r;
        if (const char* error = decodeUsedSlot(blk.data(), r)) {
            g_damaged++;
            logf("STORE 槽位 %u：%s，丢弃", i, error);
            g_freeSlots.push_back(i);
            continue;
        }
        auto existing = g_slotOfId.find(r.id);
        if (existing != g_slotOfId.end()) {
            complete = false;
            ++g_damaged;
            logf("STORE 槽位 %u：发现重复 id=%u（覆盖旧槽 %u）", i, r.id, existing->second);
            g_freeSlots.push_back(existing->second);
            existing->second = i;
            out[outIndexOfId[r.id]] = r;
        } else {
            g_slotOfId.emplace(r.id, i);
            outIndexOfId.emplace(r.id, out.size());
            out.push_back(r);
        }
        g_itemCrcOfId[r.id] = slotCrc;
        maxId = std::max(maxId, r.id);
    }
    if (mainTailBad && !g_steamMode) {
        const uint64_t tailOff = kHeaderSize + static_cast<uint64_t>(g_slotCount) * kBlockSize;
        const size_t tailLen = static_cast<size_t>(size - tailOff);
        std::vector<uint8_t> tail(tailLen);
        if (readAt(tailOff, tail.data(), static_cast<DWORD>(tailLen)))
            rawMainCrcState = crc32Update(rawMainCrcState, tail.data(), tail.size());
        logf("STORE 警告：主库尾部存在未对齐残片（%zu 字节），载入后截断修复", tailLen);
    }
    g_mainBaseCrc = g_steamMode ? crc32(g_steamBytes.data(), g_steamBytes.size())
                                : (rawMainCrcState ^ 0xFFFFFFFFu);
    g_mainBaseNextId = std::max(maxId + 1, g_nextIdHint);

    // ---- 读取并重放 WAL（本地与 Steam 共用同一套容错重放与检查点恢复逻辑）
    std::vector<uint8_t> walRaw;
    bool walPresent = false;
    bool walReadOk = true;
    if (g_steamMode) {
        walPresent = !g_walBytes.empty();
        walRaw = g_walBytes;
    } else {
        bool walMissing = false;
        walReadOk = readLocalWalBytes(g_walFilePath, walRaw, walMissing);
        walPresent = !walMissing;
    }

    bool walCleanAfterCheckpoint = false;
    bool walReplayed = false;
    if (!walReadOk) {
        g_walMismatch = true;
        logf("WAL 无法读取 %s，本次暂停装备操作", g_walFilePath.c_str());
    } else if (walPresent) {
        WalHeader wh = {};
        const bool whValid = walRaw.size() >= kWalHeaderSize &&
                             (memcpy(&wh, walRaw.data(), sizeof(wh)), validWalHeader(wh));
        const WalParseResult parsed = parseWalRecords(walRaw, whValid ? kWalHeaderSize : 0);

        auto applyWalRecords = [&](bool requireNewAddId) {
            std::unordered_set<uint32_t> removedOutIds;
            for (const auto& rec : parsed.records) {
                if (rec.op == kWalOpAdd) {
                    if (requireNewAddId && rec.item.id < g_mainBaseNextId) {
                        logf("WAL 忽略可能过期的入库记录 id=%u（< 主库 nextId=%u）", rec.item.id, g_mainBaseNextId);
                        continue;
                    }
                    maxId = std::max(maxId, rec.item.id);
                    g_walRemoved.erase(rec.item.id);
                    removedOutIds.erase(rec.item.id);
                    g_walItems[rec.item.id] = rec.payload;
                    g_itemCrcOfId[rec.item.id] = rec.payloadCrc;
                    auto it = outIndexOfId.find(rec.item.id);
                    if (it != outIndexOfId.end()) {
                        out[it->second] = rec.item;
                    } else {
                        outIndexOfId.emplace(rec.item.id, out.size());
                        out.push_back(rec.item);
                    }
                    ++g_walRecordCount;
                } else if (rec.op == kWalOpRemove) {
                    maxId = std::max(maxId, rec.itemId);
                    const bool wasLive = g_itemCrcOfId.erase(rec.itemId) > 0;
                    g_walItems.erase(rec.itemId);
                    if (g_slotOfId.count(rec.itemId)) g_walRemoved.insert(rec.itemId);
                    if (wasLive) removedOutIds.insert(rec.itemId);
                    ++g_walRecordCount;
                }
            }
            if (!removedOutIds.empty()) {
                out.erase(std::remove_if(out.begin(), out.end(),
                                         [&](const ItemRecord& x) { return removedOutIds.count(x.id) > 0; }),
                          out.end());
            }
            g_walSeq = parsed.maxSeq;
            g_walDamaged += parsed.damaged;
            walReplayed = g_walRecordCount > 0 || parsed.damaged > 0;
        };

        if (whValid && parsed.businessRecords == 0 && parsed.damaged == 0) {
            if (wh.baseCrc32 == g_mainBaseCrc && wh.baseCreateTimeMs == g_createTimeMs) {
                g_walFileInitialized = true;
            } else {
                // 空 WAL（0 条业务记录），无数据冲突风险，下次写入或合并时重建即可。
                g_walFileInitialized = false;
            }
        } else if (whValid && (wh.baseCrc32 != g_mainBaseCrc || wh.baseCreateTimeMs != g_createTimeMs)) {
            if (parsed.hasCheckpointTarget && parsed.checkpointTargetCrc == g_mainBaseCrc) {
                logf("WAL 检测到上次合并已完成主库提交（crc=%08x），直接清理旧日志", g_mainBaseCrc);
                walCleanAfterCheckpoint = true;
            } else {
                g_walMismatch = true;
                g_walConflict = {};
                g_walConflict.active = true;
                g_walConflict.rawWal = walRaw;

                // 收集主库所有装备去除 id 后的本体字节指纹，避免抢救时重复并入已存在的同一件装备。
                std::unordered_set<std::string> mainFingerprints;
                mainFingerprints.reserve(out.size() * 2 + 1);
                std::vector<uint8_t> enc;
                for (const auto& existing : out) {
                    if (encode(existing, enc) && enc.size() > 4)
                        mainFingerprints.emplace(reinterpret_cast<const char*>(enc.data() + 4), enc.size() - 4);
                }

                // 仅收集冲突 WAL 中尚未在主库出现且未被同一 WAL 自己删掉的新增装备。
                std::vector<ItemRecord> walAdds;
                std::unordered_map<uint32_t, size_t> walAddIndex;
                for (const auto& rec : parsed.records) {
                    if (rec.op == kWalOpAdd) {
                        walAddIndex[rec.itemId] = walAdds.size();
                        walAdds.push_back(rec.item);
                    } else if (rec.op == kWalOpRemove) {
                        auto it = walAddIndex.find(rec.itemId);
                        if (it != walAddIndex.end()) {
                            walAdds[it->second].id = 0;   // 同一 WAL 内先增后删：无需抢救
                            walAddIndex.erase(it);
                        } else {
                            ++g_walConflict.removeCount;
                        }
                    }
                }
                for (auto& cand : walAdds) {
                    if (cand.id == 0) continue;
                    if (encode(cand, enc) && enc.size() > 4) {
                        const std::string fp(reinterpret_cast<const char*>(enc.data() + 4), enc.size() - 4);
                        if (!mainFingerprints.insert(fp).second) continue;
                    }
                    g_walConflict.rescueItems.push_back(std::move(cand));
                }
                logf("WAL 与主装备库不匹配（walBase=%08x main=%08x），已只读载入主库 %zu 件"
                     "（冲突 WAL 可抢救新增 %zu 件，待忽略删除 %zu 条），请在面板处理冲突",
                     wh.baseCrc32, g_mainBaseCrc, out.size(), g_walConflict.rescueItems.size(),
                     g_walConflict.removeCount);
            }
        } else if (whValid) {
            applyWalRecords(false);
            g_walFileInitialized = true;
            if (g_walDamaged > 0) {
                saveCorruptWalCopy(walRaw);
                g_walNeedsCheckpoint = true;
            }
            if (g_walRecordCount >= kWalSoftThreshold) g_walNeedsCheckpoint = true;
            logf("WAL 已重放 %zu 条记录（损坏 %d 条，当前累计 %zu 条）",
                 g_walRecordCount, g_walDamaged, g_walRecordCount);
        } else {
            // WAL 文件头损坏：保留诊断副本，检查是否已有完成合并标记，否则安全恢复完好帧并立即合并自愈。
            saveCorruptWalCopy(walRaw);
            ++g_walDamaged;
            logf("WAL 文件头损坏（%zu 字节），尝试按同步标记恢复有效记录", walRaw.size());
            if (parsed.hasCheckpointTarget && parsed.checkpointTargetCrc == g_mainBaseCrc) {
                logf("WAL 虽头损坏但发现已提交主库的合并标记（crc=%08x），直接重置日志", g_mainBaseCrc);
                walCleanAfterCheckpoint = true;
            } else {
                applyWalRecords(true);
                g_walFileInitialized = false;
                g_walNeedsCheckpoint = true;
                logf("WAL 头损坏恢复完成：救回 %zu 条记录，丢弃损坏 %d 处", g_walRecordCount, g_walDamaged);
            }
        }
    }

    g_nextId = maxId + 1;
    if (g_nextId < g_nextIdHint) g_nextId = g_nextIdHint;   // 删掉最高号也不复用 id

    // 本地主库头/尾修复（必须在 WAL 比对之后执行，以免改动原始主库 CRC 导致误判）。
    if (!g_steamMode && !g_walMismatch && (mainHeaderBad || mainTailBad || g_damaged > 0)) {
        if (g_createTimeMs == 0) g_createTimeMs = GetTickCount64();
        if (mainTailBad) {
            LARGE_INTEGER endPos{};
            endPos.QuadPart = static_cast<LONGLONG>(kHeaderSize + static_cast<uint64_t>(g_slotCount) * kBlockSize);
            if (SetFilePointerEx(g_file, endPos, nullptr, FILE_BEGIN)) SetEndOfFile(g_file);
        }
        writeHeader();
        flushStore();
        const size_t repairedSize = kHeaderSize + static_cast<size_t>(g_slotCount) * kBlockSize;
        std::vector<uint8_t> repaired(repairedSize);
        if (repairedSize > 0 && readAt(0, repaired.data(), static_cast<DWORD>(repairedSize)))
            g_mainBaseCrc = crc32(repaired.data(), repaired.size());
        if (walReplayed || g_walFileInitialized) g_walNeedsCheckpoint = true;
    }

    if (g_steamMode) loadReturnIntent();
    g_layoutVerified = complete && !g_damaged && !g_walDamaged && !g_walMismatch;
    logf("STORE 载入 %zu 件（主库损坏 %d，WAL 记录 %zu / 损坏 %d，空闲槽 %zu，nextId=%u）",
         out.size(), g_damaged, g_walRecordCount, g_walDamaged, g_freeSlots.size(), g_nextId);

    if (walCleanAfterCheckpoint && storeWritable()) {
        resetWalToEmpty(g_mainBaseCrc, g_slotCount, g_nextId, false);
        g_layoutVerified = complete && !g_damaged && !g_walMismatch;
    } else if (storeWritable() && !g_returnIntent) {
        if (g_walNeedsCheckpoint || (g_walRecordCount > 0 && g_itemCrcOfId.empty()) ||
            (g_walRecordCount == 0 && shouldCompactMain())) {
            checkpointStore(true);
        }
    }
    if (g_layoutVerified) {
        requestIconCachePrune();
        retryIconPrune();
    }
    return (int)out.size();
}

uint32_t storeAppend(ItemRecord& r) {
    if (!storeWritable() || g_nextId == (std::numeric_limits<uint32_t>::max)()) return 0;
    const uint32_t assigned = g_nextId;
    r.id = assigned;
    const auto started = PerfClock::now();
    std::vector<uint8_t> payload;
    if (!encode(r, payload)) return 0;
    const auto encoded = PerfClock::now();

    uint32_t payloadCrc = 0;
    if (!appendWalRecord(kWalOpAdd, assigned, payload, "入库", &payloadCrc)) {
        logf("STORE WAL 入库失败 id=%u，本次不入库", r.id);
        return 0;
    }
    const auto committed = PerfClock::now();

    g_nextId = assigned + 1;
    g_walItems[assigned] = std::move(payload);
    g_walRemoved.erase(assigned);
    g_itemCrcOfId[assigned] = payloadCrc;
    ++g_walRecordCount;
    if (g_walRecordCount >= kWalSoftThreshold) g_walNeedsCheckpoint = true;

    const auto pruning = PerfClock::now();
    retryIconPrune();
    const auto pruned = PerfClock::now();
    // 达到硬阈值（1200 条）时强制立即合并；1000..1199 条等关仓/空闲帧再合并。
    if (g_walRecordCount >= kWalHardThreshold) checkpointStore(true);

    logf("PERF STORE 入库 id=%u 模式=%s WAL条数=%zu 编码=%.3fms WAL提交=%.3fms 图标清理检查=%.3fms",
         r.id, g_steamMode ? "Steam" : "本地", g_walRecordCount,
         perfMs(encoded - started), perfMs(committed - encoded), perfMs(pruned - pruning));
    return r.id;
}

bool storeRemove(uint32_t id) {
    if (g_steamMode) {
        if (!g_steamLoaded || g_steamReadOnly || g_unreadableIntent || g_walMismatch ||
            (g_returnIntent && g_returnIntent != id))
            return false;
    } else if (g_file == INVALID_HANDLE_VALUE || g_walMismatch) {
        return false;
    }
    if (!g_itemCrcOfId.count(id)) return false;

    const std::vector<uint8_t> empty;
    if (!appendWalRecord(kWalOpRemove, id, empty, g_returnIntent ? "取回" : "删除")) {
        logf("STORE WAL 清除失败 id=%u", id);
        return false;
    }

    g_itemCrcOfId.erase(id);
    g_walItems.erase(id);
    if (g_slotOfId.count(id)) g_walRemoved.insert(id);
    ++g_walRecordCount;
    if (g_walRecordCount >= kWalSoftThreshold) g_walNeedsCheckpoint = true;

    // 非 Steam 取回流程（即本地模式或直接删除）：空库或达硬阈值立即合并；Steam 取回在 storeFinishReturn 后合并。
    if (!g_returnIntent) {
        if (g_itemCrcOfId.empty() || g_walRecordCount >= kWalHardThreshold)
            checkpointStore(true);
    }
    retryIconPrune();
    return true;
}

// ---------------------------------------------------------------- 描述缓存

bool descFill(std::vector<ItemRecord>& items, std::string& stamp) {
    stamp.clear();
    // 主库完整时才清孤儿缓存。即使库存为空，也要回收上次中断留下的描述。
    if (g_layoutVerified) {
        if (sqlite3* writable = openDescDb(g_descFile, SQLITE_OPEN_READWRITE)) {
            if (pruneDescriptions(writable)) compactDescriptions(writable);
            sqlite3_close(writable);
        }
    }
    if (items.empty()) return false;

    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READONLY);
    if (!db) {
        logf("DESC 缓存打不开（不影响装备本体，面板会提示刷新）");
        return false;
    }

    bool ok = true;
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT v FROM meta WHERE k='data_stamp'", -1, &st, nullptr) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) {
                const unsigned char* v = sqlite3_column_text(st, 0);
                if (v) stamp = (const char*)v;
            }
            sqlite3_finalize(st);
        } else {
            ok = false;
        }
    }

    std::unordered_map<uint32_t, size_t> idx;
    idx.reserve(items.size() * 2);
    for (size_t i = 0; i < items.size(); ++i) idx[items[i].id] = i;

    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT id,name,level_req,bitmap FROM item_desc", -1, &st, nullptr) ==
            SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                auto it = idx.find((uint32_t)sqlite3_column_int64(st, 0));
                if (it == idx.end()) continue;
                ItemRecord& r = items[it->second];
                if (const unsigned char* nm = sqlite3_column_text(st, 1)) r.name = (const char*)nm;
                r.level = (uint32_t)sqlite3_column_int64(st, 2);
                if (const unsigned char* bm = sqlite3_column_text(st, 3)) r.bitmapName = (const char*)bm;
            }
            sqlite3_finalize(st);
        } else {
            ok = false;
        }
    }

    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT item_id,cls,text FROM item_line ORDER BY item_id,ord", -1, &st,
                               nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                auto it = idx.find((uint32_t)sqlite3_column_int64(st, 0));
                if (it == idx.end()) continue;
                TextLine l;
                l.cls = (uint32_t)sqlite3_column_int64(st, 1);
                if (const unsigned char* t = sqlite3_column_text(st, 2)) l.text = (const char*)t;
                items[it->second].lines.push_back(l);
            }
            sqlite3_finalize(st);
        } else {
            ok = false;
        }
    }

    sqlite3_close(db);
    if (!ok) {
        logf("DESC 缓存损坏，按空描述处理（刷新缓存可重建）");
        for (auto& r : items) {
            r.lines.clear();
            r.name.clear();
            r.bitmapName.clear();
        }
        stamp.clear();
        return false;
    }
    size_t withText = 0;
    size_t renamed = 0;
    for (auto& r : items) {
        // 名称行优先：修复旧版漏认名称类后缓存下来的 DBR 文件名，不改装备本体。
        const std::string name = text::displayName(r);
        if (r.name != name) {
            r.name = name;
            ++renamed;
        }
        if (!r.lines.empty()) withText++;
    }
    if (renamed) logf("DESC 已按游戏名称行校正 %zu 件名称", renamed);
    logf("DESC 已载入：%zu/%zu 件有文本", withText, items.size());
    return !stamp.empty();
}

bool descRebuild(const std::vector<ItemRecord>& items, const std::string& stamp) {
    const auto started = PerfClock::now();
    const std::string tmp = g_descFile + ".tmp";
    DeleteFileA(tmp.c_str());

    sqlite3* db = openDescDb(tmp, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) {
        logf("DESC 建库失败：%s", tmp.c_str());
        return false;
    }
    exec(db, "PRAGMA journal_mode=OFF");
    exec(db, "PRAGMA synchronous=OFF");
    exec(db, "CREATE TABLE meta(k TEXT PRIMARY KEY, v TEXT)");
    exec(db, "CREATE TABLE item_desc(id INTEGER PRIMARY KEY, name TEXT, rarity INTEGER, "
             "level_req INTEGER, bitmap TEXT)");
    exec(db, "CREATE TABLE item_line(item_id INTEGER, ord INTEGER, cls INTEGER, text TEXT, "
             "PRIMARY KEY(item_id, ord))");
    exec(db, "BEGIN");

    bool ok = true;
    sqlite3_stmt* si = nullptr;
    sqlite3_stmt* sl = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT INTO item_desc(id,name,rarity,level_req,bitmap) VALUES(?,?,?,?,?)",
                           -1, &si, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "INSERT INTO item_line(item_id,ord,cls,text) VALUES(?,?,?,?)", -1, &sl,
                           nullptr) != SQLITE_OK) {
        ok = false;
    }
    const auto prepared = PerfClock::now();
    size_t lines = 0;
    if (ok) {
        for (const auto& r : items) {
            lines += r.lines.size();
            sqlite3_bind_int64(si, 1, r.id);
            sqlite3_bind_text(si, 2, r.name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(si, 3, 0);
            sqlite3_bind_int64(si, 4, r.level);
            sqlite3_bind_text(si, 5, r.bitmapName.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(si) != SQLITE_DONE) ok = false;
            sqlite3_reset(si);
            for (size_t i = 0; i < r.lines.size(); ++i) {
                sqlite3_bind_int64(sl, 1, r.id);
                sqlite3_bind_int64(sl, 2, (sqlite3_int64)i);
                sqlite3_bind_int64(sl, 3, r.lines[i].cls);
                sqlite3_bind_text(sl, 4, r.lines[i].text.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(sl) != SQLITE_DONE) ok = false;
                sqlite3_reset(sl);
            }
        }
    }
    sqlite3_finalize(si);
    sqlite3_finalize(sl);
    const auto inserted = PerfClock::now();
    exec(db, ok ? "COMMIT" : "ROLLBACK");

    if (ok) {
        sqlite3_stmt* sm = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT INTO meta(k,v) VALUES(?,?)", -1, &sm, nullptr) == SQLITE_OK) {
            const char* kv[2][2] = {{"schema", "1"}, {"data_stamp", stamp.c_str()}};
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
    logf("PERF DESC 重建写入 件数=%zu 行=%zu 建库准备=%.3fms 写行=%.3fms 事务和关闭=%.3fms",
         items.size(), lines, perfMs(prepared - started), perfMs(inserted - prepared),
         perfMs(PerfClock::now() - inserted));

    if (!ok) {
        DeleteFileA(tmp.c_str());
        logf("DESC 重建失败，保留旧缓存");
        return false;
    }
    const auto replacing = PerfClock::now();
    if (!MoveFileExA(tmp.c_str(), g_descFile.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD error = GetLastError();
        logf("DESC 替换失败 err=%lu 用时=%.3fms", error, perfMs(PerfClock::now() - replacing));
        DeleteFileA(tmp.c_str());
        return false;
    }
    g_descNeedsPrune = false;
    logf("DESC 已重建：%zu 件，替换=%.3fms", items.size(), perfMs(PerfClock::now() - replacing));
    return true;
}

// 捕获时增量写一条：本体（items.gsv）与描述（items.desc.db）必须同一次操作里落盘，
// 否则重启后新装备没有名称/属性，而且指纹不变、面板也不会提示刷新。
// 同时把当前数据指纹写进 meta：这批文本就是按当前游戏数据生成的。
bool descUpsert(const ItemRecord& r, const std::string& stamp) {
    if (g_descFile.empty()) return false;
    const auto started = PerfClock::now();
    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) {
        logf("DESC 增量写打不开：%s", g_descFile.c_str());
        return false;
    }
    exec(db, "CREATE TABLE IF NOT EXISTS meta(k TEXT PRIMARY KEY, v TEXT)");
    exec(db, "CREATE TABLE IF NOT EXISTS item_desc(id INTEGER PRIMARY KEY, name TEXT, rarity INTEGER, "
             "level_req INTEGER, bitmap TEXT)");
    exec(db, "CREATE TABLE IF NOT EXISTS item_line(item_id INTEGER, ord INTEGER, cls INTEGER, text TEXT, "
             "PRIMARY KEY(item_id, ord))");

    const auto schemaReady = PerfClock::now();
    bool ok = pruneDescriptions(db);
    const auto pruned = PerfClock::now();
    if (ok) ok = exec(db, "BEGIN");
    if (ok) ok = execId(db, "DELETE FROM item_desc WHERE id=?", r.id);
    if (ok) ok = execId(db, "DELETE FROM item_line WHERE item_id=?", r.id);

    if (ok) {
        sqlite3_stmt* si = nullptr;
        ok = sqlite3_prepare_v2(db, "INSERT INTO item_desc(id,name,rarity,level_req,bitmap) "
                                    "VALUES(?,?,?,?,?)",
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
                sqlite3_bind_int64(sl, 2, (sqlite3_int64)i);
                sqlite3_bind_int64(sl, 3, r.lines[i].cls);
                sqlite3_bind_text(sl, 4, r.lines[i].text.c_str(), -1, SQLITE_TRANSIENT);
                ok = sqlite3_step(sl) == SQLITE_DONE;
                sqlite3_reset(sl);
            }
        }
        sqlite3_finalize(sl);
    }
    if (ok) {
        sqlite3_stmt* sm = nullptr;
        ok = sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(k,v) VALUES('data_stamp',?)", -1, &sm,
                                nullptr) == SQLITE_OK;
        if (ok) {
            sqlite3_bind_text(sm, 1, stamp.c_str(), -1, SQLITE_TRANSIENT);
            ok = sqlite3_step(sm) == SQLITE_DONE;
        }
        sqlite3_finalize(sm);
    }

    const auto rowsWritten = PerfClock::now();
    if (sqlite3_get_autocommit(db) == 0) ok = exec(db, ok ? "COMMIT" : "ROLLBACK") && ok;
    sqlite3_close(db);
    logf("PERF DESC 增量写 id=%u 行=%zu 成功=%d 打开和建表=%.3fms 清理检查=%.3fms "
         "写行=%.3fms 事务和关闭=%.3fms",
         r.id, r.lines.size(), ok, perfMs(schemaReady - started), perfMs(pruned - schemaReady),
         perfMs(rowsWritten - pruned), perfMs(PerfClock::now() - rowsWritten));
    if (!ok) logf("DESC 增量写失败 id=%u（装备本体已存，刷新缓存可重建）", r.id);
    return ok;
}

// 删掉该 id 的描述行；描述库不存在就当作没东西要删
bool descDelete(uint32_t id) {
    if (g_descFile.empty()) return true;
    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READWRITE);
    if (!db) {
        const DWORD attrs = GetFileAttributesA(g_descFile.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES && missingFile(GetLastError())) return true;
        g_descNeedsPrune = true;
        return false;
    }
    bool ok = exec(db, "BEGIN");
    if (ok) ok = execId(db, "DELETE FROM item_desc WHERE id=?", id);
    if (ok) ok = execId(db, "DELETE FROM item_line WHERE item_id=?", id);
    if (sqlite3_get_autocommit(db) == 0) ok = exec(db, ok ? "COMMIT" : "ROLLBACK") && ok;
    if (ok && pruneDescriptions(db)) compactDescriptions(db);
    sqlite3_close(db);
    if (!ok) {
        g_descNeedsPrune = true;
        logf("DESC 删除失败 id=%u，下次打开缓存时补清", id);
    }
    return ok;
}

}  // namespace gdia
