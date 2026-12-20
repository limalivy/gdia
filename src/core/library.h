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

struct InitResult {
    bool storeOk = false;      // items.gsv 是否可用（失败时本次只能内存运行）
    size_t loaded = 0;         // 载入件数
    std::string descStamp;     // 描述缓存对应的数据指纹（空 = 缓存缺失）
};

// 全库最大装备数上限（普通 + 专家共用主存档 items.gsv）
constexpr size_t kMaxItems = 500000;

// 打开两个 store、载入全部装备、填描述缓存
InitResult init(const std::string& dir);

// ---- 读
uint64_t version();
uint64_t generation();  // 仅初始化、整库替换时变化
// 只包含仍在本地的记录；成功回填并移除的装备不再出现在快照中。
// 快照元素为不可变共享指针，变更时仅替换受影响的条目并浅拷贝指针数组。
std::shared_ptr<const ItemList> snapshot(uint64_t* version);
size_t count();
size_t maxItems();
bool isFull();
// 仅离线单测使用：设置测试上限（传 0 恢复默认 kMaxItems）
void setMaxItemsForTest(size_t limit);
void countByMode(size_t& normal, size_t& hardcore);
bool contains(uint32_t id);
bool read(uint32_t id, ItemRecord& out, bool withLines = true);
std::vector<uint32_t> ids();
std::vector<uint32_t> nonAvailableIds();   // 返回当前 Queued / Returned 的装备 id（通常极少）
std::vector<ItemRecord> all();

// ---- 写（都会 bump 版本，除 replaceInMemory / updateDisplay / clearAllLines）
// add：写 items.gsv + items.desc.db 各一条；磁盘写失败返回 false（调用方让物品留在游戏里）
bool add(ItemRecord& r, const std::string& stamp);
// 将存储层已落盘的抢救装备并入内存库存并补写描述缓存（不再写 items.gsv/wal）
void addRescued(const std::vector<ItemRecord>& items, const std::string& stamp);
// 冲突裁决或历史备份恢复后，整体原子替换内存库存并重填描述骨架
void replaceAll(std::vector<ItemRecord> items, std::string& descStampOut);
bool remove(uint32_t id);
// 游戏 AddItem 成功后确认已交付，禁止重复排队；随后 remove 成功则移除列表条目。
bool markReturned(uint32_t id);
// 刷新缓存时逐件换文本：只改内存，收尾时由调用方统一 bumpVersion()
bool replaceInMemory(uint32_t id, const ItemRecord& nr);
bool updateDisplay(uint32_t id, uint32_t level, std::string name, std::vector<TextLine> lines, std::string bitmapName = {});
// 后台落盘完成后释放常驻内存里的属性行，详情改为按需从 SQLite 读取
void clearAllLines();
void bumpVersion();

// ---- 取回队列（去重，先进先出）
bool enqueueInsert(uint32_t id);
size_t pendingCount();
bool pendingFront(uint32_t& id);
void pendingPop();
// 未交付时取消队首，允许再次取回；已交付的 Returned 保持锁定。
void pendingDrop(uint32_t id);
bool pendingContains(uint32_t id);

}  // namespace lib
}  // namespace gdia
