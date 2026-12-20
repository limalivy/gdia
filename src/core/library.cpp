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
std::atomic<size_t> g_count{0};
std::atomic<size_t> g_maxItems{kMaxItems};
std::shared_ptr<const ItemList> g_published;
uint64_t g_publishedVersion = 0;   // g_published 对应的版本（持 g_mutex 写）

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
    for (int i = 0; i < 3; ++i) dst.velocity[i] = src.velocity[i];
    dst.owner = src.owner;
    dst.unknownDropData = src.unknownDropData;
    dst.stackSize = src.stackSize;
    dst.seedRerolls = src.seedRerolls;
    dst.affixRerolls = src.affixRerolls;
    dst.unknownFoa1 = src.unknownFoa1;
    dst.unknownFoa2 = src.unknownFoa2;
    return dst;
}

}  // namespace

InitResult init(const std::string& dir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pending.clear();
    g_published.reset();
    g_records.clear();
    InitResult r;
    r.storeOk = storeInit(dir);
    std::vector<ItemRecord> loaded;
    storeLoadAll(loaded);
    std::sort(loaded.begin(), loaded.end(),
              [](const ItemRecord& a, const ItemRecord& b) { return a.id < b.id; });
    // 描述缓存（SQLite，可重建）：填 name / 文本行 / level / bitmap，同时取出它对应的数据指纹
    descFill(loaded, r.descStamp);
    g_records.reserve(loaded.size());
    for (auto& item : loaded) {
        item.returnState = ReturnState::Available;
        g_records.push_back(std::make_shared<const ItemRecord>(std::move(item)));
    }
    r.loaded = g_records.size();
    g_count.store(g_records.size(), std::memory_order_release);
    g_generation.fetch_add(1, std::memory_order_release);
    bumpLocked();
    return r;
}

uint64_t version() { return g_version.load(std::memory_order_acquire); }
uint64_t generation() { return g_generation.load(std::memory_order_acquire); }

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
    normal = 0;
    hardcore = 0;
    for (const auto& r : g_records) {
        if (r->hardcore) ++hardcore;
        else ++normal;
    }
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

std::vector<ItemRecord> all() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<ItemRecord> out;
    out.reserve(g_records.size());
    for (const auto& r : g_records) out.push_back(*r);
    return out;
}

bool add(ItemRecord& r, const std::string& stamp) {
    // 达到库存上限时拒绝继续落盘入库（调用方让物品留在游戏中）
    if (isFull()) return false;
    r.returnState = ReturnState::Available;
    const uint32_t id = storeAppend(r);   // 写块 + 分配 id（r.id 被回填）
    if (id == 0) return false;
    // 描述是派生数据：写失败不回滚本体（刷新缓存可重建），但要让启动时能发现缺口
    descUpsert(r, stamp);
    auto ptr = std::make_shared<const ItemRecord>(r);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_records.empty() || ptr->id > g_records.back()->id) {
            g_records.push_back(std::move(ptr));
        } else {
            auto it = std::lower_bound(g_records.begin(), g_records.end(), ptr->id,
                                       [](const ItemPtr& x, uint32_t key) { return x->id < key; });
            g_records.insert(it, std::move(ptr));
        }
        g_count.store(g_records.size(), std::memory_order_release);
        bumpLocked();
    }
    return true;
}

void addRescued(const std::vector<ItemRecord>& items, const std::string& stamp) {
    if (items.empty()) return;
    for (const auto& r : items) descUpsert(r, stamp);
    std::lock_guard<std::mutex> lock(g_mutex);
    for (ItemRecord r : items) {
        r.returnState = ReturnState::Available;
        auto ptr = std::make_shared<const ItemRecord>(std::move(r));
        if (g_records.empty() || ptr->id > g_records.back()->id) {
            g_records.push_back(std::move(ptr));
        } else {
            auto it = std::lower_bound(g_records.begin(), g_records.end(), ptr->id,
                                       [](const ItemPtr& x, uint32_t key) { return x->id < key; });
            if (it != g_records.end() && (*it)->id == ptr->id)
                *it = std::move(ptr);
            else
                g_records.insert(it, std::move(ptr));
        }
    }
    g_count.store(g_records.size(), std::memory_order_release);
    bumpLocked();
}

void replaceAll(std::vector<ItemRecord> items, std::string& descStampOut) {
    std::sort(items.begin(), items.end(),
              [](const ItemRecord& a, const ItemRecord& b) { return a.id < b.id; });
    descFill(items, descStampOut);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pending.clear();
    g_published.reset();
    g_records.clear();
    g_records.reserve(items.size());
    for (auto& item : items) {
        item.returnState = ReturnState::Available;
        g_records.push_back(std::make_shared<const ItemRecord>(std::move(item)));
    }
    g_count.store(g_records.size(), std::memory_order_release);
    g_generation.fetch_add(1, std::memory_order_release);
    bumpLocked();
}

bool remove(uint32_t id) {
    if (!storeRemove(id)) return false;   // 清块失败时保留内存记录和描述缓存
    descDelete(id);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = findRecordLocked(id);
        if (it != g_records.end()) g_records.erase(it);
        if (!g_pending.empty() && g_pending.front() == id) g_pending.pop_front();
        g_count.store(g_records.size(), std::memory_order_release);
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

bool replaceInMemory(uint32_t id, const ItemRecord& nr) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto it = findRecordLocked(id);
    if (it == g_records.end()) return false;
    const ReturnState state = (*it)->returnState;
    auto updated = std::make_shared<ItemRecord>(nr);
    updated->returnState = state;   // 文本刷新不能覆盖取回状态
    *it = std::move(updated);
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

bool pendingContains(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (uint32_t v : g_pending)
        if (v == id) return true;
    return false;
}

}  // namespace lib
}  // namespace gdia
