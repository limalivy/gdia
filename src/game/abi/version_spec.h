#pragma once
// 游戏接口极简单一事实源（Vault-Only 零偏移版）：
// 本分支移除图鉴、装备过滤、音频暂停及全部游戏内部成员偏移/栈命令尺寸假设，
// 仅保留共享仓库核心与 2 钩子无状态地面拾取所需的公共交换结构边界与能力位。
// 预检不按 PE 文件大小/时间戳强阻断，由导出修饰名 + 主虚表锚点 + GuardedReplica 128B 哨兵联合把关。

#include <cstdint>

namespace gdia::game::abi {

struct GameLayout {
    // ItemEquipment 主虚表初始化求槽扫描上界（GetUIDisplayText 槽位 139，严格小于相邻主表距离 214）
    static constexpr int kItemVtableProbeMax = 200;
};

// 细粒度外部能力位图：启动预检/符号解析按子能力独立计算，未就绪项自动降级而不牵连核心仓库。
enum Capability : uint32_t {
    CapNone            = 0u,
    CapCoreVault       = 1u << 0,  // 核心入库/取回与主循环
    CapDisplayText     = 1u << 1,  // 物品本地化文本（可选降级，ItemEquipment 主表定位）
    CapObjectLifecycle = 1u << 2,  // Engine ObjectManager 托管回收
    CapGroundPickup    = 1u << 3,  // 单人地面拾取直存入库（2 钩子无 pickup.pending）
    CapLootFilter      = 1u << 4,  // 有限功能地面装备过滤（Object::GetObjectId + Item::PassLootFilter）
};

}  // namespace gdia::game::abi
