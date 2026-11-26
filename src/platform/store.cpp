// 装备存储实现：items.gsv（定长块 + 每块 CRC）+ items.desc.db（SQLite 描述缓存）。
// 规范见 docs/store-format.md，改格式前先读那一份。
#include "core/store_port.h"
#include "core/text.h"

#include <windows.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "gdia.h"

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
uint32_t g_slotCount = 0;
uint32_t g_nextId = 1;
uint32_t g_nextIdHint = 0;   // 磁盘上那份头里的 nextId（0 = 未知）
uint64_t g_createTimeMs = 0;
std::vector<uint32_t> g_freeSlots;
std::unordered_map<uint32_t, uint32_t> g_slotOfId;
std::string g_storeFile;
std::string g_descFile;
int g_damaged = 0;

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

Header makeHeader() {
    Header h = {};
    memcpy(h.magic, kMagic, 8);
    h.version = kVersion;
    h.blockSize = kBlockSize;
    h.slotCount = g_slotCount;
    h.createTimeMs = g_createTimeMs;
    h.nextId = g_nextId;
    h.headerCrc = crc32((const uint8_t*)&h, 20);
    return h;
}

bool writeHeader() {
    Header h = makeHeader();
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

bool writeSlot(uint32_t slot, uint32_t state, const std::vector<uint8_t>& payload) {
    if (payload.size() > kBlockSize - 12) {
        logf("STORE 块溢出：payload %zu > %u", payload.size(), kBlockSize - 12);
        return false;
    }
    std::vector<uint8_t> blk(kBlockSize, 0);
    memcpy(&blk[0], &state, 4);
    const uint32_t len = (uint32_t)payload.size();
    memcpy(&blk[4], &len, 4);
    if (len) memcpy(&blk[12], payload.data(), len);
    const uint32_t crc = crc32(blk.data(), kBlockSize);   // crc 字段此时为 0
    memcpy(&blk[8], &crc, 4);
    return writeAt(kHeaderSize + (uint64_t)slot * kBlockSize, blk.data(), kBlockSize);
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

}  // namespace

// ---------------------------------------------------------------- 对外接口

const std::string& storePath() { return g_storeFile; }
const std::string& descPath() { return g_descFile; }

bool storeInit(const std::string& dir) {
    g_storeFile = dir + "\\items.gsv";
    g_descFile = dir + "\\items.desc.db";
    g_file = CreateFileA(g_storeFile.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_file == INVALID_HANDLE_VALUE) {
        logf("STORE 打不开 %s（err=%lu），本次只用内存", g_storeFile.c_str(), GetLastError());
        return false;
    }

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(g_file, &sz)) return false;
    if (sz.QuadPart >= (LONGLONG)sizeof(Header)) {
        Header h;
        if (readAt(0, &h, sizeof(h)) && memcmp(h.magic, kMagic, 8) == 0 && h.version == kVersion &&
            h.blockSize == kBlockSize && h.headerCrc == crc32((const uint8_t*)&h, 20)) {
            g_slotCount = h.slotCount;
            g_createTimeMs = h.createTimeMs;
            g_nextIdHint = h.nextId;   // 老文件这里是 0，交给 storeLoadAll 兜底
            logf("STORE 已打开：%u 槽位 / %.2f MB", g_slotCount, (double)sz.QuadPart / 1048576.0);
            return true;
        }
        // 头坏了：按文件长度推算槽位数，能救回来的块照常读；载入完成后重写头
        g_slotCount = (uint32_t)((sz.QuadPart - (LONGLONG)kHeaderSize) / kBlockSize);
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
    if (g_file == INVALID_HANDLE_VALUE) return 0;

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(g_file, &sz)) return 0;
    const uint64_t body = sz.QuadPart > (LONGLONG)kHeaderSize ? (uint64_t)(sz.QuadPart - kHeaderSize) : 0;
    const uint32_t slotsInFile = (uint32_t)(body / kBlockSize);
    if (slotsInFile > g_slotCount) g_slotCount = slotsInFile;   // 头没写全时以文件为准

    std::vector<uint8_t> blk(kBlockSize);
    uint32_t maxId = 0;
    for (uint32_t i = 0; i < g_slotCount; ++i) {
        if (!readAt(kHeaderSize + (uint64_t)i * kBlockSize, blk.data(), kBlockSize)) break;
        uint32_t state, len, crc;
        memcpy(&state, &blk[0], 4);
        memcpy(&len, &blk[4], 4);
        memcpy(&crc, &blk[8], 4);
        if (state != kSlotUsed) {
            g_freeSlots.push_back(i);
            continue;
        }
        if (len > kBlockSize - 12) {
            g_damaged++;
            logf("STORE 槽位 %u：长度非法（%u），丢弃", i, len);
            g_freeSlots.push_back(i);
            continue;
        }
        const uint32_t zero = 0;
        memcpy(&blk[8], &zero, 4);
        if (crc32(blk.data(), kBlockSize) != crc) {
            g_damaged++;
            logf("STORE 槽位 %u：校验失败，丢弃", i);
            g_freeSlots.push_back(i);
            continue;
        }
        ItemRecord r;
        if (!decode(blk.data() + 12, len, r)) {
            g_damaged++;
            logf("STORE 槽位 %u：内容解析失败，丢弃", i);
            g_freeSlots.push_back(i);
            continue;
        }
        g_slotOfId[r.id] = i;
        maxId = std::max(maxId, r.id);
        out.push_back(r);
    }
    g_nextId = maxId + 1;
    if (g_nextId < g_nextIdHint) g_nextId = g_nextIdHint;   // 删掉最高号也不复用 id
    if (g_damaged) writeHeader();   // 头可能是推算出来的，补一份正确的
    logf("STORE 载入 %zu 件（损坏 %d，空闲槽 %zu，nextId=%u）", out.size(), g_damaged,
         g_freeSlots.size(), g_nextId);
    return (int)out.size();
}

uint32_t storeAppend(ItemRecord& r) {
    if (g_file == INVALID_HANDLE_VALUE) return 0;

    uint32_t slot;
    bool isNew = false;
    if (!g_freeSlots.empty()) {
        slot = g_freeSlots.back();
        g_freeSlots.pop_back();
    } else {
        slot = g_slotCount;
        isNew = true;
    }

    r.id = g_nextId++;
    std::vector<uint8_t> payload;
    if (!encode(r, payload)) return 0;
    if (!writeSlot(slot, kSlotUsed, payload)) {
        logf("STORE 写块失败 slot=%u id=%u，本次不入库", slot, r.id);
        if (!isNew) g_freeSlots.push_back(slot);
        return 0;
    }
    if (isNew) g_slotCount = slot + 1;
    // 头里带着 nextId，所以每次入库都得写它（64 字节，算不上写热点）。
    // 顺序是块先、头后：中途断电最多丢这次追加，不会让头指向一个不存在的块。
    if (!writeHeader()) logf("STORE 头写入失败（块已写，id 计数器可能落后）");
    flushStore();
    g_slotOfId[r.id] = slot;
    return r.id;
}

bool storeRemove(uint32_t id) {
    auto it = g_slotOfId.find(id);
    if (it == g_slotOfId.end()) return false;
    const std::vector<uint8_t> empty;
    if (!writeSlot(it->second, kSlotFree, empty)) {
        logf("STORE 清块失败 slot=%u id=%u", it->second, id);
        return false;
    }
    flushStore();   // 装备已经进游戏了，这一块必须当场落盘
    g_freeSlots.push_back(it->second);
    g_slotOfId.erase(it);
    return true;
}

// ---------------------------------------------------------------- 描述缓存

bool descFill(std::vector<ItemRecord>& items, std::string& stamp) {
    stamp.clear();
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
    if (ok) {
        for (const auto& r : items) {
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

    if (!ok) {
        DeleteFileA(tmp.c_str());
        logf("DESC 重建失败，保留旧缓存");
        return false;
    }
    if (!MoveFileExA(tmp.c_str(), g_descFile.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        logf("DESC 替换失败 err=%lu", GetLastError());
        DeleteFileA(tmp.c_str());
        return false;
    }
    logf("DESC 已重建：%zu 件", items.size());
    return true;
}

// 捕获时增量写一条：本体（items.gsv）与描述（items.desc.db）必须同一次操作里落盘，
// 否则重启后新装备没有名称/属性，而且指纹不变、面板也不会提示刷新。
// 同时把当前数据指纹写进 meta：这批文本就是按当前游戏数据生成的。
bool descUpsert(const ItemRecord& r, const std::string& stamp) {
    if (g_descFile.empty()) return false;
    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) {
        logf("DESC 增量写打不开：%s", g_descFile.c_str());
        return false;
    }
    exec(db, "PRAGMA journal_mode=OFF");
    exec(db, "PRAGMA synchronous=OFF");
    exec(db, "CREATE TABLE IF NOT EXISTS meta(k TEXT PRIMARY KEY, v TEXT)");
    exec(db, "CREATE TABLE IF NOT EXISTS item_desc(id INTEGER PRIMARY KEY, name TEXT, rarity INTEGER, "
             "level_req INTEGER, bitmap TEXT)");
    exec(db, "CREATE TABLE IF NOT EXISTS item_line(item_id INTEGER, ord INTEGER, cls INTEGER, text TEXT, "
             "PRIMARY KEY(item_id, ord))");

    bool ok = exec(db, "BEGIN");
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

    exec(db, ok ? "COMMIT" : "ROLLBACK");
    sqlite3_close(db);
    if (!ok) logf("DESC 增量写失败 id=%u（装备本体已存，刷新缓存可重建）", r.id);
    return ok;
}

// 取回时删掉该 id 的描述行；描述库不存在就当作没东西要删
bool descDelete(uint32_t id) {
    if (g_descFile.empty()) return true;
    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READWRITE);
    if (!db) return true;
    exec(db, "BEGIN");
    bool ok = execId(db, "DELETE FROM item_desc WHERE id=?", id);
    if (ok) ok = execId(db, "DELETE FROM item_line WHERE item_id=?", id);
    exec(db, ok ? "COMMIT" : "ROLLBACK");
    sqlite3_close(db);
    if (!ok) logf("DESC 删除失败 id=%u（下次重建会清掉）", id);
    return ok;
}

}  // namespace gdia
