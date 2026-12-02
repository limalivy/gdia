// 装备存储实现：items.gsv（定长块 + 每块 CRC）+ items.desc.db（SQLite 描述缓存）。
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

HANDLE g_file = INVALID_HANDLE_VALUE;
HANDLE g_storeLock = INVALID_HANDLE_VALUE;
bool g_steamMode = false;
bool g_steamAvailable = false;
bool g_steamLoaded = false;
bool g_steamReadOnly = false;
uint64_t g_steamAccount = 0;
std::string g_root;
std::vector<uint8_t> g_steamBytes;
bool g_steamBackupSynced = false;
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

uint32_t crc32(const uint8_t* p, size_t n) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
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
                if (parsed.ec != std::errc{} || parsed.ptr != end || g_slotOfId.count(id)) continue;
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

bool patchSteamBackup(uint64_t oldSize, uint64_t off, const void* block, const Header* header, bool& incremental) {
    incremental = false;
    if (!g_steamBackupSynced) return backupSteamSnapshot();
    const HANDLE file = CreateFileA(g_storeFile.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        g_steamBackupSynced = false;
        return backupSteamSnapshot();
    }
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && static_cast<uint64_t>(size.QuadPart) == oldSize;
    if (ok) {
        OVERLAPPED ov{};
        ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFFull);
        ov.OffsetHigh = static_cast<DWORD>(off >> 32);
        DWORD put = 0;
        ok = WriteFile(file, block, kBlockSize, &put, &ov) && put == kBlockSize;
    }
    if (ok && header) {
        OVERLAPPED ov{};
        DWORD put = 0;
        ok = WriteFile(file, header, sizeof(*header), &put, &ov) && put == sizeof(*header);
    }
    if (ok) ok = FlushFileBuffers(file) != 0;
    CloseHandle(file);
    if (ok) {
        incremental = true;
        return true;
    }
    g_steamBackupSynced = false;
    return backupSteamSnapshot();
}

bool openSteamStore(const std::string& dir) {
    std::vector<uint8_t> snapshot, backup;
    if (!steam_cloud::read(snapshot)) {
        logf("STEAM 读取装备库失败，本次暂停装备操作");
        return false;
    }
    const bool backupReadable = readDiskBytes(g_storeFile, backup);
    if (!backupReadable) {
        backup.clear();
        logf("STEAM 本地备份无法读取");
    }

    bool migrate = false;
    if (snapshot.empty()) {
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
            migrate = true;
        }
    }

    if (!snapshot.empty() && !validSteamSnapshot(snapshot)) {
        logf("STEAM 装备库格式或校验失败，本次暂停装备操作（来源=%s）", migrate ? "旧本地库" : "Steam");
        return false;
    }
    if (snapshot != backup && !discardCloudCache(dir)) {
        logf("STEAM 清理旧描述或图标缓存失败，本次暂停装备操作");
        return false;
    }
    if (migrate && !steam_cloud::write(snapshot)) {
        logf("STEAM 旧装备库提交失败，旧本地库保留");
        return false;
    }

    const bool changed = snapshot != backup;
    if (snapshot.empty()) {
        g_createTimeMs = GetTickCount64();
        const Header blank = makeHeader(0, 1);
        g_steamBytes.resize(sizeof(blank));
        memcpy(g_steamBytes.data(), &blank, sizeof(blank));
        g_steamBackupSynced = false;
        logf("STEAM 首次使用，装备库为空");
    } else {
        g_steamBytes = std::move(snapshot);
        if (changed)
            backupSteamSnapshot();
        else
            g_steamBackupSynced = true;
        logf("STEAM %s：%zu 字节 crc=%08x%s", migrate ? "旧库已提交" : "已采用 Steam 副本",
             g_steamBytes.size(), crc32(g_steamBytes.data(), g_steamBytes.size()),
             changed ? "，描述和图标将在本机重建" : "");
    }
    g_steamLoaded = true;
    return true;
}

bool commitSlot(uint32_t slot, const std::vector<uint8_t>& block, const Header* header, const char* action) {
    const uint64_t off = kHeaderSize + static_cast<uint64_t>(slot) * kBlockSize;
    if (!g_steamMode) return writeAt(off, block.data(), kBlockSize);
    if (!g_steamLoaded || off + kBlockSize > steam_cloud::kMaxBytes) return false;

    const auto started = PerfClock::now();
    const size_t oldSize = g_steamBytes.size();
    const bool hadSlot = off + kBlockSize <= oldSize;
    uint8_t oldBlock[kBlockSize];
    if (hadSlot) memcpy(oldBlock, g_steamBytes.data() + off, kBlockSize);
    Header oldHeader{};
    const bool hadHeader = header && oldSize >= sizeof(Header);
    if (hadHeader) memcpy(&oldHeader, g_steamBytes.data(), sizeof(Header));

    if (g_steamBytes.size() < off + kBlockSize)
        g_steamBytes.resize(static_cast<size_t>(off + kBlockSize));
    memcpy(g_steamBytes.data() + off, block.data(), kBlockSize);
    if (header) memcpy(g_steamBytes.data(), header, sizeof(*header));
    const auto prepared = PerfClock::now();

    const bool ok = steam_cloud::write(g_steamBytes);
    const auto written = PerfClock::now();
    if (!ok) {
        const size_t nextSize = g_steamBytes.size();
        if (hadSlot) memcpy(g_steamBytes.data() + off, oldBlock, kBlockSize);
        if (hadHeader) memcpy(g_steamBytes.data(), &oldHeader, sizeof(Header));
        g_steamBytes.resize(oldSize);
        logf("STEAM %s提交失败，保留上次 Steam 副本：%zu 字节 快照准备=%.3fms Steam写入=%.3fms",
             action, nextSize, perfMs(prepared - started), perfMs(written - prepared));
        return false;
    }
    bool incrementalBackup = false;
    patchSteamBackup(oldSize, off, block.data(), header, incrementalBackup);
    const auto backedUp = PerfClock::now();
    uint32_t slotCrc = 0;
    memcpy(&slotCrc, block.data() + 8, sizeof(slotCrc));
    logf("STEAM %s已提交：%zu 字节 slot=%u slotCrc=%08x（等待 Steam 同步） "
         "快照准备=%.3fms Steam写入=%.3fms 本机备份(%s)=%.3fms",
         action, g_steamBytes.size(), slot, slotCrc, perfMs(prepared - started),
         perfMs(written - prepared), incrementalBackup ? "增量" : "全量", perfMs(backedUp - written));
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
    if (g_file == INVALID_HANDLE_VALUE) logf("STORE 压缩后无法重新打开，本次暂停装备操作");
    if (!replaced) removeDiskFile(tmp);
    return replaced;
}

void compactStore() {
    const size_t used = g_slotOfId.size();
    const size_t free = g_freeSlots.size();
    if (!g_layoutVerified || !storeWritable() || !free ||
        (used && (free < 16 || free < used))) return;
    const uint64_t packedSize = kHeaderSize + static_cast<uint64_t>(used) * kBlockSize;
    if (packedSize > steam_cloud::kMaxBytes) return;

    // 只搬移整块，保留所有物品字段、ID 和 nextId。
    std::vector<std::pair<uint32_t, uint32_t>> slots;
    slots.reserve(used);
    for (const auto& entry : g_slotOfId) slots.emplace_back(entry.second, entry.first);
    std::sort(slots.begin(), slots.end());
    std::vector<uint8_t> packed(static_cast<size_t>(packedSize));
    const Header header = makeHeader(static_cast<uint32_t>(used), g_nextId);
    memcpy(packed.data(), &header, sizeof(header));
    for (size_t i = 0; i < slots.size(); ++i) {
        const uint64_t old = kHeaderSize + static_cast<uint64_t>(slots[i].first) * kBlockSize;
        if (!readAt(old, packed.data() + kHeaderSize + i * kBlockSize, kBlockSize)) return;
    }

    const bool saved = g_steamMode ? steam_cloud::write(packed) : replaceLocalSnapshot(packed);
    if (!saved) {
        logf("STORE 压缩未提交，保留现有装备块");
        return;
    }
    if (g_steamMode) {
        g_steamBytes = std::move(packed);
        backupSteamSnapshot();
    }
    for (uint32_t i = 0; i < slots.size(); ++i) g_slotOfId.at(slots[i].second) = i;
    logf("STORE 已回收 %zu 个空槽（%u → %zu）", free, g_slotCount, used);
    g_slotCount = static_cast<uint32_t>(used);
    g_nextIdHint = g_nextId;
    g_freeSlots.clear();
}

struct ReturnIntent {
    uint32_t id;
    uint32_t slotCrc;
};

bool returnIntent(uint32_t id, ReturnIntent& intent) {
    const auto it = g_slotOfId.find(id);
    if (it == g_slotOfId.end()) return false;
    intent.id = id;
    return readAt(kHeaderSize + static_cast<uint64_t>(it->second) * kBlockSize + 8, &intent.slotCrc, 4);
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
    for (auto it = g_slotOfId.begin(); ok && it != g_slotOfId.end(); ++it) {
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
const std::string& descPath() { return g_descFile; }
void requestIconCachePrune() { ++g_iconPruneRequested; }
bool iconCacheWritable() { return g_iconPruneRequested.load() == g_iconPruneCompleted.load(); }

std::string prepareStore(const std::string& root, bool gameCloudEnabled) {
    if (g_file != INVALID_HANDLE_VALUE) CloseHandle(g_file);
    if (g_storeLock != INVALID_HANDLE_VALUE) CloseHandle(g_storeLock);
    g_file = g_storeLock = INVALID_HANDLE_VALUE;
    g_root = root;
    g_steamMode = false;
    g_steamAvailable = false;
    g_steamLoaded = false;
    g_steamReadOnly = false;
    g_steamBytes.clear();
    g_steamBackupSynced = false;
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
    return g_steamMode ? g_steamLoaded && !g_steamReadOnly && !g_returnIntent && !g_unreadableIntent :
                         g_file != INVALID_HANDLE_VALUE;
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
        compactStore();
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
    // 清理副本前确认本地库已经刷盘，云库由 Steam 接口确认写入。
    return !g_pickupFile.empty() && (g_steamMode || FlushFileBuffers(g_file)) && removeDiskFile(g_pickupFile);
}

bool storeInit(const std::string& dir) {
    g_storeFile = dir + "\\items.gsv";
    g_descFile = dir + "\\items.desc.db";
    g_pickupFile = dir + "\\pickup.pending";
    g_slotCount = g_nextIdHint = 0;
    g_nextId = 1;
    g_createTimeMs = 0;
    g_layoutVerified = false;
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
            logf("STORE 打不开 %s（err=%lu），本次只用内存", g_storeFile.c_str(), GetLastError());
            return false;
        }
        LARGE_INTEGER localSize;
        if (!GetFileSizeEx(g_file, &localSize)) {
            CloseHandle(g_file);
            g_file = INVALID_HANDLE_VALUE;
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
        // 头坏了：按文件长度推算槽位数，能救回来的块照常读；载入完成后重写头
        g_slotCount = (uint32_t)((size - kHeaderSize) / kBlockSize);
        logf("STORE 警告：文件头不合法，按文件长度推算 %u 槽位（载入后重写头）", g_slotCount);
        return true;
    }

    g_createTimeMs = GetTickCount64();
    writeHeader();
    logf("STORE 已创建：%s", g_storeFile.c_str());
    return true;
}

int storeLoadAll(std::vector<ItemRecord>& out) {
    out.clear();
    g_freeSlots.clear();
    g_slotOfId.clear();
    g_damaged = 0;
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
    Header header;
    bool complete = body % kBlockSize == 0 && readAt(0, &header, sizeof(header)) &&
                    validHeader(header) && header.slotCount == slotsInFile;
    g_slotCount = slotsInFile;   // 可读范围以文件为准，避免按错误的头写出稀疏空洞

    std::vector<uint8_t> blk(kBlockSize);
    uint32_t maxId = 0;
    for (uint32_t i = 0; i < g_slotCount; ++i) {
        if (!readAt(kHeaderSize + (uint64_t)i * kBlockSize, blk.data(), kBlockSize)) {
            complete = false;
            break;
        }
        uint32_t state;
        memcpy(&state, &blk[0], 4);
        if (state != kSlotUsed) {
            uint32_t len, crc;
            memcpy(&len, blk.data() + 4, 4);
            memcpy(&crc, blk.data() + 8, 4);
            memset(blk.data() + 8, 0, 4);
            if (state != kSlotFree || len || crc != crc32(blk.data(), kBlockSize)) complete = false;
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
        if (!g_slotOfId.emplace(r.id, i).second) {
            complete = false;
            g_slotOfId[r.id] = i;
        }
        maxId = std::max(maxId, r.id);
        out.push_back(r);
    }
    g_nextId = maxId + 1;
    if (g_nextId < g_nextIdHint) g_nextId = g_nextIdHint;   // 删掉最高号也不复用 id
    if (g_steamMode)
        loadReturnIntent();
    else if (g_damaged)
        writeHeader();   // 头可能是推算出来的，补一份正确的
    g_layoutVerified = complete && !g_damaged;
    logf("STORE 载入 %zu 件（损坏 %d，空闲槽 %zu，nextId=%u）", out.size(), g_damaged,
         g_freeSlots.size(), g_nextId);
    compactStore();
    if (g_layoutVerified) {
        requestIconCachePrune();
        retryIconPrune();
    }
    return (int)out.size();
}

uint32_t storeAppend(ItemRecord& r) {
    if (!storeWritable() || g_nextId == (std::numeric_limits<uint32_t>::max)()) return 0;
    const bool isNew = g_freeSlots.empty();
    if (isNew && g_slotCount == (std::numeric_limits<uint32_t>::max)()) return 0;
    const uint32_t slot = isNew ? g_slotCount : g_freeSlots.back();
    const uint32_t slots = isNew ? slot + 1 : g_slotCount;
    const uint32_t assigned = g_nextId;
    r.id = assigned;
    const auto started = PerfClock::now();
    std::vector<uint8_t> payload;
    if (!encode(r, payload)) return 0;
    const auto block = makeSlot(kSlotUsed, payload);
    const Header header = makeHeader(slots, assigned + 1);
    const auto encoded = PerfClock::now();
    if (block.empty() || !commitSlot(slot, block, &header, "入库")) {
        logf("STORE 写块失败 slot=%u id=%u，本次不入库", slot, r.id);
        return 0;
    }
    const auto committed = PerfClock::now();
    g_nextId = assigned + 1;
    g_slotCount = slots;
    if (!isNew) g_freeSlots.pop_back();
    // 头里带着 nextId，所以每次入库都得写它（64 字节，算不上写热点）。
    // 顺序是块先、头后：中途断电最多丢这次追加，不会让头指向一个不存在的块。
    PerfClock::duration headerTime{}, flushTime{};
    if (g_steamMode) {
        g_nextIdHint = g_nextId;
    } else {
        const auto headerStarted = PerfClock::now();
        if (!writeHeader()) logf("STORE 头写入失败（块已写，id 计数器可能落后）");
        const auto headerWritten = PerfClock::now();
        flushStore();
        headerTime = headerWritten - headerStarted;
        flushTime = PerfClock::now() - headerWritten;
    }
    g_slotOfId[r.id] = slot;
    const auto pruning = PerfClock::now();
    retryIconPrune();
    logf("PERF STORE 入库 id=%u slot=%u 模式=%s 编码=%.3fms 提交=%.3fms 本地头=%.3fms "
         "本地刷盘=%.3fms 图标清理检查=%.3fms",
         r.id, slot, g_steamMode ? "Steam" : "本地", perfMs(encoded - started), perfMs(committed - encoded),
         perfMs(headerTime), perfMs(flushTime), perfMs(PerfClock::now() - pruning));
    return r.id;
}

bool storeRemove(uint32_t id) {
    if (g_steamMode && (g_steamReadOnly || g_unreadableIntent ||
                        (g_returnIntent && g_returnIntent != id))) return false;
    auto it = g_slotOfId.find(id);
    if (it == g_slotOfId.end()) return false;
    const std::vector<uint8_t> empty;
    const auto block = makeSlot(kSlotFree, empty);
    if (!commitSlot(it->second, block, nullptr, g_returnIntent ? "取回" : "删除")) {
        logf("STORE 清块失败 slot=%u id=%u", it->second, id);
        return false;
    }
    flushStore();   // 清块后立即刷盘
    g_freeSlots.push_back(it->second);
    g_slotOfId.erase(it);
    compactStore();   // 云端正常取回在 storeFinishReturn 清完意图后再压缩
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
