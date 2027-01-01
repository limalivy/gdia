// 描述缓存与 SQLite schema v2 查询引擎（纯本机派生可重建，与底层本地/Steam 存储完全解耦）。
#include "core/pinyin.h"
#include "core/query.h"
#include "core/store_port.h"
#include "core/text.h"

#include <windows.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "platform/log.h"
#include "platform/store_internal.h"

namespace gdia {

namespace store_detail {

// 锁序约定：g_descFileMu -> g_queryExecMu -> g_queryHandleMu（descInterruptQuery 只取 g_queryHandleMu）
// 放在 store_detail 中供 p1_storage 离线并发点查测试持有 g_queryExecMu。
std::mutex g_queryExecMu;

namespace {

constexpr const char* kDescSchemaVersion = "2";
constexpr const char* kDescStatsVersion = "2";

DescTypeResolver g_descTypeResolver = nullptr;
std::string g_descFile;
bool g_descNeedsPrune = false;
std::atomic<bool> g_descIdentityBlocked{false};

std::mutex g_descFileMu;
uint64_t g_descMutationEpoch = 0;
std::atomic<int> g_descWritersWaiting{0};
std::mutex g_queryHandleMu;
sqlite3* g_queryDb = nullptr;
std::string g_queryDbPath;
std::mutex g_pointExecMu;
sqlite3* g_pointDb = nullptr;

struct WriterWaitGuard {
    bool waiting = true;
    WriterWaitGuard() {
        g_descWritersWaiting.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
        if (g_queryDb) sqlite3_interrupt(g_queryDb);
    }
    void doneWaiting() {
        if (waiting) {
            waiting = false;
            g_descWritersWaiting.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    ~WriterWaitGuard() { doneWaiting(); }
};

struct DescAsyncRebuildState {
    std::mutex mu;
    std::thread worker;
    bool active = false;
    bool running = false;
    bool ok = false;
    double elapsedMs = 0.0;
    DescRebuildInfo info;
};
DescAsyncRebuildState g_descAsync;

void closeReadersLocked() {
    std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
    if (g_queryDb) sqlite3_close(g_queryDb);
    if (g_pointDb) sqlite3_close(g_pointDb);
    g_queryDb = g_pointDb = nullptr;
    g_queryDbPath.clear();
}

void closeQueryConnLocked() {
    WriterWaitGuard writerGuard;
    std::scoped_lock execLock(g_queryExecMu, g_pointExecMu);
    writerGuard.doneWaiting();
    closeReadersLocked();
}

void dropQueryConnLocked() {
    std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
    if (g_queryDb) {
        sqlite3_close(g_queryDb);
        g_queryDb = nullptr;
    }
    g_queryDbPath.clear();
}

void dropPointConnLocked() {
    std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
    if (g_pointDb) {
        sqlite3_close(g_pointDb);
        g_pointDb = nullptr;
    }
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
            if (isMissingWinError(we)) return DescQueryError::Missing;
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

bool execSql(sqlite3* db, const char* sql) {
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
    return execSql(db, "CREATE TABLE IF NOT EXISTS meta(k TEXT PRIMARY KEY, v TEXT)") &&
           execSql(db, "CREATE TABLE IF NOT EXISTS item_desc("
                       "id INTEGER PRIMARY KEY, hardcore INTEGER NOT NULL, level_req INTEGER NOT NULL, "
                       "rarity_idx INTEGER NOT NULL, rarity_cls INTEGER NOT NULL, type_label TEXT NOT NULL, "
                       "flags INTEGER NOT NULL, name TEXT NOT NULL, name_lines INTEGER NOT NULL, "
                       "bitmap TEXT NOT NULL, search_text TEXT NOT NULL, content_key BLOB)") &&
           execSql(db, "CREATE TABLE IF NOT EXISTS item_stats(id INTEGER PRIMARY KEY, stats_blob BLOB NOT NULL)") &&
           execSql(db, "CREATE TABLE IF NOT EXISTS item_detail(id INTEGER PRIMARY KEY, lines_blob BLOB NOT NULL)");
}

bool createSchemaV2Indexes(sqlite3* db) {
    return execSql(db, "CREATE INDEX IF NOT EXISTS idx_desc_hc_lv_id ON item_desc(hardcore, level_req DESC, id DESC)") &&
           execSql(db, "CREATE INDEX IF NOT EXISTS idx_desc_hc_type ON item_desc(hardcore, type_label, level_req DESC, id DESC)") &&
           execSql(db, "CREATE INDEX IF NOT EXISTS idx_desc_hc_rar ON item_desc(hardcore, rarity_idx, level_req DESC, id DESC)") &&
           execSql(db, "CREATE INDEX IF NOT EXISTS idx_desc_hc_name ON item_desc(hardcore, name, id)");
}

sqlite3* ensureQueryConnLocked(DescQueryError* errOut = nullptr, int* rcOut = nullptr) {
    if (errOut) *errOut = DescQueryError::None;
    if (rcOut) *rcOut = SQLITE_OK;
    if (g_descIdentityBlocked.load()) {
        if (errOut) *errOut = DescQueryError::IdentityBlocked;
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
    sqlite3_progress_handler(
        db, 1000,
        [](void*) -> int {
            return g_descWritersWaiting.load(std::memory_order_acquire) > 0 ? 1 : 0;
        },
        nullptr);
    {
        std::lock_guard<std::mutex> handleLock(g_queryHandleMu);
        g_queryDb = db;
        g_queryDbPath = g_descFile;
    }
    return db;
}

bool pruneDescriptions(sqlite3* db) {
    if (!g_descNeedsPrune) return true;
    if (!vaultCanPruneForDesc()) return false;
    const int schema = readDescSchemaVersion(db);
    if (schema != 1 && schema != 2) return true;

    std::unordered_set<uint32_t> orphanSet;
    auto scanOrphans = [&](const char* sql) -> bool {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            const uint32_t id = static_cast<uint32_t>(sqlite3_column_int64(st, 0));
            if (!vaultLiveContainsForDesc(id)) orphanSet.insert(id);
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

    if (!execSql(db, "BEGIN")) return false;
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
    ok = execSql(db, ok ? "COMMIT" : "ROLLBACK") && ok;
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
    if (compact && execSql(db, "VACUUM")) logf("DESC 已回收描述缓存的空闲页");
}

template <typename ItemAccessor>
bool writeSchemaV2TempAndReplace(const std::string& targetPath, size_t count, ItemAccessor getItem,
                                 const std::string& stamp, bool keepUnrefreshed = false,
                                 const std::unordered_map<std::string, std::string_view>* precomputedTypes = nullptr,
                                 const uint64_t* expectedMutationEpoch = nullptr,
                                 uint64_t expectedVaultId = 0,
                                 DescRebuildInfo* infoOut = nullptr) {
    if (infoOut) *infoOut = {};
    const auto started = PerfClock::now();
    std::string tmp = targetPath + ".tmp";
    removeDiskFile(tmp);

    sqlite3* db = openDescDb(tmp, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) {
        tmp = targetPath + "." + std::to_string(GetCurrentProcessId()) + "." +
              std::to_string(GetTickCount64()) + ".tmp";
        removeDiskFile(tmp);
        db = openDescDb(tmp, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    }
    if (!db) {
        if (infoOut) infoOut->failReason = DescRebuildFailReason::OpenTempFailed;
        logf("DESC 建库失败：%s", tmp.c_str());
        return false;
    }
    bool ok = execSql(db, "PRAGMA page_size=8192") &&
              execSql(db, "PRAGMA cache_size=-32768") &&
              execSql(db, "PRAGMA temp_store=MEMORY") &&
              execSql(db, "PRAGMA locking_mode=EXCLUSIVE") &&
              execSql(db, "PRAGMA journal_mode=OFF") &&
              execSql(db, "PRAGMA synchronous=OFF") &&
              createSchemaV2Tables(db) &&
              execSql(db, "BEGIN");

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
    size_t missingDetails = 0;
    std::string oldStamp;
    const uint64_t metaVaultId = expectedMutationEpoch ? expectedVaultId : vaultIdForDesc();
    sqlite3* old = nullptr;
    sqlite3_stmt* prior = nullptr;
    if (ok && keepUnrefreshed) {
        old = openDescDb(targetPath, SQLITE_OPEN_READONLY);
        if (old) {
            bool oldMetaOk = true;
            std::string candStamp;
            sqlite3_stmt* smOld = nullptr;
            if (sqlite3_prepare_v2(old, "SELECT k,v FROM meta WHERE k IN ('data_stamp','vault_id')", -1, &smOld,
                                   nullptr) == SQLITE_OK) {
                while (sqlite3_step(smOld) == SQLITE_ROW) {
                    const char* k = reinterpret_cast<const char*>(sqlite3_column_text(smOld, 0));
                    const char* v = reinterpret_cast<const char*>(sqlite3_column_text(smOld, 1));
                    if (!k || !v) continue;
                    if (strcmp(k, "data_stamp") == 0) {
                        candStamp = v;
                    } else if (strcmp(k, "vault_id") == 0 && v[0] != '\0') {
                        const uint64_t dbVault = std::strtoull(v, nullptr, 10);
                        if (dbVault != 0 && metaVaultId != 0 && dbVault != metaVaultId) oldMetaOk = false;
                    }
                }
                sqlite3_finalize(smOld);
            }
            if (oldMetaOk) oldStamp = std::move(candStamp);
            if (!oldMetaOk ||
                sqlite3_prepare_v2(old,
                    "SELECT d.id,d.hardcore,d.level_req,d.rarity_idx,d.rarity_cls,d.type_label,d.flags,"
                    "d.name,d.name_lines,d.bitmap,d.search_text,s.stats_blob,t.lines_blob FROM item_desc d "
                    "LEFT JOIN item_stats s ON s.id=d.id JOIN item_detail t ON t.id=d.id WHERE d.id=? AND d.content_key=?",
                    -1, &prior, nullptr) != SQLITE_OK) {
                sqlite3_close(old);
                old = nullptr;
                prior = nullptr;
            }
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
                    if (sqlite3_column_bytes(prior, 12) <= 1) ++missingDetails;
                    for (int j = 0; j < 11; ++j) sqlite3_bind_value(sDesc, j + 1, sqlite3_column_value(prior, j));
                    sqlite3_bind_int64(sStat, 1, r.id);
                    if (sqlite3_column_type(prior, 11) == SQLITE_BLOB) {
                        sqlite3_bind_value(sStat, 2, sqlite3_column_value(prior, 11));
                    } else {
                        std::vector<TextLine> decoded;
                        const auto* blobPtr = static_cast<const uint8_t*>(sqlite3_column_blob(prior, 12));
                        const int blobLen = sqlite3_column_bytes(prior, 12);
                        if (blobPtr && blobLen > 0)
                            descDecodeLinesBlob(blobPtr, static_cast<size_t>(blobLen), decoded);
                        descEncodeStatsBlob(decoded, statsBlob);
                        sqlite3_bind_blob(sStat, 2, statsBlob.data(), static_cast<int>(statsBlob.size()),
                                          SQLITE_STATIC);
                    }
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
            if (r.lines.empty()) ++missingDetails;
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
    if (ok && !stamp.empty() && written > 0 && totalLines == 0 && missingDetails == written) {
        logf("DESC 拒绝用无属性文本的描述缓存覆盖旧库");
        ok = false;
    }
    const bool allDetailsPresent = (written == 0 || missingDetails == 0);
    const std::string effectiveStamp =
        !stamp.empty() ? stamp : ((keepUnrefreshed && allDetailsPresent && !oldStamp.empty()) ? oldStamp : std::string());
    const auto inserted = PerfClock::now();
    if (ok) ok = execSql(db, "COMMIT");
    else execSql(db, "ROLLBACK");

    const auto indexing = PerfClock::now();
    if (ok) ok = createSchemaV2Indexes(db);
    if (ok) {
        sqlite3_stmt* sm = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO meta(k,v) VALUES(?,?)", -1, &sm, nullptr) == SQLITE_OK) {
            const std::string vaultStr = metaVaultId ? std::to_string(metaVaultId) : std::string();
            const char* kv[4][2] = {{"schema", kDescSchemaVersion},
                                    {"stats_ver", kDescStatsVersion},
                                    {"data_stamp", effectiveStamp.c_str()},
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
    logf("PERF DESC v2重建写入 件数=%zu 行=%zu 缺详情=%zu 建库准备=%.3fms 写行=%.3fms 索引和关闭=%.3fms",
         written, totalLines, missingDetails, perfMs(prepared - started), perfMs(inserted - prepared),
         perfMs(closed - indexing));

    if (!ok) {
        removeDiskFile(tmp);
        if (infoOut) infoOut->failReason = DescRebuildFailReason::WriteFailed;
        logf("DESC v2 重建失败，保留旧缓存");
        return false;
    }

    const auto replacing = PerfClock::now();
    bool moved = false;
    bool staleRejected = false;
    {
        std::lock_guard<std::mutex> fileLock(g_descFileMu);
        if (expectedMutationEpoch &&
            (g_descMutationEpoch != *expectedMutationEpoch || g_descFile != targetPath ||
             vaultIdForDesc() != expectedVaultId)) {
            staleRejected = true;
        } else {
            WriterWaitGuard writerGuard;
            std::scoped_lock execLock(g_queryExecMu, g_pointExecMu);
            writerGuard.doneWaiting();
            closeReadersLocked();
            const std::wstring wtmp = toWidePath(tmp);
            const std::wstring wdst = toWidePath(targetPath);
            if (!wtmp.empty() && !wdst.empty()) {
                moved = MoveFileExW(wtmp.c_str(), wdst.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
                if (!moved && GetLastError() == ERROR_ACCESS_DENIED && clearReadOnlyAttr(wdst)) {
                    moved = MoveFileExW(wtmp.c_str(), wdst.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
                }
            }
            if (moved) {
                ++g_descMutationEpoch;
                g_descNeedsPrune = false;
                g_descIdentityBlocked.store(false);
            }
        }
    }
    if (staleRejected) {
        removeDiskFile(tmp);
        if (infoOut) {
            infoOut->staleRejected = true;
            infoOut->failReason = DescRebuildFailReason::StaleRejected;
        }
        logf("DESC 异步重建期间装备库发生变更，已放弃覆盖新缓存");
        return false;
    }
    if (!moved) {
        removeDiskFile(tmp);
        if (infoOut) infoOut->failReason = DescRebuildFailReason::ReplaceFailed;
        logf("DESC v2 原子替换失败 err=%lu，保留旧缓存", GetLastError());
        return false;
    }
    if (infoOut) {
        infoOut->allDetailsPresent = allDetailsPresent;
        infoOut->effectiveStamp = effectiveStamp;
    }
    logf("PERF DESC v2重建替换完成 替换=%.3fms 总计=%.3fms",
         perfMs(PerfClock::now() - replacing), perfMs(PerfClock::now() - started));
    return true;
}

}  // namespace

void descSetDbPath(const std::string& path) {
    std::lock_guard<std::mutex> fileLock(g_descFileMu);
    WriterWaitGuard writerGuard;
    std::scoped_lock execLock(g_queryExecMu, g_pointExecMu);
    writerGuard.doneWaiting();
    closeReadersLocked();
    g_descFile = path;
    ++g_descMutationEpoch;
}

void descOnVaultOpened(bool dropExistingDb) {
    std::lock_guard<std::mutex> fileLock(g_descFileMu);
    WriterWaitGuard writerGuard;
    std::scoped_lock execLock(g_queryExecMu, g_pointExecMu);
    writerGuard.doneWaiting();
    closeReadersLocked();
    ++g_descMutationEpoch;
    g_descIdentityBlocked.store(false);
    if (dropExistingDb && !g_descFile.empty()) {
        removeDiskFile(g_descFile);
        g_descNeedsPrune = false;
    }
}

void descMarkNeedsPrune() {
    std::lock_guard<std::mutex> fileLock(g_descFileMu);
    g_descNeedsPrune = true;
}

}  // namespace store_detail

// ---------------------------------------------------------------- 对外描述缓存 API（core/store_port.h）

const std::string& descPath() { return store_detail::g_descFile; }

void descSetTypeResolver(DescTypeResolver resolver) { store_detail::g_descTypeResolver = resolver; }

void descInterruptQuery() {
    std::lock_guard<std::mutex> handleLock(store_detail::g_queryHandleMu);
    if (store_detail::g_queryDb) sqlite3_interrupt(store_detail::g_queryDb);
}

void descCloseQueryConn() {
    std::lock_guard<std::mutex> fileLock(store_detail::g_descFileMu);
    store_detail::closeQueryConnLocked();
}

bool descFill(std::vector<ItemRecord>& items, std::string& stamp) {
    using namespace store_detail;
    const auto fillStarted = PerfClock::now();
    stamp.clear();
    descCloseQueryConn();

    if (vaultCanPruneForDesc() && !g_descFile.empty()) {
        const auto tPrune = PerfClock::now();
        if (sqlite3* writable = openDescDb(g_descFile, SQLITE_OPEN_READWRITE)) {
            if (pruneDescriptions(writable)) compactDescriptions(writable);
            sqlite3_close(writable);
        }
        logPerfMem("desc.prune", perfMs(PerfClock::now() - tPrune));
    }
    if (items.empty()) {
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

    const uint64_t curVaultId = vaultIdForDesc();
    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READONLY);
    int schemaVer = db ? readDescSchemaVersion(db) : 0;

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
                        if (dbVault != 0 && curVaultId != 0 && dbVault != curVaultId) {
                            logf("DESC 检测到描述缓存属于不同库（db=%llu cur=%llu），将重建干净骨架",
                                 static_cast<unsigned long long>(dbVault),
                                 static_cast<unsigned long long>(curVaultId));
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
        std::vector<uint32_t> missingStatsIds;
        size_t descRows = 0;
        size_t withoutDetails = 0;
        const auto tDesc = PerfClock::now();
        if (ok) {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(db,
                                   "SELECT d.id,d.name,d.level_req,d.bitmap,d.hardcore,d.flags,d.type_label,"
                                   "length(t.lines_blob),d.content_key,s.id IS NOT NULL "
                                   "FROM item_desc d LEFT JOIN item_detail t ON t.id=d.id "
                                   "LEFT JOIN item_stats s ON s.id=d.id",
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
                    if (sqlite3_column_int(st, 9) == 0) missingStatsIds.push_back(r.id);
                    seen[pos] = 1;
                    ++descRows;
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
                snprintf(extra, sizeof(extra), "schema=2 rows=%zu drifted=%zu missingStats=%zu",
                         descRows, drifted.size(), missingStatsIds.size());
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
            bool synced = missing.empty() && drifted.empty() && missingStatsIds.empty() && !needReindexStats;
            if (!missing.empty() || !drifted.empty() || !missingStatsIds.empty() || needReindexStats) {
                const auto tSync = PerfClock::now();
                std::lock_guard<std::mutex> fileLock(g_descFileMu);
                closeQueryConnLocked();
                if (sqlite3* wdb = openDescDb(g_descFile, SQLITE_OPEN_READWRITE)) {
                    bool syncOk = execSql(wdb, "BEGIN");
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
                    if (syncOk && !missingStatsIds.empty() && !needReindexStats) {
                        sqlite3_stmt* sRead = nullptr;
                        sqlite3_stmt* sUpd = nullptr;
                        if (sqlite3_prepare_v2(wdb, "SELECT lines_blob FROM item_detail WHERE id=?", -1, &sRead, nullptr) == SQLITE_OK &&
                            sqlite3_prepare_v2(wdb, "INSERT OR REPLACE INTO item_stats(id,stats_blob) VALUES(?,?)", -1, &sUpd, nullptr) == SQLITE_OK) {
                            std::vector<TextLine> decodedLines;
                            std::vector<uint8_t> newStatsBlob;
                            for (uint32_t id : missingStatsIds) {
                                if (!syncOk) break;
                                decodedLines.clear();
                                sqlite3_bind_int64(sRead, 1, id);
                                const int rc = sqlite3_step(sRead);
                                if (rc == SQLITE_ROW) {
                                    const auto* blobPtr = static_cast<const uint8_t*>(sqlite3_column_blob(sRead, 0));
                                    const int blobLen = sqlite3_column_bytes(sRead, 0);
                                    if (blobPtr && blobLen > 0)
                                        descDecodeLinesBlob(blobPtr, static_cast<size_t>(blobLen), decodedLines);
                                } else if (rc != SQLITE_DONE) {
                                    syncOk = false;
                                }
                                sqlite3_reset(sRead);
                                if (!syncOk) break;
                                descEncodeStatsBlob(decodedLines, newStatsBlob);
                                sqlite3_bind_int64(sUpd, 1, id);
                                sqlite3_bind_blob(sUpd, 2, newStatsBlob.data(), static_cast<int>(newStatsBlob.size()),
                                                  SQLITE_STATIC);
                                if (sqlite3_step(sUpd) != SQLITE_DONE) syncOk = false;
                                sqlite3_reset(sUpd);
                            }
                        } else {
                            syncOk = false;
                        }
                        sqlite3_finalize(sRead);
                        sqlite3_finalize(sUpd);
                    }
                    if (syncOk && needReindexStats) {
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
                    synced = execSql(wdb, syncOk ? "COMMIT" : "ROLLBACK") && syncOk;
                    if (synced) ++g_descMutationEpoch;
                    sqlite3_close(wdb);
                    logf("DESC v2 同步完成：补齐 %zu 件，校正 %zu 件，补算属性索引 %zu 件，重算数值索引=%d，用时=%.3fms",
                         missing.size(), drifted.size(), missingStatsIds.size(), needReindexStats ? 1 : 0,
                         perfMs(PerfClock::now() - tSync));
                }
            }
            if (!synced) {
                logf("DESC 路径1就地同步失败，尝试通过临时库原子重建并保留健康详情");
                DescRebuildInfo fbInfo;
                if (writeSchemaV2TempAndReplace(
                        g_descFile, items.size(), [&](size_t i) { return &items[i]; }, "", true,
                        nullptr, nullptr, 0, &fbInfo)) {
                    stamp = fbInfo.allDetailsPresent ? fbInfo.effectiveStamp : std::string();
                    logf("DESC 路径1回退重建成功（全量保留详情=%d）", fbInfo.allDetailsPresent ? 1 : 0);
                    return !stamp.empty();
                }
                stamp.clear();
                logf("DESC 缓存身份同步与回退重建均失败，暂停读取旧索引，请点击修复检索索引");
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
        schemaVer = 0;
        stamp.clear();
    }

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
                        if (dbVault != 0 && curVaultId != 0 && dbVault != curVaultId) {
                            logf("DESC 检测到描述缓存属于不同库（db=%llu cur=%llu），将重建干净骨架",
                                 static_cast<unsigned long long>(dbVault),
                                 static_cast<unsigned long long>(curVaultId));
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
            for (auto& r : items) std::vector<TextLine>().swap(r.lines);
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

bool descRebuild(const ItemList& items, const std::string& stamp, bool keepUnrefreshed,
                 DescRebuildInfo* infoOut) {
    using namespace store_detail;
    if (g_descFile.empty()) return false;
    return writeSchemaV2TempAndReplace(
        g_descFile, items.size(), [&](size_t i) { return items[i].get(); }, stamp, keepUnrefreshed,
        nullptr, nullptr, 0, infoOut);
}

bool descRebuildStartAsync(std::shared_ptr<const ItemList> items, const std::string& stamp, bool keepUnrefreshed) {
    using namespace store_detail;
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
        g_descAsync.info = {};
    }
    if (oldWorker.joinable()) oldWorker.join();

    std::unordered_map<std::string, std::string_view> frozenTypes;
    frozenTypes.reserve((std::min)(items->size(), static_cast<size_t>(16384)) * 2 + 16);
    for (const auto& ptr : *items) {
        if (!ptr) continue;
        if (frozenTypes.find(ptr->baseRecord) == frozenTypes.end()) {
            frozenTypes.emplace(ptr->baseRecord, resolveDescTypeLabel(*ptr));
        }
    }

    std::string targetPath;
    uint64_t startEpoch = 0;
    uint64_t startVaultId = 0;
    {
        std::lock_guard<std::mutex> fileLock(g_descFileMu);
        targetPath = g_descFile;
        startEpoch = g_descMutationEpoch;
        startVaultId = vaultIdForDesc();
    }

    std::thread t([items = std::move(items), frozenTypes = std::move(frozenTypes), targetPath = std::move(targetPath),
                   stamp, keepUnrefreshed, startEpoch, startVaultId]() {
        const auto started = PerfClock::now();
        DescRebuildInfo info;
        const bool ok = writeSchemaV2TempAndReplace(
            targetPath, items->size(), [&](size_t i) { return (*items)[i].get(); }, stamp, keepUnrefreshed,
            &frozenTypes, &startEpoch, startVaultId, &info);
        const double ms = perfMs(PerfClock::now() - started);
        std::lock_guard<std::mutex> lk(g_descAsync.mu);
        g_descAsync.ok = ok;
        g_descAsync.elapsedMs = ms;
        g_descAsync.info = std::move(info);
        g_descAsync.running = false;
    });
    {
        std::lock_guard<std::mutex> lk(g_descAsync.mu);
        g_descAsync.worker = std::move(t);
    }
    return true;
}

bool descRebuildPoll(bool& running, bool& ok, double* elapsedMs, DescRebuildInfo* infoOut) {
    using namespace store_detail;
    std::thread toJoin;
    bool finished = false;
    {
        std::lock_guard<std::mutex> lk(g_descAsync.mu);
        if (!g_descAsync.active) {
            running = false;
            ok = false;
            if (infoOut) *infoOut = {};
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
        if (infoOut) *infoOut = std::move(g_descAsync.info);
        g_descAsync.active = false;
        if (g_descAsync.worker.joinable()) toJoin = std::move(g_descAsync.worker);
        finished = true;
    }
    if (finished && toJoin.joinable()) toJoin.join();
    return true;
}

bool descUpsert(const ItemRecord& r, const std::string& stamp) {
    using namespace store_detail;
    if (g_descFile.empty()) return false;
    const auto started = PerfClock::now();
    std::lock_guard<std::mutex> fileLock(g_descFileMu);
    // 协调内部后台搜索与点查：立即打断长扫描并串行写入，避免盒子内部读写锁互卡；
    // 外部进程占用时仍即时返回 false 走 [E405] 降级，绝不在游戏线程长等。
    WriterWaitGuard writerGuard;
    std::scoped_lock execLock(g_queryExecMu, g_pointExecMu);
    writerGuard.doneWaiting();
    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) {
        ++g_descMutationEpoch;
        logf("DESC 增量写打不开：%s", g_descFile.c_str());
        return false;
    }
    int schema = readDescSchemaVersion(db);
    bool ok = true;
    if (schema == 0) {
        execSql(db, "PRAGMA page_size=8192");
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

    if (ok && schema == 2 &&
        sqlite3_table_column_metadata(db, nullptr, "item_desc", "content_key", nullptr, nullptr, nullptr,
                                      nullptr, nullptr) != SQLITE_OK)
        ok = execSql(db, "ALTER TABLE item_desc ADD COLUMN content_key BLOB");
    const auto schemaReady = PerfClock::now();
    if (ok) ok = pruneDescriptions(db);
    const auto pruned = PerfClock::now();
    if (ok) ok = execSql(db, "BEGIN");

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
                const uint64_t curVaultId = vaultIdForDesc();
                const std::string vaultStr = curVaultId ? std::to_string(curVaultId) : std::string();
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
    if (sqlite3_get_autocommit(db) == 0) ok = execSql(db, ok ? "COMMIT" : "ROLLBACK") && ok;
    // 无论成败都推进变更纪元，确保基于旧快照的并发后台重建拒绝覆盖
    ++g_descMutationEpoch;
    sqlite3_close(db);
    logf("PERF DESC 增量写 id=%u 行=%zu 成功=%d 打开和建表=%.3fms 清理检查=%.3fms "
         "写行=%.3fms 事务和关闭=%.3fms",
         r.id, r.lines.size(), ok, perfMs(schemaReady - started), perfMs(pruned - schemaReady),
         perfMs(rowsWritten - pruned), perfMs(PerfClock::now() - rowsWritten));
    if (!ok) logf("DESC 增量写失败 id=%u（装备本体已存，刷新缓存可重建）", r.id);
    return ok;
}

bool descDelete(uint32_t id) {
    using namespace store_detail;
    if (g_descFile.empty()) return true;
    std::lock_guard<std::mutex> fileLock(g_descFileMu);
    WriterWaitGuard writerGuard;
    std::scoped_lock execLock(g_queryExecMu, g_pointExecMu);
    writerGuard.doneWaiting();
    sqlite3* db = openDescDb(g_descFile, SQLITE_OPEN_READWRITE);
    if (!db) {
        const std::wstring wdesc = toWidePath(g_descFile);
        const DWORD attrs = wdesc.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wdesc.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES && isMissingWinError(GetLastError())) return true;
        ++g_descMutationEpoch;
        g_descNeedsPrune = true;
        return false;
    }
    const int schema = readDescSchemaVersion(db);
    bool ok = execSql(db, "BEGIN");
    if (ok) ok = execId(db, "DELETE FROM item_desc WHERE id=?", id);
    if (ok && schema == 1) {
        ok = execId(db, "DELETE FROM item_line WHERE item_id=?", id);
    } else if (ok && schema == 2) {
        ok = execId(db, "DELETE FROM item_stats WHERE id=?", id) &&
             execId(db, "DELETE FROM item_detail WHERE id=?", id);
    }
    if (sqlite3_get_autocommit(db) == 0) ok = execSql(db, ok ? "COMMIT" : "ROLLBACK") && ok;
    ++g_descMutationEpoch;
    if (ok && pruneDescriptions(db)) {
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
    using namespace store_detail;
    outTypes.clear();
    if (modeCount) *modeCount = 0;
    if (g_descWritersWaiting.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
        return false;
    }
    std::lock_guard<std::mutex> execLock(g_queryExecMu);
    if (g_descWritersWaiting.load(std::memory_order_acquire) > 0) return false;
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
    using namespace store_detail;
    out = {};
    if (g_descWritersWaiting.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
        out.interrupted = true;
        return false;
    }
    std::lock_guard<std::mutex> execLock(g_queryExecMu);
    if (g_descWritersWaiting.load(std::memory_order_acquire) > 0) {
        out.interrupted = true;
        return false;
    }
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
    using namespace store_detail;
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
        dropPointConnLocked();
        return false;
    }
    outRows.reserve(ids.size());
    for (uint32_t id : ids) {
        sqlite3_bind_int64(st, 1, id);
        const int rc = sqlite3_step(st);
        if (rc == SQLITE_ROW) {
            DescQueryRow row;
            row.id = id;
            row.level = static_cast<uint32_t>(sqlite3_column_int64(st, 0));
            row.rarityClass = static_cast<uint32_t>(sqlite3_column_int64(st, 1));
            row.labelLines = static_cast<uint32_t>(sqlite3_column_int64(st, 2));
            if (const unsigned char* nm = sqlite3_column_text(st, 3))
                row.name = reinterpret_cast<const char*>(nm);
            outRows.push_back(std::move(row));
        } else if (rc != SQLITE_DONE) {
            outRows.clear();
            sqlite3_finalize(st);
            dropPointConnLocked();
            return false;
        }
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    return true;
}

bool descLoadLines(uint32_t id, std::vector<TextLine>& outLines) {
    using namespace store_detail;
    outLines.clear();
    if (id == 0) return false;
    std::lock_guard<std::mutex> execLock(g_pointExecMu);
    if (g_descIdentityBlocked.load()) return false;
    if (!g_pointDb && !g_descFile.empty()) g_pointDb = openDescDb(g_descFile, SQLITE_OPEN_READONLY);
    sqlite3* db = g_pointDb;
    if (!db) return false;

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT lines_blob FROM item_detail WHERE id=?", -1, &st, nullptr) != SQLITE_OK) {
        dropPointConnLocked();
        return false;
    }
    sqlite3_bind_int64(st, 1, id);
    bool ok = false;
    const int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const auto* data = static_cast<const uint8_t*>(sqlite3_column_blob(st, 0));
        const int len = sqlite3_column_bytes(st, 0);
        ok = descDecodeLinesBlob(data, len > 0 ? static_cast<size_t>(len) : 0, outLines);
    } else if (rc == SQLITE_DONE) {
        // 查询成功但该记录暂无详情行（与忙锁/损坏等查询失败区分）
        ok = true;
    }
    sqlite3_finalize(st);
    if (!ok) dropPointConnLocked();
    return ok;
}

}  // namespace gdia
