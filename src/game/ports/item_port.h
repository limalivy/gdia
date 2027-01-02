#pragma once

#include <memory>
#include "core/item.h"

namespace gdia::game::ports {

enum class ArchiveRejectReason : uint8_t {
    None = 0,
    MissingApiOrItem,
    AbiReadOnlyLock,
    ArzNotOpen,
    RuntimeSoulbound,
    ReplicaReadFailed,
    Stacked,
    DbrSoulbound,
    NotEquipmentClass,
};

struct ArchiveCheckDetail {
    ArchiveRejectReason reason = ArchiveRejectReason::None;
    std::string recordClass;
};

// 装备入库准入：基于 ARZ Class 判定为装备/遗物、非堆叠且非灵魂绑定（零内部偏移）
bool readArchivableItem(const void* item, ItemRecord& record, ArchiveCheckDetail* detailOut = nullptr);
bool isItemSoulbound(const void* item);
bool displayTextAvailable();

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

// 刷新多件装备时复用原生文本缓冲，布局与释放方式由本模块管理。
class DisplayTextBuffer {
public:
    DisplayTextBuffer();
    ~DisplayTextBuffer();
    void reset();
    bool allocated() const;
private:
    struct Storage;
    std::unique_ptr<Storage> storage_;
    friend DisplayTextStatus fillDisplayText(void*, void*, ItemRecord&, bool, DisplayTextBuffer*);
};

// 使用初始化阶段在 ItemEquipment 主虚表求得的 GetUIDisplayText 槽位动态分派
DisplayTextStatus fillDisplayText(void* engine, void* item, ItemRecord& record, bool quiet = false,
                                  DisplayTextBuffer* scratchVec = nullptr);

}  // namespace gdia::game::ports
