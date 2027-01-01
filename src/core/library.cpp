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
ItemList g_records;
std::deque<uint32_t> g_pending;

// 只读快照：数据突变时只把版本 +1（O(1)，不拷贝），
// 渲染侧发现版本变了才浅拷贝一次指针数组（50 万件约 5ms / 8MiB），避免整库深拷贝。
std::atomic<uint64_t> g_version{0};
std::atomic<uint64_t> g_generation{0};
std::atomic<uint64_t> g_mutationEpoch{0};
std::atomic<size_t> g_count{0};
std::atomic<size_t> g_maxItems{kMaxItems};
std::atomic<size_t> g_descIndexFailed{0};
std::shared_ptr<const ItemList> g_published;
uint64_t g_publishedVersion = 0;   // g_published 对应的版本（持 g_mutex 写）
size_t g_normalCount = 0;          // 持 g_mutex 增量维护，供 countByMode O(1) 返回
size_t g_hardcoreCount = 0;
uint64_t g_modCheckVersion = 0;    // hasItemsInMod 轻量缓存，避免 50 万件每帧全扫
bool g_modCheckValid = false;
std::string g_modCheckNorm;
bool g_modCheckResult = false;

void bumpLocked() { g_version.fetch_add(1, std::memory_order_release); }


// g_records 始终按 id 升序维护，查询走 O(log N) 二分，避免刷新/删除等路径退化成 O(N²)。
ItemList::iterator findRecordLocked(uint32_t id) {
    auto it = std::lower_bound(g_records.begin(), g_records.end(), id,
                               [](const ItemPtr& r, uint32_t key) { return r->id < key; });
    return (it != g_records.end() && (*it)->id == id) ? it : g_records.end();
}

void dropFrontLocked() {
    if (g_pending.empty()) return;
    const auto it = findRecordLocked(g_pending.front());
    if (it != g_records.end() && (*it)->returnState == ReturnState::Queued) {
        auto updated = std::make_shared<ItemRecord>(**it);
        updated->returnState = ReturnState::Available;
        *it = std::move(updated);
    }
    g_pending.pop_front();
    bumpLocked();
}

ItemRecord copyWithoutLines(const ItemRecord& src) {
    ItemRecord dst;
    dst.id = src.id;
    dst.itemId = src.itemId;
    dst.timeMs = src.timeMs;
    dst.level = src.level;
    dst.name = src.name;
    dst.bitmapName = src.bitmapName;
    dst.returnState = src.returnState;
    dst.baseRecord = src.baseRecord;
    dst.prefixRecord = src.prefixRecord;
    dst.suffixRecord = src.suffixRecord;
    dst.modifierRecord = src.modifierRecord;
    dst.materiaRecord = src.materiaRecord;
    dst.relicBonus = src.relicBonus;
    dst.enchantmentRecord = src.enchantmentRecord;
    dst.transmuteRecord = src.transmuteRecord;
    dst.ascendant1 = src.ascendant1;
    dst.ascendant2 = src.ascendant2;
    dst.mod = src.mod;
    dst.cloudId = src.cloudId;
    dst.materiaCombines = src.materiaCombines;
    dst.prefixRarity = src.prefixRarity;
    dst.rawFlags = src.rawFlags;
    dst.reserved0 = src.reserved0;
    dst.reserved1 = src.reserved1;
    dst.unknownExt = src.unknownExt;
    dst.hardcore = src.hardcore;
    dst.seed = src.seed;
    dst.relicSeed = src.relicSeed;
    dst.enchantmentLevel = src.enchantmentLevel;
    dst.enchantmentSeed = src.enchantmentSeed;
    dst.var1 = src.var1;
    dst.stackSize = src.stackSize;
    dst.seedRerolls = src.seedRerolls;
    dst.affixRerolls = src.affixRerolls;
    return dst;
}

}  // namespace

uint64_t version() { return g_version.load(std::memory_order_acquire); }
uint64_t generation() { return g_generation.load(std::memory_order_acquire); }
uint64_t mutationEpoch() { return g_mutationEpoch.load(std::memory_order_acquire); }

std::shared_ptr<const ItemList> snapshot(uint64_t* versionOut) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const uint64_t v = g_version.load(std::memory_order_relaxed);
    if (!g_published || g_publishedVersion != v) {
        // 仅浅拷贝指针数组：50 万件约 5ms / 8MiB，不深拷贝 ItemRecord 与字符串
        g_published = std::make_shared<const ItemList>(g_records);
        g_publishedVersion = v;
    }
    if (versionOut) *versionOut = v;
    return g_published;
}

size_t count() { return g_count.load(std::memory_order_acquire); }

size_t maxItems() { return g_maxItems.load(std::memory_order_acquire); }

bool isFull() { return count() >= maxItems(); }

void setMaxItemsForTest(size_t limit) {
    g_maxItems.store(limit ? limit : kMaxItems, std::memory_order_release);
}

void countByMode(size_t& normal, size_t& hardcore) {
    std::lock_guard<std::mutex> lock(g_mutex);
    normal = g_normalCount;
    hardcore = g_hardcoreCount;
}

bool hasItemsInMod(std::string_view mod) {
    const std::string norm = normalizeModName(mod);
    std::lock_guard<std::mutex> lock(g_mutex);
    const uint64_t curVer = g_version.load(std::memory_order_relaxed);
    if (g_modCheckValid && g_modCheckVersion == curVer && g_modCheckNorm == norm) {
        return g_modCheckResult;
    }
    bool found = false;
    for (const auto& r : g_records) {
        if (r && sameModName(r->mod, norm)) {
            found = true;
            break;
        }
    }
    g_modCheckVersion = curVer;
    g_modCheckNorm = norm;
    g_modCheckResult = found;
    g_modCheckValid = true;
    return found;
}

bool contains(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return findRecordLocked(id) != g_records.end();
}

bool read(uint32_t id, ItemRecord& out, bool withLines) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = findRecordLocked(id);
    if (it == g_records.end()) return false;
    out = withLines ? **it : copyWithoutLines(**it);
    return true;
}

std::vector<uint32_t> ids() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<uint32_t> v;
    v.reserve(g_records.size());
    for (const auto& r : g_records) v.push_back(r->id);
    return v;
}

std::vector<uint32_t> nonAvailableIds() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<uint32_t> v;
    for (const auto& r : g_records)
        if (r->returnState != ReturnState::Available) v.push_back(r->id);
    return v;
}

std::vector<uint32_t> queuedIds() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<uint32_t> v;
    for (const auto& r : g_records)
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
        g_descIndexFailed.fetch_add(1, std::memory_order_acq_rel);
    }
    auto ptr = std::make_shared<const ItemRecord>(r);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const bool isHc = ptr->hardcore;
        if (g_records.empty() || ptr->id > g_records.back()->id) {
            g_records.push_back(std::move(ptr));
        } else {
            auto it = std::lower_bound(g_records.begin(), g_records.end(), ptr->id,
                                       [](const ItemPtr& x, uint32_t key) { return x->id < key; });
            g_records.insert(it, std::move(ptr));
        }
        if (isHc) ++g_hardcoreCount;
        else ++g_normalCount;
        g_modCheckValid = false;
        g_count.store(g_records.size(), std::memory_order_release);
        g_mutationEpoch.fetch_add(1, std::memory_order_release);
        bumpLocked();
    }
    return true;
}

void replaceAll(std::vector<ItemRecord> items, std::string& descStampOut) {
    std::sort(items.begin(), items.end(),
              [](const ItemRecord& a, const ItemRecord& b) { return a.id < b.id; });
    descFill(items, descStampOut);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pending.clear();
    g_published.reset();
    g_records.clear();
    g_normalCount = 0;
    g_hardcoreCount = 0;
    g_modCheckValid = false;
    g_descIndexFailed.store(0, std::memory_order_release);
    g_records.reserve(items.size());
    for (auto& item : items) {
        item.returnState = ReturnState::Available;
        if (item.hardcore) ++g_hardcoreCount;
        else ++g_normalCount;
        g_records.push_back(std::make_shared<const ItemRecord>(std::move(item)));
    }
    g_count.store(g_records.size(), std::memory_order_release);
    g_generation.fetch_add(1, std::memory_order_release);
    g_mutationEpoch.fetch_add(1, std::memory_order_release);
    bumpLocked();
}

bool remove(uint32_t id) {
    if (!storeRemove(id)) return false;   // 清块失败时保留内存记录和描述缓存
    // 描述索引删除失败不回滚已持久化的本体删除，登记未同步计数触发面板 [E405] 一键修复提示
    if (!descDelete(id)) {
        g_descIndexFailed.fetch_add(1, std::memory_order_acq_rel);
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = findRecordLocked(id);
        if (it != g_records.end()) {
            if ((*it)->hardcore) {
                if (g_hardcoreCount > 0) --g_hardcoreCount;
            } else {
                if (g_normalCount > 0) --g_normalCount;
            }
            g_records.erase(it);
            g_modCheckValid = false;
        }
        if (!g_pending.empty() && g_pending.front() == id) g_pending.pop_front();
        g_count.store(g_records.size(), std::memory_order_release);
        g_mutationEpoch.fetch_add(1, std::memory_order_release);
        bumpLocked();
    }
    return true;
}

bool markReturned(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = findRecordLocked(id);
    if (it == g_records.end() || (*it)->returnState == ReturnState::Returned) return false;
    auto updated = std::make_shared<ItemRecord>(**it);
    updated->returnState = ReturnState::Returned;
    *it = std::move(updated);
    g_pending.erase(std::remove(g_pending.begin(), g_pending.end(), id), g_pending.end());
    bumpLocked();
    return true;
}

bool updateDisplay(uint32_t id, uint32_t level, std::string name, std::vector<TextLine> lines, std::string bitmapName) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = findRecordLocked(id);
    if (it == g_records.end()) return false;
    auto updated = std::make_shared<ItemRecord>(**it);
    updated->level = level;
    updated->name = std::move(name);
    updated->bitmapName = std::move(bitmapName);
    updated->lines = std::move(lines);
    *it = std::move(updated);
    // 重建落盘前就要读取新属性，面板的数据版本仍由整批刷新收尾时更新。
    g_published.reset();
    return true;
}

void clearAllLines() {
    std::lock_guard<std::mutex> lock(g_mutex);
    bool changed = false;
    for (auto& ptr : g_records) {
        if (!ptr || ptr->lines.empty()) continue;
        ptr = std::make_shared<const ItemRecord>(copyWithoutLines(*ptr));
        changed = true;
    }
    if (changed) g_published.reset();
}

void bumpVersion() { g_version.fetch_add(1, std::memory_order_release); }

bool enqueueInsert(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (uint32_t v : g_pending)
        if (v == id) return false;
    const auto it = findRecordLocked(id);
    // 旧库可以保留堆叠记录，但目前游戏重建只支持单件（历史 0 与 1 均表示单件）。
    if (it == g_records.end() || (*it)->returnState != ReturnState::Available || (*it)->stackSize > 1) return false;
    auto updated = std::make_shared<ItemRecord>(**it);
    updated->returnState = ReturnState::Queued;
    *it = std::move(updated);
    g_pending.push_back(id);
    bumpLocked();
    return true;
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

void cancelAllQueued() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_pending.empty()) return;
    while (!g_pending.empty()) {
        const auto it = findRecordLocked(g_pending.front());
        if (it != g_records.end() && (*it)->returnState == ReturnState::Queued) {
            auto updated = std::make_shared<ItemRecord>(**it);
            updated->returnState = ReturnState::Available;
            *it = std::move(updated);
        }
        g_pending.pop_front();
    }
    bumpLocked();
}

bool pendingContains(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (uint32_t v : g_pending)
        if (v == id) return true;
    return false;
}

size_t descIndexFailedCount() { return g_descIndexFailed.load(std::memory_order_acquire); }
void clearDescIndexFailed() { g_descIndexFailed.store(0, std::memory_order_release); }

}  // namespace lib
}  // namespace gdia
