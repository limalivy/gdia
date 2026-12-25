#pragma once
// 游戏版本单一事实源（Single Source of Truth）：
// 全项目所有模块指纹、结构体尺寸、仅存偏移常量、枚举映射与能力位均集中声明于此。
// 业务编排层（bridge.cpp / filter_runtime.cpp / app/）严禁再出现任何字节偏移或版本号常量；
// tools/check-game-version.ps1 与 tools/verify-game-abi.py 直接解析本文件进行自动化校验。

#include <cstddef>
#include <cstdint>

#include "core/filter_model.h"

namespace gdia::game::abi {

struct KnownModule {
    const char* name;
    unsigned long long size;
    uint32_t stamp;
};

// Steam playtest 与正式服显示版本相同，必须同时匹配测试服的两个模块。
// 已适配版本：1.3.1.2（x64，Steam build 27562863）
inline constexpr KnownModule kKnownModules[] = {
    {"Game.dll", 11393536ULL, 0x6B289AE8u},
    {"Engine.dll", 4486656ULL, 0x6B289A69u},
};

// 全部仍保留的游戏原生内存布局常量（均受 tools/verify-game-abi.py 反汇编校验守卫）。
// 已通过命名函数或离线 ARZ 替代的偏移不再列于此处：
//   - 已移除：InventorySack::GetInventory 红黑树（+0x19/+0x1C/+0x20）
//   - 已移除：Item+0xB88 光柱请求标志写入（避免污染存档/联机复制）
//   - 已移除：ItemEquipment 种族伤害（+0x1388/+0x5B0/RacialBonusRaw）→ 改调 ContributeRacialBonusDamage
//   - 已移除：ItemEquipment 全技能（+0x1468/+0x5C0/+0x38/+0x40）→ 改走 Replica + ARZ 离线读取
//   - 已移除：Actor::Detach 裸虚槽（+0x3A0）→ 改调 Engine.dll 具名导出
//   - 已移除：RenderTexture 256B 内存盲扫 → 改走 ARC（含活跃 Mod 资源包）
struct GameLayout {
    // RTTI 与拾取命令
    static constexpr size_t kRttiParent          = 0x10;
    static constexpr size_t kRemoveCmdSize       = 0x18;

    // 4 组原生属性累加器栈缓冲区尺寸（均经构造函数反汇编核验）
    static constexpr size_t kCharAccSize         = 0x340;
    static constexpr size_t kCombatAccSize       = 0x80;
    static constexpr size_t kSkillAccSize        = 0x60;
    static constexpr size_t kConvAccSize         = 0x18;

    // ItemEquipment 主虚表初始化求槽扫描上界（槽位实际位于 134 / 139，严格小于相邻主表距离 214）
    static constexpr int    kItemVtableProbeMax  = 200;

    // L1 受版本守卫的样式覆写写偏移（仅用于自定义光柱/小地图换色，读旧值已全部改走导出 getter）
    static constexpr size_t kItemClassEffective  = 0x878;
    static constexpr size_t kItemClassBase       = 0x87C;
    static constexpr size_t kItemPrefixClass     = 0x880;
    static constexpr size_t kItemSuffixClass     = 0x884;

    // L1 物品光柱/闪光槽（仅在清理自定义光柱或回退原版时使用，不写 +0xB88 请求位）
    static constexpr size_t kItemBeamStart       = 0xB70;
    static constexpr size_t kItemBeamLoop        = 0xB78;

    // 宠物正例读取偏移（入口已由 HasPetBonus + HasAscendantBonus 双布尔门控，95%+ 装备零解引用）
    static constexpr size_t kItemEquipPetBonuses = 0x13A0;
    static constexpr size_t kItemEquipAscendant  = 0x1568;
    static constexpr size_t kAscendantPetBonus   = 0x5B8;
    static constexpr size_t kPetBonusAttrPak     = 0x28;

    // AttributePak（宠物正例）虚表字节位移
    static constexpr size_t kVtAttrPakChar       = 0x20;
    static constexpr size_t kVtAttrPakOffDmg     = 0x30;
    static constexpr size_t kVtAttrPakOffMod     = 0x38;
    static constexpr size_t kVtAttrPakRetDmg     = 0x40;
    static constexpr size_t kVtAttrPakRetMod     = 0x48;
    static constexpr size_t kVtAttrPakDef        = 0x50;
    static constexpr size_t kVtAttrPakConv       = 0x58;

    // CombatAttribute 防御上限 / 防御时长虚表字节位移
    static constexpr size_t kVtCombatAttrType    = 0x10;
    static constexpr size_t kVtCombatAttrDef     = 0x50;
    static constexpr size_t kVtCombatAttrMinMax  = 0x78;
};

// 游戏版本枚举桥接层（屏蔽未来 Grim Dawn 版本枚举重排，core/ 层保持永久规范 ID 不变）
struct GameEnumBridge {
    int32_t gameClassCommon       = 0;
    int32_t gameClassMagical      = 1;
    int32_t gameClassRare         = 2;
    int32_t gameClassEpic         = 3;
    int32_t gameClassLegendary    = 4;
    int32_t gameClassBroken       = 5;
    int32_t gameClassDoubleRare   = 16;
    int32_t gameClassMiDoubleRare = 17;

    int32_t toCanonicalClass(int32_t raw) const {
        if (raw == gameClassCommon) return filter::canonical_class::kCommon;
        if (raw == gameClassMagical) return filter::canonical_class::kMagical;
        if (raw == gameClassRare) return filter::canonical_class::kRare;
        if (raw == gameClassEpic) return filter::canonical_class::kEpic;
        if (raw == gameClassLegendary) return filter::canonical_class::kLegendary;
        return -1;
    }

    int32_t beamStyleToGameClass(filter::BeamStyle s) const {
        switch (s) {
            case filter::BeamStyle::Epic:         return gameClassEpic;
            case filter::BeamStyle::Legendary:    return gameClassLegendary;
            case filter::BeamStyle::DoubleRare:   return gameClassDoubleRare;
            case filter::BeamStyle::MiDoubleRare: return gameClassMiDoubleRare;
            default: return -1;
        }
    }

    int32_t minimapStyleToGameClass(filter::MinimapStyle s) const {
        switch (s) {
            case filter::MinimapStyle::Epic:         return gameClassEpic;
            case filter::MinimapStyle::Legendary:    return gameClassLegendary;
            case filter::MinimapStyle::DoubleRare:   return gameClassDoubleRare;
            case filter::MinimapStyle::MiDoubleRare: return gameClassMiDoubleRare;
            default: return -1;
        }
    }

    // 当前 1.3.1.2 与规范编号 1:1 映射；未来版本改号时仅更新此桥接表
    int32_t charAttrToGame(uint8_t canonical) const { return static_cast<int32_t>(canonical); }
    int32_t combatAttrToGame(uint8_t canonical) const { return static_cast<int32_t>(canonical); }
    int32_t damageTypeToGame(uint8_t canonical) const { return static_cast<int32_t>(canonical); }
    int32_t skillAttrToGame(uint8_t canonical) const { return static_cast<int32_t>(canonical); }
};

inline const GameEnumBridge& enumBridge() {
    static const GameEnumBridge bridge;
    return bridge;
}

// 细粒度外部能力位图：启动预检/符号解析按子能力独立计算，未就绪项自动降级而不牵连核心仓库。
enum Capability : uint32_t {
    CapNone                 = 0u,
    CapCoreVault            = 1u << 0,  // 核心入库/取回与主循环
    CapDisplayText          = 1u << 1,  // 物品本地化文本（ItemEquipment 主表定位）
    CapBitmapName           = 1u << 2,  // 物品贴图名分派（ItemEquipment 主表定位）
    CapObjectLifecycle      = 1u << 3,  // Engine ObjectManager 托管回收
    CapPauseAudio           = 1u << 4,  // 音频暂停控制
    CapLiveLanguage         = 1u << 5,  // Engine 实时语言快照
    CapGroundPickup         = 1u << 6,  // 单人地面拾取自动入库
    CapFilterL0             = 1u << 7,  // 零写入核心过滤（显示/隐藏/静音/开关光柱与地图）
    CapFilterStatsFunc      = 1u << 8,  // 函数级精准属性（累加器/盾牌/种族聚合/ARZ全技能）
    CapFilterStatsLayout    = 1u << 9,  // 受控布局读取（宠物正例/防御/转换）
    CapFilterVisualOverride = 1u << 10, // L1 版本守卫样式换色（4 品质写 + 2 特效槽清理）
};

}  // namespace gdia::game::abi
