#include "platform/index/index_internal.h"

namespace gdia {
namespace store_detail {

bool descReadVarint(const uint8_t*& p, const uint8_t* end, uint32_t& out) {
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

sqlite3* ensureQueryConnLocked(DescQueryError* errOut = nullptr) {
    if (errOut) *errOut = DescQueryError::None;
    if (indexDb.identityBlocked.load()) {
        if (errOut) *errOut = DescQueryError::IdentityBlocked;
        return nullptr;
    }
    if (indexDb.scope.path.empty()) {
        if (errOut) *errOut = DescQueryError::Missing;
        return nullptr;
    }
    if (indexDb.queryDb && indexDb.queryDbPath == indexDb.scope.path) return indexDb.queryDb;
    dropQueryConnLocked();
    int openRc = SQLITE_OK;
    sqlite3* db = openDescDb(indexDb.scope.path, SQLITE_OPEN_READONLY, &openRc);
    if (!db) {
        if (errOut) *errOut = classifyDescSqliteError(openRc, indexDb.scope.path);
        return nullptr;
    }
    int schemaRc = SQLITE_OK;
    if (readDescSchemaVersion(db, &schemaRc) != kDescSchemaVersionInt) {
        sqlite3_close(db);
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
            return indexDb.writersWaiting.load(std::memory_order_acquire) > 0 ? 1 : 0;
        },
        nullptr);
    {
        std::lock_guard<std::mutex> handleLock(indexDb.queryHandleMu);
        indexDb.queryDb = db;
        indexDb.queryDbPath = indexDb.scope.path;
    }
    return db;
}

}  // namespace store_detail

bool descListTypes(bool hardcore, std::vector<std::string>& outTypes, size_t* modeCount) {
    using namespace store_detail;
    outTypes.clear();
    if (modeCount) *modeCount = 0;
    if (indexDb.writersWaiting.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
        return false;
    }
    std::lock_guard<std::mutex> execLock(indexDb.queryExecMu);
    if (indexDb.writersWaiting.load(std::memory_order_acquire) > 0) return false;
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
    const auto qStart = PerfClock::now();
    out = {};
    if (indexDb.writersWaiting.load(std::memory_order_acquire) > 0) {
        std::this_thread::yield();
        out.interrupted = true;
        return false;
    }
    std::lock_guard<std::mutex> execLock(indexDb.queryExecMu);
    if (indexDb.writersWaiting.load(std::memory_order_acquire) > 0) {
        out.interrupted = true;
        return false;
    }
    sqlite3* db = ensureQueryConnLocked(&out.error);
    if (!db) return false;

    auto failQuery = [&](int rc, const char* stage) {
        out.ids.clear();
        out.error = classifyDescSqliteError(rc, indexDb.scope.path);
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
    const bool rangeActive = (params.statMin != panel::kStatMinDefault) || (params.statMax != panel::kStatMaxDefault);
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
        GDIB_DBG_LOG("SQL queryIds 被打断 hc=%d 用时=%.3fms", params.hardcore ? 1 : 0, perfMs(PerfClock::now() - qStart));
        return false;
    }
    if (rc != SQLITE_DONE) {
        return failQuery(rc, "执行");
    }
    out.ok = true;
#if GDIB_DEBUG_TRACE
    const double qMs = perfMs(PerfClock::now() - qStart);
    if (qMs >= 2.0 || hasTextScan) {
        GDIB_DBG_LOG("SQL queryIds hc=%d hits=%zu/%zu search=%d stat=%d type=\"%s\" sort=%d 用时=%.3fms",
                     params.hardcore ? 1 : 0, out.ids.size(), out.modeCount,
                     !tokens.empty() ? 1 : 0, hasStat ? 1 : 0, params.typeLabel.c_str(), params.sort, qMs);
    }
#else
    (void)qStart;
#endif
    return true;
}

bool descFetchRows(const std::vector<uint32_t>& ids, std::vector<DescQueryRow>& outRows) {
    using namespace store_detail;
#if GDIB_DEBUG_TRACE
    const auto started = PerfClock::now();
#endif
    outRows.clear();
    if (ids.empty()) return true;
    std::lock_guard<std::mutex> execLock(indexDb.pointExecMu);
    if (indexDb.identityBlocked.load()) return false;
    if (!indexDb.pointDb && !indexDb.scope.path.empty()) indexDb.pointDb = openDescDb(indexDb.scope.path, SQLITE_OPEN_READONLY);
    sqlite3* db = indexDb.pointDb;
    if (!db) {
        GDIB_DBG_LOG("SQL fetchRows 失败：无法打开 pointDb count=%zu", ids.size());
        return false;
    }

    // 单只读事务包裹整批 256 行点查，避免 256 次独立 auto-commit 反复加解 Win32 文件锁（~12ms → <0.5ms）。
    const bool inTxn = execSql(db, "BEGIN");
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT level_req,rarity_cls,name FROM item_desc WHERE id=?", -1, &st,
                           nullptr) != SQLITE_OK) {
        GDIB_DBG_LOG("SQL fetchRows prepare失败：%s", sqlite3_errmsg(db));
        if (inTxn && sqlite3_get_autocommit(db) == 0) execSql(db, "ROLLBACK");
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
            if (const unsigned char* nm = sqlite3_column_text(st, 2))
                row.name = reinterpret_cast<const char*>(nm);
            outRows.push_back(std::move(row));
        } else if (rc != SQLITE_DONE) {
            GDIB_DBG_LOG("SQL fetchRows step失败 id=%u rc=%d", id, rc);
            outRows.clear();
            sqlite3_finalize(st);
            if (inTxn && sqlite3_get_autocommit(db) == 0) execSql(db, "ROLLBACK");
            dropPointConnLocked();
            return false;
        }
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    if (inTxn && sqlite3_get_autocommit(db) == 0) execSql(db, "COMMIT");
#if GDIB_DEBUG_TRACE
    const double ms = perfMs(PerfClock::now() - started);
    if (ms >= 2.0) GDIB_DBG_LOG("SQL fetchRows 慢点查 count=%zu rows=%zu 用时=%.3fms", ids.size(), outRows.size(), ms);
#endif
    return true;
}

bool descLoadLines(uint32_t id, std::vector<TextLine>& outLines) {
    using namespace store_detail;
#if GDIB_DEBUG_TRACE
    const auto started = PerfClock::now();
#endif
    outLines.clear();
    if (id == 0) return false;
    std::lock_guard<std::mutex> execLock(indexDb.pointExecMu);
    if (indexDb.identityBlocked.load()) return false;
    if (!indexDb.pointDb && !indexDb.scope.path.empty()) indexDb.pointDb = openDescDb(indexDb.scope.path, SQLITE_OPEN_READONLY);
    sqlite3* db = indexDb.pointDb;
    if (!db) {
        GDIB_DBG_LOG("SQL loadLines 失败：无法打开 pointDb id=%u", id);
        return false;
    }

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT lines_blob FROM item_detail WHERE id=?", -1, &st, nullptr) != SQLITE_OK) {
        GDIB_DBG_LOG("SQL loadLines prepare失败 id=%u：%s", id, sqlite3_errmsg(db));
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
    } else {
        GDIB_DBG_LOG("SQL loadLines step失败 id=%u rc=%d", id, rc);
    }
    sqlite3_finalize(st);
    if (!ok) dropPointConnLocked();
#if GDIB_DEBUG_TRACE
    const double ms = perfMs(PerfClock::now() - started);
    if (ms >= 2.0) GDIB_DBG_LOG("SQL loadLines 慢点查 id=%u lines=%zu ok=%d 用时=%.3fms", id, outLines.size(), ok ? 1 : 0, ms);
#endif
    return ok;
}

}  // namespace gdia
