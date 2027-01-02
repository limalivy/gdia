#include "platform/index/index_internal.h"

namespace gdia {
namespace store_detail {

bool writeSchemaV2TempAndReplace(const std::string& targetPath, size_t count, const ItemAccessor& getItem,
                                 const std::string& stamp, bool keepUnrefreshed,
                                 const std::unordered_map<std::string, std::string_view>* precomputedTypes,
                                 const uint64_t* expectedMutationEpoch,
                                 uint64_t expectedVaultId,
                                 DescRebuildInfo* infoOut) {
    if (infoOut) *infoOut = {};
#if GDIB_DEBUG_TRACE
    const auto started = PerfClock::now();
#endif
    std::string tmp = targetPath + ".tmp";
    removeDiskFile(tmp);
    removeDescSidecarFiles(tmp);

    sqlite3* db = openDescDb(tmp, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (!db) {
        tmp = targetPath + "." + std::to_string(GetCurrentProcessId()) + "." +
              std::to_string(GetTickCount64()) + ".tmp";
        removeDiskFile(tmp);
        removeDescSidecarFiles(tmp);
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

#if GDIB_DEBUG_TRACE
    const auto prepared = PerfClock::now();
#endif
    size_t written = 0;
    size_t totalLines = 0;
    size_t missingDetails = 0;
    std::string oldStamp;
    const uint64_t metaVaultId = expectedMutationEpoch ? expectedVaultId : indexDb.scope.vaultId;
    sqlite3* old = nullptr;
    sqlite3_stmt* prior = nullptr;
    if (ok && keepUnrefreshed) {
        old = openDescDb(targetPath, SQLITE_OPEN_READONLY);
        if (old) {
            const bool oldMetaOk = readIndexMeta(old, metaVaultId, oldStamp);
            if (!oldMetaOk) oldStamp.clear();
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
    {
        IndexWriter writer;
        if (ok) ok = writer.prepare(db);
        for (size_t i = 0; i < count && ok; ++i) {
            const ItemRecord* ptr = getItem(i);
            if (!ptr) continue;
            const ItemRecord& r = *ptr;
            if (prior && r.lines.empty()) {
                sqlite3_bind_int64(prior, 1, r.id);
                if (!bindDescIdentity(prior, 2, r)) { ok = false; break; }
                const int rc = sqlite3_step(prior);
                if (rc == SQLITE_ROW) {
                    if (sqlite3_column_bytes(prior, PriorDescCol::kLinesBlob) <= 1) ++missingDetails;
                    ok = writer.copyCached(r, prior);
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
            std::string_view typeSv;
            if (precomputedTypes) {
                const auto tit = precomputedTypes->find(r.baseRecord);
                typeSv = (tit != precomputedTypes->end()) ? tit->second : query::typeLabelOf(r);
            } else {
                typeSv = resolveDescTypeLabel(r);
            }
            ok = writer.write(r, typeSv);
            if (r.lines.empty()) ++missingDetails;
            totalLines += r.lines.size();
            ++written;
        }
    }
    sqlite3_finalize(prior);
    if (old) sqlite3_close(old);
    if (ok && !stamp.empty() && written > 0 && totalLines == 0 && missingDetails == written) {
        logf("DESC 拒绝用无属性文本的描述缓存覆盖旧库");
        ok = false;
    }
    const bool allDetailsPresent = (written == 0 || missingDetails == 0);
    const std::string effectiveStamp =
        !stamp.empty() ? stamp : ((keepUnrefreshed && allDetailsPresent && !oldStamp.empty()) ? oldStamp : std::string());
#if GDIB_DEBUG_TRACE
    const auto inserted = PerfClock::now();
#endif
    if (ok) ok = execSql(db, "COMMIT");
    else execSql(db, "ROLLBACK");

#if GDIB_DEBUG_TRACE
    const auto indexing = PerfClock::now();
#endif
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
#if GDIB_DEBUG_TRACE
    const auto closed = PerfClock::now();
    GDIB_DBG_LOG("PERF DESC v2重建写入 件数=%zu 行=%zu 缺详情=%zu 建库准备=%.3fms 写行=%.3fms 索引和关闭=%.3fms",
                 written, totalLines, missingDetails, perfMs(prepared - started), perfMs(inserted - prepared),
                 perfMs(closed - indexing));
#endif

    if (!ok) {
        removeDiskFile(tmp);
        removeDescSidecarFiles(tmp);
        if (infoOut) infoOut->failReason = DescRebuildFailReason::WriteFailed;
        logf("DESC v2 重建失败，保留旧缓存");
        return false;
    }

#if GDIB_DEBUG_TRACE
    const auto replacing = PerfClock::now();
#endif
    bool moved = false;
    bool staleRejected = false;
    {
        std::lock_guard<std::mutex> fileLock(indexDb.fileMu);
        if (expectedMutationEpoch &&
            (indexDb.epoch != *expectedMutationEpoch || indexDb.scope.path != targetPath ||
             indexDb.scope.vaultId != expectedVaultId)) {
            staleRejected = true;
        } else {
            WriterWaitGuard writerGuard;
            std::scoped_lock execLock(indexDb.queryExecMu, indexDb.pointExecMu);
            writerGuard.doneWaiting();
            closeReadersLocked();
            // 替换主库前清理所有 SQLite 伴生文件（-wal/-shm/-journal），防止旧损坏日志在下次打开时重放污染新库
            removeDescSidecarFiles(targetPath);
            const std::wstring wtmp = toWidePath(tmp);
            const std::wstring wdst = toWidePath(targetPath);
            if (!wtmp.empty() && !wdst.empty()) moved = replaceDiskFile(wtmp, wdst);
            if (moved) {
                removeDescSidecarFiles(targetPath);
                ++indexDb.epoch;
                indexDb.identityBlocked.store(false);
            }
        }
    }
    if (staleRejected) {
        removeDiskFile(tmp);
        removeDescSidecarFiles(tmp);
        if (infoOut) infoOut->failReason = DescRebuildFailReason::StaleRejected;
        logf("DESC 异步重建期间装备库发生变更，已放弃覆盖新缓存");
        return false;
    }
    if (!moved) {
        removeDiskFile(tmp);
        removeDescSidecarFiles(tmp);
        if (infoOut) infoOut->failReason = DescRebuildFailReason::ReplaceFailed;
        logf("DESC v2 原子替换失败 err=%lu，保留旧缓存", GetLastError());
        return false;
    }
    if (infoOut) {
        infoOut->allDetailsPresent = allDetailsPresent;
        infoOut->effectiveStamp = effectiveStamp;
    }
#if GDIB_DEBUG_TRACE
    GDIB_DBG_LOG("PERF DESC v2重建替换完成 替换=%.3fms 总计=%.3fms",
                 perfMs(PerfClock::now() - replacing), perfMs(PerfClock::now() - started));
#endif
    return true;
}

}  // namespace store_detail

bool descRebuild(const ItemList& items, const std::string& stamp, bool keepUnrefreshed,
                 DescRebuildInfo* infoOut) {
    using namespace store_detail;
    if (indexDb.scope.path.empty()) return false;
    return writeSchemaV2TempAndReplace(
        indexDb.scope.path, items.size(), [&](size_t i) { return items[i].get(); }, stamp, keepUnrefreshed,
        nullptr, nullptr, 0, infoOut);
}

bool descRebuildStartAsync(std::shared_ptr<const ItemList> items, const std::string& stamp, bool keepUnrefreshed) {
    using namespace store_detail;
    if (indexDb.scope.path.empty() || !items) return false;
    std::shared_ptr<DescRebuildShared> shared = indexDb.rebuild.shared;
    std::thread oldWorker;
    {
        std::lock_guard<std::mutex> lk(shared->mu);
        if (shared->running) return false;
        if (indexDb.rebuild.worker.joinable()) oldWorker = std::move(indexDb.rebuild.worker);
        shared->active = true;
        shared->running = true;
        shared->ok = false;
        shared->elapsedMs = 0.0;
        shared->info = {};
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
        std::lock_guard<std::mutex> fileLock(indexDb.fileMu);
        targetPath = indexDb.scope.path;
        startEpoch = indexDb.epoch;
        startVaultId = indexDb.scope.vaultId;
    }
    if (targetPath.empty()) {
        std::lock_guard<std::mutex> lk(shared->mu);
        shared->active = false;
        shared->running = false;
        return false;
    }

    std::thread t([shared, items = std::move(items), frozenTypes = std::move(frozenTypes),
                   targetPath = std::move(targetPath), stamp, keepUnrefreshed, startEpoch, startVaultId]() mutable {
        const auto started = PerfClock::now();
        DescRebuildInfo info;
        const bool ok = writeSchemaV2TempAndReplace(
            targetPath, items->size(), [&](size_t i) { return (*items)[i].get(); }, stamp, keepUnrefreshed,
            &frozenTypes, &startEpoch, startVaultId, &info);
        const double ms = perfMs(PerfClock::now() - started);
        // 在标记 running=false 之前由后台线程完成大快照（含几十万行属性文本）析构，
        // 确保主线程 descRebuildPoll()->join() 绝不因释放字符串而产生 ~120ms 冻帧。
        items.reset();
        frozenTypes.clear();
        std::lock_guard<std::mutex> lk(shared->mu);
        shared->ok = ok;
        shared->elapsedMs = ms;
        shared->info = std::move(info);
        shared->running = false;
    });
    {
        std::lock_guard<std::mutex> lk(shared->mu);
        indexDb.rebuild.worker = std::move(t);
    }
    return true;
}

bool descRebuildPoll(bool& running, bool& ok, double* elapsedMs, DescRebuildInfo* infoOut) {
    using namespace store_detail;
    std::shared_ptr<DescRebuildShared> shared = indexDb.rebuild.shared;
    std::thread toJoin;
    bool finished = false;
    {
        std::lock_guard<std::mutex> lk(shared->mu);
        if (!shared->active) {
            running = false;
            ok = false;
            if (infoOut) *infoOut = {};
            return false;
        }
        if (shared->running) {
            running = true;
            ok = false;
            return true;
        }
        running = false;
        ok = shared->ok;
        if (elapsedMs) *elapsedMs = shared->elapsedMs;
        if (infoOut) *infoOut = std::move(shared->info);
        shared->active = false;
        if (indexDb.rebuild.worker.joinable()) toJoin = std::move(indexDb.rebuild.worker);
        finished = true;
    }
    if (finished && toJoin.joinable()) toJoin.join();
    return true;
}

bool descRebuildRunning() {
    using namespace store_detail;
    std::shared_ptr<DescRebuildShared> shared = indexDb.rebuild.shared;
    std::lock_guard<std::mutex> lk(shared->mu);
    return shared->running;
}

}  // namespace gdia
