#pragma once
// 共享仓库页、入库准入、副本读写与本地化展示文本门面（Vault-Only 零内部偏移版）。
// 已移除红黑树裸遍历、RenderTexture 盲扫、RTTI(+0x10) 偏移遍历与 GetBitmapName 虚表探测。

#include <cstddef>
#include <cstdint>
#include <string>

#include "core/item.h"
#include "game/abi/msvc_abi.h"
#include "platform/arz.h"

namespace gdia::game::ports {

size_t transferSackCount(void* engine);
void* intakeSack(void* engine);
void* returnTargetSack(void* engine, size_t* pageOut = nullptr, size_t* pagesOut = nullptr);
void* findReturnPosition(void* engine, void* item, float outRect[4],
                         size_t* pageOut = nullptr, size_t* pagesOut = nullptr);

// 运行期 ItemReplicaInfo / GameTextLineW / 进世界活体自检熔断状态：
// 任意一项检测到结构或接口异常即锁存只读保护并弹出警告。
bool replicaLayoutMismatch();
void resetReplicaLayoutMismatchForTest();
bool displayTextLayoutMismatch();
void resetDisplayTextLayoutMismatchForTest();
// 运行期探测锁存的 GameTextLine 元素步长（未探测前默认 64B，自检自动适应 56/64/72/80... 等尾部扩容版本）
size_t gameTextLineStride();
bool gameTextLineStrideProbed();
void setGameTextLineStrideForTest(size_t stride, bool probed = true);
bool selfTestFailed();
bool abiReadOnlyLock();
const char* abiLockCode();  // 返回首个触发只读保护的唯一问题编号（E105~E110、E115~E132），未触发返回 nullptr
void resetAbiGuardsForTest();

struct SelfTestResult {
    bool ok = false;
    bool skipped = false;
    std::string failReason;
};

// 进世界一次性活体探针：使用已知固定装备（优先原版出生盐袋 + 前缀 + 适用附魔）
// 端到端校验 CreateItem / GetItemReplicaInfo(128B 哨兵) / IsSoulbound / GetUIDisplayText(GameTextLine)，
// 临时探针立刻交还 ObjectManager::DestroyObjectEx 回收，零存档污染；失败自动切只读并警告。
SelfTestResult runStartupSelfTest(void* engine, const arz::SelfTestSamples& samples);
SelfTestResult runStartupSelfTest(void* engine);

// 装备入库准入：基于 ARZ Class 判定为装备/遗物、非堆叠且非灵魂绑定（零内部偏移）
bool canArchiveItem(const void* item);
bool isItemSoulbound(const void* item);

// 严格读取物品副本与等级（哨兵越界或任一字符串布局损坏立即返回 false，杜绝 G07 静默丢词缀）
bool readItemReplica(const void* item, ItemRecord& outRecord);
uint32_t readItemLevel(const void* item);

// 核对 CreateItem 重建出的物品与源记录核心身份字段一致（G07 交付前复核）
bool verifyReconstructedItem(const void* item, const ItemRecord& expected);

enum class DisplayTextStatus {
    Ok,
    Unavailable,
    LayoutMismatch,
};

// 使用初始化阶段在 ItemEquipment 主虚表求得的 GetUIDisplayText 槽位动态分派
DisplayTextStatus fillDisplayText(void* engine, void* item, ItemRecord& record, bool quiet = false,
                                  MsvcGameTextVector* scratchVec = nullptr);

}  // namespace gdia::game::ports
