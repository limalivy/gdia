#include "core/library.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>

#include "core/store_port.h"

namespace gdia {
namespace lib {
namespace {

struct LibraryState {
    std::mutex mutex;
    ItemList records;
    std::deque<uint32_t> pending;

    // 只读快照：数据突变时只把版本 +1（O(1)，不拷贝），
    // 渲染侧发现版本变了才浅拷贝一次指针数组（50 万件约 5ms / 8MiB），避免整库深拷贝。
    std::atomic<uint64_t> version{0};
    std::atomic<uint64_t> generation{0};
    std::atomic<uint64_t> mutationEpoch{0};
    std::atomic<size_t> count{0};
    std::atomic<size_t> maxItems{kMaxItems};
    std::atomic<size_t> descIndexFailed{0};
    std::shared_ptr<const ItemList> published;
    uint64_t publishedVersion = 0;   // published 对应的版本（持 mutex 写）
    size_t normalCount = 0;          // 持 mutex 增量维护，供 countByMode O(1) 返回
    size_t hardcoreCount = 0;
    uint64_t modCheckVersion = 0;    // hasItemsInMod 轻量缓存，避免 50 万件每帧全扫
    bool modCheckValid = false;
    std::string modCheckNorm;
    bool modCheckResult = false;
};
LibraryState inventory;

void bumpLocked() { inventory.version.fetch_add(1, std::memory_order_release); }

// inventory.records 始终按 id 升序维护，查询走 O(log N) 二分，避免刷新/删除等路径退化成 O(N²)。
ItemList::iterator findRecordLocked(uint32_t id) {
    auto it = std::lower_bound(inventory.records.begin(), inventory.records.end(), id,
                               [](const ItemPtr& r, uint32_t key) { return r->id < key; });
    return (it != inventory.records.end() && (*it)->id == id) ? it : inventory.records.end();
}

void dropFrontLocked() {
    if (inventory.pending.empty()) return;
    const auto it = findRecordLocked(inventory.pending.front());
    if (it != inventory.records.end() && (*it)->returnState == ReturnState::Queued) {
        auto updated = std::make_shared<ItemRecord>(**it);
        updated->returnState = ReturnState::Available;
        *it = std::move(updated);
    }
    inventory.pending.pop_front();
    bumpLocked();
}

ItemRecord copyWithoutLines(const ItemRecord& src) {
    ItemRecord dst = src;
    dst.lines = std::vector<TextLine>{};  // 释放行数组的容量，批量刷新后只保留轻量信息。
    return dst;
}

}  // namespace

uint64_t version() { return inventory.version.load(std::memory_order_acquire); }
uint64_t generation() { return inventory.generation.load(std::memory_order_acquire); }
uint64_t mutationEpoch() { return inventory.mutationEpoch.load(std::memory_order_acquire); }

std::shared_ptr<const ItemList> snapshot(uint64_t* versionOut) {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    const uint64_t v = inventory.version.load(std::memory_order_relaxed);
    if (!inventory.published || inventory.publishedVersion != v) {
        // 仅浅拷贝指针数组：50 万件约 5ms / 8MiB，不深拷贝 ItemRecord 与字符串
        inventory.published = std::make_shared<const ItemList>(inventory.records);
        inventory.publishedVersion = v;
    }
    if (versionOut) *versionOut = v;
    return inventory.published;
}

size_t count() { return inventory.count.load(std::memory_order_acquire); }

size_t maxItems() { return inventory.maxItems.load(std::memory_order_acquire); }

bool isFull() { return count() >= maxItems(); }

void setMaxItemsForTest(size_t limit) {
    inventory.maxItems.store(limit ? limit : kMaxItems, std::memory_order_release);
}

void countByMode(size_t& normal, size_t& hardcore) {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    normal = inventory.normalCount;
    hardcore = inventory.hardcoreCount;
}

bool hasItemsInMod(std::string_view mod) {
    const std::string norm = normalizeModName(mod);
    std::lock_guard<std::mutex> lock(inventory.mutex);
    const uint64_t curVer = inventory.version.load(std::memory_order_relaxed);
    if (inventory.modCheckValid && inventory.modCheckVersion == curVer && inventory.modCheckNorm == norm) {
        return inventory.modCheckResult;
    }
    bool found = false;
    for (const auto& r : inventory.records) {
        if (r && sameModName(r->mod, norm)) {
            found = true;
            break;
        }
    }
    inventory.modCheckVersion = curVer;
    inventory.modCheckNorm = norm;
    inventory.modCheckResult = found;
    inventory.modCheckValid = true;
    return found;
}

bool contains(uint32_t id) {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    return findRecordLocked(id) != inventory.records.end();
}

bool read(uint32_t id, ItemRecord& out, bool withLines) {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    const auto it = findRecordLocked(id);
    if (it == inventory.records.end()) return false;
    out = withLines ? **it : copyWithoutLines(**it);
    return true;
}

std::vector<uint32_t> ids() {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    std::vector<uint32_t> v;
    v.reserve(inventory.records.size());
    for (const auto& r : inventory.records) v.push_back(r->id);
    return v;
}

std::vector<uint32_t> nonAvailableIds() {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    std::vector<uint32_t> v;
    for (const auto& r : inventory.records)
        if (r->returnState != ReturnState::Available) v.push_back(r->id);
    return v;
}

std::vector<uint32_t> queuedIds() {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    std::vector<uint32_t> v;
    for (const auto& r : inventory.records)
        if (r->returnState == ReturnState::Queued) v.push_back(r->id);
    return v;
}

bool add(ItemRecord& r, const std::string& stamp) {
    // 达到库存上限时拒绝继续落盘入库（调用方让物品留在游戏中）
    if (isFull()) return false;
    r.returnState = ReturnState::Available;
    const uint32_t id = storeAppend(r);   // 写块 + 分配 id（r.id 被回填）
    if (id == 0) return false;
    // 描述是派生数据：写失败不回滚本体（刷新缓存可重建），同时登记缺口计数供面板提示用户（C05）
    if (!descUpsert(r, stamp)) {
        inventory.descIndexFailed.fetch_add(1, std::memory_order_acq_rel);
    }
    auto ptr = std::make_shared<const ItemRecord>(r);
    {
        std::lock_guard<std::mutex> lock(inventory.mutex);
        const bool isHc = ptr->hardcore;
        if (inventory.records.empty() || ptr->id > inventory.records.back()->id) {
            inventory.records.push_back(std::move(ptr));
        } else {
            auto it = std::lower_bound(inventory.records.begin(), inventory.records.end(), ptr->id,
                                       [](const ItemPtr& x, uint32_t key) { return x->id < key; });
            inventory.records.insert(it, std::move(ptr));
        }
        if (isHc) ++inventory.hardcoreCount;
        else ++inventory.normalCount;
        inventory.modCheckValid = false;
        inventory.count.store(inventory.records.size(), std::memory_order_release);
        inventory.mutationEpoch.fetch_add(1, std::memory_order_release);
        bumpLocked();
    }
    return true;
}

void replaceAll(std::vector<ItemRecord> items, std::string& descStampOut) {
    std::sort(items.begin(), items.end(),
              [](const ItemRecord& a, const ItemRecord& b) { return a.id < b.id; });
    descFill(items, descStampOut);
    std::lock_guard<std::mutex> lock(inventory.mutex);
    inventory.pending.clear();
    inventory.published.reset();
    inventory.records.clear();
    inventory.normalCount = 0;
    inventory.hardcoreCount = 0;
    inventory.modCheckValid = false;
    inventory.descIndexFailed.store(0, std::memory_order_release);
    inventory.records.reserve(items.size());
    for (auto& item : items) {
        item.returnState = ReturnState::Available;
        if (item.hardcore) ++inventory.hardcoreCount;
        else ++inventory.normalCount;
        inventory.records.push_back(std::make_shared<const ItemRecord>(std::move(item)));
    }
    inventory.count.store(inventory.records.size(), std::memory_order_release);
    inventory.generation.fetch_add(1, std::memory_order_release);
    inventory.mutationEpoch.fetch_add(1, std::memory_order_release);
    bumpLocked();
}

bool remove(uint32_t id) {
    if (!storeRemove(id)) return false;   // 清块失败时保留内存记录和描述缓存
    // 描述索引删除失败不回滚已持久化的本体删除，登记未同步计数触发面板 [E405] 一键修复提示
    if (!descDelete(id)) {
        inventory.descIndexFailed.fetch_add(1, std::memory_order_acq_rel);
    }
    {
        std::lock_guard<std::mutex> lock(inventory.mutex);
        const auto it = findRecordLocked(id);
        if (it != inventory.records.end()) {
            if ((*it)->hardcore) {
                if (inventory.hardcoreCount > 0) --inventory.hardcoreCount;
            } else {
                if (inventory.normalCount > 0) --inventory.normalCount;
            }
            inventory.records.erase(it);
            inventory.modCheckValid = false;
        }
        auto pending = std::find(inventory.pending.begin(), inventory.pending.end(), id);
        if (pending != inventory.pending.end()) inventory.pending.erase(pending);
        inventory.count.store(inventory.records.size(), std::memory_order_release);
        inventory.mutationEpoch.fetch_add(1, std::memory_order_release);
        bumpLocked();
    }
    return true;
}

bool markReturned(uint32_t id) {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    const auto it = findRecordLocked(id);
    if (it == inventory.records.end() || (*it)->returnState == ReturnState::Returned) return false;
    auto updated = std::make_shared<ItemRecord>(**it);
    updated->returnState = ReturnState::Returned;
    *it = std::move(updated);
    inventory.pending.erase(std::remove(inventory.pending.begin(), inventory.pending.end(), id), inventory.pending.end());
    bumpLocked();
    return true;
}

bool updateDisplay(uint32_t id, uint32_t level, std::string name, std::vector<TextLine> lines, std::string bitmapName) {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    const auto it = findRecordLocked(id);
    if (it == inventory.records.end()) return false;
    auto updated = std::make_shared<ItemRecord>(**it);
    updated->level = level;
    updated->name = std::move(name);
    updated->bitmapName = std::move(bitmapName);
    updated->lines = std::move(lines);
    *it = std::move(updated);
    // 重建落盘前就要读取新属性，面板的数据版本仍由整批刷新收尾时更新。
    inventory.published.reset();
    return true;
}

size_t applyDisplayMetaBatch(const std::vector<DisplayMetaUpdate>& updates) {
    if (updates.empty()) return 0;
    std::lock_guard<std::mutex> lock(inventory.mutex);
    size_t changed = 0;
    size_t recIdx = 0;
    const size_t recCount = inventory.records.size();
    for (const auto& u : updates) {
        if (recIdx < recCount && inventory.records[recIdx]->id <= u.id) {
            while (recIdx < recCount && inventory.records[recIdx]->id < u.id) ++recIdx;
        } else {
            auto it = findRecordLocked(u.id);
            if (it == inventory.records.end()) continue;
            recIdx = static_cast<size_t>(it - inventory.records.begin());
        }
        if (recIdx >= recCount || inventory.records[recIdx]->id != u.id) continue;
        const ItemPtr& cur = inventory.records[recIdx];
        if (cur->level == u.level && cur->name == u.name && cur->bitmapName == u.bitmapName) continue;
        auto updated = std::make_shared<ItemRecord>(copyWithoutLines(*cur));
        updated->level = u.level;
        updated->name = u.name;
        updated->bitmapName = u.bitmapName;
        inventory.records[recIdx] = std::move(updated);
        ++changed;
    }
    if (changed > 0) inventory.published.reset();
    return changed;
}

void clearAllLines() {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    bool changed = false;
    for (auto& ptr : inventory.records) {
        if (!ptr || ptr->lines.empty()) continue;
        ptr = std::make_shared<const ItemRecord>(copyWithoutLines(*ptr));
        changed = true;
    }
    if (changed) inventory.published.reset();
}

void bumpVersion() { inventory.version.fetch_add(1, std::memory_order_release); }

bool enqueueInsert(uint32_t id) {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    for (uint32_t v : inventory.pending)
        if (v == id) return false;
    const auto it = findRecordLocked(id);
    // 旧库可以保留堆叠记录，但目前游戏重建只支持单件（历史 0 与 1 均表示单件）。
    if (it == inventory.records.end() || (*it)->returnState != ReturnState::Available || (*it)->stackSize > 1) return false;
    auto updated = std::make_shared<ItemRecord>(**it);
    updated->returnState = ReturnState::Queued;
    *it = std::move(updated);
    inventory.pending.push_back(id);
    bumpLocked();
    return true;
}

size_t pendingCount() {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    return inventory.pending.size();
}

bool pendingFront(uint32_t& id) {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    if (inventory.pending.empty()) return false;
    id = inventory.pending.front();
    return true;
}

void pendingPop() {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    dropFrontLocked();
}

void pendingDrop(uint32_t id) {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    if (!inventory.pending.empty() && inventory.pending.front() == id) dropFrontLocked();
}

void cancelAllQueued() {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    if (inventory.pending.empty()) return;
    while (!inventory.pending.empty()) {
        const auto it = findRecordLocked(inventory.pending.front());
        if (it != inventory.records.end() && (*it)->returnState == ReturnState::Queued) {
            auto updated = std::make_shared<ItemRecord>(**it);
            updated->returnState = ReturnState::Available;
            *it = std::move(updated);
        }
        inventory.pending.pop_front();
    }
    bumpLocked();
}

bool pendingContains(uint32_t id) {
    std::lock_guard<std::mutex> lock(inventory.mutex);
    for (uint32_t v : inventory.pending)
        if (v == id) return true;
    return false;
}

size_t descIndexFailedCount() { return inventory.descIndexFailed.load(std::memory_order_acquire); }
void clearDescIndexFailed() { inventory.descIndexFailed.store(0, std::memory_order_release); }

}  // namespace lib
}  // namespace gdia
