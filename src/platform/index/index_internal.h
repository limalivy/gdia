#pragma once
#include "platform/index/index_db.h"
#include "platform/index/index_schema.h"
#include "platform/item_codec.h"
#include "platform/win_fs.h"
#include <functional>
#include "core/pinyin.h"
#include "core/query.h"
#include "core/query_port.h"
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

namespace gdia::store_detail {

struct DescRebuildShared {
    std::mutex mu;
    bool active = false;
    bool running = false;
    bool ok = false;
    double elapsedMs = 0.0;
    DescRebuildInfo info;
};

struct DescAsyncRebuildState {
    std::shared_ptr<DescRebuildShared> shared = std::make_shared<DescRebuildShared>();
    std::thread worker;

    ~DescAsyncRebuildState() {
        // 进程直接退出（未调 descShutdown）时避免 ~thread() 触发 std::terminate，
        // 且不在 DllMain/CRT 析构期 join 防止 Windows loader lock 死锁。
        if (worker.joinable()) worker.detach();
    }
};

// 锁序约定：indexDb.fileMu -> indexDb.queryExecMu -> indexDb.queryHandleMu（descInterruptQuery 只取 indexDb.queryHandleMu）
struct IndexState {
    IndexScope scope;
    std::mutex queryExecMu;
    std::mutex pointExecMu;
    std::mutex queryHandleMu;
    std::mutex fileMu;
    sqlite3* queryDb = nullptr;
    sqlite3* pointDb = nullptr;
    std::string queryDbPath;
    std::atomic<int> writersWaiting{0};
    std::atomic<bool> identityBlocked{false};
    uint64_t epoch = 0;
    DescTypeResolver typeResolver = nullptr;
    DescAsyncRebuildState rebuild;
};
extern IndexState indexDb;

struct WriterWaitGuard {
    bool waiting = true;
    WriterWaitGuard() {
        indexDb.writersWaiting.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> handleLock(indexDb.queryHandleMu);
        if (indexDb.queryDb) sqlite3_interrupt(indexDb.queryDb);
    }
    void doneWaiting() {
        if (waiting) {
            waiting = false;
            indexDb.writersWaiting.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    ~WriterWaitGuard() { doneWaiting(); }
};

void closeReadersLocked();
void closeQueryConnLocked();
void dropQueryConnLocked();
void dropPointConnLocked();
void removeDescSidecarFiles(const std::string& dbPath);
sqlite3* openDescDb(const std::string& path, int flags, int* rcOut = nullptr);
DescQueryError classifyDescSqliteError(int rc, const std::string& path);
std::string descToLowerAscii(std::string_view sv);
std::string_view resolveDescTypeLabel(const ItemRecord& r);
bool bindDescIdentity(sqlite3_stmt* st, int index, const ItemRecord& r);
bool descReadVarint(const uint8_t*& p, const uint8_t* end, uint32_t& out);
bool descDecodeLinesBlob(const uint8_t* data, size_t size, std::vector<TextLine>& out);
void descEncodeStatsBlob(const std::vector<TextLine>& lines, std::vector<uint8_t>& buf);
bool execSql(sqlite3* db, const char* sql);
int readDescSchemaVersion(sqlite3* db, int* rcOut = nullptr);
bool createSchemaV2Tables(sqlite3* db);
bool createSchemaV2Indexes(sqlite3* db);
bool readIndexMeta(sqlite3* db, uint64_t vaultId, std::string& stamp, std::string* statsVersion = nullptr);

// 在同一批写入中复用语句和工作缓冲，关闭数据库前释放语句。
struct IndexWriter {
    sqlite3_stmt* sDesc = nullptr;
    sqlite3_stmt* sStat = nullptr;
    sqlite3_stmt* sDet = nullptr;
    std::string searchText;
    std::vector<uint8_t> statsBlob;
    std::vector<uint8_t> linesBlob;

    bool prepare(sqlite3* db);
    bool write(const ItemRecord& r, std::string_view typeSv);
    bool copyCached(const ItemRecord& r, sqlite3_stmt* prior);
    ~IndexWriter();
};

using ItemAccessor = std::function<const ItemRecord*(size_t)>;
bool writeSchemaV2TempAndReplace(const std::string& targetPath, size_t count, const ItemAccessor& getItem,
                                 const std::string& stamp, bool keepUnrefreshed = false,
                                 const std::unordered_map<std::string, std::string_view>* precomputedTypes = nullptr,
                                 const uint64_t* expectedMutationEpoch = nullptr,
                                 uint64_t expectedVaultId = 0,
                                 DescRebuildInfo* infoOut = nullptr);
}  // namespace gdia::store_detail
