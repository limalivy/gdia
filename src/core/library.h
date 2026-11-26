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

// 打开两个 store、载入全部装备、填描述缓存
InitResult init(const std::string& dir);

// ---- 读
uint64_t version();
std::shared_ptr<const std::vector<ItemRecord>> snapshot(uint64_t* version);
size_t count();
bool read(uint32_t id, ItemRecord& out);
std::vector<uint32_t> ids();
std::vector<ItemRecord> all();

// ---- 写（都会 bump 版本，除 replaceInMemory）
// add：写 items.gsv + items.desc.db 各一条；磁盘写失败返回 false（调用方让物品留在游戏里）
bool add(ItemRecord& r, const std::string& stamp);
bool remove(uint32_t id);
// 刷新缓存时逐件换文本：只改内存，收尾时由调用方统一 bumpVersion()
bool replaceInMemory(uint32_t id, const ItemRecord& nr);
void bumpVersion();

// ---- 取回队列（去重，先进先出）
void enqueueInsert(uint32_t id);
size_t pendingCount();
bool pendingFront(uint32_t& id);
void pendingPop();
void pendingDrop(uint32_t id);
bool pendingContains(uint32_t id);

}  // namespace lib
}  // namespace gdia
