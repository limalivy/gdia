#include "platform/index/index_internal.h"

namespace gdia {
namespace store_detail {

IndexState indexDb;

void closeReadersLocked() {
    std::lock_guard<std::mutex> handleLock(indexDb.queryHandleMu);
    if (indexDb.queryDb) sqlite3_close(indexDb.queryDb);
    if (indexDb.pointDb) sqlite3_close(indexDb.pointDb);
    indexDb.queryDb = indexDb.pointDb = nullptr;
    indexDb.queryDbPath.clear();
}

void closeQueryConnLocked() {
    WriterWaitGuard writerGuard;
    std::scoped_lock execLock(indexDb.queryExecMu, indexDb.pointExecMu);
    writerGuard.doneWaiting();
    closeReadersLocked();
}

void dropQueryConnLocked() {
    std::lock_guard<std::mutex> handleLock(indexDb.queryHandleMu);
    if (indexDb.queryDb) {
        sqlite3_close(indexDb.queryDb);
        indexDb.queryDb = nullptr;
    }
    indexDb.queryDbPath.clear();
}

void dropPointConnLocked() {
    std::lock_guard<std::mutex> handleLock(indexDb.queryHandleMu);
    if (indexDb.pointDb) {
        sqlite3_close(indexDb.pointDb);
        indexDb.pointDb = nullptr;
    }
}

void removeDescSidecarFiles(const std::string& dbPath) {
    if (dbPath.empty()) return;
    removeDiskFile(dbPath + "-wal");
    removeDiskFile(dbPath + "-shm");
    removeDiskFile(dbPath + "-journal");
}

sqlite3* openDescDb(const std::string& path, int flags, int* rcOut) {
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

bool execSql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        logf("DESC SQL 失败：%s  [%s]", err ? err : "?", sql);
        sqlite3_free(err);
        return false;
    }
    return true;
}

int readDescSchemaVersion(sqlite3* db, int* rcOut) {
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


bool readIndexMeta(sqlite3* db, uint64_t vaultId, std::string& stamp, std::string* statsVersion) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT k,v FROM meta WHERE k IN ('data_stamp','vault_id','stats_ver')",
                           -1, &st, nullptr) != SQLITE_OK) return false;
    uint64_t stored = 0;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const auto* k = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
        const auto* v = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
        if (!k || !v) continue;
        if (strcmp(k, "data_stamp") == 0) stamp = v;
        else if (strcmp(k, "vault_id") == 0) stored = std::strtoull(v, nullptr, 10);
        else if (statsVersion && strcmp(k, "stats_ver") == 0) *statsVersion = v;
    }
    sqlite3_finalize(st);
    return rc == SQLITE_DONE && (!stored || !vaultId || stored == vaultId);
}

void joinRebuildWorker() {
    auto& task = indexDb.rebuild;
    std::thread worker;
    {
        std::lock_guard lock(task.shared->mu);
        worker = std::move(task.worker);
        task.shared->active = false;
    }
    if (worker.joinable()) worker.join();
}

void descOpen(IndexScope scope, bool reset) {
    if (reset) {
        // 重置删除旧文件前先等后台重建退出，避免 Windows 文件占用导致删盘静默失败。
        {
            std::lock_guard fileLock(indexDb.fileMu);
            ++indexDb.epoch;
        }
        joinRebuildWorker();
    }
    std::lock_guard fileLock(indexDb.fileMu);
    WriterWaitGuard writerGuard;
    std::scoped_lock execLock(indexDb.queryExecMu, indexDb.pointExecMu);
    writerGuard.doneWaiting();
    closeReadersLocked();
    ++indexDb.epoch;
    indexDb.scope = std::move(scope);
    indexDb.identityBlocked.store(false);
    if (reset && !indexDb.scope.path.empty()) {
        removeDiskFile(indexDb.scope.path);
        removeDescSidecarFiles(indexDb.scope.path);
    }
}

void descShutdown() {
    // 先让旧快照失效，再等后台线程退出。等待期间不能持有文件锁或任务锁。
    descOpen({});
    joinRebuildWorker();
}

}  // namespace store_detail

std::string descPath() {
    std::lock_guard lock(store_detail::indexDb.fileMu);
    return store_detail::indexDb.scope.path;
}

void descSetTypeResolver(DescTypeResolver resolver) { store_detail::indexDb.typeResolver = resolver; }

void descInterruptQuery() {
    std::lock_guard<std::mutex> handleLock(store_detail::indexDb.queryHandleMu);
    if (store_detail::indexDb.queryDb) sqlite3_interrupt(store_detail::indexDb.queryDb);
}

void descCloseQueryConn() {
    std::lock_guard<std::mutex> fileLock(store_detail::indexDb.fileMu);
    store_detail::closeQueryConnLocked();
}

}  // namespace gdia
