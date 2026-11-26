#include "core/library.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>

#include "core/store_port.h"

namespace gdia {
namespace lib {
namespace {

std::mutex g_mutex;
std::vector<ItemRecord> g_records;
std::deque<uint32_t> g_pending;

// 只读快照：数据突变时只把版本 +1（O(1)，不拷贝），
// 渲染侧发现版本变了才真的拷一份，之后每帧只做一次原子读。
std::atomic<uint64_t> g_version{0};
std::shared_ptr<const std::vector<ItemRecord>> g_published;
uint64_t g_publishedVersion = 0;   // g_published 对应的版本（持 g_mutex 写）

void bumpLocked() { g_version.fetch_add(1, std::memory_order_release); }

void dropFrontLocked() {
    if (g_pending.empty()) return;
    g_pending.pop_front();
    // 回填未完成也保留已取回标记，直到重启，不重新开放取回按钮。
    bumpLocked();
}

}  // namespace

InitResult init(const std::string& dir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pending.clear();
    g_published.reset();
    InitResult r;
    r.storeOk = storeInit(dir);
    storeLoadAll(g_records);
    std::sort(g_records.begin(), g_records.end(),
              [](const ItemRecord& a, const ItemRecord& b) { return a.id < b.id; });
    // 描述缓存（SQLite，可重建）：填 name / 文本行 / level / bitmap，同时取出它对应的数据指纹
    descFill(g_records, r.descStamp);
    for (auto& item : g_records) item.returnState = ReturnState::Available;
    r.loaded = g_records.size();
    bumpLocked();
    return r;
}

uint64_t version() { return g_version.load(std::memory_order_acquire); }

std::shared_ptr<const std::vector<ItemRecord>> snapshot(uint64_t* versionOut) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const uint64_t v = g_version.load(std::memory_order_relaxed);
    if (!g_published || g_publishedVersion != v) {
        // 全量拷贝只在这里发生：数据变化后的第一帧付一次（1200 件约 3ms）
        g_published = std::make_shared<const std::vector<ItemRecord>>(g_records);
        g_publishedVersion = v;
    }
    if (versionOut) *versionOut = v;
    return g_published;
}

size_t count() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_records.size();
}

bool read(uint32_t id, ItemRecord& out) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const auto& r : g_records)
        if (r.id == id) {
            out = r;
            return true;
        }
    return false;
}

std::vector<uint32_t> ids() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<uint32_t> v;
    v.reserve(g_records.size());
    for (const auto& r : g_records) v.push_back(r.id);
    return v;
}

std::vector<ItemRecord> all() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_records;
}

bool add(ItemRecord& r, const std::string& stamp) {
    r.returnState = ReturnState::Available;
    const uint32_t id = storeAppend(r);   // 写块 + 分配 id（r.id 被回填）
    if (id == 0) return false;
    // 描述是派生数据：写失败不回滚本体（刷新缓存可重建），但要让启动时能发现缺口
    descUpsert(r, stamp);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_records.push_back(r);
        bumpLocked();
    }
    return true;
}

bool remove(uint32_t id) {
    if (!storeRemove(id)) return false;   // 块没清掉：磁盘上这件还在，不能装作取回完成
    descDelete(id);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_records.erase(std::remove_if(g_records.begin(), g_records.end(),
                                       [id](const ItemRecord& x) { return x.id == id; }),
                        g_records.end());
        if (!g_pending.empty() && g_pending.front() == id) g_pending.pop_front();
        bumpLocked();
    }
    return true;
}

bool markReturned(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& r : g_records) {
        if (r.id != id || r.returnState == ReturnState::Returned) continue;
        r.returnState = ReturnState::Returned;
        g_pending.erase(std::remove(g_pending.begin(), g_pending.end(), id), g_pending.end());
        bumpLocked();
        return true;
    }
    return false;
}

bool replaceInMemory(uint32_t id, const ItemRecord& nr) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (auto& r : g_records)
        if (r.id == id) {
            const ReturnState state = r.returnState;
            r = nr;
            r.returnState = state;   // 文本刷新不能覆盖取回状态
            return true;
        }
    return false;
}

void bumpVersion() { g_version.fetch_add(1, std::memory_order_release); }

bool enqueueInsert(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (uint32_t v : g_pending)
        if (v == id) return false;
    for (auto& r : g_records) {
        if (r.id != id || r.returnState != ReturnState::Available) continue;
        r.returnState = ReturnState::Queued;
        g_pending.push_back(id);
        bumpLocked();
        return true;
    }
    return false;
}

size_t pendingCount() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_pending.size();
}

bool pendingFront(uint32_t& id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_pending.empty()) return false;
    id = g_pending.front();
    return true;
}

void pendingPop() {
    std::lock_guard<std::mutex> lock(g_mutex);
    dropFrontLocked();
}

void pendingDrop(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_pending.empty() && g_pending.front() == id) dropFrontLocked();
}

bool pendingContains(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (uint32_t v : g_pending)
        if (v == id) return true;
    return false;
}

}  // namespace lib
}  // namespace gdia
