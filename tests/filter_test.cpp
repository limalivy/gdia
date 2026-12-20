// 装备过滤核心引擎、多方案持久化、普通/专家隔离与图鉴联动离线测试。
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "core/codex_model.h"
#include "core/filter_model.h"
#include "core/library.h"
#include "core/store_port.h"
#include "game/abi/version_spec.h"
#include "game/api.h"
#include "game/filter_runtime.h"
#include "game/ports/loot_visual_port.h"
#include "game/ports/object_lifecycle.h"
#include "game/replica.h"
#include "game/symbols.h"
#include "gdia.h"
#include "platform/arz.h"
#include "platform/codex_store.h"
#include "platform/filter_service.h"
#include "platform/log.h"
#include "platform/panel_prefs.h"

namespace gdia {
void logf(const char*, ...) {}

// 为 core/library.cpp 提供轻量内存存储桩，验证普通/专家仓库库存严格隔离
namespace {
uint32_t g_stubNextId = 1;
}
bool storeInit(const std::string&) { return true; }
int storeLoadAll(std::vector<ItemRecord>& out) { out.clear(); return 0; }
uint32_t storeAppend(ItemRecord& r) { r.id = g_stubNextId++; return r.id; }
bool storeRemove(uint32_t) { return true; }
const std::string& storePath() { static const std::string p = "mem"; return p; }
void descSetTypeResolver(DescTypeResolver) {}
bool descFill(std::vector<ItemRecord>&, std::string&) { return true; }
bool descRebuild(const ItemList&, const std::string&) { return true; }
bool descRebuildStartAsync(std::shared_ptr<const ItemList>, const std::string&) { return true; }
bool descRebuildPoll(bool& running, bool& ok, double*) { running = false; ok = true; return true; }
bool descUpsert(const ItemRecord&, const std::string&) { return true; }
bool descDelete(uint32_t) { return true; }
bool descListTypes(bool, std::vector<std::string>&, size_t*) { return true; }
bool descQueryIds(const DescQueryParams&, DescQueryIdsResult&) { return true; }
bool descFetchRows(const std::vector<uint32_t>&, std::vector<DescQueryRow>&) { return true; }
bool descLoadLines(uint32_t, std::vector<TextLine>&) { return true; }
void descInterruptQuery() {}
void descCloseQueryConn() {}
const std::string& descPath() { static const std::string p = "mem"; return p; }

// 为 filter_runtime.cpp 提供最小全局变量与游戏判定桩
void* g_engine = nullptr;
volatile long g_worldAlive = 1;
volatile long g_hardcore = 0;
volatile long g_updateTid = 0;

namespace game {
namespace {
uint32_t g_testDisabledCaps = 0;
bool g_stubIsShield = false;
}  // namespace

ItemTypeInfo classifyItem(const void* item) {
    if (!item) return {};
    return {true, true, false, g_stubIsShield};
}
bool isItemEquipment(const void* item) { return item != nullptr; }
bool isWeaponShield(const void* item) { return item != nullptr && g_stubIsShield; }
bool hasCapability(uint32_t capMask) {
    const uint32_t allCaps = 0xFFFFFFFFu & ~g_testDisabledCaps;
    return (allCaps & capMask) == capMask;
}
void setDisabledCapabilitiesForTest(uint32_t mask) { g_testDisabledCaps = mask; }
bool isSinglePlayer() { return true; }
bool groundPickupSymbolsReady() { return false; }
void removeCharacterItem(uint32_t, uint32_t) {}
}  // namespace game
}  // namespace gdia

namespace {

using namespace gdia::filter;

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char* expr, int line) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("FAIL  行 %d：%s\n", line, expr);
    }
}

#define CHECK(cond) check((cond), #cond, __LINE__)

struct MockItem final : public IItemView {
    int eff = canonical_class::kRare;
    int baseCls = canonical_class::kRare;
    int preCls = canonical_class::kMagical;
    int sufCls = canonical_class::kMagical;
    int reqLv = 94;
    bool asc = false;
    std::string base = "records/items/gearlegs/b101e_legs.dbr";
    std::string pre;
    std::string suf;
    std::string asc1;
    std::string asc2;
    std::string setRec;
    int stashQty = 0;
    std::unordered_map<std::string, float> stats;
    std::unordered_map<std::string, bool> statUnavailable;
    std::unordered_map<std::string, StashStatBounds> stashBounds;
    int statReadCalls = 0;

    int effectiveClass() override { return eff; }
    int baseClass() override { return baseCls; }
    int prefixClass() override { return preCls; }
    int suffixClass() override { return sufCls; }
    int reqLevel() override { return reqLv; }
    bool isAscended() override { return asc; }
    std::string_view baseRecord() override { return base; }
    std::string_view prefixRecord() override { return pre; }
    std::string_view suffixRecord() override { return suf; }
    std::string_view ascendant1() override { return asc1; }
    std::string_view ascendant2() override { return asc2; }
    std::string_view setRecord() override { return setRec; }
    int stashCountSameBase() override { return stashQty; }
    float readStat(const StatSpec& spec) override {
        ++statReadCalls;
        auto it = stats.find(spec.id);
        return it == stats.end() ? 0.0f : it->second;
    }
    bool tryReadStat(const StatSpec& spec, float& out) override {
        ++statReadCalls;
        if (statUnavailable.count(spec.id)) {
            out = 0.0f;
            return false;
        }
        auto it = stats.find(spec.id);
        out = (it == stats.end()) ? 0.0f : it->second;
        return true;
    }
    StashStatBounds stashStatBounds(const StatSpec& spec) override {
        auto it = stashBounds.find(spec.id);
        return it == stashBounds.end() ? StashStatBounds{} : it->second;
    }
};

// 1) 通用规则基础条件 + 品质互斥清晰性 + 手动顺序优先级 + 启用/停用 + 兜底
void testGeneralRulesAndOrdering() {
    FilterConfig cfg;
    cfg.enabled = true;
    cfg.ensureValid();
    auto* prof = cfg.activeProfile();
    prof->fallback = VisibilityAction::Vanilla;

    // 规则 #1：特绿双绿 -> 显示 + 特绿双绿光柱 + 特绿双绿星
    GeneralRule r1;
    r1.id = 101;
    r1.qualityMask = QMiDoubleRare;
    r1.action = {VisibilityAction::Show, BeamStyle::MiDoubleRare, MinimapStyle::MiDoubleRare, SoundStyle::Keep};

    // 规则 #2：传奇 且 仓库数 < 2 且 需求等级 >= 94 -> 显示 + 传奇光柱
    GeneralRule r2;
    r2.id = 102;
    r2.qualityMask = QLegendary;
    r2.hasStashCount = true;
    r2.stashCountOp = CompareOp::Lt;
    r2.stashCount = 2;
    r2.hasReqLevel = true;
    r2.reqLevelOp = CompareOp::Ge;
    r2.reqLevel = 94;
    r2.action = {VisibilityAction::Show, BeamStyle::Legendary, MinimapStyle::Legendary, SoundStyle::Keep};

    // 规则 #3：属于指定套装 或 飞升装备演示（先测属于指定套装）
    GeneralRule r3;
    r3.id = 103;
    r3.setMode = 1;
    r3.setPaths = {"records/items/lootsets/set_d001.dbr"};
    r3.action = {VisibilityAction::Show, BeamStyle::Epic, MinimapStyle::Epic, SoundStyle::Keep};

    // 规则 #4：飞升装备 -> 显示 + 双绿光柱
    GeneralRule r4;
    r4.id = 104;
    r4.ascendedMode = 1;
    r4.action = {VisibilityAction::Show, BeamStyle::DoubleRare, MinimapStyle::DoubleRare, SoundStyle::Keep};

    // 规则 #5：白/黄/普通绿装 -> 隐藏（静音）
    GeneralRule r5;
    r5.id = 105;
    r5.qualityMask = QCommon | QMagical | QRareNormal;
    r5.action = {VisibilityAction::Hide, BeamStyle::None, MinimapStyle::None, SoundStyle::None};

    prof->generalRules = {r1, r2, r3, r4, r5};
    auto cp = compileActiveProfile(cfg);

    // 1.1 普通绿装命中 r5 隐藏
    MockItem greenTrash;
    greenTrash.eff = canonical_class::kRare;
    greenTrash.baseCls = canonical_class::kMagical;
    greenTrash.preCls = canonical_class::kRare;
    greenTrash.sufCls = canonical_class::kMagical;
    auto dec = evaluate(cp, greenTrash);
    CHECK(dec.matched && !dec.fromPrecision && dec.matchedRuleId == 105);
    CHECK(dec.action.visibility == VisibilityAction::Hide);

    // 1.2 特绿（非双绿）绝不会被 r5（普通绿装）误隐藏 → 走兜底 Vanilla
    MockItem miSingle;
    miSingle.eff = canonical_class::kRare;
    miSingle.baseCls = canonical_class::kRare;
    miSingle.preCls = canonical_class::kRare;
    miSingle.sufCls = canonical_class::kMagical;
    dec = evaluate(cp, miSingle);
    CHECK(!dec.matched && dec.action.visibility == VisibilityAction::Vanilla);

    // 1.3 特绿双绿命中 r1
    MockItem miDr = miSingle;
    miDr.sufCls = canonical_class::kRare;
    dec = evaluate(cp, miDr);
    CHECK(dec.matched && dec.matchedRuleId == 101 && dec.action.beam == BeamStyle::MiDoubleRare);

    // 1.4 传奇且仓库=1、Lv94 命中 r2；仓库=2 时不命中 r2，落入兜底
    MockItem leg;
    leg.eff = canonical_class::kLegendary;
    leg.baseCls = canonical_class::kLegendary;
    leg.reqLv = 94;
    leg.stashQty = 1;
    dec = evaluate(cp, leg);
    CHECK(dec.matched && dec.matchedRuleId == 102 && dec.action.beam == BeamStyle::Legendary);
    leg.stashQty = 2;
    dec = evaluate(cp, leg);
    CHECK(!dec.matched);

    // 1.5 指定套装命中 r3；其他套装不命中 r3
    MockItem setItem;
    setItem.eff = canonical_class::kEpic;
    setItem.baseCls = canonical_class::kEpic;
    setItem.setRec = "records/items/lootsets/set_d001.dbr";
    dec = evaluate(cp, setItem);
    CHECK(dec.matched && dec.matchedRuleId == 103);
    setItem.setRec = "records/items/lootsets/set_other.dbr";
    dec = evaluate(cp, setItem);
    CHECK(!dec.matched);

    // 1.6 飞升装备命中 r4
    MockItem ascItem;
    ascItem.eff = canonical_class::kEpic;
    ascItem.baseCls = canonical_class::kEpic;
    ascItem.asc = true;
    dec = evaluate(cp, ascItem);
    CHECK(dec.matched && dec.matchedRuleId == 104);

    // 1.7 手动调序 + 单条停用测试
    prof->generalRules[0].enabled = false;  // 停用 r1
    GeneralRule rMiHide;
    rMiHide.id = 106;
    rMiHide.qualityMask = QMonsterMI;
    rMiHide.action.visibility = VisibilityAction::Hide;
    prof->generalRules.insert(prof->generalRules.begin(), rMiHide);  // 手动放到最前
    cp = compileActiveProfile(cfg);
    dec = evaluate(cp, miDr);
    CHECK(dec.matched && dec.matchedRuleId == 106 && dec.action.visibility == VisibilityAction::Hide);

    // 1.8 全局兜底切为 Hide，未命中项返回 Hide；总开关关闭时一律返回 Vanilla
    prof->fallback = VisibilityAction::Hide;
    cp = compileActiveProfile(cfg);
    dec = evaluate(cp, leg);  // stashQty=2 未命中任何规则
    CHECK(!dec.matched && dec.action.visibility == VisibilityAction::Hide);

    cfg.enabled = false;
    cp = compileActiveProfile(cfg);
    dec = evaluate(cp, miDr);
    CHECK(!dec.matched && dec.action.visibility == VisibilityAction::Vanilla);
}

// 同一组词缀条件，通用规则跨底材生效，精准规则仍优先。
void testGeneralAffixes() {
    FilterConfig cfg;
    cfg.enabled = true;
    cfg.ensureValid();
    auto& profile = *cfg.activeProfile();
    profile.fallback = VisibilityAction::Hide;

    AffixStatIndex index;
    index.pathToFamily["test/pre1.dbr"] = "new_family";
    index.familyToPaths["new_family"] = {"test/pre1.dbr", "test/pre2.dbr"};
    index.affixToStats["test/post.dbr"] = {"da"};
    index.affixToStats["test/asc.dbr"] = {"oa"};

    PrecisionCondition pre;
    pre.kind = PrecisionCondition::Kind::Affix;
    pre.affixSlot = AffixSlot::Prefix;
    pre.affixPaths = {"TEST\\PRE1.DBR"};
    pre.affixName = "测试前缀";
    PrecisionCondition post;
    post.kind = PrecisionCondition::Kind::AffixStat;
    post.affixSlot = AffixSlot::Suffix;
    post.statId = "da";

    GeneralRule rule;
    rule.id = 41;
    rule.qualityMask = QMonsterMI;
    rule.hasReqLevel = true;
    rule.reqLevel = 90;
    rule.conditions = {post, pre};
    rule.action.visibility = VisibilityAction::Show;
    profile.generalRules.push_back(rule);
    MockItem item;
    item.pre = "test/pre2.dbr";
    item.suf = "test/post.dbr";
    PrecisionRule precise;
    precise.id = 42;
    precise.primaryBaseRecord = item.base;
    precise.conditions = rule.conditions;
    precise.action.visibility = VisibilityAction::Hide;
    profile.precisionRules.push_back(precise);

    FilterConfig loaded;
    CHECK(parseConfigJson(serializeConfigJson(cfg), loaded));
    auto& general = loaded.activeProfile()->generalRules.front();
    CHECK(general.conditions.size() == 2 && general.conditions[1].affixPaths == std::vector<std::string>{"test/pre1.dbr"});
    const auto summary = summarizeGeneralRule(general);
    CHECK(summary.find("测试前缀") != std::string::npos && summary.find("含[") != std::string::npos);
    auto compiled = compileActiveProfile(loaded, &index);
    auto decision = evaluate(compiled, item, &index);
    CHECK(decision.fromPrecision && decision.matchedRuleId == 42 && decision.action.visibility == VisibilityAction::Hide);
    item.base = "test/other.dbr";
    decision = evaluate(compiled, item, &index);
    CHECK(!decision.fromPrecision && decision.matchedRuleId == 41 && decision.action.visibility == VisibilityAction::Show);
    item.reqLv = 50;
    CHECK(!evaluate(compiled, item, &index).matched);
    item.reqLv = 94;
    item.baseCls = canonical_class::kCommon;
    CHECK(!evaluate(compiled, item, &index).matched);
    item.baseCls = canonical_class::kRare;

    // 先按指定词缀短路。仅当确实需要读取未知词缀属性时，才保护后续隐藏动作。
    item.pre.clear();
    CHECK(!evaluate(compiled, item).unresolved);
    item.pre = "test/pre2.dbr";
    decision = evaluate(compiled, item);
    CHECK(!decision.matched && decision.unresolved && decision.action.visibility == VisibilityAction::Vanilla);
    GeneralRule hide;
    hide.id = 43;
    hide.action.visibility = VisibilityAction::Hide;
    profile.generalRules.push_back(hide);
    auto ordered = compileActiveProfile(cfg, &index);
    item.suf = "test/unknown.dbr";
    decision = evaluate(ordered, item, &index);
    CHECK(!decision.matched && decision.unresolved && decision.action.visibility == VisibilityAction::Vanilla);
    item.suf = "test/asc.dbr";
    CHECK(evaluate(ordered, item, &index).matchedRuleId == 43);
    item.suf = "test/post.dbr";

    // 自选多档只匹配选中路径，飞升两个槽位和任意槽位均能按路径及属性匹配。
    auto& path = general.conditions[1];
    path.allTiers = false;
    path.affixPaths.push_back("test/pre3.dbr");
    CHECK(parseConfigJson(serializeConfigJson(loaded), cfg));
    auto custom = compileActiveProfile(cfg, &index);
    CHECK(!evaluate(custom, item, &index).matched);
    item.pre = "test/pre3.dbr";
    CHECK(evaluate(custom, item, &index).matchedRuleId == 41);
    path.affixPaths = {"test/asc.dbr"};
    general.conditions[0].statId = "oa";
    for (auto slot : {AffixSlot::Ascendant, AffixSlot::Any}) {
        path.affixSlot = general.conditions[0].affixSlot = slot;
        auto asc = compileActiveProfile(loaded, &index);
        item.asc2 = "test/asc.dbr";
        CHECK(evaluate(asc, item, &index).matchedRuleId == 41);
        item.asc1.swap(item.asc2);
        CHECK(evaluate(asc, item, &index).matchedRuleId == 41);
        item.asc1.clear();
        CHECK(!evaluate(asc, item, &index).matched);
    }
    CHECK(item.statReadCalls == 0);
    path.affixPaths.clear();
    item.pre = "test/asc.dbr";
    CHECK(!evaluate(compileActiveProfile(loaded, &index), item, &index).matched);
    CHECK(!parseConfigJson(R"({"profiles":[{"generalRules":[{"conditions":{}}]}]})", cfg));
    CHECK(!parseConfigJson(R"({"profiles":[{"generalRules":[{"conditions":[{"kind":"item_stat"}]}]}]})", cfg));
}

// 2) 精准规则优先于通用规则 + 同装备多条精准规则 + 多档位 + A方案语义 + 短路验证
void testPrecisionRulesAndShortCircuit() {
    AffixStatIndex idx;
    idx.familyToPaths["fam_aleks_legs"] = {
        "records/items/gearlegs/b101c_legs.dbr",
        "records/items/gearlegs/b101d_legs.dbr",
        "records/items/gearlegs/b101e_legs.dbr",
    };
    idx.familyToPaths["fam_pre_aggressive"] = {
        "records/items/lootaffixes/prefix/p01_t1.dbr",
        "records/items/lootaffixes/prefix/p01_t2.dbr",
    };
    idx.affixToStats["records/items/lootaffixes/prefix/p01_t2.dbr"].insert("oa");
    idx.affixToStats["records/items/lootaffixes/suffix/s01_ready.dbr"].insert("da");

    FilterConfig cfg;
    cfg.enabled = true;
    cfg.ensureValid();
    auto* prof = cfg.activeProfile();

    // 精准规则 #1（优先）：仅 Lv84 + Lv94 两档，前缀为 p01 任意档位 且 后缀含 DA 且 整件 OA >= 90 -> 传奇光柱
    PrecisionRule p1;
    p1.id = 201;
    p1.baseFamily = "fam_aleks_legs";
    p1.primaryBaseRecord = "records/items/gearlegs/b101e_legs.dbr";
    p1.allTiers = false;
    p1.targetBaseRecords = {
        "records/items/gearlegs/b101d_legs.dbr",
        "records/items/gearlegs/b101e_legs.dbr",
    };
    {
        PrecisionCondition c1;
        c1.kind = PrecisionCondition::Kind::Affix;
        c1.affixSlot = AffixSlot::Prefix;
        c1.affixFamily = "fam_pre_aggressive";
        c1.allTiers = true;
        p1.conditions.push_back(c1);

        PrecisionCondition c2;
        c2.kind = PrecisionCondition::Kind::AffixStat;
        c2.affixSlot = AffixSlot::Suffix;
        c2.statId = "da";
        p1.conditions.push_back(c2);

        PrecisionCondition c3;
        c3.kind = PrecisionCondition::Kind::ItemStat;
        c3.statId = "oa";
        c3.op = CompareOp::Ge;
        c3.value = 90.0;
        p1.conditions.push_back(c3);
    }
    p1.action = {VisibilityAction::Show, BeamStyle::Legendary, MinimapStyle::Legendary, SoundStyle::Keep};

    // 精准规则 #2（同装备第二条，全部同名档位）：任意掉落 -> 隐藏
    PrecisionRule p2;
    p2.id = 202;
    p2.baseFamily = "fam_aleks_legs";
    p2.primaryBaseRecord = "records/items/gearlegs/b101e_legs.dbr";
    p2.allTiers = true;
    p2.action = {VisibilityAction::Hide, BeamStyle::None, MinimapStyle::None, SoundStyle::None};

    // 通用规则：所有特绿显示（用于验证精准规则优先于通用规则）
    GeneralRule g1;
    g1.id = 301;
    g1.qualityMask = QMonsterMI;
    g1.action = {VisibilityAction::Show, BeamStyle::Epic, MinimapStyle::Epic, SoundStyle::Keep};

    prof->precisionRules = {p1, p2};
    prof->generalRules = {g1};
    auto cp = compileActiveProfile(cfg, &idx);

    // 2.1 Lv94 满足 p1 全部条件 -> 立即命中 p1 并中断（不跑 p2 和 g1）
    MockItem item;
    item.base = "records/items/gearlegs/b101e_legs.dbr";
    item.pre = "records/items/lootaffixes/prefix/p01_t2.dbr";
    item.suf = "records/items/lootaffixes/suffix/s01_ready.dbr";
    item.stats["oa"] = 95.0f;
    auto dec = evaluate(cp, item, &idx);
    CHECK(dec.matched && dec.fromPrecision && dec.matchedRuleId == 201);
    CHECK(dec.action.beam == BeamStyle::Legendary);
    CHECK(item.statReadCalls == 1);
    auto missing = evaluate(cp, item, nullptr);
    CHECK(!missing.matched && missing.unresolved && missing.action.visibility == VisibilityAction::Vanilla);
    AffixStatIndex emptyIndex;
    CHECK(evaluate(cp, item, &emptyIndex).unresolved);

    // 2.2 前缀不满足 p1 -> 短路不调 readStat，切换到 p2 隐藏（且压过通用规则 g1！）
    MockItem badPre = item;
    badPre.pre = "records/items/lootaffixes/prefix/other.dbr";
    badPre.statReadCalls = 0;
    dec = evaluate(cp, badPre, &idx);
    CHECK(dec.matched && dec.fromPrecision && dec.matchedRuleId == 202);
    CHECK(dec.action.visibility == VisibilityAction::Hide);
    CHECK(badPre.statReadCalls == 0);  // 验证短路：未触发昂贵属性读取

    // 2.3 Lv70 档位不在 p1 多选档位中，但被 allTiers=true 的 p2 接管
    MockItem lowTier = item;
    lowTier.base = "records/items/gearlegs/b101c_legs.dbr";
    dec = evaluate(cp, lowTier, &idx);
    CHECK(dec.matched && dec.fromPrecision && dec.matchedRuleId == 202);

    // 2.4 其他特绿不受精准规则影响，走通用规则 g1
    MockItem otherMi = item;
    otherMi.base = "records/items/gearshoulders/b999_other.dbr";
    dec = evaluate(cp, otherMi, &idx);
    CHECK(dec.matched && !dec.fromPrecision && dec.matchedRuleId == 301);
}

// 2.5) 精准规则：大于仓库同装备同属性最大值 / 小于仓库同装备同属性最小值 + 跨语言 DBR 同族展开
void testStashStatBoundsAndLanguageIndependence() {
    AffixStatIndex idx;
    // 模拟切换为英文或新汉化包后，family 键已变为英文格式；规则中不存任何中文 family 也能靠纯 DBR 展开全部档位
    idx.pathToFamily["records/items/gearlegs/b101e_legs.dbr"] = "taglegs|Legs|0|2";
    idx.pathToFamily["records/items/gearlegs/b101d_legs.dbr"] = "taglegs|Legs|0|2";
    idx.familyToPaths["taglegs|Legs|0|2"] = {
        "records/items/gearlegs/b101d_legs.dbr",
        "records/items/gearlegs/b101e_legs.dbr",
    };

    FilterConfig cfg;
    cfg.enabled = true;
    cfg.ensureValid();
    auto* prof = cfg.activeProfile();

    // 规则 #1：OA 大于仓库同装备最大值 -> 传奇光柱
    PrecisionRule rMax;
    rMax.id = 401;
    rMax.baseFamily = "";  // 刻意置空，验证仅凭 primaryBaseRecord 即可跨语言展开 allTiers
    rMax.primaryBaseRecord = "records/items/gearlegs/b101e_legs.dbr";
    rMax.allTiers = true;
    {
        PrecisionCondition c;
        c.kind = PrecisionCondition::Kind::ItemStat;
        c.statId = "oa";
        c.op = CompareOp::GtStashMax;
        rMax.conditions.push_back(c);
    }
    rMax.action = {VisibilityAction::Show, BeamStyle::Legendary, MinimapStyle::Legendary, SoundStyle::Keep};

    // 规则 #2：OA 小于仓库同装备最小值 -> 隐藏
    PrecisionRule rMin;
    rMin.id = 402;
    rMin.primaryBaseRecord = "records/items/gearlegs/b101e_legs.dbr";
    rMin.allTiers = true;
    {
        PrecisionCondition c;
        c.kind = PrecisionCondition::Kind::ItemStat;
        c.statId = "oa";
        c.op = CompareOp::LtStashMin;
        rMin.conditions.push_back(c);
    }
    rMin.action = {VisibilityAction::Hide, BeamStyle::None, MinimapStyle::None, SoundStyle::None};

    prof->precisionRules = {rMax, rMin};

    // 验证序列化 JSON 不含 baseFamily/affixFamily，且新运算符完整往返
    const std::string json = serializeConfigJson(cfg);
    CHECK(json.find("\"baseFamily\"") == std::string::npos);
    CHECK(json.find("\"affixFamily\"") == std::string::npos);
    CHECK(json.find("\"gt_stash_max\"") != std::string::npos);
    CHECK(json.find("\"lt_stash_min\"") != std::string::npos);

    FilterConfig reloaded;
    CHECK(parseConfigJson(json, reloaded));
    auto cp = compileActiveProfile(reloaded, &idx);

    // 1) 同族另一档位 b101d_legs 也能通过纯 DBR 展开命中
    MockItem item;
    item.base = "records/items/gearlegs/b101d_legs.dbr";
    item.stashBounds["oa"] = {2, 60.0f, 90.0f, StashStatStatus::Ready};

    item.stats["oa"] = 95.0f;  // > 90 -> 命中 rMax
    auto dec = evaluate(cp, item, &idx);
    CHECK(dec.matched && dec.matchedRuleId == 401 && dec.action.beam == BeamStyle::Legendary);

    item.stats["oa"] = 90.0f;  // == 90（非严格大于），且不小于 60 -> 均不命中，走兜底
    dec = evaluate(cp, item, &idx);
    CHECK(!dec.matched && dec.action.visibility == VisibilityAction::Vanilla);

    item.stats["oa"] = 55.0f;  // < 60 -> 命中 rMin 隐藏
    dec = evaluate(cp, item, &idx);
    CHECK(dec.matched && dec.matchedRuleId == 402 && dec.action.visibility == VisibilityAction::Hide);

    // 1.5) Pending / Unavailable 状态严格区分于 Empty，不得误判空仓放行，且禁止被兜底 Hide 误杀
    MockItem pendingItem = item;
    pendingItem.stashBounds["oa"] = {0, 0.0f, 0.0f, StashStatStatus::Pending};
    dec = evaluate(cp, pendingItem, &idx);
    CHECK(!dec.matched && dec.deferred && dec.action.visibility == VisibilityAction::Vanilla);

    MockItem unavailItem = item;
    unavailItem.stashBounds["oa"] = {0, 0.0f, 0.0f, StashStatStatus::Unavailable};
    dec = evaluate(cp, unavailItem, &idx);
    CHECK(!dec.matched && !dec.deferred && dec.unresolved && dec.action.visibility == VisibilityAction::Vanilla);
    {
        auto guard = reloaded;
        auto& rules = guard.activeProfile()->precisionRules;
        auto lower = rules.front();
        lower.id = 490;
        lower.conditions.clear();
        lower.action.visibility = VisibilityAction::Hide;
        rules = {rules.front(), lower};
        auto guarded = compileActiveProfile(guard, &idx);
        CHECK(evaluate(guarded, pendingItem, &idx).action.visibility == VisibilityAction::Vanilla);
        CHECK(evaluate(guarded, unavailItem, &idx).action.visibility == VisibilityAction::Vanilla);
        std::swap(rules[0], rules[1]);
        auto reversed = compileActiveProfile(guard, &idx);
        CHECK(evaluate(reversed, pendingItem, &idx).action.visibility == VisibilityAction::Hide);
    }

    // 1.6) 当全局兜底或低优先级通用规则为 Hide 时，属性不可用（unresolved）必须保护装备退回 Vanilla
    {
        FilterConfig guardCfg = reloaded;
        guardCfg.activeProfile()->fallback = VisibilityAction::Hide;
        GeneralRule hideAll;
        hideAll.id = 499;
        hideAll.qualityMask = QCommon | QMagical | QRareNormal | QMonsterMI | QDoubleRare | QMiDoubleRare | QEpic | QLegendary;
        hideAll.action.visibility = VisibilityAction::Hide;
        guardCfg.activeProfile()->generalRules = {hideAll};
        auto guardCp = compileActiveProfile(guardCfg, &idx);

        MockItem badStat = item;
        badStat.statUnavailable["oa"] = true;
        auto gdec = evaluate(guardCp, badStat, &idx);
        CHECK(!gdec.matched && gdec.unresolved && gdec.action.visibility == VisibilityAction::Vanilla);

        auto udec = evaluate(guardCp, unavailItem, &idx);
        CHECK(!udec.matched && udec.unresolved && udec.action.visibility == VisibilityAction::Vanilla);
    }

    // 2) 仓库无同装备（count == 0, Empty）：GtStashMax 默认满足；若仅配 LtStashMin，则不满足且短路不读属性
    MockItem emptyStash;
    emptyStash.base = "records/items/gearlegs/b101e_legs.dbr";
    emptyStash.stashBounds["oa"] = {0, 0.0f, 0.0f, StashStatStatus::Empty};
    emptyStash.stats["oa"] = 10.0f;
    dec = evaluate(cp, emptyStash, &idx);
    CHECK(dec.matched && dec.matchedRuleId == 401);

    reloaded.activeProfile()->precisionRules[0].enabled = false;  // 停用 rMax，只留 rMin
    cp = compileActiveProfile(reloaded, &idx);
    emptyStash.statReadCalls = 0;
    dec = evaluate(cp, emptyStash, &idx);
    CHECK(!dec.matched && emptyStash.statReadCalls == 0);

    // 3) 词缀索引支持判断与 DBR 键数组后缀/元素复合键展开
    const auto* oaSpec = findStat("oa");
    CHECK(oaSpec != nullptr && statSupportsAffixIndex(*oaSpec));
    bool sawUnsupportedAffixStat = false;
    for (const auto& sp : allStats()) {
        if (!statSupportsAffixIndex(sp)) {
            sawUnsupportedAffixStat = true;
            break;
        }
    }
    CHECK(sawUnsupportedAffixStat);
    const auto fireArr = findStatsByDbrKey("defensiveFire[1]");
    CHECK(fireArr.size() == 1 && std::string(fireArr[0]->id) == "res.fire");
    const auto elemRes = findStatsByDbrKey("defensiveElementalResistance");
    CHECK(elemRes.size() == 4);  // res.elem + res.fire / res.cold / res.lightning
    const auto allRes = findStatsByDbrKey("defensiveAllResistance");
    CHECK(allRes.size() == 12);  // res.all + 10单抗 + res.elem
    const auto allMaxRes = findStatsByDbrKey("defensiveAllMaxResist");
    CHECK(allMaxRes.size() == 11);  // res_max.all + 10单抗上限
    const auto elemDmg = findStatsByDbrKey("offensiveElementalModifier");
    CHECK(elemDmg.size() == 4);  // dmg.elem + fire / cold / lightning
    const auto baseArmor = findStatsByDbrKey("defensiveProtection");
    CHECK(baseArmor.size() == 1 && std::string(baseArmor[0]->id) == "armor");
    const auto petDmg = findStatsByDbrKey("petBonusName.offensiveTotalDamageModifier");
    CHECK(petDmg.size() == 1 && std::string(petDmg[0]->id) == "pet.dmg_all");
}

// 3) JSON 多方案序列化往返 & 非法输入容错
void testJsonRoundTrip() {
    FilterConfig orig;
    orig.enabled = true;
    orig.activeProfileId = "endgame";
    orig.nextRuleId = 50;

    FilterProfile p1;
    p1.id = "leveling";
    p1.name = "开荒方案";
    p1.fallback = VisibilityAction::Vanilla;

    FilterProfile p2;
    p2.id = "endgame";
    p2.name = "终局\"双绿\"方案";
    p2.fallback = VisibilityAction::Hide;

    PrecisionRule pr;
    pr.id = 11;
    pr.name = "毕业裤子";
    pr.enabled = true;
    pr.baseFamily = "fam_legs";
    pr.baseName = "亚历山大的皮护腿";
    pr.primaryBaseRecord = "records/items/gearlegs/b101e_legs.dbr";
    pr.allTiers = false;
    pr.targetBaseRecords = {"records/items/gearlegs/b101d_legs.dbr", "records/items/gearlegs/b101e_legs.dbr"};
    PrecisionCondition c;
    c.kind = PrecisionCondition::Kind::ItemStat;
    c.statId = "res.fire";
    c.statLabel = "火焰抗性 (%)";
    c.op = CompareOp::Ge;
    c.value = 35.5;
    pr.conditions.push_back(c);
    pr.action = {VisibilityAction::Show, BeamStyle::MiDoubleRare, MinimapStyle::Legendary, SoundStyle::None};
    p2.precisionRules.push_back(pr);

    GeneralRule gr;
    gr.id = 12;
    gr.name = "套装高亮";
    gr.enabled = false;
    gr.qualityMask = QEpic | QLegendary;
    gr.hasReqLevel = true;
    gr.reqLevelOp = CompareOp::Eq;
    gr.reqLevel = 94;
    gr.hasStashCount = true;
    gr.stashCountOp = CompareOp::Le;
    gr.stashCount = 3;
    gr.ascendedMode = 2;
    gr.setMode = 1;
    gr.setPaths = {"records/items/lootsets/set_d001.dbr"};
    gr.setNames = {"克里格的武装"};
    gr.action = {VisibilityAction::Show, BeamStyle::Epic, MinimapStyle::Epic, SoundStyle::Keep};
    p2.generalRules.push_back(gr);

    orig.profiles = {p1, p2};

    const std::string json = serializeConfigJson(orig);
    FilterConfig parsed;
    CHECK(parseConfigJson(json, parsed));
    CHECK(parsed.enabled == true);
    CHECK(parsed.activeProfileId == "endgame");
    CHECK(parsed.profiles.size() == 2);
    CHECK(parsed.activeProfile()->name == "终局\"双绿\"方案");
    CHECK(parsed.activeProfile()->fallback == VisibilityAction::Hide);
    CHECK(parsed.activeProfile()->precisionRules.size() == 1);
    CHECK(parsed.activeProfile()->precisionRules[0].targetBaseRecords.size() == 2);
    CHECK(parsed.activeProfile()->precisionRules[0].conditions[0].statId == "res.fire");
    CHECK(evalCompare(parsed.activeProfile()->precisionRules[0].conditions[0].value, CompareOp::Eq, 35.5));
    CHECK(parsed.activeProfile()->generalRules.size() == 1);
    CHECK(parsed.activeProfile()->generalRules[0].enabled == false);
    CHECK(parsed.activeProfile()->generalRules[0].setNames[0] == "克里格的武装");

    FilterConfig bad;
    CHECK(!parseConfigJson("{not valid json", bad));

    // UTF-8 BOM 容错 + NaN/Inf/超大数安全序列化 + 重复方案 ID 去重
    const std::string withBom = std::string("\xEF\xBB\xBF") + json;
    FilterConfig bomParsed;
    CHECK(parseConfigJson(withBom, bomParsed) && bomParsed.profiles.size() == 2);

    FilterConfig edge = orig;
    edge.profiles[1].precisionRules[0].conditions[0].value = std::numeric_limits<double>::quiet_NaN();
    const std::string safeJson = serializeConfigJson(edge);
    CHECK(safeJson.find("nan") == std::string::npos && safeJson.find("NaN") == std::string::npos);
    FilterConfig safeParsed;
    CHECK(parseConfigJson(safeJson, safeParsed));
    CHECK(std::isfinite(safeParsed.profiles[1].precisionRules[0].conditions[0].value));

    edge.profiles[0].id = "dup";
    edge.profiles[1].id = "dup";
    edge.ensureValid();
    CHECK(edge.profiles[0].id != edge.profiles[1].id);
}

// 在临时目录模拟重启，验证开关与面板布局可分别更新。
void testGroundPickupPrefs(const std::string& dir) {
    using namespace gdia::platform;
    const auto path = pathToWide(panelPrefsPath(dir));
    CHECK(!loadGroundPickupPref(dir));
    CHECK(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES);
    const wchar_t* layout = L"v2 1 0 2 350 10 20 900 600";
    CHECK(WritePrivateProfileStringW(L"Panel", L"Layout", layout, path.c_str()));
    CHECK(!loadGroundPickupPref(dir));
    CHECK(saveGroundPickupPref(dir, true));
    CHECK(loadGroundPickupPref(dir));
    wchar_t value[80] = {};
    GetPrivateProfileStringW(L"Panel", L"Layout", L"", value, 80, path.c_str());
    CHECK(std::wstring(value) == layout);
    CHECK(WritePrivateProfileStringW(L"Panel", L"Layout", L"v2 0 1 0 300 0 0 800 600", path.c_str()));
    CHECK(loadGroundPickupPref(dir));
    CHECK(saveGroundPickupPref(dir, false));
    CHECK(!loadGroundPickupPref(dir));
    for (const auto* invalid : {L"", L"2", L"-1", L"10", L"1broken"}) {
        CHECK(WritePrivateProfileStringW(L"Pickup", L"Enabled", invalid, path.c_str()));
        CHECK(!loadGroundPickupPref(dir));
    }
    CHECK(!saveGroundPickupPref("", true));
    CHECK(!saveGroundPickupPref(dir + "\\panel.ini", true));
    CHECK(DeleteFileW(path.c_str()));
}

// 4) 普通模式与专家（HC）模式仓库库存严格隔离测试 + 磁盘持久化测试
void testNormalHardcoreIsolationAndPersistence() {
    char tmpBuf[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmpBuf);
    const std::string workDir = std::string(tmpBuf) + "gdib-filter-test-" + std::to_string(GetCurrentProcessId());
    CreateDirectoryA(workDir.c_str(), nullptr);
    testGroundPickupPrefs(workDir);

    gdia::lib::init(workDir);
    gdia::filter_svc::init(workDir);

    const std::string baseA = "records/items/gearlegs/b101e_legs.dbr";
    const std::string baseB = "records/items/gearhead/d001_helm.dbr";

    // 普通模式入库 3 件 baseA；专家模式入库 5 件 baseB 和 1 件已取回（不可用）的 baseA
    for (int i = 0; i < 3; ++i) {
        gdia::ItemRecord r;
        r.baseRecord = baseA;
        r.hardcore = false;
        r.returnState = gdia::ReturnState::Available;
        CHECK(gdia::lib::add(r, "stamp"));
    }
    for (int i = 0; i < 5; ++i) {
        gdia::ItemRecord r;
        r.baseRecord = baseB;
        r.hardcore = true;
        r.returnState = gdia::ReturnState::Available;
        CHECK(gdia::lib::add(r, "stamp"));
    }
    gdia::ItemRecord returnedHc;
    returnedHc.baseRecord = baseA;
    returnedHc.hardcore = true;
    returnedHc.returnState = gdia::ReturnState::Available;
    CHECK(gdia::lib::add(returnedHc, "stamp"));
    CHECK(gdia::lib::markReturned(returnedHc.id));

    gdia::filter_svc::syncStashCounts();
    // 严格隔离：普通看不到任何 HC，HC 看不到任何普通，已取回件不计入
    CHECK(gdia::filter_svc::stashCountSameBase(baseA, false) == 3);
    CHECK(gdia::filter_svc::stashCountSameBase(baseA, true) == 0);
    CHECK(gdia::filter_svc::stashCountSameBase(baseB, false) == 0);
    CHECK(gdia::filter_svc::stashCountSameBase(baseB, true) == 5);
    CHECK(gdia::filter_svc::stashItemsSameBase(baseA, false).size() == 3);
    CHECK(gdia::filter_svc::stashItemsSameBase(baseA, true).empty());
    CHECK(gdia::filter_svc::stashItemsSameBase(baseB, false).empty());
    CHECK(gdia::filter_svc::stashItemsSameBase(baseB, true).size() == 5);

    // MOD 维度严格隔离：同名底材在不同 MOD 下互不串数
    gdia::ItemRecord modItem;
    modItem.baseRecord = baseA;
    modItem.hardcore = false;
    modItem.mod = "grimarillion";
    modItem.returnState = gdia::ReturnState::Available;
    CHECK(gdia::lib::add(modItem, "stamp"));
    gdia::filter_svc::syncStashCounts();
    CHECK(gdia::filter_svc::stashCountSameBase(baseA, false, "") == 3);
    CHECK(gdia::filter_svc::stashCountSameBase(baseA, false, "grimarillion") == 1);
    CHECK(gdia::filter_svc::stashCountSameBase(baseA, true, "grimarillion") == 0);

    // 掉落诊断日志普通/专家严格隔离
    gdia::filter_svc::clearDropEvals();
    gdia::filter_svc::DropEvalRecord dNorm;
    dNorm.objectId = 101;
    dNorm.hardcore = false;
    dNorm.displayName = "普通裤子";
    gdia::filter_svc::DropEvalRecord dHc;
    dHc.objectId = 202;
    dHc.hardcore = true;
    dHc.displayName = "专家头盔";
    gdia::filter_svc::recordDropEval(dNorm);
    gdia::filter_svc::recordDropEval(dHc);
    CHECK(gdia::filter_svc::recentDropEvals(false).size() == 1 &&
          gdia::filter_svc::recentDropEvals(false)[0].displayName == "普通裤子");
    CHECK(gdia::filter_svc::recentDropEvals(true).size() == 1 &&
          gdia::filter_svc::recentDropEvals(true)[0].displayName == "专家头盔");

    // 写入磁盘后重新加载，验证持久化生效
    CHECK(gdia::filter_svc::updateConfig([](FilterConfig& cfg) {
        cfg.enabled = true;
        GeneralRule g;
        g.id = cfg.nextRuleId++;
        g.qualityMask = QLegendary;
        g.hasStashCount = true;
        g.stashCountOp = CompareOp::Lt;
        g.stashCount = 2;
        PrecisionCondition pre;
        pre.kind = PrecisionCondition::Kind::Affix;
        pre.affixSlot = AffixSlot::Prefix;
        pre.affixPaths = {"records/items/lootaffixes/prefix/p_oa.dbr"};
        g.conditions.push_back(pre);
        g.action.visibility = VisibilityAction::Show;
        g.action.beam = BeamStyle::Legendary;
        cfg.activeProfile()->generalRules.push_back(g);
    }));
    gdia::filter_svc::init(workDir);
    CHECK(gdia::filter_svc::isEnabled());
    const auto reloaded = gdia::filter_svc::configSnapshot();
    CHECK(reloaded.activeProfile()->generalRules.size() == 1);
    CHECK(reloaded.activeProfile()->generalRules[0].conditions.size() == 1);
    CHECK(reloaded.activeProfile()->generalRules[0].conditions[0].affixSlot == AffixSlot::Prefix);

    // 5) 图鉴 SQLite 联动与汉化包切换本地化名称刷新测试
    const std::string codexPath = workDir + "\\codex.db";
    {
        gdia::codex::Catalog cat;
        gdia::codex::Entry base1;
        base1.kind = gdia::codex::Kind::Base;
        base1.path = baseA;
        base1.family = "fam_aleks";
        base1.name = "亚历山大的皮护腿";
        base1.slot = "护腿";
        base1.level = 94;
        base1.grade = 2;
        base1.set = "records/items/lootsets/set_01.dbr";
        base1.properties.push_back({"characterOffensiveAbility", "攻击能力", "45", {40.0, 50.0}, true});
        base1.properties.push_back({"itemSetName", "套装", "测试套装A", {}, false});

        gdia::codex::Entry af1;
        af1.kind = gdia::codex::Kind::Prefix;
        af1.path = "records/items/lootaffixes/prefix/p_oa.dbr";
        af1.family = "fam_p_oa";
        af1.name = "无畏的";
        af1.level = 92;
        af1.grade = 2;
        af1.properties.push_back({"characterOffensiveAbility", "攻击能力", "60", {55.0, 65.0}, true});
        af1.properties.push_back({"defensiveFire", "火焰抗性", "30", {25.0, 35.0}, true});

        auto outsidePool = af1;
        outsidePool.name = "池外前缀";
        outsidePool.path = "records/test/other_prefix.dbr";
        outsidePool.family = "other_prefix";
        cat.entries = {base1, af1, outsidePool};
        cat.pools.push_back({baseA, "tbl_pre", "src_boss", gdia::codex::Slot::RarePrefix, {1, 200, 10}});
        cat.members.push_back({"tbl_pre", af1.path, {1, 200, 10}});

        gdia::codex::Database db;
        CHECK(db.open(codexPath));
        CHECK(db.replace(cat, "stamp_zh1"));
    }

    uint64_t editVer = 0;
    gdia::filter_svc::configSnapshot(&editVer);
    CHECK(gdia::filter_svc::loadCodexIndexFromPath(codexPath));
    CHECK(gdia::filter_svc::updateConfigMemory([](auto&) {}, editVer));
    CHECK(!gdia::filter_svc::updateConfigMemory([](auto&) {}, editVer));
    auto idx = gdia::filter_svc::affixStatIndex();
    CHECK(idx != nullptr);
    CHECK(idx->hasStat("records/items/lootaffixes/prefix/p_oa.dbr", "oa"));
    CHECK(idx->hasStat("records/items/lootaffixes/prefix/p_oa.dbr", "res.fire"));
    CHECK(!idx->hasStat("records/items/lootaffixes/prefix/p_oa.dbr", "res.cold"));
    CHECK(gdia::filter_svc::localizedEntryName(baseA, "fallback") == "亚历山大的皮护腿");
    CHECK(gdia::filter_svc::localizedSetName("records/items/lootsets/set_01.dbr", "fallback") == "测试套装A");

    const auto sets = gdia::filter_svc::listSets(codexPath);
    CHECK(sets.size() == 1 && sets[0].name == "测试套装A");
    const auto bases = gdia::filter_svc::searchBaseItems(codexPath, "ylsd", 20);
    CHECK(bases.size() == 1 && bases[0].path == baseA);
    const auto tiersByPath = gdia::filter_svc::listBaseTiersByPath(codexPath, baseA);
    CHECK(tiersByPath.size() == 1 && tiersByPath[0].path == baseA);
    const auto affixes = gdia::filter_svc::listAffixesForBases(codexPath, {baseA}, AffixSlot::Prefix);
    CHECK(affixes.size() == 1 && affixes[0].name == "无畏的");
    const auto allPrefixes = gdia::filter_svc::listAffixesForBases(codexPath, {}, AffixSlot::Prefix);
    CHECK(allPrefixes.size() == 2);
    CHECK(gdia::filter_svc::listAffixesForBases(codexPath, {}, AffixSlot::Suffix).empty());
    const auto hints = gdia::filter_svc::listStatHintsForBases(codexPath, {baseA});
    CHECK(hints.size() >= 2);

    // 验证修复后的过滤器 DBR 绑定（defensiveSlowLifeLeach / offensiveBonusPhysicalMin / offensiveTotalDamageModifier）
    // 与 blockRecoveryTime 秒→毫秒 1000x 单位换算
    {
        const auto ll = findStatsByDbrKey("defensiveSlowLifeLeach");
        CHECK(ll.size() == 1 && std::string(ll[0]->id) == "res.life_leech");
        const auto bp = findStatsByDbrKey("offensiveBonusPhysicalMin");
        CHECK(bp.size() == 1 && std::string(bp[0]->id) == "flat_dmg.phys");
        const auto allDmg = findStatsByDbrKey("offensiveTotalDamageModifier");
        CHECK(allDmg.size() >= 10);

        gdia::codex::Catalog catShield;
        gdia::codex::Entry sh;
        sh.kind = gdia::codex::Kind::Base;
        sh.path = "records/items/gearweapons/shields/test_sh.dbr";
        sh.family = "fam_sh";
        sh.name = "测试盾";
        sh.slot = "盾牌";
        sh.level = 94;
        sh.properties.push_back({"blockRecoveryTime", "格挡恢复时间", {}, {2.0, 2.0}, true});
        catShield.entries = {sh};
        gdia::codex::Database shDb;
        const std::string shDbPath = workDir + "\\codex_sh.db";
        CHECK(shDb.open(shDbPath) && shDb.replace(catShield, "sh_stamp"));
        const auto shHints = gdia::filter_svc::listStatHintsForBases(shDbPath, {sh.path});
        CHECK(shHints.size() == 1 && shHints[0].statId == "block_recovery" &&
              std::abs(shHints[0].minVal - 2000.0) < 1e-3 && std::abs(shHints[0].maxVal - 2000.0) < 1e-3);
        shDb.close();
        DeleteFileA(shDbPath.c_str());
        DeleteFileA((shDbPath + "-wal").c_str());
        DeleteFileA((shDbPath + "-shm").c_str());
    }

    gdia::filter_svc::EntryPreview basePrev;
    CHECK(gdia::filter_svc::loadEntryPreview(codexPath, baseA, basePrev));
    CHECK(basePrev.title == "亚历山大的皮护腿" && basePrev.level == 94 && !basePrev.properties.empty());

    gdia::filter_svc::EntryPreview affixPrev;
    CHECK(gdia::filter_svc::loadEntryPreview(codexPath, "records/items/lootaffixes/prefix/p_oa.dbr", affixPrev));
    CHECK(affixPrev.title == "无畏的" && affixPrev.level == 92 && affixPrev.properties.size() == 2);

    // 模拟用户切换另一个汉化包重建 codex.db -> 规则底层 DBR 不变，界面自动显示新汉化包译名！
    {
        gdia::codex::Catalog cat2;
        gdia::codex::Entry base1;
        base1.kind = gdia::codex::Kind::Base;
        base1.path = baseA;
        base1.family = "fam_aleks";
        base1.name = "亚历山大的胫甲（新汉化）";
        base1.slot = "护腿";
        base1.level = 94;
        base1.grade = 2;
        base1.set = "records/items/lootsets/set_01.dbr";
        base1.properties.push_back({"itemSetName", "套装", "新汉化套装名", {}, false});
        cat2.entries = {base1};
        gdia::codex::Database db;
        CHECK(db.open(codexPath));
        CHECK(db.replace(cat2, "stamp_zh2"));
    }
    gdia::filter_svc::loadCodexIndexFromPath(codexPath);
    CHECK(gdia::filter_svc::localizedEntryName(baseA, "旧缓存名") == "亚历山大的胫甲（新汉化）");
    CHECK(gdia::filter_svc::localizedSetName("records/items/lootsets/set_01.dbr", "旧套装名") == "新汉化套装名");

    // lookupBaseInfo 只查底材（拒收词缀）；lookupAffixInfo 只查词缀（拒收底材）
    {
        gdia::codex::Catalog cat3;
        gdia::codex::Entry b;
        b.kind = gdia::codex::Kind::Base;
        b.path = baseA;
        b.family = "fam_aleks";
        b.name = "底材A";
        gdia::codex::Entry p;
        p.kind = gdia::codex::Kind::Prefix;
        p.path = "records/items/lootaffixes/prefix/p_oa.dbr";
        p.family = "fam_p_oa";
        p.name = "词缀P";
        cat3.entries = {b, p};
        gdia::codex::Database db;
        CHECK(db.open(codexPath) && db.replace(cat3, "stamp_kind"));
    }
    gdia::filter_svc::BaseTierInfo baseInfo;
    gdia::filter_svc::AffixFamilyOption affixInfo;
    CHECK(gdia::filter_svc::lookupBaseInfo(codexPath, baseA, baseInfo));
    CHECK(!gdia::filter_svc::lookupBaseInfo(codexPath, "records/items/lootaffixes/prefix/p_oa.dbr", baseInfo));
    CHECK(gdia::filter_svc::lookupAffixInfo(codexPath, "records/items/lootaffixes/prefix/p_oa.dbr", affixInfo));
    CHECK(!gdia::filter_svc::lookupAffixInfo(codexPath, baseA, affixInfo));

    {
        using namespace gdia::filter_svc;
        const std::string path = configFilePath();
        HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        CHECK(!updateConfig([](auto& cfg) { cfg.enabled = false; }));
        CHECK(persistenceStatus().dirtyPending && persistenceStatus().saveFailed);
        CloseHandle(h);
        flushPendingSave(true);
        CHECK(!persistenceStatus().saveFailed && !persistenceStatus().dirtyPending);
        init(workDir);
        CHECK(!isEnabled());
        const std::string future = R"({"schemaVersion":2,"profiles":"new","extra":1})";
        std::ofstream(path) << future;
        init(workDir);
        CHECK(persistenceStatus().loadStatus == ConfigLoadStatus::UnsupportedVersion);
        allowOverwriteAfterIoError();
        CHECK(!updateConfig([](auto& cfg) { cfg.enabled = true; }));
        CHECK(!updateConfigMemory([](auto& cfg) { cfg.enabled = true; }));
        CHECK(persistenceStatus().writeBlocked && !persistenceStatus().dirtyPending && !isEnabled());
        CHECK(!retryLoadConfig() && persistenceStatus().writeBlocked);
        std::string actual;
        std::getline(std::ifstream(path), actual);
        CHECK(actual == future);
        setRuntimeCatalogStamp("stamp_kind");
        CHECK(loadCodexIndexFromPath(codexPath));
        setRuntimeCatalogStamp("other_mod");
        CHECK(!loadCodexIndexFromPath(codexPath) && !affixStatIndex());
        const std::string broken = R"({"schemaVersion":1,"profiles":"bad"})";
        std::ofstream(path) << broken;
        h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        init(workDir);
        CHECK(persistenceStatus().loadStatus == ConfigLoadStatus::BackupFailed);
        CHECK(persistenceStatus().writeBlocked && !updateConfigMemory([](auto& cfg) { cfg.enabled = true; }));
        CloseHandle(h);
        allowOverwriteAfterIoError();
        CHECK(!updateConfig([](auto& cfg) { cfg.enabled = false; }));
        std::getline(std::ifstream(path), actual);
        CHECK(actual == broken);
    }
    // 损坏 JSON 持久化保护：保留 .corrupt 备份并上报 ParseErrorBackedUp
    {
        std::ofstream ofs(workDir + "\\filter_rules.json", std::ios::binary | std::ios::trunc);
        ofs << "{corrupted_json";
    }
    gdia::filter_svc::init(workDir);
    const auto st = gdia::filter_svc::persistenceStatus();
    CHECK(st.loadStatus == gdia::filter_svc::ConfigLoadStatus::ParseErrorBackedUp);
    WIN32_FIND_DATAA fd{};
    HANDLE hFind = FindFirstFileA((workDir + "\\filter_rules.json.corrupt.*").c_str(), &fd);
    CHECK(hFind != INVALID_HANDLE_VALUE);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            DeleteFileA((workDir + "\\" + fd.cFileName).c_str());
        } while (FindNextFileA(hFind, &fd));
        FindClose(hFind);
    }

    DeleteFileA((workDir + "\\filter_rules.json").c_str());
    DeleteFileA(codexPath.c_str());
    DeleteFileA((codexPath + "-wal").c_str());
    DeleteFileA((codexPath + "-shm").c_str());
    RemoveDirectoryA(workDir.c_str());
}

// 合成极简 ARZ v3 写入器（采用合法 LZ4 纯字面量块，无额外压缩依赖），用于离线回归 ARZ 全技能与 Mod 种族标签
namespace synth_arz {

struct Field {
    std::string name;
    uint16_t type = 0;  // 0=int, 1=float, 2=string
    std::vector<int32_t> ints;
    std::vector<float> floats;
    std::vector<std::string> strs;
};

struct Record {
    std::string path;
    std::string type = "ArmorProtective_Head";
    std::vector<Field> fields;
};

std::vector<uint8_t> lz4LiteralBlock(const std::vector<uint8_t>& raw) {
    std::vector<uint8_t> out;
    const size_t n = raw.size();
    if (n < 15) {
        out.push_back(static_cast<uint8_t>(n << 4));
    } else {
        out.push_back(0xF0u);
        size_t rem = n - 15;
        while (rem >= 255) {
            out.push_back(255u);
            rem -= 255;
        }
        out.push_back(static_cast<uint8_t>(rem));
    }
    out.insert(out.end(), raw.begin(), raw.end());
    return out;
}

bool writeArzV3(const std::string& filePath, const std::vector<Record>& records) {
    std::vector<std::string> strings;
    std::unordered_map<std::string, uint32_t> strMap;
    auto intern = [&](const std::string& s) -> uint32_t {
        auto it = strMap.find(s);
        if (it != strMap.end()) return it->second;
        const uint32_t idx = static_cast<uint32_t>(strings.size());
        strings.push_back(s);
        strMap.emplace(s, idx);
        return idx;
    };

    auto pushU16 = [](std::vector<uint8_t>& b, uint16_t v) {
        const size_t o = b.size();
        b.resize(o + 2);
        std::memcpy(b.data() + o, &v, 2);
    };
    auto pushU32 = [](std::vector<uint8_t>& b, uint32_t v) {
        const size_t o = b.size();
        b.resize(o + 4);
        std::memcpy(b.data() + o, &v, 4);
    };

    std::vector<uint8_t> file(24, 0);
    struct RecMeta {
        uint32_t pathIdx;
        std::string type;
        uint32_t offset;
        uint32_t compSize;
        uint32_t uncompSize;
    };
    std::vector<RecMeta> metas;
    for (const auto& rec : records) {
        const uint32_t pathIdx = intern(rec.path);
        std::vector<uint8_t> body;
        for (const auto& f : rec.fields) {
            const uint32_t keyIdx = intern(f.name);
            uint16_t count = 0;
            if (f.type == 1) count = static_cast<uint16_t>(f.floats.size());
            else if (f.type == 2) count = static_cast<uint16_t>(f.strs.size());
            else count = static_cast<uint16_t>(f.ints.size());
            pushU16(body, f.type);
            pushU16(body, count);
            pushU32(body, keyIdx);
            if (f.type == 1) {
                for (float fv : f.floats) {
                    uint32_t bits = 0;
                    std::memcpy(&bits, &fv, 4);
                    pushU32(body, bits);
                }
            } else if (f.type == 2) {
                for (const auto& sv : f.strs) pushU32(body, intern(sv));
            } else {
                for (int32_t iv : f.ints) pushU32(body, static_cast<uint32_t>(iv));
            }
        }
        const auto comp = lz4LiteralBlock(body);
        RecMeta m;
        m.pathIdx = pathIdx;
        m.type = rec.type;
        m.offset = static_cast<uint32_t>(file.size() - 24);
        m.compSize = static_cast<uint32_t>(comp.size());
        m.uncompSize = static_cast<uint32_t>(body.size());
        file.insert(file.end(), comp.begin(), comp.end());
        metas.push_back(std::move(m));
    }

    const uint32_t recStart = static_cast<uint32_t>(file.size());
    for (const auto& m : metas) {
        pushU32(file, m.pathIdx);
        pushU32(file, static_cast<uint32_t>(m.type.size()));
        file.insert(file.end(), m.type.begin(), m.type.end());
        pushU32(file, m.offset);
        pushU32(file, m.compSize);
        pushU32(file, m.uncompSize);
        pushU32(file, 0u);  // ts low
        pushU32(file, 0u);  // ts high
    }
    const uint32_t recSize = static_cast<uint32_t>(file.size()) - recStart;

    const uint32_t strStart = static_cast<uint32_t>(file.size());
    pushU32(file, static_cast<uint32_t>(strings.size()));
    for (const auto& s : strings) {
        pushU32(file, static_cast<uint32_t>(s.size()));
        file.insert(file.end(), s.begin(), s.end());
    }
    const uint32_t strSize = static_cast<uint32_t>(file.size()) - strStart;

    uint16_t u2 = 2, v3 = 3;
    uint32_t recCount = static_cast<uint32_t>(metas.size());
    std::memcpy(file.data() + 0, &u2, 2);
    std::memcpy(file.data() + 2, &v3, 2);
    std::memcpy(file.data() + 4, &recStart, 4);
    std::memcpy(file.data() + 8, &recSize, 4);
    std::memcpy(file.data() + 12, &recCount, 4);
    std::memcpy(file.data() + 16, &strStart, 4);
    std::memcpy(file.data() + 20, &strSize, 4);

    std::ofstream ofs(filePath, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    return ofs.good();
}

}  // namespace synth_arz

// 6) 2026-12-18 / 2026-12-19 运行时架构回归测试
namespace rt_mock {

struct FakeGameItem {
    uint8_t raw[0x1600]{};
    uint32_t objId = 100;
    std::string baseRecord;
    std::string prefixRecord;
    std::string suffixRecord;
    std::string asc1Record;
    std::string asc2Record;
    uint32_t seed = 0;
    float hpVal = 0.0f;
    bool hasPetFlag = false;
    bool hasRelicFlag = false;
    bool hasEnchantFlag = false;
    std::unordered_map<std::string, float> racialPct;
    bool destroyed = false;

    int32_t& effClass() { return *reinterpret_cast<int32_t*>(raw + 0x878); }
    int32_t& baseClass() { return *reinterpret_cast<int32_t*>(raw + 0x87C); }
    int32_t& preClass() { return *reinterpret_cast<int32_t*>(raw + 0x880); }
    int32_t& sufClass() { return *reinterpret_cast<int32_t*>(raw + 0x884); }
};

struct FakeBeamActor {
    int detachCalls = 0;
    bool destroyed = false;
};

struct FakeAttrPak {
    void** vtable = nullptr;
    float oaVal = 0.0f;
};

struct FakePetBonus {
    uint8_t pad[0x28]{};
    FakeAttrPak pak{};
};

struct FakeAscendantBonus {
    uint8_t raw[0x6A8]{};
};

int g_fakePlayer = 1;
int g_fakeEngine = 1;
int g_fakeOm = 1;
int g_ctorCalls = 0;
int g_dtorCalls = 0;
int g_soundCalls = 0;
int g_nestedPassResult = -1;
int g_minimapObservedClass = -1;
uint32_t g_lastPetAttrLevel = 9999;
int g_petAttrCalls = 0;
int g_beamEndOrigCalls = 0;
int g_toggleBeamFalseCalls = 0;
int g_toggleBeamTrueCalls = 0;
int g_destroyBeamCount = 0;
int g_createItemFailOnCall = -1;
int g_createItemCalls = 0;
std::vector<void*> g_destroyedObjs;
std::vector<FakeGameItem*> g_createdTempItems;

void fakeActorDetach(void*, void* child) {
    if (child) ++static_cast<FakeBeamActor*>(child)->detachCalls;
}

void fakeToggleLootBeam(void*, bool show) {
    if (show) ++g_toggleBeamTrueCalls;
    else ++g_toggleBeamFalseCalls;
}

void fakePakGetCharAttributes(const void* pakPtr, void* acc, uint32_t level) {
    g_lastPetAttrLevel = level;
    ++g_petAttrCalls;
    // 与 Game.dll CharAttributeVal::AddToAccumulator 一致：1-based level，传 0 返回 0.0f
    if (level == 0) return;
    const auto* pak = static_cast<const FakeAttrPak*>(pakPtr);
    *reinterpret_cast<float*>(acc) += pak->oaVal;
}

void* g_fakePakVt[0x60 / sizeof(void*) + 1] = {};

void initFakeVtables() {
    g_fakePakVt[0x20 / sizeof(void*)] = reinterpret_cast<void*>(&fakePakGetCharAttributes);
}

void* getMainPlayer(const void*) { return &g_fakePlayer; }
bool isHardcore(const void*) { return false; }
uint32_t getObjectId(const void* item) { return static_cast<const FakeGameItem*>(item)->objId; }
int32_t getItemClass(const void* item, bool inclAffix) {
    return *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(item) + (inclAffix ? 0x878 : 0x87C));
}
int32_t getPreClass(const void* item) {
    return *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(item) + 0x880);
}
int32_t getSufClass(const void* item) {
    return *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(item) + 0x884);
}
uint32_t getLevelReq(const void*) { return 94; }
bool hasPet(const void* item) {
    return item && static_cast<const FakeGameItem*>(item)->hasPetFlag;
}
bool hasAsc(const void* item) {
    if (!item) return false;
    return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(item) + 0x1568) != nullptr;
}
bool hasRelic(const void* item) {
    return item && static_cast<const FakeGameItem*>(item)->hasRelicFlag;
}
bool hasEnchant(const void* item) {
    return item && static_cast<const FakeGameItem*>(item)->hasEnchantFlag;
}
void contributeRacial(const void* item, const void* racesVecPtr, void* outPtr, float scale) {
    if (!item || !racesVecPtr || !outPtr) return;
    const auto* fi = static_cast<const FakeGameItem*>(item);
    const auto* vec = static_cast<const gdia::MsvcVectorView<gdia::MsvcString>*>(racesVecPtr);
    auto* out = static_cast<gdia::RacialBonusDamageOut*>(outPtr);
    size_t raceCount = 0;
    if (!vec->valid(64, raceCount)) return;
    for (const gdia::MsvcString* p = vec->begin; p != vec->end; ++p) {
        std::string race;
        if (!gdia::tryReadMsvcString(*p, race)) continue;
        auto it = fi->racialPct.find(race);
        if (it != fi->racialPct.end()) out->percent += it->second * scale;
    }
}
void getReplica(const void* item, void* outRep) {
    const auto* fi = static_cast<const FakeGameItem*>(item);
    auto* rep = static_cast<gdia::Replica*>(outRep);
    gdia::initReplica(*rep);
    gdia::writeMsvcString(rep->baseRecord, fi->baseRecord);
    gdia::writeMsvcString(rep->prefixRecord, fi->prefixRecord);
    gdia::writeMsvcString(rep->suffixRecord, fi->suffixRecord);
    gdia::writeMsvcString(rep->ascendant1, fi->asc1Record);
    gdia::writeMsvcString(rep->ascendant2, fi->asc2Record);
    rep->seed = fi->seed;
}
void* createItem(const void* repPtr) {
    ++g_createItemCalls;
    if (g_createItemFailOnCall > 0 && g_createItemCalls == g_createItemFailOnCall) return nullptr;
    const auto* rep = static_cast<const gdia::Replica*>(repPtr);
    auto* fi = new FakeGameItem();
    fi->objId = 9000 + static_cast<uint32_t>(g_createdTempItems.size());
    fi->baseRecord = gdia::readMsvcString(rep->baseRecord);
    fi->seed = rep->seed;
    fi->hpVal = static_cast<float>(rep->seed); // 约定：合成测试里 seed 直接代表该库存装备的 HP 值
    fi->effClass() = 2;
    fi->baseClass() = 2;
    g_createdTempItems.push_back(fi);
    return fi;
}
void* getObjectManager() { return &g_fakeOm; }
void destroyObjectEx(void*, void* obj, const char*, int) {
    if (!obj) return;
    g_destroyedObjs.push_back(obj);
    for (auto* p : g_createdTempItems) {
        if (p == obj) {
            p->destroyed = true;
            return;
        }
    }
    ++g_destroyBeamCount;
}
void* ctorCharAcc(void* acc) {
    ++g_ctorCalls;
    *reinterpret_cast<float*>(acc) = 0.0f;
    return acc;
}
void dtorCharAcc(void*) { ++g_dtorCalls; }
void getCharAttributes(const void* item, void* acc) {
    *reinterpret_cast<float*>(acc) = static_cast<const FakeGameItem*>(item)->hpVal;
}
float charAccGetValue(const void* acc, int32_t) { return *reinterpret_cast<const float*>(acc); }

bool vanillaOnlyLegendary(const void* item, int) {
    return getItemClass(item, true) == 4;
}
void origAppendDetailMap(void* item, void*) {
    // 模拟 Game.dll Item::AppendDetailMapData 内部先调用 Item::PassLootFilter(item, 0)，再读取当前品质绘制小地图图标
    g_nestedPassResult = gdia::filter_rt::onPassLootFilter(item, 0, vanillaOnlyLegendary) ? 1 : 0;
    g_minimapObservedClass = getItemClass(item, true);
}
void origPlaySound(void*) { ++g_soundCalls; }
void origCreateBeamEnd(void*) { ++g_beamEndOrigCalls; }
void origOnPickupWithBeamEnd(void* item, void*) {
    // 模拟 Game.dll Item::OnPickup 内部先调用 Item::CreateBeamEnd
    gdia::filter_rt::onCreateBeamEnd(item, origCreateBeamEnd);
}

void setupApi() {
    initFakeVtables();
    gdia::game::setDisabledCapabilitiesForTest(0);
    g_createItemFailOnCall = -1;
    g_createItemCalls = 0;
    g_toggleBeamFalseCalls = 0;
    g_toggleBeamTrueCalls = 0;
    auto& a = gdia::game::api();
    a = {};
    a.getMainPlayer = getMainPlayer;
    a.isHardcore = isHardcore;
    a.getObjectId = getObjectId;
    a.getItemClassification = getItemClass;
    a.getPrefixClassification = getPreClass;
    a.getSuffixClassification = getSufClass;
    a.getLevelRequirement = getLevelReq;
    a.hasPetBonus = hasPet;
    a.hasAscendantBonus = hasAsc;
    a.hasRelic = hasRelic;
    a.hasEnchantment = hasEnchant;
    a.contributeRacialBonusDamage = contributeRacial;
    a.actorDetach = fakeActorDetach;
    a.toggleLootBeam = fakeToggleLootBeam;
    a.getReplica = getReplica;
    a.createItem = createItem;
    a.getObjectManager = getObjectManager;
    a.destroyObjectEx = destroyObjectEx;
    a.ctorCharAcc = ctorCharAcc;
    a.dtorCharAcc = dtorCharAcc;
    a.getCharAttributes = getCharAttributes;
    a.charAccGetValue = charAccGetValue;

    gdia::g_engine = &g_fakeEngine;
    gdia::g_worldAlive = 1;
    gdia::g_hardcore = 0;
    gdia::g_updateTid = static_cast<long>(GetCurrentThreadId());
    gdia::filter_rt::setHooksActive(true);
}

void cleanupCreated() {
    for (auto* p : g_createdTempItems) delete p;
    g_createdTempItems.clear();
}

}  // namespace rt_mock

void testRuntimeRegressions20261218() {
    rt_mock::setupApi();
    gdia::filter_rt::tick(gdia::g_engine); // 模拟已进入世界后再开始掉落事件
    char tmpRoot[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmpRoot);
    const std::string rtWorkDir = std::string(tmpRoot) + "gdib_filter_rt_reg_" + std::to_string(GetCurrentProcessId());
    CreateDirectoryA(rtWorkDir.c_str(), nullptr);
    gdia::filter_svc::init(rtWorkDir);
    auto applyCfg = [](const FilterConfig& cfg) {
        gdia::filter_svc::updateConfig([&](FilterConfig& dst) { dst = cfg; });
    };
    const std::string base = "records/items/gearhead/rt_reg_helm.dbr";

    // 模拟真实掉落入口，同一件装备修改通用词缀条件后应立即重新判定。
    {
        FilterConfig cfg;
        cfg.enabled = true;
        cfg.ensureValid();
        GeneralRule rule;
        rule.id = 40;
        rule.action.visibility = VisibilityAction::Show;
        PrecisionCondition affix;
        affix.kind = PrecisionCondition::Kind::Affix;
        affix.affixSlot = AffixSlot::Suffix;
        affix.affixPaths = {"test/post.dbr"};
        rule.conditions.push_back(affix);
        cfg.activeProfile()->generalRules.push_back(rule);
        applyCfg(cfg);
        rt_mock::FakeGameItem drop;
        drop.objId = 200;
        drop.baseRecord = base;
        drop.effClass() = 2;
        drop.suffixRecord = "TEST\\POST.DBR";
        CHECK(gdia::filter_rt::onPassLootFilter(&drop, 0, rt_mock::vanillaOnlyLegendary));
        cfg.activeProfile()->generalRules.front().conditions.front().affixSlot = AffixSlot::Prefix;
        applyCfg(cfg);
        CHECK(!gdia::filter_rt::onPassLootFilter(&drop, 0, rt_mock::vanillaOnlyLegendary));
    }

    // P2-01：小地图 Hook 临时改写品质为传奇（4）后重入 PassLootFilter，原版过滤必须看到真实稀有品质（2）
    {
        FilterConfig cfg;
        cfg.enabled = true;
        cfg.ensureValid();
        auto* prof = cfg.activeProfile();
        prof->fallback = VisibilityAction::Vanilla;
        GeneralRule r;
        r.id = 1;
        r.enabled = true;
        r.qualityMask = QRareNormal | QMonsterMI;
        r.action.visibility = VisibilityAction::Vanilla;
        r.action.minimap = MinimapStyle::Legendary;
        prof->generalRules.push_back(r);
        applyCfg(cfg);

        rt_mock::FakeGameItem rareItem;
        rareItem.objId = 201;
        rareItem.baseRecord = base;
        rareItem.effClass() = 2; // Rare
        rareItem.baseClass() = 2;
        rareItem.preClass() = 0;
        rareItem.sufClass() = 0;

        const bool direct = gdia::filter_rt::onPassLootFilter(&rareItem, 0, rt_mock::vanillaOnlyLegendary);
        rt_mock::g_nestedPassResult = -1;
        rt_mock::g_minimapObservedClass = -1;
        gdia::filter_rt::onAppendDetailMapData(&rareItem, nullptr, rt_mock::origAppendDetailMap);
        CHECK(!direct);
        CHECK(rt_mock::g_nestedPassResult == 0);
        CHECK(rt_mock::g_minimapObservedClass == 4); // 小地图自身仍按传奇样式渲染
        CHECK(rareItem.effClass() == 2);             // 退出后完整恢复原品质
    }

    // P2-02：可选属性接口缺失（dtor 缺失或 getter 缺失）不得把未知值当作 0.0f 命中 <= 100
    {
        FilterConfig cfg;
        cfg.enabled = true;
        cfg.ensureValid();
        auto* prof = cfg.activeProfile();
        prof->fallback = VisibilityAction::Hide;
        PrecisionRule pr;
        pr.id = 10;
        pr.enabled = true;
        pr.primaryBaseRecord = base;
        pr.targetBaseRecords = {base};
        PrecisionCondition c;
        c.kind = PrecisionCondition::Kind::ItemStat;
        c.statId = "hp";
        c.op = CompareOp::Le;
        c.value = 100.0;
        pr.conditions.push_back(c);
        pr.action.visibility = VisibilityAction::Show;
        prof->precisionRules.push_back(pr);
        applyCfg(cfg);

        rt_mock::FakeGameItem drop;
        drop.objId = 202;
        drop.baseRecord = base;
        drop.effClass() = 2;
        drop.baseClass() = 2;
        drop.hpVal = 50.0f;

        auto& a = gdia::game::api();
        // 正常齐全：HP=50 <= 100 -> 命中 Show
        CHECK(gdia::filter_rt::onPassLootFilter(&drop, 0, rt_mock::vanillaOnlyLegendary));

        // 缺失 dtorCharAcc：既不能调用 ctorCharAcc（防泄漏），也不能将未知值视作 0 命中 <= 100
        rt_mock::g_ctorCalls = 0;
        a.dtorCharAcc = nullptr;
        drop.objId = 203;
        CHECK(!gdia::filter_rt::onPassLootFilter(&drop, 0, rt_mock::vanillaOnlyLegendary));
        CHECK(rt_mock::g_ctorCalls == 0);
        a.dtorCharAcc = rt_mock::dtorCharAcc;

        // 缺失 charAccGetValue：不能将未知值视作 0 命中 <= 100
        a.charAccGetValue = nullptr;
        drop.objId = 204;
        CHECK(!gdia::filter_rt::onPassLootFilter(&drop, 0, rt_mock::vanillaOnlyLegendary));
        a.charAccGetValue = rt_mock::charAccGetValue;
    }

    // P1-09 + P2-03：库存极值精确过滤（冷缓存不吞首播音效、热缓存精确放行/静音、同号历史替换后不命中旧属性）
    {
        FilterConfig cfg;
        cfg.enabled = true;
        cfg.ensureValid();
        auto* prof = cfg.activeProfile();
        prof->fallback = VisibilityAction::Hide;
        PrecisionRule pr;
        pr.id = 20;
        pr.enabled = true;
        pr.primaryBaseRecord = base;
        pr.targetBaseRecords = {base};
        PrecisionCondition c;
        c.kind = PrecisionCondition::Kind::ItemStat;
        c.statId = "hp";
        c.op = CompareOp::GtStashMax;
        pr.conditions.push_back(c);
        pr.action.visibility = VisibilityAction::Show;
        pr.action.sound = SoundStyle::Keep;
        prof->precisionRules.push_back(pr);
        applyCfg(cfg);

        // 初始库存：ID 1，HP=10（seed=10）
        gdia::ItemRecord st1;
        st1.id = 1;
        st1.hardcore = false;
        st1.baseRecord = base;
        st1.seed = 10;
        std::string stamp;
        gdia::lib::replaceAll({st1}, stamp);
        gdia::filter_svc::syncStashCounts();

        rt_mock::FakeGameItem drop50;
        drop50.objId = 301;
        drop50.baseRecord = base;
        drop50.effClass() = 2;
        drop50.baseClass() = 2;
        drop50.hpVal = 50.0f;

        // P2-03 冷缓存：仓库极值尚在 Pending，首次掉落音效绝不被临时兜底 Hide 吞掉
        rt_mock::g_soundCalls = 0;
        gdia::filter_rt::onPlayDropSound(&drop50, rt_mock::origPlaySound);
        CHECK(rt_mock::g_soundCalls == 1);

        // 帧初物化完成后（热缓存）：50 > 10 -> Show 且播放音效；5 <= 10 -> Hide 且静音
        gdia::filter_rt::tick(gdia::g_engine);
        CHECK(gdia::filter_rt::onPassLootFilter(&drop50, 0, rt_mock::vanillaOnlyLegendary));
        gdia::filter_rt::onPlayDropSound(&drop50, rt_mock::origPlaySound);
        CHECK(rt_mock::g_soundCalls == 2);

        rt_mock::FakeGameItem drop5 = drop50;
        drop5.objId = 302;
        drop5.hpVal = 5.0f;
        CHECK(!gdia::filter_rt::onPassLootFilter(&drop5, 0, rt_mock::vanillaOnlyLegendary));
        gdia::filter_rt::onPlayDropSound(&drop5, rt_mock::origPlaySound);
        CHECK(rt_mock::g_soundCalls == 2); // 热缓存隐藏 -> 不播

        // P1-09：历史恢复将同号 ID 1 替换为 HP=90（seed=90），同会话内不得复用旧缓存值 10
        gdia::ItemRecord st1New = st1;
        st1New.seed = 90;
        gdia::lib::replaceAll({st1New}, stamp);
        gdia::filter_svc::syncStashCounts();
        // 触发重算并执行帧初物化
        (void)gdia::filter_rt::onPassLootFilter(&drop50, 0, rt_mock::vanillaOnlyLegendary);
        gdia::filter_rt::tick(gdia::g_engine);
        CHECK(!gdia::filter_rt::onPassLootFilter(&drop50, 0, rt_mock::vanillaOnlyLegendary));

        // 反向替换回 HP=10（seed=10）应立即恢复显示
        gdia::lib::replaceAll({st1}, stamp);
        gdia::filter_svc::syncStashCounts();
        (void)gdia::filter_rt::onPassLootFilter(&drop50, 0, rt_mock::vanillaOnlyLegendary);
        gdia::filter_rt::tick(gdia::g_engine);
        CHECK(gdia::filter_rt::onPassLootFilter(&drop50, 0, rt_mock::vanillaOnlyLegendary));

        // P2-03 明确静音规则（热缓存 + SoundStyle::None）必须保持静音
        cfg.activeProfile()->precisionRules[0].action.sound = SoundStyle::None;
        applyCfg(cfg);
        gdia::filter_rt::tick(gdia::g_engine);
        const int beforeMute = rt_mock::g_soundCalls;
        gdia::filter_rt::onPlayDropSound(&drop50, rt_mock::origPlaySound);
        CHECK(rt_mock::g_soundCalls == beforeMute);
    }

    // 2026-12-19 架构优化回归：宠物双布尔门控、ARZ全技能与Mod种族聚合、ContributeRacialBonusDamage、
    // L0/L1样式降级与零+0xB88写入、回填音效屏蔽、完整库存样本门控
    {
        // 准备合成 ARZ v3（基础库 + Mod 库），覆盖全技能（底材 + 飞升）与 Mod 自定义种族标签
        const std::string fakeGameDir = rtWorkDir + "\\fake_game";
        const std::string baseDbDir = fakeGameDir + "\\database";
        const std::string modRootDir = fakeGameDir + "\\mods";
        const std::string modDir = modRootDir + "\\testmod";
        const std::string modDbDir = modDir + "\\database";
        CreateDirectoryA(fakeGameDir.c_str(), nullptr);
        CreateDirectoryA(baseDbDir.c_str(), nullptr);
        CreateDirectoryA(modRootDir.c_str(), nullptr);
        CreateDirectoryA(modDir.c_str(), nullptr);
        CreateDirectoryA(modDbDir.c_str(), nullptr);

        const std::string ascRec = "records/items/ascendant/asc_allskill_test.dbr";
        const std::string baseArzPath = baseDbDir + "\\database.arz";
        const std::string modArzPath = modDbDir + "\\testmod.arz";
        CHECK(synth_arz::writeArzV3(baseArzPath, {
            {base, "ArmorProtective_Head", {
                {"augmentAllLevel", 0, {1}, {}, {}},
                {"racialBonusRace", 2, {}, {}, {"Race012"}},
            }},
            {ascRec, "ItemAscendant", {
                {"augmentAllLevel", 0, {1}, {}, {}},
            }},
        }));
        CHECK(synth_arz::writeArzV3(modArzPath, {
            {base, "ArmorProtective_Head", {
                {"augmentAllLevel", 0, {1}, {}, {}},
                {"racialBonusRace", 2, {}, {}, {"Race012", "ModCustomRace"}},
            }},
        }));
    {
        std::ifstream src(baseArzPath, std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(src)), {});
        src.close();
        auto bad = bytes;
        const uint32_t shortSize = 8;
        memcpy(bad.data() + 8, &shortSize, sizeof(shortSize));
        std::ofstream(baseArzPath, std::ios::binary).write(bad.data(), bad.size());
        gdia::arz::close();
        CHECK(!gdia::arz::openAll(fakeGameDir, "testmod") && !gdia::arz::isOpen());
        std::ofstream(baseArzPath, std::ios::binary).write(bytes.data(), bytes.size());
        CHECK(!gdia::arz::openAll(fakeGameDir, "missing") && !gdia::arz::isOpen());
    }
        CHECK(gdia::arz::openAll(fakeGameDir, "testmod"));
        CHECK(gdia::arz::activeMod() == "testmod");

        // P0-01 + O-10：宠物双布尔门控（HasPetBonus=false && HasAscendantBonus=false -> 零解引用返回 0）
        FilterConfig cfg;
        cfg.enabled = true;
        cfg.ensureValid();
        auto* prof = cfg.activeProfile();
        prof->fallback = VisibilityAction::Hide;
        PrecisionRule pr;
        pr.id = 30;
        pr.enabled = true;
        pr.primaryBaseRecord = base;
        pr.targetBaseRecords = {base};
        PrecisionCondition c;
        c.kind = PrecisionCondition::Kind::ItemStat;
        c.statId = "pet.oa";
        c.op = CompareOp::Ge;
        c.value = 50.0;
        pr.conditions.push_back(c);
        pr.action.visibility = VisibilityAction::Show;
        prof->precisionRules.push_back(pr);
        applyCfg(cfg);

        // 1) 双布尔皆 false：即使 +0x13A0 填毒指针也绝不解引用
        rt_mock::FakeGameItem noPetItem;
        noPetItem.objId = 400;
        noPetItem.baseRecord = base;
        noPetItem.effClass() = 2;
        noPetItem.baseClass() = 2;
        noPetItem.hasPetFlag = false;
        *reinterpret_cast<uintptr_t*>(noPetItem.raw + 0x13A0) = 0xDEADBEEF;
        rt_mock::g_petAttrCalls = 0;
        CHECK(!gdia::filter_rt::onPassLootFilter(&noPetItem, 0, rt_mock::vanillaOnlyLegendary));
        CHECK(rt_mock::g_petAttrCalls == 0);

        // 2) HasPetBonus=true：传入 1-based level=1 并命中
        rt_mock::FakePetBonus petBonus{};
        petBonus.pak.vtable = rt_mock::g_fakePakVt;
        petBonus.pak.oaVal = 75.0f;
        void* petVecArr[1] = {&petBonus};

        rt_mock::FakeGameItem petItem;
        petItem.objId = 401;
        petItem.baseRecord = base;
        petItem.effClass() = 2;
        petItem.baseClass() = 2;
        petItem.hasPetFlag = true;
        void** petVecSlot = reinterpret_cast<void**>(petItem.raw + 0x13A0);
        petVecSlot[0] = &petVecArr[0];
        petVecSlot[1] = &petVecArr[1];
        petVecSlot[2] = &petVecArr[1];

        rt_mock::g_lastPetAttrLevel = 9999;
        rt_mock::g_petAttrCalls = 0;
        CHECK(gdia::filter_rt::onPassLootFilter(&petItem, 0, rt_mock::vanillaOnlyLegendary));
        CHECK(rt_mock::g_petAttrCalls > 0);
        CHECK(rt_mock::g_lastPetAttrLevel == 1u);

        // 3) 关闭 CapFilterStatsLayout 后宠物读取退回 Unavailable（不得解引用，且触发 unresolved 保护）
        gdia::game::setDisabledCapabilitiesForTest(gdia::game::abi::CapFilterStatsLayout);
        rt_mock::g_petAttrCalls = 0;
        petItem.objId = 4011;
        // fallback=Hide 但 unresolved 保护使其退回 Vanilla（对于非传奇装备 vanillaOnlyLegendary 返回 false）
        CHECK(!gdia::filter_rt::onPassLootFilter(&petItem, 0, rt_mock::vanillaOnlyLegendary));
        CHECK(rt_mock::g_petAttrCalls == 0);
        gdia::game::setDisabledCapabilitiesForTest(0);

        auto makeStatCond = [](const char* statId, CompareOp op, double val) {
            PrecisionCondition cond;
            cond.kind = PrecisionCondition::Kind::ItemStat;
            cond.statId = statId;
            cond.op = op;
            cond.value = val;
            return cond;
        };

        // P1-01 + O-08 + O-09：飞升宠物(+0x1568) + ContributeRacialBonusDamage(含 Mod 种族) + ARZ 全技能(+1 底材 +1 飞升 = +2)
        FilterConfig ascCfg;
        ascCfg.enabled = true;
        ascCfg.ensureValid();
        auto* ascProf = ascCfg.activeProfile();
        ascProf->fallback = VisibilityAction::Hide;
        PrecisionRule ascRule;
        ascRule.id = 31;
        ascRule.enabled = true;
        ascRule.primaryBaseRecord = base;
        ascRule.targetBaseRecords = {base};
        ascRule.conditions = {
            makeStatCond("pet.oa", CompareOp::Ge, 100.0),
            makeStatCond("racial_dmg.beast", CompareOp::Ge, 12.0),
            makeStatCond("racial_dmg.any", CompareOp::Ge, 20.0),
            makeStatCond("skills.all", CompareOp::Ge, 2.0),
        };
        ascRule.action.visibility = VisibilityAction::Show;
        ascProf->precisionRules.push_back(ascRule);
        applyCfg(ascCfg);

        rt_mock::FakePetBonus ascPet{};
        ascPet.pak.vtable = rt_mock::g_fakePakVt;
        ascPet.pak.oaVal = 120.0f;
        rt_mock::FakeAscendantBonus ascBonus{};
        *reinterpret_cast<void**>(ascBonus.raw + 0x5B8) = &ascPet;

        rt_mock::FakeGameItem ascItem;
        ascItem.objId = 402;
        ascItem.baseRecord = base;
        ascItem.asc1Record = ascRec;
        ascItem.effClass() = 2;
        ascItem.baseClass() = 2;
        ascItem.racialPct["Race012"] = 15.0f;
        ascItem.racialPct["ModCustomRace"] = 25.0f;  // 仅存在于 Mod ARZ，验证 racial_dmg.any 自动聚合 Mod 种族
        *reinterpret_cast<void**>(ascItem.raw + 0x1568) = &ascBonus;

        CHECK(gdia::filter_rt::onPassLootFilter(&ascItem, 0, rt_mock::vanillaOnlyLegendary));

        // HasRelic=true 时种族伤害必须降级不可用，不得把镶嵌物带来的伤害算成裸装
        rt_mock::FakeGameItem relicItem = ascItem;
        relicItem.objId = 4021;
        relicItem.hasRelicFlag = true;
        CHECK(!gdia::filter_rt::onPassLootFilter(&relicItem, 0, rt_mock::vanillaOnlyLegendary));

        // 未知底材（ARZ 中无此记录）查询 skills.all 必须返回 Unavailable，而非 0（防 <= 0 误杀）
        {
            FilterConfig missingSkillCfg;
            missingSkillCfg.enabled = true;
            missingSkillCfg.ensureValid();
            PrecisionRule mr;
            mr.id = 32;
            mr.enabled = true;
            mr.primaryBaseRecord = "records/items/gearhead/not_in_arz.dbr";
            mr.targetBaseRecords = {mr.primaryBaseRecord};
            mr.conditions.push_back(makeStatCond("skills.all", CompareOp::Le, 0.0));
            mr.action.visibility = VisibilityAction::Show;
            missingSkillCfg.activeProfile()->fallback = VisibilityAction::Hide;
            missingSkillCfg.activeProfile()->precisionRules.push_back(mr);
            applyCfg(missingSkillCfg);

            rt_mock::FakeGameItem missingRecItem;
            missingRecItem.objId = 4022;
            missingRecItem.baseRecord = "records/items/gearhead/not_in_arz.dbr";
            missingRecItem.effClass() = 2;
            missingRecItem.baseClass() = 2;
            CHECK(!gdia::filter_rt::onPassLootFilter(&missingRecItem, 0, rt_mock::vanillaOnlyLegendary));
            applyCfg(ascCfg);
            // 恢复 ascCfg 会刷新配置版本号，先热身一次使 ascItem 进入评估缓存
            CHECK(gdia::filter_rt::onPassLootFilter(&ascItem, 0, rt_mock::vanillaOnlyLegendary));
        }

        // P2-01：onPickup 先执行 orig（期间 CreateBeamEnd 命中缓存不复活），结束后再擦除缓存
        rt_mock::g_beamEndOrigCalls = 0;
        rt_mock::g_petAttrCalls = 0;
        gdia::filter_rt::onPickup(&ascItem, &rt_mock::g_fakePlayer, rt_mock::origOnPickupWithBeamEnd);
        CHECK(rt_mock::g_petAttrCalls == 0); // CreateBeamEnd 命中既有缓存，未重复求值
        // 拾取结束后缓存已被清理：再次调用 PassLootFilter 会重新求值
        CHECK(gdia::filter_rt::onPassLootFilter(&ascItem, 0, rt_mock::vanillaOnlyLegendary));
        CHECK(rt_mock::g_petAttrCalls > 0);

        // P2-04 + O-04 + O-07：隐藏装备或关闭光柱时：
        // 1) 调用 ToggleLootBeam(false) + 具名 Engine.dll!Actor::Detach + DestroyObjectEx 回收 +0xB78/+0xB70
        // 2) 绝对不修改 Item+0xB88（永久保持哨兵值 0x5A）
        rt_mock::FakeBeamActor startBeam{0, false};
        rt_mock::FakeBeamActor loopBeam{0, false};
        rt_mock::FakeGameItem hideItem;
        hideItem.objId = 403;
        hideItem.baseRecord = "records/items/gearhead/unmatched_hide.dbr";
        hideItem.effClass() = 2;
        hideItem.baseClass() = 2;
        hideItem.raw[0xB88] = 0x5Au;
        *reinterpret_cast<void**>(hideItem.raw + 0xB70) = &startBeam;
        *reinterpret_cast<void**>(hideItem.raw + 0xB78) = &loopBeam;
        rt_mock::g_destroyedObjs.clear();
        rt_mock::g_toggleBeamFalseCalls = 0;
    {
        auto& a = gdia::game::api();
        const auto manager = a.getObjectManager;
        const auto detach = a.actorDetach;
        const auto destroy = a.destroyObjectEx;
        const int created = rt_mock::g_createItemCalls;
        gdia::ItemRecord sample;
        sample.baseRecord = base;
        a.getObjectManager = []() -> void* { return nullptr; };
        CHECK(!gdia::game::ports::createTempItem(sample));
        gdia::filter_rt::onCreateBeamLoop(&hideItem, [](void*) {});
        CHECK(loopBeam.detachCalls == 0 && startBeam.detachCalls == 0);
        a.getObjectManager = manager;
        a.actorDetach = nullptr;
        gdia::filter_rt::onCreateBeamLoop(&hideItem, [](void*) {});
        CHECK(*reinterpret_cast<void**>(hideItem.raw + 0xB78) == &loopBeam);
        a.actorDetach = detach;
        a.destroyObjectEx = nullptr;
        CHECK(!gdia::game::ports::createTempItem(sample) && created == rt_mock::g_createItemCalls);
        a.destroyObjectEx = destroy;
    }
        gdia::filter_rt::onCreateBeamLoop(&hideItem, [](void*) {});
        CHECK(hideItem.raw[0xB88] == 0x5Au);  // 严禁写 +0xB88
        CHECK(startBeam.detachCalls == 1);
        CHECK(loopBeam.detachCalls == 1);
        CHECK(*reinterpret_cast<void**>(hideItem.raw + 0xB70) == nullptr);
        CHECK(*reinterpret_cast<void**>(hideItem.raw + 0xB78) == nullptr);
        bool destroyedStart = false, destroyedLoop = false;
        for (void* p : rt_mock::g_destroyedObjs) {
            if (p == &startBeam) destroyedStart = true;
            if (p == &loopBeam) destroyedLoop = true;
        }
        CHECK(destroyedStart && destroyedLoop);
        // L0 ToggleLootBeam(true) 被拦截转为原版 ToggleLootBeam(false) 且不写 +0xB88
        gdia::filter_rt::onToggleLootBeam(&hideItem, true, rt_mock::fakeToggleLootBeam);
        CHECK(rt_mock::g_toggleBeamFalseCalls == 1);
        CHECK(hideItem.raw[0xB88] == 0x5Au);

        // O-13：禁用 CapFilterVisualOverride 后，L1 自定义光柱/小地图换色安全退化为 Keep（零写入 0x878..0x884），L0 仍正常
        {
            FilterConfig visCfg;
            visCfg.enabled = true;
            visCfg.ensureValid();
            GeneralRule vr;
            vr.id = 40;
            vr.enabled = true;
            vr.qualityMask = QMonsterMI;
            vr.action = {VisibilityAction::Show, BeamStyle::Legendary, MinimapStyle::Legendary, SoundStyle::None};
            visCfg.activeProfile()->generalRules.push_back(vr);
            applyCfg(visCfg);

            gdia::game::setDisabledCapabilitiesForTest(gdia::game::abi::CapFilterVisualOverride);
            rt_mock::FakeGameItem miItem;
            miItem.objId = 404;
            miItem.baseRecord = base;
            miItem.effClass() = 2;
            miItem.baseClass() = 2;
            miItem.raw[0xB88] = 0xA5u;
            rt_mock::g_minimapObservedClass = -1;
            gdia::filter_rt::onAppendDetailMapData(&miItem, nullptr, rt_mock::origAppendDetailMap);
            CHECK(rt_mock::g_minimapObservedClass == 2);  // 未改写 0x878..0x884
            CHECK(miItem.raw[0xB88] == 0xA5u);
            // L0 显示与静音仍然生效
            CHECK(gdia::filter_rt::onPassLootFilter(&miItem, 0, rt_mock::vanillaOnlyLegendary));
            const int beforeMute = rt_mock::g_soundCalls;
            gdia::filter_rt::onPlayDropSound(&miItem, rt_mock::origPlaySound);
            CHECK(rt_mock::g_soundCalls == beforeMute);
            // G06：回填音效屏蔽（ScopedSuppressDropSoundFilter）放行原版音效而不走过滤拦截
            {
                gdia::game::ports::ScopedSuppressDropSoundFilter suppress;
                gdia::filter_rt::onPlayDropSound(&miItem, rt_mock::origPlaySound);
            }
            CHECK(rt_mock::g_soundCalls == beforeMute + 1);
            gdia::game::setDisabledCapabilitiesForTest(0);
        auto& api = gdia::game::api();
        static int observedClass = -1;
        static rt_mock::FakeBeamActor beam{};
        api.createBeamLoop = [](void* ptr) {
            auto& item = *static_cast<rt_mock::FakeGameItem*>(ptr);
            observedClass = item.effClass();
            *reinterpret_cast<void**>(item.raw + 0xB78) = &beam;
        };
        auto detach = api.actorDetach;
        api.actorDetach = nullptr;
        gdia::filter_rt::onCreateBeamLoop(&miItem, api.createBeamLoop);
        CHECK(observedClass == 2 && beam.detachCalls == 0);
        api.actorDetach = detach;
        gdia::filter_rt::onCreateBeamLoop(&miItem, api.createBeamLoop);
        CHECK(observedClass == gdia::game::abi::enumBridge().beamStyleToGameClass(BeamStyle::Legendary));
        CHECK(beam.detachCalls == 1 && miItem.effClass() == 2 && miItem.baseClass() == 2);
        CHECK(miItem.raw[0xB88] == 0xA5u);
        *reinterpret_cast<void**>(miItem.raw + 0xB70) = &beam;
        CHECK(gdia::game::ports::destroyBeamOnItem(&miItem) && beam.detachCalls == 2);
        api.createBeamLoop = nullptr;
        }

        // O-11：完整库存样本门控——同底材 2 件库存中有 1 件 CreateItem 失败时，必须标 Unavailable（不得只按剩余 1 件下判断）
        {
            FilterConfig stCfg;
            stCfg.enabled = true;
            stCfg.ensureValid();
            stCfg.activeProfile()->fallback = VisibilityAction::Hide;
            PrecisionRule sr;
            sr.id = 50;
            sr.enabled = true;
            sr.primaryBaseRecord = base;
            sr.targetBaseRecords = {base};
            sr.conditions.push_back(makeStatCond("hp", CompareOp::GtStashMax, 0.0));
            sr.action.visibility = VisibilityAction::Show;
            stCfg.activeProfile()->precisionRules.push_back(sr);
            applyCfg(stCfg);

            gdia::ItemRecord rA, rB;
            rA.id = 10; rA.hardcore = false; rA.mod = ""; rA.baseRecord = base; rA.seed = 10;
            rB.id = 11; rB.hardcore = false; rB.mod = ""; rB.baseRecord = base; rB.seed = 999;
            std::string stamp;
            gdia::lib::replaceAll({rA, rB}, stamp);
            gdia::filter_svc::syncStashCounts();

            // 模拟第 2 件 CreateItem 失败（如果错误把 max 当成 10，drop50 就会被误判 Show！）
            rt_mock::g_createItemCalls = 0;
            rt_mock::g_createItemFailOnCall = 2;
            rt_mock::FakeGameItem drop50;
            drop50.objId = 405;
            drop50.baseRecord = base;
            drop50.effClass() = 2;
            drop50.baseClass() = 2;
            drop50.hpVal = 50.0f;
            (void)gdia::filter_rt::onPassLootFilter(&drop50, 0, rt_mock::vanillaOnlyLegendary);
            gdia::filter_rt::tick(gdia::g_engine);
            CHECK(!gdia::filter_rt::onPassLootFilter(&drop50, 0, rt_mock::vanillaOnlyLegendary));
            rt_mock::g_createItemFailOnCall = -1;
        }

        // 清理临时 ARZ 文件
        gdia::arz::close();
        DeleteFileA(modArzPath.c_str());
        DeleteFileA(baseArzPath.c_str());
        RemoveDirectoryA(modDbDir.c_str());
        RemoveDirectoryA(modDir.c_str());
        RemoveDirectoryA(modRootDir.c_str());
        RemoveDirectoryA(baseDbDir.c_str());
        RemoveDirectoryA(fakeGameDir.c_str());
    }

    // 最后模拟创建后管理器消失。故障锁在进程内不可重置。
    {
        gdia::ItemRecord record;
        record.baseRecord = base;
        record.stackSize = 1;
        auto& api = gdia::game::api();
        gdia::game::setDisabledCapabilitiesForTest(gdia::game::abi::CapObjectLifecycle);
        CHECK(!gdia::game::ports::createTempItem(record));
        gdia::game::setDisabledCapabilitiesForTest(0);
        const auto count = rt_mock::g_destroyedObjs.size();
        auto sent = gdia::game::ports::createTempItem(record);
        CHECK(sent.release() && !sent.reset() && count == rt_mock::g_destroyedObjs.size());
        auto temp = gdia::game::ports::createTempItem(record);
        CHECK(temp.reset() && rt_mock::g_destroyedObjs.size() == count + 1);
        auto lost = gdia::game::ports::createTempItem(record);
        CHECK(lost.get());
        api.getObjectManager = nullptr;
        CHECK(!lost.reset());
        api.getObjectManager = rt_mock::getObjectManager;
        const int created = rt_mock::g_createItemCalls;
        CHECK(!gdia::game::ports::createTempItem(record) && rt_mock::g_createItemCalls == created);
    }
    gdia::filter_rt::setHooksActive(false);
    rt_mock::cleanupCreated();
    DeleteFileA((rtWorkDir + "\\filter_rules.json").c_str());
    RemoveDirectoryA(rtWorkDir.c_str());
}

}  // namespace

int main() {
    testGeneralRulesAndOrdering();
    testGeneralAffixes();
    testPrecisionRulesAndShortCircuit();
    testStashStatBoundsAndLanguageIndependence();
    testJsonRoundTrip();
    testNormalHardcoreIsolationAndPersistence();
    testRuntimeRegressions20261218();

    std::printf("装备过滤离线测试完成：通过 %d 项，失败 %d 项\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
