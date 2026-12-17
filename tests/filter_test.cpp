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
    StashStatBounds stashStatBounds(const StatSpec& spec) override {
        auto it = stashBounds.find(spec.id);
        return it == stashBounds.end() ? StashStatBounds{} : it->second;
    }
};

// 1) 通用规则 5 项条件 + 品质互斥清晰性 + 手动顺序优先级 + 启用/停用 + 兜底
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

    // 1.5) Pending / Unavailable 状态严格区分于 Empty，不得误判空仓放行
    MockItem pendingItem = item;
    pendingItem.stashBounds["oa"] = {0, 0.0f, 0.0f, StashStatStatus::Pending};
    dec = evaluate(cp, pendingItem, &idx);
    CHECK(!dec.matched && dec.deferred);

    MockItem unavailItem = item;
    unavailItem.stashBounds["oa"] = {0, 0.0f, 0.0f, StashStatStatus::Unavailable};
    dec = evaluate(cp, unavailItem, &idx);
    CHECK(!dec.matched && !dec.deferred);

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
        g.action.visibility = VisibilityAction::Show;
        g.action.beam = BeamStyle::Legendary;
        cfg.activeProfile()->generalRules.push_back(g);
    }));
    gdia::filter_svc::init(workDir);
    CHECK(gdia::filter_svc::isEnabled());
    const auto reloaded = gdia::filter_svc::configSnapshot();
    CHECK(reloaded.activeProfile()->generalRules.size() == 1);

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

        cat.entries = {base1, af1};
        cat.pools.push_back({baseA, "tbl_pre", "src_boss", gdia::codex::Slot::RarePrefix, {1, 200, 10}});
        cat.members.push_back({"tbl_pre", af1.path, {1, 200, 10}});

        gdia::codex::Database db;
        CHECK(db.open(codexPath));
        CHECK(db.replace(cat, "stamp_zh1"));
    }

    gdia::filter_svc::loadCodexIndexFromPath(codexPath);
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

}  // namespace

int main() {
    testGeneralRulesAndOrdering();
    testPrecisionRulesAndShortCircuit();
    testStashStatBoundsAndLanguageIndependence();
    testJsonRoundTrip();
    testNormalHardcoreIsolationAndPersistence();

    std::printf("装备过滤离线测试完成：通过 %d 项，失败 %d 项\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
