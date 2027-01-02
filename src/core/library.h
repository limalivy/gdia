#pragma once
// 库存：唯一的装备集合 + 数据版本 + 只读快照 + 取回队列。
// 只依赖 core 层与存储端口；不碰游戏 ABI、D3D、ImGui。
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/item.h"

namespace gdia {
namespace lib {

// 全库最大装备数上限（普通 + 专家共用主存档）
constexpr size_t kMaxItems = gdia::kMaxItems;

// ---- 读
uint64_t version();
uint64_t generation();     // 仅初始化、整库替换时变化
uint64_t mutationEpoch();  // 仅装备本体增删或整库替换时递增（不含取回排队等纯内存状态变更）
// 只包含仍在本地的记录；成功回填并移除的装备不再出现在快照中。
// 快照元素为不可变共享指针，变更时仅替换受影响的条目并浅拷贝指针数组。
std::shared_ptr<const ItemList> snapshot(uint64_t* version);
size_t count();
size_t maxItems();
bool isFull();
// 仅离线单测使用：设置测试上限（传 0 恢复默认 kMaxItems）
void setMaxItemsForTest(size_t limit);
void countByMode(size_t& normal, size_t& hardcore);
bool hasItemsInMod(std::string_view mod);
bool contains(uint32_t id);
bool read(uint32_t id, ItemRecord& out, bool withLines = true);
std::vector<uint32_t> ids();
std::vector<uint32_t> nonAvailableIds();   // 返回当前 Queued / Returned 的装备 id（通常极少）
std::vector<uint32_t> queuedIds();         // 仅返回待入仓（Queued）的装备 id

// ---- 写（都会 bump 版本，除 updateDisplay / clearAllLines）
// add：写 items.gsv + items.desc.db 各一条；磁盘写失败返回 false（调用方让物品留在游戏里）
bool add(ItemRecord& r, const std::string& stamp);
// 冲突裁决或历史备份恢复后，整体原子替换内存库存并重填描述骨架
void replaceAll(std::vector<ItemRecord> items, std::string& descStampOut);
bool remove(uint32_t id);
// 游戏 AddItem 成功后确认已交付，禁止重复排队；随后 remove 成功则移除列表条目。
bool markReturned(uint32_t id);
bool updateDisplay(uint32_t id, uint32_t level, std::string name, std::vector<TextLine> lines, std::string bitmapName = {});
// 批量同步刷新后的轻量展示元数据（不含 lines，避免内存常驻属性行与逐件刷新破坏只读快照缓存）
struct DisplayMetaUpdate {
    uint32_t id = 0;
    uint32_t level = 0;
    std::string name;
    std::string bitmapName;
};
size_t applyDisplayMetaBatch(const std::vector<DisplayMetaUpdate>& updates);
// 后台落盘完成后释放常驻内存里的属性行，详情改为按需从 SQLite 读取
void clearAllLines();
void bumpVersion();
// C05：记录增量索引写入失败件数（装备本体已保存，面板据此提示用户刷新缓存重建索引）
size_t descIndexFailedCount();
void clearDescIndexFailed();

// ---- 取回队列（去重，先进先出）
bool enqueueInsert(uint32_t id);
size_t pendingCount();
bool pendingFront(uint32_t& id);
void pendingPop();
// 未交付时取消队首，允许再次取回；已交付的 Returned 保持锁定。
void pendingDrop(uint32_t id);
void cancelAllQueued();
bool pendingContains(uint32_t id);

}  // namespace lib
}  // namespace gdia
