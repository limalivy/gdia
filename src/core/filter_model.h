#pragma once
// 装备过滤核心模型、结构化属性目录、规则求值器与 JSON 序列化。
// 严格遵守 core 层纯洁性：仅依赖标准库与 core 内部头，禁止平台/UI/游戏/SQLite 头文件。

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gdia::filter {

// 比较运算符（用于等级、仓库数量、装备属性值）
enum class CompareOp : uint8_t {
    Gt         = 0,  // >
    Ge         = 1,  // >=
    Lt         = 2,  // <
    Le         = 3,  // <=
    Eq         = 4,  // =
    GtStashMax = 5,  // 大于仓库同装备同属性最大值（仅精准规则数值属性）
    LtStashMin = 6,  // 小于仓库同装备同属性最小值（仅精准规则数值属性）
};

const char* compareOpSymbol(CompareOp op);
const char* compareOpName(CompareOp op);
bool isStashStatCompareOp(CompareOp op);
bool evalCompare(double lhs, CompareOp op, double rhs);

// 过滤结果动作枚举（与游戏原版表现及 gd_super_filter 对齐）
enum class VisibilityAction : uint8_t {
    Vanilla = 0,  // 沿用原版过滤
    Show    = 1,  // 强制显示
    Hide    = 2,  // 强制隐藏（同步关闭光柱、小地图、音效）
};

enum class BeamStyle : uint8_t {
    Keep         = 0,  // 保持原版
    None         = 1,  // 关闭光柱
    Epic         = 2,  // 史诗（蓝）
    Legendary    = 3,  // 传奇（紫）
    DoubleRare   = 4,  // 双绿
    MiDoubleRare = 5,  // 特绿双绿
};

enum class MinimapStyle : uint8_t {
    Keep         = 0,  // 保持原版
    None         = 1,  // 不显示
    Epic         = 2,  // 史诗（蓝星）
    Legendary    = 3,  // 传奇（紫星）
    DoubleRare   = 4,  // 双绿（绿星）
    MiDoubleRare = 5,  // 特绿双绿星
};

enum class SoundStyle : uint8_t {
    Keep = 0,  // 保持原版
    None = 1,  // 静音
};

const char* visibilityLabel(VisibilityAction v);
const char* beamStyleLabel(BeamStyle b);
const char* minimapStyleLabel(MinimapStyle m);
const char* soundStyleLabel(SoundStyle s);

struct FilterAction {
    VisibilityAction visibility = VisibilityAction::Show;
    BeamStyle beam = BeamStyle::Keep;
    MinimapStyle minimap = MinimapStyle::Keep;
    SoundStyle sound = SoundStyle::Keep;
};

// 通用规则品质多选掩码（互斥清晰的掉落分档，避免勾“普通绿装”误伤特绿/双绿）
enum QualityBit : uint32_t {
    QCommon       = 1u << 0,  // 普通（白装）
    QMagical      = 1u << 1,  // 魔法（黄装）
    QRareNormal   = 1u << 2,  // 普通绿装（非特绿且非双绿）
    QMonsterMI    = 1u << 3,  // 特绿（MI，含特绿双绿）
    QDoubleRare   = 1u << 4,  // 双绿（双稀有词缀，含特绿双绿）
    QMiDoubleRare = 1u << 5,  // 特绿双绿（MI + 双稀有词缀）
    QEpic         = 1u << 6,  // 史诗（蓝装）
    QLegendary    = 1u << 7,  // 传奇（紫装）
};

struct QualityOption {
    uint32_t bit;
    const char* label;
    const char* shortLabel;
};
const std::vector<QualityOption>& qualityOptions();

// 规范化装备品质值（屏蔽游戏内部版本号变化）
namespace canonical_class {
constexpr int kCommon    = 0;
constexpr int kMagical   = 1;
constexpr int kRare      = 2;
constexpr int kEpic      = 3;
constexpr int kLegendary = 4;
}  // namespace canonical_class

// 词缀槽位
enum class AffixSlot : uint8_t {
    Any       = 0,  // 任意词缀（前缀 / 后缀 / 飞升）
    Prefix    = 1,  // 前缀
    Suffix    = 2,  // 后缀
    Ascendant = 3,  // 飞升词缀
};
const char* affixSlotLabel(AffixSlot s);

// 结构化属性底层读取方式（与 Game.dll 原生 Accumulator 对齐）
enum class StatBinding : uint8_t {
    Char = 0,       // CharAttributeAccumulator: a=attrType, b=mode(0=Val,1=Mod,2=Mult)
    Combat = 1,     // CombatAttributeAccumulator: a=domain, b=combatType, c=dmgType
    Skill = 2,      // SkillAttributeAccumulator: a=skillAttrType, b=isMod
    Shield = 3,     // WeaponArmor_Shield: a=field(0=chance,1=defense,2=absorb,3=recovery)
    PetChar = 4,    // PetBonus CharAttributeAccumulator
    PetCombat = 5,  // PetBonus CombatAttributeAccumulator
    Conversion = 6, // ConversionAttributeAccumulator: a=scope(0=player,1=pet), b=fromType, c=toType
    RacialDmg = 7,  // ItemEquipment RacialBonus: a=raceId (0=任意最大, 1..12)
    AllSkills = 8,  // ItemEquipment +全技能等级
};

// CombatAttributeAccumulator 查询域（与游戏适配层共享规范编号）
enum class CombatDomain : uint8_t {
    OffenseMin          = 0,
    OffenseMax          = 1,
    OffenseMod          = 2,
    Defense             = 3,
    DefenseMod          = 4,
    RetalMin            = 5,
    RetalMod            = 6,
    DefenseCap          = 7,
    DefenseEffective    = 8,
    OffenseModEffective = 9,
    DefenseCapEffective = 10,
    OffenseDurMod       = 11,
    DefenseDur          = 12,
};

struct StatSpec {
    const char* id;
    const char* label;
    const char* category;
    StatBinding binding;
    uint8_t a;
    uint8_t b;
    uint8_t c;
    const char* dbrKey;      // 主 ARZ 属性字段名（用于联动图鉴属性范围与词缀属性索引）
    const char* altDbrKey;   // 次要 ARZ 字段名（可空，例如 armorProtection / defensiveProtection）
    bool isPercent;
};

const std::vector<StatSpec>& allStats();
const StatSpec* findStat(std::string_view id);
std::vector<const StatSpec*> findStatsByDbrKey(std::string_view dbrKey);
bool statSupportsAffixIndex(const StatSpec& spec);
const std::vector<const char*>& statCategories();

// 两类规则共用词缀和词缀属性条件，整件属性仅用于精准规则。
struct PrecisionCondition {
    enum class Kind : uint8_t {
        ItemStat  = 0,  // 整件装备最终合并属性值（> / >= / < / <= / =）
        Affix     = 1,  // 掉落词缀（前缀 / 后缀 / 飞升，支持全档位或多选档位）
        AffixStat = 2,  // 掉落词缀本身具备某属性（由图鉴词缀索引 O(1) 判定）
    };

    Kind kind = Kind::ItemStat;

    // ItemStat / AffixStat 共用
    std::string statId;
    std::string statLabel;
    CompareOp op = CompareOp::Ge;
    double value = 0.0;

    // Affix / AffixStat 共用
    AffixSlot affixSlot = AffixSlot::Any;

    // Affix 专用
    std::string affixFamily;
    std::string affixName;
    bool allTiers = true;
    std::vector<std::string> affixPaths;  // 规范化 DBR 路径集合
};

// ---- 通用规则（不绑定底材，全部条件为且关系）
struct GeneralRule {
    uint64_t id = 0;
    std::string name;
    bool enabled = true;

    uint32_t qualityMask = 0;  // 0 = 不限；非 0 = 品质命中选中集合中任一档

    bool hasReqLevel = false;
    CompareOp reqLevelOp = CompareOp::Ge;
    int reqLevel = 1;

    bool hasStashCount = false;
    CompareOp stashCountOp = CompareOp::Lt;
    int stashCount = 1;

    int ascendedMode = 0;  // 0 = 不限，1 = 是飞升装备，2 = 不是飞升装备

    int setMode = 0;  // 0 = 不限，1 = 属于套装，2 = 不属于套装
    std::vector<std::string> setPaths;  // 空 = 任意套装；非空 = 命中集合中任一套装 DBR
    std::vector<std::string> setNames;  // 界面展示缓存名（与 setPaths 同步）
    std::vector<PrecisionCondition> conditions;  // 仅 Affix / AffixStat
    FilterAction action;
};

// ---- 精准规则（绑定单个目标装备，支持单档位 / 全部同名档位 / 自定义多选档位）
struct PrecisionRule {
    uint64_t id = 0;
    std::string name;
    bool enabled = true;

    std::string baseFamily;
    std::string baseName;
    std::string primaryBaseRecord;        // 主绑定档位 DBR
    bool allTiers = false;                // true = 全部同名档位；false = 按 targetBaseRecords 匹配
    std::vector<std::string> targetBaseRecords;  // 实际生效的规范化底材 DBR 集合

    std::vector<PrecisionCondition> conditions;
    FilterAction action;
};

// ---- 一套过滤方案（精准规则与通用规则均按列表从上到下的手动顺序执行）
struct FilterProfile {
    std::string id;
    std::string name;
    VisibilityAction fallback = VisibilityAction::Vanilla;
    std::vector<PrecisionRule> precisionRules;
    std::vector<GeneralRule> generalRules;
};

// ---- 全局过滤配置（支持多方案切换与总开关）
struct FilterConfig {
    bool enabled = false;
    std::string activeProfileId;
    std::vector<FilterProfile> profiles;
    uint64_t nextRuleId = 1;

    FilterProfile* activeProfile();
    const FilterProfile* activeProfile() const;
    void ensureValid();
};

// ---- 词缀属性索引（由 codex.db 加载，供 AffixStat 在游戏线程 O(1) 判定）
struct AffixStatIndex {
    // canonical affix DBR path -> 该词缀拥有的规范 statId 集合
    std::unordered_map<std::string, std::unordered_set<std::string>> affixToStats;
    // canonical entry DBR path -> 当前图鉴内部家族键（完全通过纯英文 DBR 路径反查，不依赖 JSON 中的本地化字符串）
    std::unordered_map<std::string, std::string> pathToFamily;
    // base/affix family -> 所有同家族规范 DBR 路径集合（用于 allTiers 动态展开）
    std::unordered_map<std::string, std::vector<std::string>> familyToPaths;

    bool hasStat(std::string_view affixPath, std::string_view statId) const;
    const std::vector<std::string>* siblingPathsByRecord(std::string_view canonicalRecord,
                                                         std::string_view legacyFamily = {}) const;
};

// ---- 编译后的只读运行时方案快照（供游戏主线程极速 O(1) 路由）
struct CompiledProfile {
    bool enabled = false;
    VisibilityAction fallback = VisibilityAction::Vanilla;
    // 保留所有启用规则的拥有副本，指针稳定
    std::vector<PrecisionRule> precisionStorage;
    std::vector<GeneralRule> generalStorage;
    // canonical baseRecord -> 按用户手动顺序排列的启用精准规则
    std::unordered_map<std::string, std::vector<const PrecisionRule*>> byBaseRecord;
    // 需要仓库同底材极值比较的 (canonicalBase -> 去重后的 StatSpec 列表)，供游戏线程帧初分片预计算
    std::unordered_map<std::string, std::vector<const StatSpec*>> stashBoundSpecsByBase;
};

CompiledProfile compileActiveProfile(const FilterConfig& config, const AffixStatIndex* index = nullptr);

// 仓库同底材极值查询状态（严格区分「空仓」「就绪」「预计算中」「不可用」，禁止将失败误判为空仓）
enum class StashStatStatus : uint8_t {
    Empty       = 0,  // 当前模式仓库确实无该底材装备
    Ready       = 1,  // 已完成统计，minVal/maxVal/count 有效
    Pending     = 2,  // 正在帧初分片物化，稍后自动重评
    Unavailable = 3,  // 引擎接口缺失或物化全部失败
};

// 当前模式仓库中同底材装备某数值属性的统计边界（普通/专家严格隔离）
struct StashStatBounds {
    int count = 0;      // 仓库中同底材有效装备件数
    float minVal = 0.0f;
    float maxVal = 0.0f;
    StashStatStatus status = StashStatStatus::Empty;
};

// ---- 装备只读抽象视图（游戏线程由 GameItemInspector 实现，离线测试由 Mock 实现）
class IItemView {
public:
    virtual ~IItemView() = default;

    virtual int effectiveClass() = 0;   // canonical_class::kCommon..kLegendary
    virtual int baseClass() = 0;        // 仅基底品质（== kRare 为特绿 MI）
    virtual int prefixClass() = 0;      // 前缀品质（== kRare 为稀有前缀）
    virtual int suffixClass() = 0;      // 后缀品质（== kRare 为稀有后缀）
    virtual int reqLevel() = 0;         // 穿戴需求等级
    virtual bool isAscended() = 0;      // 是否含飞升词缀

    virtual std::string_view baseRecord() = 0;
    virtual std::string_view prefixRecord() = 0;
    virtual std::string_view suffixRecord() = 0;
    virtual std::string_view ascendant1() = 0;
    virtual std::string_view ascendant2() = 0;
    virtual std::string_view setRecord() = 0;

    // 当前模式（普通/专家独立）GDIB 仓库中同底材（baseRecord）数量
    virtual int stashCountSameBase() = 0;

    // 惰性读取整件装备最终合并后的结构化属性值
    virtual float readStat(const StatSpec& spec) = 0;

    // P2-02：可区分“接口缺失/不可读（返回 false）”与“真实零值（返回 true, out=0）”的属性读取接口
    virtual bool tryReadStat(const StatSpec& spec, float& out) {
        out = readStat(spec);
        return true;
    }

    // 惰性读取当前模式仓库中同底材（baseRecord）全部装备在该属性上的最小/最大值（普通/专家严格隔离）
    virtual StashStatBounds stashStatBounds(const StatSpec& spec) {
        (void)spec;
        return {};
    }
};

struct FilterDecision {
    bool matched = false;
    bool fromPrecision = false;
    bool deferred = false;    // 命中尚未完成分片预计算的仓库极值条件，运行时勿永久钉死缓存
    bool unresolved = false;  // 命中属性/仓库样本不可用（Unavailable），兜底绝不得误隐藏
    uint64_t matchedRuleId = 0;
    FilterAction action;
};

// 规范化 DBR 记录路径（小写 + '/'，不依赖平台头）
std::string canonicalPath(std::string_view raw);

// 核心求值入口：精准规则优先（手动顺序）→ 通用规则（手动顺序）→ 方案兜底；规则间或，规则内且并短路
FilterDecision evaluate(const CompiledProfile& profile, IItemView& item, const AffixStatIndex* index = nullptr);

// 中文自然语言摘要（用于规则列表展示）
std::string summarizeAction(const FilterAction& action);
std::string summarizeGeneralRule(const GeneralRule& rule);
std::string summarizePrecisionRule(const PrecisionRule& rule);
std::string summarizePrecisionCondition(const PrecisionCondition& cond);

// JSON 持久化序列化与反序列化（纯 C++17，跨平台可单测）
std::string serializeConfigJson(const FilterConfig& config);
bool parseConfigJson(std::string_view json, FilterConfig& outConfig, bool* unsupportedVersion = nullptr);

}  // namespace gdia::filter
