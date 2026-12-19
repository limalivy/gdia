#pragma once
// 共享仓库页、入库准入、副本读写与本地化展示文本/贴图名门面。
// 已彻底移除红黑树裸遍历（GetInventory）与 RenderTexture 256B COM 盲扫（findSRV）。

#include <cstddef>
#include <cstdint>
#include <string>

#include "core/item.h"
#include "game/abi/msvc_abi.h"

namespace gdia::game::ports {

struct StashSacksView {
    void* const* data = nullptr;
    size_t count = 0;
};

// 单次取值并做边界校验（防止空/乱序/越界向量指针）
StashSacksView transferSacks(void* engine);
size_t transferSackCount(void* engine);
void* intakeSack(void* engine);
void* returnTargetSack(void* engine, size_t* pageOut = nullptr, size_t* pagesOut = nullptr);
void* findReturnPosition(void* engine, void* item, float outRect[4],
                         size_t* pageOut = nullptr, size_t* pagesOut = nullptr);

// 装备入库准入：ItemEquipment 或可装备 ItemArtifact 且非灵魂绑定
bool canArchiveItem(const void* item);

// 严格读取物品副本与等级（任一字符串布局损坏立即返回 false，杜绝 G07 静默丢词缀）
bool readItemReplica(const void* item, ItemRecord& outRecord);
uint32_t readItemLevel(const void* item);

// 核对 CreateItem 重建出的物品与源记录核心身份字段一致（G07 交付前复核）
bool verifyReconstructedItem(const void* item, const ItemRecord& expected);

// 使用初始化阶段在 ItemEquipment 主虚表求得的槽位，对传入活对象自身主虚表动态分派
std::string readBitmapName(void* item);
void fillDisplayText(void* engine, void* item, ItemRecord& record, bool quiet = false,
                     MsvcGameTextVector* scratchVec = nullptr);

}  // namespace gdia::game::ports
