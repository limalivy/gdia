#pragma once
// 有限功能地面装备过滤器（core 纯逻辑层，零平台/UI/游戏头依赖）：
// - OR 放行语义：仅当命中规则时返回 true 强制显示，否则交回游戏自带过滤器判断；
// - 品质范围：特绿（MI，baseRecord 的 itemClassification == "Rare"）、史诗（Epic）、传奇（Legendary）；
// - 特殊词缀：蓝/紫专属词缀（prefixunique/suffixunique）与飞升词缀（ascendant1/2），与「少于 X 件」为或关系；
// - 两级解耦缓存：L1-Meta（按 objectId 存静态属性，不因仓库变更失效）+ L1-Decision（绑定 epoch）+ L2 仓库计数表。

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "core/item.h"

namespace gdia::loot_filter {

constexpr int kMinOwnedThreshold = 1;
constexpr int kMaxOwnedThreshold = 100;
constexpr int kDefaultOwnedThreshold = 5;
constexpr size_t kMaxCachedGroundObjects = 4096;

enum class BaseRarity : uint8_t {
    Other = 0,          // 普通/魔法/破损/圣物/未知等，不参与三档数量统计
    MonsterInfrequent,  // 特绿（baseRecord 本身 itemClassification == "Rare"）
    Epic,               // 史诗（baseRecord 本身 itemClassification == "Epic"）
    Legendary,          // 传奇（baseRecord 本身 itemClassification == "Legendary"）
};

enum class AffixMatchMode : uint8_t {
    BaseOnly = 0,        // 仅底材
    BaseAndAffixes = 1,  // 底材 + 前后缀词缀
};

struct Config {
    bool enabled = false;                                         // 总开关（默认关）
    int maxOwnedToShow = kDefaultOwnedThreshold;                  // 仓库同装备少于 X 件时显示（默认 5）
    bool showMonsterInfrequent = false;                           // 特绿 < X 显示
    bool showEpic = true;                                         // 史诗 < X 显示
    bool showLegendary = true;                                    // 传奇 < X 显示
    AffixMatchMode miAffixMode = AffixMatchMode::BaseAndAffixes;  // 特绿匹配模式（默认底材+词缀）
    bool forceShowUniqueAffix = true;                             // 蓝/紫专属词缀强制显示
    bool forceShowAscendant = true;                               // 飞升词缀强制显示
};

struct FilterEpoch {
    uint64_t libVersion = 0;
    uint64_t configVersion = 0;
    bool hardcore = false;
    std::string mod;

    bool operator==(const FilterEpoch& other) const {
        return libVersion == other.libVersion && configVersion == other.configVersion &&
               hardcore == other.hardcore && mod == other.mod;
    }
    bool operator!=(const FilterEpoch& other) const { return !(*this == other); }
};

// 地面物品的静态不可变元数据（一旦生成在地面上，自身身份与词缀永不变，可跨仓库变更长期复用）
struct GroundItemMeta {
    bool eligible = false;                  // 可入库、非破损且具备被任一规则命中的可能
    BaseRarity rarity = BaseRarity::Other;
    bool hasUniqueAffix = false;            // 含蓝/紫专属词缀（prefixunique/suffixunique）
    bool hasAscendant = false;              // 含 FoA 飞升词缀（ascendant1/ascendant2）
    std::string baseKey;                    // 仅 rarity != Other 时填充（带品级前缀防 Mod 跨品级碰撞）
    std::string miAffixKey;                 // 仅 rarity == MonsterInfrequent 时填充（底材+前缀+后缀）
};

// 配置规范化与有效性判定
Config sanitizeConfig(Config cfg);
bool hasAnyActiveRule(const Config& cfg);
bool needsVaultCounts(const Config& cfg);

// 路径/键规范化与静态分类辅助
std::string normalizeRecord(std::string_view raw);
std::string makeBaseKey(BaseRarity rarity, std::string_view normBase);
std::string makeAffixKey(std::string_view normBase, std::string_view normPrefix, std::string_view normSuffix);
BaseRarity classifyBaseRecord(std::string_view baseClassification);
bool isUniqueAffixRecord(std::string_view normAffix);

// 从地面物品副本 + 离线 DBR 属性构建静态元数据
GroundItemMeta buildGroundItemMeta(const ItemRecord& probe, bool isEquipClass, bool isSoulbound,
                                   std::string_view baseClassification);

// L2：当前 (hardcore, mod) 的仓库计数索引（仅收录 Available 且底材为特绿/史诗/传奇的装备）
class VaultCountIndex {
  public:
    using ClassifyBaseFn = std::function<std::string_view(const std::string&)>;

    void clear();
    bool matches(uint64_t libVersion, bool hardcore, std::string_view mod) const;
    void rebuild(const ItemList& items, uint64_t libVersion, bool hardcore, std::string_view mod,
                 const ClassifyBaseFn& classifyBase);

    uint32_t countFor(const GroundItemMeta& meta, const Config& cfg) const;
    size_t indexedItemCount() const { return indexedItems_; }

  private:
    bool populated_ = false;
    uint64_t libVersion_ = 0;
    bool hardcore_ = false;
    std::string mod_;
    size_t indexedItems_ = 0;
    std::unordered_map<std::string, uint32_t> baseCounts_;
    std::unordered_map<std::string, uint32_t> miAffixCounts_;
};

// 核心 OR 放行判定：返回 true 表示 GDIB 命中规则强制显示；false 表示交给游戏自带过滤器
bool shouldForceShow(const GroundItemMeta& meta, const Config& cfg, const VaultCountIndex& counts);

// L1：地面对象两级缓存（L1-Meta 静态复用 + L1-Decision 绑定 epoch 自动失效）
class GroundFilterCache {
  public:
    void clearAll();
    void clearDecisions();

    bool tryGetDecision(uint32_t objectId, const FilterEpoch& epoch, bool& outShow);
    void putDecision(uint32_t objectId, const FilterEpoch& epoch, bool show);

    const GroundItemMeta* findMeta(uint32_t objectId) const;
    const GroundItemMeta& putMeta(uint32_t objectId, GroundItemMeta meta);

    size_t metaSize() const { return meta_.size(); }
    size_t decisionSize() const { return decisions_.size(); }

  private:
    void syncEpoch(const FilterEpoch& epoch);

    bool hasEpoch_ = false;
    FilterEpoch epoch_;
    std::unordered_map<uint32_t, GroundItemMeta> meta_;
    std::unordered_map<uint32_t, bool> decisions_;
};

}  // namespace gdia::loot_filter
