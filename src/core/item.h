#pragma once
// 领域数据：一件装备的“身份”（还原所需）+“描述”（可重建的文本）。
// core 层只放纯数据/纯函数：这里**禁止** include windows.h / d3d11.h / imgui.h，
// 也不允许出现任何游戏 ABI 类型（build.ps1 会做 include 检查）。
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace gdia {

// ItemReplicaInfo 的字段（按 iagd 的 GrimTypes.h 对齐 GD 1.3.0.8，sizeof == 0x190）
struct TextLine {
    uint32_t cls = 0;   // GAME::GameTextClass
    std::string text;   // UTF-8
};

// 取回流程的内部状态，不写入装备本体或描述缓存；Queued / Returned 在界面上统一显示已取回。
enum class ReturnState { Available, Queued, Returned };

struct ItemRecord {
    uint32_t id = 0;      // 本地库 id
    uint32_t itemId = 0;  // 游戏内 replica.id
    uint64_t timeMs = 0;
    uint32_t level = 0;
    std::string name;     // 显示名（优先用游戏给的名称行）
    std::string bitmapName;   // 游戏给的贴图名（GetBitmapName），用于从 Items.arc 取图标
    std::vector<TextLine> lines;   // 游戏 GetUIDisplayText 生成的本地化文本（含名称/属性/词缀）
    ReturnState returnState = ReturnState::Available;

    std::string baseRecord, prefixRecord, suffixRecord, modifierRecord, materiaRecord, relicBonus,
        enchantmentRecord, transmuteRecord, ascendant1, ascendant2;
    std::string mod;      // 当前 mod 名（空 = 原版）
    std::string cloudId;  // 预留：云同步 id

    uint32_t materiaCombines = 0, prefixRarity = 0;   // iagd 字段，本版本恒 0
    uint32_t rawFlags = 0;                            // 持久化 32 位标志（bit0=hardcore，其余位透传保真）
    uint32_t reserved0 = 0, reserved1 = 0;            // 持久化保留字段（透传保真）
    std::vector<uint8_t> unknownExt;                  // 未知扩展 TLV 原始字节（透传保真）
    bool hardcore = false;                            // 专家模式（HC），捕获时按当前角色写

    uint32_t seed = 0, relicSeed = 0, enchantmentLevel = 0, enchantmentSeed = 0, var1 = 0;
    uint32_t stackSize = 0, seedRerolls = 0, affixRerolls = 0;
};

// 全库最大装备数上限（普通 + 专家共用主存档）
inline constexpr size_t kMaxItems = 500000;

// 不可变装备句柄与快照列表：UI 快照只拷贝指针数组，避免 50 万件整库深拷贝。
using ItemPtr = std::shared_ptr<const ItemRecord>;
using ItemList = std::vector<ItemPtr>;

// 规范化 Mod 身份名（单一事实源）：
// 1. 剥离首尾斜杠及可选的 "mods/" 前缀；
// 2. 官方 DLC「生存模式 / 试炼场（Crucible）」在游戏内返回 "survivalmode"，
//    与主线原版共享角色与共享仓库，统一归一化为空串 ""（原版）；
// 3. 其余第三方 Mod 名原样保留。
inline std::string normalizeModName(std::string_view raw) {
    auto trimSlashes = [](std::string_view& s) {
        while (!s.empty() && (s.front() == '/' || s.front() == '\\')) s.remove_prefix(1);
        while (!s.empty() && (s.back() == '/' || s.back() == '\\')) s.remove_suffix(1);
    };
    trimSlashes(raw);
    while (raw.size() >= 5 &&
           (raw[0] == 'm' || raw[0] == 'M') && (raw[1] == 'o' || raw[1] == 'O') &&
           (raw[2] == 'd' || raw[2] == 'D') && (raw[3] == 's' || raw[3] == 'S') &&
           (raw[4] == '/' || raw[4] == '\\')) {
        raw.remove_prefix(5);
        trimSlashes(raw);
    }
    constexpr std::string_view kCrucible = "survivalmode";
    if (raw.size() == kCrucible.size()) {
        bool isCrucible = true;
        for (size_t i = 0; i < kCrucible.size(); ++i) {
            const char c = (raw[i] >= 'A' && raw[i] <= 'Z')
                               ? static_cast<char>(raw[i] - 'A' + 'a')
                               : raw[i];
            if (c != kCrucible[i]) {
                isCrucible = false;
                break;
            }
        }
        if (isCrucible) return {};
    }
    return std::string(raw);
}

inline bool sameModName(std::string_view a, std::string_view b) {
    return normalizeModName(a) == normalizeModName(b);
}

}  // namespace gdia
