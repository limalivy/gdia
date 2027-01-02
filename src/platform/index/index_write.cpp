#include "platform/index/index_internal.h"

namespace gdia {
namespace store_detail {

std::string descToLowerAscii(std::string_view sv) {
    std::string out;
    out.resize(sv.size());
    for (size_t i = 0; i < sv.size(); ++i) out[i] = text::lowerAscii(sv[i]);
    return out;
}

std::string_view resolveDescTypeLabel(const ItemRecord& r) {
    return indexDb.typeResolver ? indexDb.typeResolver(r) : query::typeLabelOf(r);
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
        for (char c : s) out.push_back(text::lowerAscii(c));
        out.push_back('\n');
    };
    appendLower(dispName);
    appendLower(r.baseRecord);
    appendLower(r.prefixRecord);
    appendLower(r.suffixRecord);
    for (const auto& l : r.lines) appendLower(l.text);
}

bool IndexWriter::prepare(sqlite3* db) {
    return sqlite3_prepare_v2(
             db,
             "INSERT OR REPLACE INTO item_desc(id,hardcore,level_req,rarity_idx,rarity_cls,type_label,"
             "flags,name,name_lines,bitmap,search_text,content_key) VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
             -1, &sDesc, nullptr) == SQLITE_OK &&
         sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO item_stats(id,stats_blob) VALUES(?,?)", -1, &sStat,
                            nullptr) == SQLITE_OK &&
         sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO item_detail(id,lines_blob) VALUES(?,?)", -1, &sDet,
                            nullptr) == SQLITE_OK;
}

IndexWriter::~IndexWriter() {
    sqlite3_finalize(sDesc);
    sqlite3_finalize(sStat);
    sqlite3_finalize(sDet);
}

bool IndexWriter::copyCached(const ItemRecord& r, sqlite3_stmt* prior) {
    if (!bindDescIdentity(sDesc, InsertDescBind::kContentKey, r)) return false;
    bool ok = true;
    for (int j = 0; j < PriorDescCol::kItemDescCopyCount; ++j)
        sqlite3_bind_value(sDesc, j + 1, sqlite3_column_value(prior, j));
    sqlite3_bind_int64(sStat, 1, r.id);
    if (sqlite3_column_type(prior, PriorDescCol::kStatsBlob) == SQLITE_BLOB) {
        sqlite3_bind_value(sStat, 2, sqlite3_column_value(prior, PriorDescCol::kStatsBlob));
    } else {
        std::vector<TextLine> decoded;
        const auto* blobPtr = static_cast<const uint8_t*>(sqlite3_column_blob(prior, PriorDescCol::kLinesBlob));
        const int blobLen = sqlite3_column_bytes(prior, PriorDescCol::kLinesBlob);
        if (blobPtr && blobLen > 0)
            descDecodeLinesBlob(blobPtr, static_cast<size_t>(blobLen), decoded);
        descEncodeStatsBlob(decoded, statsBlob);
        sqlite3_bind_blob(sStat, 2, statsBlob.data(), static_cast<int>(statsBlob.size()),
                          SQLITE_TRANSIENT);
    }
    sqlite3_bind_int64(sDet, 1, r.id);
    sqlite3_bind_value(sDet, 2, sqlite3_column_value(prior, PriorDescCol::kLinesBlob));
    for (auto* st : {sDesc, sStat, sDet}) {
        if (sqlite3_step(st) != SQLITE_DONE) ok = false;
        sqlite3_reset(st);
    }
    return ok;
}

bool IndexWriter::write(const ItemRecord& r, std::string_view typeSv) {
    if (!bindDescIdentity(sDesc, InsertDescBind::kContentKey, r)) return false;
    bool ok = true;
    const std::string dispName = text::displayName(r);
    const uint32_t rarCls = text::rarityOf(r);
    const int rarIdx = query::rarityIndex(r);
    const uint32_t flags = descItemFlags(r);
    const uint32_t nameLines = descCountLabelLines(dispName);
    descBuildSearchText(r, dispName, searchText);
    descEncodeStatsBlob(r.lines, statsBlob);
    descEncodeLinesBlob(r.lines, linesBlob);
    sqlite3_bind_int64(sDesc, InsertDescBind::kId, r.id);
    sqlite3_bind_int(sDesc, InsertDescBind::kHardcore, r.hardcore ? 1 : 0);
    sqlite3_bind_int64(sDesc, InsertDescBind::kLevelReq, r.level);
    sqlite3_bind_int(sDesc, InsertDescBind::kRarityIdx, rarIdx);
    sqlite3_bind_int64(sDesc, InsertDescBind::kRarityCls, rarCls);
    sqlite3_bind_text(sDesc, InsertDescBind::kTypeLabel, typeSv.data(), static_cast<int>(typeSv.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(sDesc, InsertDescBind::kFlags, flags);
    sqlite3_bind_text(sDesc, InsertDescBind::kName, dispName.data(), static_cast<int>(dispName.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(sDesc, InsertDescBind::kNameLines, nameLines);
    sqlite3_bind_text(sDesc, InsertDescBind::kBitmap, r.bitmapName.data(), static_cast<int>(r.bitmapName.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(sDesc, InsertDescBind::kSearchText, searchText.data(), static_cast<int>(searchText.size()), SQLITE_TRANSIENT);
    if (sqlite3_step(sDesc) != SQLITE_DONE) ok = false;
    sqlite3_reset(sDesc);

    if (ok) {
        sqlite3_bind_int64(sStat, 1, r.id);
        sqlite3_bind_blob(sStat, 2, statsBlob.data(), static_cast<int>(statsBlob.size()), SQLITE_TRANSIENT);
        if (sqlite3_step(sStat) != SQLITE_DONE) ok = false;
        sqlite3_reset(sStat);
    }
    if (ok) {
        sqlite3_bind_int64(sDet, 1, r.id);
        sqlite3_bind_blob(sDet, 2, linesBlob.data(), static_cast<int>(linesBlob.size()), SQLITE_TRANSIENT);
        if (sqlite3_step(sDet) != SQLITE_DONE) ok = false;
        sqlite3_reset(sDet);
    }
    return ok;
}
bool execId(sqlite3* db, const char* sql, uint32_t id) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_int64(st, 1, id);
    const bool ok = sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

template <class Contains>
bool pruneDescriptions(sqlite3* db, Contains contains) {
    const int schema = readDescSchemaVersion(db);
    if (schema != kDescSchemaVersionInt) return true;

    std::unordered_set<uint32_t> orphanSet;
    auto scanOrphans = [&](const char* sql) -> bool {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return false;
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            const uint32_t id = static_cast<uint32_t>(sqlite3_column_int64(st, 0));
            if (!contains(id)) orphanSet.insert(id);
        }
        sqlite3_finalize(st);
        return rc == SQLITE_DONE;
    };
    if (!scanOrphans("SELECT id FROM item_desc")) return false;
    if (!scanOrphans("SELECT id FROM item_stats") || !scanOrphans("SELECT id FROM item_detail"))
        return false;
    if (orphanSet.empty()) {
        return true;
    }

    if (!execSql(db, "BEGIN")) return false;
    bool ok = true;
    sqlite3_stmt* delDesc = nullptr;
    sqlite3_stmt* delAux1 = nullptr;
    sqlite3_stmt* delAux2 = nullptr;
    ok = sqlite3_prepare_v2(db, "DELETE FROM item_desc WHERE id=?", -1, &delDesc, nullptr) == SQLITE_OK;
    if (ok) {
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

}  // namespace store_detail

bool descFill(std::vector<ItemRecord>& items, std::string& stamp) {
    using namespace store_detail;
#if GDIB_DEBUG_TRACE
    const auto fillStarted = PerfClock::now();
#endif
    stamp.clear();
    descCloseQueryConn();

#if GDIB_DEBUG_TRACE
    const auto tIdx = PerfClock::now();
#endif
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
#if GDIB_DEBUG_TRACE
    GDIB_PERF_MEM("desc.buildIndex", perfMs(PerfClock::now() - tIdx));
#endif

    if (indexDb.scope.complete && !indexDb.scope.path.empty()) {
#if GDIB_DEBUG_TRACE
        const auto tPrune = PerfClock::now();
#endif
        if (sqlite3* writable = openDescDb(indexDb.scope.path, SQLITE_OPEN_READWRITE)) {
            if (pruneDescriptions(writable, [&](uint32_t id) { return findIndexById(id) < items.size(); })) compactDescriptions(writable);
            sqlite3_close(writable);
        }
#if GDIB_DEBUG_TRACE
        GDIB_PERF_MEM("desc.prune", perfMs(PerfClock::now() - tPrune));
#endif
    }
    if (items.empty()) {
        bool ready = false;
        if (!indexDb.scope.path.empty()) {
            if (sqlite3* existing = openDescDb(indexDb.scope.path, SQLITE_OPEN_READONLY)) {
                ready = (readDescSchemaVersion(existing) == kDescSchemaVersionInt);
                sqlite3_close(existing);
            }
            if (!ready) {
                ready = writeSchemaV2TempAndReplace(
                    indexDb.scope.path, 0, [](size_t) -> const ItemRecord* { return nullptr; }, "");
            }
        }
        indexDb.identityBlocked.store(false);
        return ready;
    }
    indexDb.identityBlocked.store(true);
    const uint64_t curVaultId = indexDb.scope.vaultId;
    sqlite3* db = openDescDb(indexDb.scope.path, SQLITE_OPEN_READONLY);
    int schemaVer = db ? readDescSchemaVersion(db) : 0;

    if (db && schemaVer == kDescSchemaVersionInt) {
        std::string statsVer;
        bool ok = readIndexMeta(db, curVaultId, stamp, &statsVer);
        std::vector<uint8_t> seen(items.size(), 0);
        std::vector<size_t> drifted;
        std::vector<uint32_t> missingStatsIds;
        size_t descRows = 0;
        size_t withoutDetails = 0;
#if GDIB_DEBUG_TRACE
        const auto tDesc = PerfClock::now();
#endif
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
#if GDIB_DEBUG_TRACE
            {
                char extra[128] = {};
                snprintf(extra, sizeof(extra), "schema=2 rows=%zu drifted=%zu missingStats=%zu",
                         descRows, drifted.size(), missingStatsIds.size());
                GDIB_PERF_MEM("desc.itemDesc", perfMs(PerfClock::now() - tDesc), extra);
            }
#endif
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
                std::lock_guard<std::mutex> fileLock(indexDb.fileMu);
                closeQueryConnLocked();
                if (sqlite3* wdb = openDescDb(indexDb.scope.path, SQLITE_OPEN_READWRITE)) {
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
                        IndexWriter writer;
                        syncOk = writer.prepare(wdb);
                        for (size_t pos : missing) {
                            if (!syncOk) break;
                            const auto& r = items[pos];
                            syncOk = writer.write(r, resolveDescTypeLabel(r));
                        }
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
                    if (synced) ++indexDb.epoch;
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
                        indexDb.scope.path, items.size(), [&](size_t i) { return &items[i]; }, "", true,
                        nullptr, nullptr, 0, &fbInfo)) {
                    stamp = fbInfo.allDetailsPresent ? fbInfo.effectiveStamp : std::string();
                    logf("DESC 路径1回退重建成功（全量保留详情=%d）", fbInfo.allDetailsPresent ? 1 : 0);
                    return !stamp.empty();
                }
                stamp.clear();
                logf("DESC 缓存身份同步与回退重建均失败，暂停读取旧索引，请点击修复检索索引");
                return false;
            }
            indexDb.identityBlocked.store(false);
#if GDIB_DEBUG_TRACE
            char extra[128] = {};
            snprintf(extra, sizeof(extra), "schema=2 matched=%zu/%zu missing=%zu",
                     descRows, items.size(), missing.size());
            GDIB_PERF_MEM("desc.total", perfMs(PerfClock::now() - fillStarted), extra);
#endif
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
        bool ok = readIndexMeta(db, curVaultId, stamp);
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
                indexDb.scope.path, items.size(), [&](size_t i) { return &items[i]; }, stamp);
            for (auto& r : items) std::vector<TextLine>().swap(r.lines);
            logf("DESC 自动升级 schema=1 → schema=2：%zu 件 成功=%d 用时=%.3fms",
                 items.size(), upgraded ? 1 : 0, perfMs(PerfClock::now() - tUpgrade));
#if GDIB_DEBUG_TRACE
            GDIB_PERF_MEM("desc.total", perfMs(PerfClock::now() - fillStarted), "upgraded=1->2");
#endif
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
    if (!indexDb.scope.path.empty()) {
        writeSchemaV2TempAndReplace(
            indexDb.scope.path, items.size(), [&](size_t i) { return &items[i]; }, "");
    }
#if GDIB_DEBUG_TRACE
    GDIB_PERF_MEM("desc.total", perfMs(PerfClock::now() - fillStarted), "skeleton=1");
#endif
    return false;
}

bool descUpsert(const ItemRecord& r, const std::string& stamp) {
    using namespace store_detail;
#if GDIB_DEBUG_TRACE
    const auto started = PerfClock::now();
#endif
    std::lock_guard<std::mutex> fileLock(indexDb.fileMu);
    if (indexDb.scope.path.empty()) return false;
    // 协调内部后台搜索与点查：立即打断长扫描并串行写入，避免盒子内部读写锁互卡；
    // 外部进程占用时仍即时返回 false 走 [E405] 降级，绝不在游戏线程长等。
    WriterWaitGuard writerGuard;
    std::scoped_lock execLock(indexDb.queryExecMu, indexDb.pointExecMu);
    writerGuard.doneWaiting();
    sqlite3* db = openDescDb(indexDb.scope.path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) {
        ++indexDb.epoch;
        logf("DESC 增量写打不开：%s", indexDb.scope.path.c_str());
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
        schema = kDescSchemaVersionInt;
    }

    if (ok && schema == kDescSchemaVersionInt &&
        sqlite3_table_column_metadata(db, nullptr, "item_desc", "content_key", nullptr, nullptr, nullptr,
                                      nullptr, nullptr) != SQLITE_OK)
        ok = execSql(db, "ALTER TABLE item_desc ADD COLUMN content_key BLOB");
#if GDIB_DEBUG_TRACE
    const auto schemaReady = PerfClock::now();
#endif
    if (ok && schema != kDescSchemaVersionInt) ok = false;
    if (ok) ok = execSql(db, "BEGIN");

    if (ok) {
        IndexWriter writer;
        ok = writer.prepare(db) && writer.write(r, resolveDescTypeLabel(r));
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
                const uint64_t curVaultId = indexDb.scope.vaultId;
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

#if GDIB_DEBUG_TRACE
    const auto rowsWritten = PerfClock::now();
#endif
    if (sqlite3_get_autocommit(db) == 0) ok = execSql(db, ok ? "COMMIT" : "ROLLBACK") && ok;
    // 无论成败都推进变更纪元，确保基于旧快照的并发后台重建拒绝覆盖
    ++indexDb.epoch;
    sqlite3_close(db);
#if GDIB_DEBUG_TRACE
    GDIB_DBG_LOG("PERF DESC 增量写 id=%u 行=%zu 成功=%d 打开和建表=%.3fms 写行=%.3fms 事务和关闭=%.3fms",
                 r.id, r.lines.size(), ok, perfMs(schemaReady - started), perfMs(rowsWritten - schemaReady),
                 perfMs(PerfClock::now() - rowsWritten));
#endif
    if (!ok) logf("DESC 增量写失败 id=%u（装备本体已存，刷新缓存可重建）", r.id);
    return ok;
}

bool descDelete(uint32_t id) {
    using namespace store_detail;
#if GDIB_DEBUG_TRACE
    const auto started = PerfClock::now();
#endif
    std::lock_guard<std::mutex> fileLock(indexDb.fileMu);
    if (indexDb.scope.path.empty()) return true;
    WriterWaitGuard writerGuard;
    std::scoped_lock execLock(indexDb.queryExecMu, indexDb.pointExecMu);
    writerGuard.doneWaiting();
    sqlite3* db = openDescDb(indexDb.scope.path, SQLITE_OPEN_READWRITE);
    if (!db) {
        const std::wstring wdesc = toWidePath(indexDb.scope.path);
        const DWORD attrs = wdesc.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wdesc.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES && isMissingWinError(GetLastError())) return true;
        ++indexDb.epoch;
        logf("DESC 删除打不开 id=%u", id);
        return false;
    }
    const int schema = readDescSchemaVersion(db);
    bool ok = schema == kDescSchemaVersionInt && execSql(db, "BEGIN");
    if (ok) ok = execId(db, "DELETE FROM item_desc WHERE id=?", id);
    if (ok) {
        ok = execId(db, "DELETE FROM item_stats WHERE id=?", id) &&
             execId(db, "DELETE FROM item_detail WHERE id=?", id);
    }
    if (sqlite3_get_autocommit(db) == 0) ok = execSql(db, ok ? "COMMIT" : "ROLLBACK") && ok;
    ++indexDb.epoch;
    sqlite3_close(db);
#if GDIB_DEBUG_TRACE
    GDIB_DBG_LOG("PERF DESC 删除 id=%u 成功=%d 用时=%.3fms", id, ok ? 1 : 0, perfMs(PerfClock::now() - started));
#endif
    if (!ok) {
        logf("DESC 删除失败 id=%u，下次打开缓存时补清", id);
    }
    return ok;
}

}  // namespace gdia
