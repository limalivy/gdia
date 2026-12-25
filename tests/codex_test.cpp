#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <string>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "core/codex_localization.h"
#include "core/text.h"
#include "platform/arc.h"
#include "platform/codex_store.h"

// 离线测试只加载图鉴的资料读取器，不打开 GDIB 的真实装备库。
namespace gdia::lib {
std::shared_ptr<const ItemList> snapshot(uint64_t*) { return {}; }
}
namespace gdia {
void logf(const char*, ...) {}
}

namespace {

using namespace gdia::codex;
using gdia::ItemList;
using gdia::ItemRecord;

int passed = 0, failed = 0;
void check(bool ok, const char* expression, int line) {
    if (ok) ++passed;
    else { ++failed; std::printf("FAIL %d: %s\n", line, expression); }
}
#define CHECK(expr) check((expr), #expr, __LINE__)

const char* ring = "records/items/gearaccessories/rings/synthetic_01.dbr";
const char* ring2 = "records/items/gearaccessories/rings/synthetic_02.dbr";
const char* noLoot = "records/items/gearaccessories/rings/synthetic_unreferenced.dbr";
const char* epic = "records/items/gearaccessories/rings/synthetic_epic.dbr";
const char* prefix = "records/items/lootaffixes/prefix/synthetic_01.dbr";
const char* suffix = "records/items/lootaffixes/suffix/synthetic_02.dbr";
const char* tooHigh = "records/items/lootaffixes/prefix/synthetic_03.dbr";
const char* pool = "records/items/randomizertables/synthetic_pool.dbr";
const char* setPath = "records/items/lootsets/synthetic_set.dbr";
const char* lootPath = "records/items/loottables/synthetic_01.dbr";
const char* formulaPath = "records/items/crafting/synthetic_recipe.dbr";
const char* derivedFormulaPath = "records/items/crafting/synthetic_derived_recipe.dbr";
const char* monsterPath = "records/creatures/enemies/synthetic_boss.dbr";
const char* ascensionPath = "records/items/crafting/blueprints/ascension/synthetic.dbr";
const char* crafterPath = "records/creatures/npcs/merchants/synthetic_smith.dbr";

Fields item(const char* tag, int level) {
    Fields f;
    f.strings["itemNameTag"] = {tag};
    f.numbers["levelRequirement"] = {static_cast<double>(level)};
    f.numbers["itemLevel"] = {static_cast<double>(level) + 2};
    f.numbers["offensiveFireModifier"] = {15};
    return f;
}

Catalog fixture() {
    Tags tags;
    addTags(tags, "\xef\xbb\xbf" "# 注释\r\ntagItem=火焰戒指\r\ntagHidden=隐藏戒指\r\n"
                  "tagEpic=史诗戒指\ntagPrefix=[ms]^g炽热的[fs]炽热\n"
                  "tagSuffix=余烬之\ntagHigh=耀眼的\ntagSet=测试套装\n"
                  "tagRecipe=设计图：试验戒指\ntagBoss=合成怪物\ntagSmith=测试铁匠\n");
    Builder b(tags, true);
    b.add(ring, "ArmorJewelry_Ring", item("tagItem", 15));
    auto high = item("tagItem", 80);
    high.numbers["offensiveFireModifier"] = {70};
    high.strings["itemSetName"] = {setPath};
    b.add(ring2, "ArmorJewelry_Ring", high);
    b.add(noLoot, "ArmorJewelry_Ring", item("tagHidden", 94));
    auto unique = item("tagEpic", 50);
    unique.strings["itemClassification"] = {"Epic"};
    unique.strings["itemSetName"] = {setPath};
    b.add(epic, "ArmorJewelry_Ring", unique);
    for (auto path : {"records/items/enemygear/skip.dbr", "records/items/sandbox/skip.dbr",
                      "records/items/transmutes/skip.dbr"})
        b.add(path, "ArmorJewelry_Ring", unique);
    Fields set;
    set.strings["setName"] = {"tagSet"};
    set.numbers["characterLife"] = {0, 100};
    b.add(setPath, "", set);

    Fields affix;
    affix.strings["lootRandomizerName"] = {"tagPrefix"};
    affix.strings["itemClassification"] = {"Rare"};
    affix.numbers["lootRandomizerJitter"] = {15};
    affix.numbers["offensiveFireModifier"] = {35};
    b.add(prefix, "LootRandomizer", affix);
    affix.strings["lootRandomizerName"] = {"tagSuffix"};
    b.add(suffix, "LootRandomizer", affix);
    affix.strings["lootRandomizerName"] = {"tagHigh"};
    b.add(tooHigh, "LootRandomizer", affix);

    Fields member;
    member.strings["randomizerName1"] = {prefix};
    member.strings["randomizerName2"] = {tooHigh};
    member.strings["randomizerName3"] = {suffix};
    member.numbers["randomizerLevelMin1"] = {22};
    member.numbers["randomizerLevelMax1"] = {94};
    member.numbers["randomizerWeight1"] = {500};
    member.numbers["randomizerLevelMin2"] = {98};
    member.numbers["randomizerWeight2"] = {2};
    member.numbers["randomizerWeight3"] = {0};
    b.add(pool, "LootRandomizerTable", member);

    Fields dyn;
    dyn.strings["lootName1"] = {ring};
    dyn.strings["lootName2"] = {ring2};
    dyn.strings["rarePrefixTableName1"] = {pool};
    dyn.numbers["rarePrefixTableWeight1"] = {2000};
    dyn.numbers["rarePrefixTableLevelMin1"] = {50};
    dyn.numbers["rarePrefixTableLevelMax1"] = {96};
    dyn.numbers["rarePrefixOnly"] = {900};
    b.add(lootPath, "LootItemTable_DynWeight", dyn);
    dyn.strings["lootName1"] = {epic};
    dyn.strings.erase("lootName2");
    dyn.numbers["rarePrefixOnly"] = {0};
    dyn.numbers["noPrefixNoSuffix"] = {10000};
    b.add("records/items/loottables/synthetic_02.dbr", "LootItemTable_DynWeight", dyn);

    Fields recipe;
    recipe.strings["offhandTablesAffix"] = {pool};
    recipe.numbers["affixWeight"] = {100};
    b.add(ascensionPath, "ItemAscensionFormula", recipe);
    Fields crafter;
    crafter.strings["description"] = {"tagSmith"};
    crafter.strings["enhancementTable"] = {pool};
    b.add(crafterPath, "NpcCrafter", crafter);

    Fields monster;
    monster.strings["description"] = {"tagBoss"};
    monster.strings["lootName1"] = {lootPath};
    b.add(monsterPath, "Monster", monster);
    Fields formula;
    formula.strings["description"] = {"tagRecipe"};
    formula.strings["artifactName"] = {ring2};
    b.add(formulaPath, "ItemArtifactFormula", formula);
    formula.strings.erase("description");
    b.add(derivedFormulaPath, "ItemArtifactFormula", formula);
    return b.finish();
}

void testModel() {
    auto low = rollRange(1, 20, 0, true);
    CHECK(low.low == 1 && low.high == 2);
    auto minStep = rollRange(3, 20, 0, true);
    CHECK(minStep.low == 2 && minStep.high == 4);
    auto negative = rollRange(-6, 20, 0, true);
    CHECK(negative.low == -7 && negative.high == -5);
    auto scaled = rollRange(130, 20, 40, true);
    CHECK(scaled.low == 145 && scaled.high == 218);
    auto speed = rollRange(3, 15, 0, false);
    CHECK(std::abs(speed.low - 2.55) < 1e-5 && std::abs(speed.high - 3.45) < 1e-5);
    CHECK(canonical("Records\\Items\\Test.DBR") == "records/items/test.dbr");
    CHECK(cleanName("[ms]^g炽热的[fs]炽热") == "炽热的");
    CHECK(cleanName("[MS]炽热$[FS]次选") == "炽热");

    // 验证 addTags：支持 key 两侧空白裁剪、\r 换行与空值覆盖（如 DLC/MOD 清空原版词条）
    Tags t;
    addTags(t, "tagA = Old\rtagB=Val\r\n  # tagComment=Ignore\ntagA=\n");
    CHECK(t["taga"].empty());
    CHECK(t["tagb"] == "Val");
    CHECK(t.count("tagcomment") == 0);

    // 验证 propertyUnit / formatProperty 权威单位（修复 10% CDR 变 10 秒、固定降抗变 % 等 P0 单位 Bug）
    CHECK(std::string(propertyUnit("skillCooldownReduction")) == "%");
    CHECK(std::string(propertyUnit("characterDefensiveBlockRecoveryReduction")) == "%");
    CHECK(std::string(propertyUnit("offensiveTotalResistanceReductionAbsoluteMin")) == "");
    CHECK(std::string(propertyUnit("offensiveElementalResistanceReductionAbsoluteMin")) == "");
    CHECK(std::string(propertyUnit("offensiveLifeLeechMin")) == "%");
    CHECK(std::string(propertyUnit("skillManaCostReduction")) == "%");
    CHECK(std::string(propertyUnit("skillComboChargeSpendReduction")) == "%");
    CHECK(std::string(propertyUnit("offensiveSlowTotalSpeedMin")) == "%");
    CHECK(std::string(propertyUnit("characterIncreasedExperience")) == "%");
    CHECK(std::string(propertyUnit("defensiveReflect")) == "%");
    CHECK(std::string(propertyUnit("characterGlobalReqReduction")) == "%");
    CHECK(std::string(propertyUnit("characterLevelReqReduction")) == "");
    CHECK(std::string(propertyUnit("blockAbsorption[2]")) == "%");
    CHECK(std::string(propertyUnit("petBonusName.offensivePierceRatioMin")) == "%");
    CHECK(std::string(propertyUnit("offensiveStunMin")) == " 秒");
    CHECK(std::string(propertyUnit("defensiveFireDuration")) == "%");
    CHECK(std::string(propertyUnit("characterLifeRegen")) == "/秒");
    CHECK(std::string(propertyUnit("blockRecoveryTime")) == " 秒");
    CHECK(std::string(propertyUnit("skillTargetRadius")) == " 米");
    CHECK(std::string(propertyUnit("characterBaseAttackSpeed")) == " 次/秒");

    Property cdrProp{"skillCooldownReduction", "技能冷却缩减", {}, {10, 10}, true};
    CHECK(formatProperty(cdrProp) == "10%");
    Property flatRrProp{"offensiveTotalResistanceReductionAbsoluteMin", "降低所有抗性（固定值）", {}, {25, 25}, true};
    CHECK(formatProperty(flatRrProp) == "25");
    Property stunProp{"offensiveStunMin", "晕眩", {}, {1.5, 1.5}, true};
    CHECK(formatProperty(stunProp) == "1.5 秒");
}

void testDatabase() {
    const auto catalog = fixture();
    CHECK(catalog.entries.size() == 7);
    CHECK(catalog.pools.size() == 2);
    CHECK(catalog.members.size() == 2);
    Database db;
    CHECK(db.open(":memory:"));
    CHECK(db.replace(catalog, "example"));
    CHECK(db.matches("example") && !db.matches("stale"));
    auto broken = catalog;
    broken.entries.push_back(broken.entries.front());
    CHECK(!db.replace(broken, "duplicate") && db.matches("example"));

    auto normal = std::make_shared<ItemRecord>();
    normal->baseRecord = ring2;
    auto hardcore = std::make_shared<ItemRecord>(*normal);
    hardcore->hardcore = true;
    auto returned = std::make_shared<ItemRecord>(*normal);
    returned->returnState = gdia::ReturnState::Returned;
    CHECK(db.setOwnership({normal, hardcore, returned}, false));
    Query q;
    Page page;
    CHECK(db.read(q, page));
    CHECK(page.total == 2 && page.rows.size() == 2 && page.selected.path == ring2);
    CHECK(page.rows.front().tiers == 2 && page.rows.front().lowest == 15 && page.rows.front().highest == 80);
    CHECK(page.selected.owned == 1 && page.tiers.size() == 2);
    CHECK(page.setPieces.size() == 1 && page.setPieces.front().path == epic);
    CHECK(page.setProperties.size() == 1 && page.setProperties.front().range.low == 100);
    CHECK(page.links.size() == 1 && page.links.front().row.path == prefix);
    const auto sourceIs = [&](std::string_view record, std::string_view label, std::string_view name) {
        return std::any_of(page.sources.begin(), page.sources.end(), [&](const auto& source) {
            return source.record == record && source.label == label && source.name == name;
        });
    };
    CHECK(sourceIs(formulaPath, "锻造配方", "设计图：试验戒指"));
    CHECK(sourceIs(derivedFormulaPath, "锻造配方", "火焰戒指配方"));
    CHECK(sourceIs(monsterPath, "怪物", "合成怪物"));
    CHECK(!sourceIs(lootPath, "掉落表", "装备掉落表"));
    if (!page.links.empty())
        CHECK(page.links.front().band.low == 50 && page.links.front().band.high == 94 &&
              page.links.front().band.weight == 2000 && page.links.front().memberWeight == 500 &&
              page.links.front().sourceName == "合成怪物掉落池" && page.links.front().tableName == "测试铁匠奖励池");
    q.selection = epic;
    CHECK(db.read(q, page) && page.links.empty());
    q.selection.clear();
    q.filter.name = "hyjz";
    CHECK(db.read(q, page) && page.total == 1);
    q.filter.name = "huoyanjiezhi";
    q.filter.grouped = false;
    CHECK(db.read(q, page) && page.total == 2);
    q.filter.stat = "火焰伤害";
    q.filter.withRange = true;
    q.filter.low = 18; q.filter.high = 22;
    CHECK(db.read(q, page) && page.total == 1 && page.selected.path == ring);
    q.filter.withRange = false;
    q.filter.stat.clear();
    q.filter.unowned = true;
    CHECK(db.read(q, page) && page.total == 1 && page.selected.path == ring);
    // 合并同款时按家族维度汇总拥有数：拥有高档 ring2 时整个火焰戒指家族视为已拥有，未拥有筛选仅剩 epic
    q.filter.name.clear();
    q.filter.grouped = true;
    CHECK(db.read(q, page) && page.total == 1 && page.selected.path == epic);
    // MOD 隔离：给 "modA" 入库 epic，不应污染主线（""）的拥有统计
    auto modOwned = std::make_shared<ItemRecord>();
    modOwned->baseRecord = epic;
    modOwned->mod = "modA";
    CHECK(db.setOwnership({normal, hardcore, returned, modOwned}, false, ""));
    CHECK(db.read(q, page) && page.total == 1 && page.selected.path == epic);
    CHECK(db.setOwnership({normal, hardcore, returned, modOwned}, false, "modA"));
    CHECK(db.read(q, page) && page.total == 1 && page.selected.path == ring2);
    CHECK(db.setOwnership({normal, hardcore, returned}, false, ""));
    q = {};
    q.filter.showHidden = true;
    CHECK(db.read(q, page) && page.total == 3);

    q = {};
    q.filter.pageKind = 1;
    q.filter.name = "炽热";
    q.selection = prefix;
    CHECK(db.read(q, page) && page.total == 1 && page.selected.level == 22);
    CHECK(page.applicable.size() == 2 && page.links.size() == 2);
    CHECK(sourceIs(ascensionPath, "飞升配方", "装备飞升配方"));
    CHECK(sourceIs(crafterPath, "铁匠", "测试铁匠"));
    q.filter.slot = "戒指";
    CHECK(db.read(q, page) && page.total == 1);
    q.filter.slot = "单手剑";
    CHECK(db.read(q, page) && page.total == 0);
    q.filter.slot = "副手";
    CHECK(db.read(q, page) && page.total == 1);
    q.filter.slot.clear();
    CHECK(!db.read(q, page, nullptr, [] { return true; }) && db.read(q, page));
}

void testLocalizedDetails() {
    constexpr auto wrapper = "records/skills/itemskills/synthetic_cast.dbr";
    constexpr auto buff = "records/skills/itemskills/synthetic_buff.dbr";
    constexpr auto modifier = "records/skills/itemskills/synthetic_modifier.dbr";
    constexpr auto controller = "records/controllers/itemskills/synthetic_controller.dbr";
    Tags tags;
    addTags(tags, "tagItem=试验戒指\ntagBuff=合成技能\ntagBuffDesc=一段中文说明\n");
    Builder builder(tags, true);
    Fields trigger;
    trigger.strings["triggerType"] = {"LowHealth"};
    trigger.strings["targetType"] = {"Ally"};
    trigger.numbers["triggerParam"] = {35};
    trigger.numbers["chanceToRun"] = {25};
    CHECK(wantsRecord(controller, ""));
    builder.add(controller, "", trigger);

    Fields link;
    link.strings["buffSkillName"] = {buff};
    builder.add(wrapper, "Skill_AttackBuff", link);
    Fields effect;
    effect.strings["skillDisplayName"] = {"tagBuff"};
    effect.strings["skillBaseDescription"] = {"tagBuffDesc"};
    effect.strings["conversionInType"] = {"Physical;Fire;Stun"};
    effect.strings["conversionOutType"] = {"Physical;Fire;Stun"};
    effect.strings["refreshDurationTrigger"] = {"OnEquip;OnKill"};
    effect.numbers["offensiveBaseFireMin"] = {10, 20, 30};
    builder.add(buff, "Skill_Buff", effect);
    Fields skillModifier;
    skillModifier.numbers["characterOffensiveAbilityModifier"] = {8};
    skillModifier.strings["refreshCooldownTrigger"] = {"AttackEnemy;AttackEnemyCrit"};
    skillModifier.numbers["refreshCooldownAmount"] = {2};
    skillModifier.strings["conversionInType"] = {"Stun"};
    builder.add(modifier, "Skill_Modifier", skillModifier);

    auto base = item("tagItem", 6);
    base.strings["itemSkillName"] = {wrapper};
    base.strings["itemSkillAutoController"] = {controller};
    base.strings["itemSkillLevelEq"] = {"(itemLevel*.25)+1"};
    // 带数据库根前缀的引用也要能跟随 buffSkillName，生成完整的技能修正标签。
    base.strings["modifiedSkillName1"] = {std::string("/database/") + wrapper};
    CHECK(canonical(R"(\Database\Records\Skills\Synthetic.DBR)") == "records/skills/synthetic.dbr");
    CHECK(canonical("mods/synthetic/database/records/a.dbr") == "mods/synthetic/database/records/a.dbr");
    base.strings["modifierSkillName1"] = {modifier};
    base.strings["conversionInType2"] = {"Fire"};
    base.strings["conversionOutType2"] = {"Cold"};
    base.numbers["conversionPercentage2"] = {45};
    base.numbers["defensiveChaosMaxResist"] = {4};
    builder.add(ring, "ArmorJewelry_Ring", base);

    Fields unnamed;
    unnamed.numbers["characterLife"] = {20};
    builder.add(suffix, "LootRandomizer", unnamed);
    const auto catalog = builder.finish();
    CHECK(catalog.entries.size() == 2);
    if (catalog.entries.size() != 2) return;
    const auto& localized = catalog.entries.front();
    const auto hasProperty = [&](std::string_view key, std::string_view label, std::string_view value) {
        return std::any_of(localized.properties.begin(), localized.properties.end(), [&](const auto& p) {
            return p.key == key && p.label == label && p.value == value;
        });
    };
    CHECK(localized.name == "试验戒指");
    CHECK(hasProperty("itemSkillAutoController", "技能触发条件", "生命值低于35%时，有25%几率对友方施放"));
    CHECK(hasProperty("itemSkillLevelEq", "赋予技能等级", "3 级"));
    CHECK(hasProperty("itemSkillName", "赋予技能", "合成技能"));
    CHECK(hasProperty("itemSkillName.offensiveBaseFireMin", "赋予技能 · 基础火焰伤害", ""));
    CHECK(hasProperty("modifierSkillName1.characterOffensiveAbilityModifier", "技能修正效果 · 合成技能 · 攻击能力加成", ""));
    CHECK(hasProperty("modifierSkillName1.refreshCooldownTrigger", "技能修正效果 · 合成技能 · 缩短冷却触发条件",
                      "攻击命中时、攻击造成暴击时"));
    CHECK(hasProperty("modifierSkillName1.conversionInType", "技能修正效果 · 合成技能 · 转化前伤害类型", "晕眩"));
    CHECK(std::none_of(localized.properties.begin(), localized.properties.end(),
                       [](const auto& p) {
                           return p.key == "modifierSkillName1" || p.key == "modifiedSkillName1" ||
                                  p.key == "itemSkillName.conversionInType" ||
                                  p.key == "itemSkillName.conversionOutType" || p.key == "itemSkillName.refreshDurationTrigger" ||
                                  p.key == "conversionInType2" || p.key == "conversionOutType2";
                       }));
    CHECK(hasProperty("conversionPercentage2", "伤害转化（火焰 → 冰冷）", ""));
    CHECK(hasProperty("defensiveChaosMaxResist", "混乱抗性上限", ""));
    CHECK(catalog.entries.back().name == "魔法后缀 · 生命");

    Database db;
    CHECK(db.open(":memory:") && db.replace(catalog, "localized-fixture"));
    Query query;
    query.filter.showHidden = true;
    query.filter.stat = "有25%几率对友方施放";
    Page page;
    CHECK(db.read(query, page) && page.total == 1 && page.selected.path == ring);
    query.filter.stat = "混乱抗性上限";
    CHECK(db.read(query, page) && page.total == 1 && page.selected.path == ring);
}

void testSourceGraphAndSemantics() {
    Tags tags;
    addTags(tags,
            "tagLegA=合成复仇皮护腿\ntagLegB=合成复仇马裤\ntagNemesis=合成复仇首领\n"
            "tagTownNpc=城镇铁匠学徒\ntagNoDrop=召唤幻影\ntagFactionTitle=合成派系军需官\n"
            "tagFactionNpc=军需官甲\ntagChestSacrifice=合成祭品箱\ntagBrain=合成脑物质\n"
            "tagAltarAether=虚化属性装备掉落几率提升\ntagWorldAxe=合成世界斧\n"
            "tagRace004=冥煞\ntagShield=合成重盾\ntagRelic=合成神话圣物\n"
            "tagSetName=合成战甲套\ntagSkillMod=旋风斩\ntagSetModDesc=合成修正\n"
            "tagRandSword=随机锻造剑\ntagRandFormula=设计图：随机锻造剑\n"
            "tagRarePrefix=合成稀有前缀\n");

    Builder b(tags, true);

    // 1) 双 family 复仇专属表 + 3 档 LevelTable + 碎境/试炼场复仇综合池 + 词缀池去重
    constexpr auto legA1 = "records/items/gearlegs/syn_b101a_legs.dbr";
    constexpr auto legA2 = "records/items/gearlegs/syn_b101e_legs.dbr";
    constexpr auto legB1 = "records/items/gearlegs/syn_b102a_legs.dbr";
    constexpr auto legB2 = "records/items/gearlegs/syn_b102e_legs.dbr";
    auto rareLeg = [&](const char* tag, int lv) {
        auto f = item(tag, lv);
        f.strings["itemClassification"] = {"Rare"};
        return f;
    };
    b.add(legA1, "ArmorProtective_Legs", rareLeg("tagLegA", 40));
    b.add(legA2, "ArmorProtective_Legs", rareLeg("tagLegA", 94));
    b.add(legB1, "ArmorProtective_Legs", rareLeg("tagLegB", 40));
    b.add(legB2, "ArmorProtective_Legs", rareLeg("tagLegB", 94));

    constexpr auto rPool = "records/items/lootaffixes/prefix/prefixtables/prefixb02_armor_all.dbr";
    constexpr auto rAffix = "records/items/lootaffixes/prefix/syn_rare_pre.dbr";
    Fields affix;
    affix.strings["lootRandomizerName"] = {"tagRarePrefix"};
    affix.strings["itemClassification"] = {"Rare"};
    affix.numbers["characterLife"] = {100};
    b.add(rAffix, "LootRandomizer", affix);
    Fields rMem;
    rMem.strings["randomizerName1"] = {rAffix};
    rMem.numbers["randomizerLevelMin1"] = {70};
    rMem.numbers["randomizerWeight1"] = {500};
    b.add(rPool, "LootRandomizerTable", rMem);

    auto makeNemTdyn = [&](bool full) {
        Fields t;
        if (full) {
            t.strings["lootName1"] = {legA1}; t.numbers["lootWeight1"] = {1000};
            t.strings["lootName2"] = {legA2}; t.numbers["lootWeight2"] = {1000};
            t.strings["lootName3"] = {legB1}; t.numbers["lootWeight3"] = {1000};
            t.strings["lootName4"] = {legB2}; t.numbers["lootWeight4"] = {1000};
        } else {
            t.strings["lootName1"] = {legA2}; t.numbers["lootWeight1"] = {1000};
            t.strings["lootName2"] = {legB2}; t.numbers["lootWeight2"] = {1000};
        }
        t.numbers["normalPrefixRareSuffix"] = {475};
        t.numbers["rarePrefixNormalSuffix"] = {475};
        t.numbers["rareBothPrefixSuffix"] = {50};
        t.strings["rarePrefixTableName1"] = {rPool};
        t.numbers["rarePrefixTableWeight1"] = {1000};
        t.numbers["rarePrefixTableLevelMin1"] = {70};
        t.numbers["rarePrefixTableLevelMax1"] = {500};
        return t;
    };
    constexpr auto tdyn1 = "records/items/loottables/gearlegs/tdyn_legs_syn_nemesis.dbr";
    constexpr auto tdyn3 = "records/items/loottables/gearlegs/tdyn_legs_syn_nemesis_03.dbr";
    b.add(tdyn1, "LootItemTable_DynWeight", makeNemTdyn(true));
    b.add(tdyn3, "LootItemTable_DynWeight", makeNemTdyn(false));

    constexpr auto ltNem = "records/items/loottables/gearlegs/lt_legs_syn_nemesis.dbr";
    Fields lt;
    lt.strings["records"] = {tdyn1, tdyn3};
    lt.numbers["levels"] = {1, 95};
    b.add(ltNem, "LevelTable", lt);

    constexpr auto mtNem = "records/items/loottables/mastertables/mt_legs_syn_nemesis.dbr";
    Fields mt;
    mt.strings["lootName1"] = {ltNem};
    mt.numbers["lootWeight1"] = {100};
    b.add(mtNem, "LootMasterTable", mt);

    constexpr auto nemMob = "records/creatures/enemies/nemesis/syn_nemesis.dbr";
    Fields mob;
    mob.strings["description"] = {"tagNemesis"};
    mob.numbers["dropItems"] = {1};
    mob.strings["lootMisc1Item1"] = {mtNem};
    b.add(nemMob, "Monster", mob);

    // 碎境与试炼场复仇综合大池（含 >=5 family，触发宽池高阶归类）
    constexpr auto srNemMt = "records/endlessdungeon/loottables/master/mt_monsterinfrequents_nemesis.dbr";
    constexpr auto srChestLoot = "records/endlessdungeon/lootchests/chestloottables/chestloot_l01.dbr";
    constexpr auto srChest = "records/endlessdungeon/lootchests/chest_l01.dbr";
    constexpr auto crNemMt = "records/items/loottables/master/mt_monsterinfrequents_nemesis.dbr";
    constexpr auto crChestLoot = "records/items/lootchests/chestloottables/chestloot_o01.dbr";
    constexpr auto crChest = "records/items/lootchests/survivalchest_o01.dbr";
    Fields wideMt;
    wideMt.strings["lootName1"] = {ltNem}; wideMt.numbers["lootWeight1"] = {100};
    for (int i = 0; i < 5; ++i) {
        const auto p = "records/items/gearlegs/syn_filler_" + std::to_string(i) + ".dbr";
        addTags(tags, "tagFiller" + std::to_string(i) + "=占位护腿" + std::to_string(i) + "\n");
        b.add(p, "ArmorProtective_Legs", item(("tagFiller" + std::to_string(i)).c_str(), 50));
        wideMt.strings["lootName" + std::to_string(i + 2)] = {p};
        wideMt.numbers["lootWeight" + std::to_string(i + 2)] = {100};
    }
    b.add(srNemMt, "LootMasterTable", wideMt);
    b.add(crNemMt, "LootMasterTable", wideMt);
    Fields srLoot, crLoot, chestRef;
    srLoot.strings["loot2Name6"] = {srNemMt}; srLoot.numbers["loot2Weight6"] = {100};
    crLoot.strings["loot2Name6"] = {crNemMt}; crLoot.numbers["loot2Weight6"] = {100};
    b.add(srChestLoot, "", srLoot);
    b.add(crChestLoot, "", crLoot);
    chestRef.strings["lootTable"] = {srChestLoot};
    b.add(srChest, "FixedItemContainer", chestRef);
    chestRef.strings["lootTable"] = {crChestLoot};
    b.add(crChest, "FixedItemContainer", chestRef);

    // 2) 噪声过滤：城镇 Npc 外观、dropItems=0 怪物、sandbox 记录、空白模板底材
    Fields townNpc;
    townNpc.strings["description"] = {"tagTownNpc"};
    townNpc.strings["defaultChestPiece"] = {legA2};
    b.add("records/creatures/npcs/questnpcs/syn_town_npc.dbr", "Npc", townNpc);
    Fields noDropMob;
    noDropMob.strings["description"] = {"tagNoDrop"};
    noDropMob.numbers["dropItems"] = {0};
    noDropMob.strings["lootMisc1Item1"] = {legA2};
    b.add("records/creatures/enemies/syn_nodrop.dbr", "Monster", noDropMob);
    b.add("records/sandbox/dev/syn_test_mob.dbr", "Monster", mob);
    Fields blankBase;
    blankBase.strings["itemNameTag"] = {"tagDeadBlankBase000"};
    blankBase.strings["FileDescription"] = {"BASE BLANK LEGENDARY AXE"};
    b.add("records/items/gearweapons/axe1h/d000_axe.dbr", "WeaponMelee_Axe", blankBase);

    // 3) 派系商店穿透（空 Class factiontier + factionmarket + NpcMerchant）
    constexpr auto facTier = "records/creatures/npcs/merchants/factiontables/syn_revered_01.dbr";
    constexpr auto facMkt = "records/creatures/npcs/merchants/factiontables/_merchanttbl_faction_syn.dbr";
    constexpr auto facNpc = "records/creatures/npcs/merchants/merchantfaction_syn_01.dbr";
    Fields ft, fm, fn;
    ft.strings["marketStaticItems"] = {legB1};
    b.add(facTier, "", ft);
    fm.strings["reveredNormalTable"] = {facTier};
    b.add(facMkt, "", fm);
    fn.strings["description"] = {"tagFactionNpc"};
    fn.strings["professionTag"] = {"tagFactionTitle"};
    fn.strings["marketFileName"] = {facMkt};
    b.add(facNpc, "NpcMerchant", fn);

    // 4) 空 Class 一次性宝箱 + forcedRandomArtifactName + GDX3 飞升祭坛
    constexpr auto chestItem = "records/items/gearweapons/swords1h/syn_rand_sword.dbr";
    b.add(chestItem, "WeaponMelee_Sword", item("tagRandSword", 60));
    Fields randForm;
    randForm.strings["description"] = {"tagRandFormula"};
    randForm.strings["forcedRandomArtifactName"] = {chestItem};
    b.add("records/items/crafting/blueprints/random/syn_craft_rand.dbr", "ItemArtifactFormula", randForm);
    constexpr auto oneShotTbl = "records/items/lootchests/oneshotchests/loottable_oneshotchest_syn.dbr";
    constexpr auto oneShotBox = "records/items/lootchests/oneshotchests/d07_oneshotchest_syn.dbr";
    Fields ost, osb;
    ost.strings["loot1Name1"] = {chestItem}; ost.numbers["loot1Weight1"] = {100};
    b.add(oneShotTbl, "", ost);
    osb.strings["description"] = {"tagChestSacrifice"};
    osb.strings["lootTable"] = {oneShotTbl};
    b.add(oneShotBox, "FixedItemContainer", osb);

    constexpr auto worldAxe = "records/items/gearweapons/axe1h/syn_world_axe.dbr";
    b.add(worldAxe, "WeaponMelee_Axe", item("tagWorldAxe", 94));
    constexpr auto dmgTdyn = "records/items/loottables/damagetables/aether/tdyn_syn_axe.dbr";
    constexpr auto dmgMt = "records/items/loottables/damagetables/aether/mastertable/mt_syn_axe.dbr";
    constexpr auto brainMat = "records/items/crafting/materials/craft_syn_brain.dbr";
    constexpr auto altarRec = "records/interactive/ascendant/altar_exclusiveformula_syn.dbr";
    Fields dt, dmt, mat, alt;
    dt.strings["lootName1"] = {worldAxe}; dt.numbers["lootWeight1"] = {100};
    for (int i = 0; i < 5; ++i) {
        dt.strings["lootName" + std::to_string(i + 2)] = {"records/items/gearlegs/syn_filler_" + std::to_string(i) + ".dbr"};
        dt.numbers["lootWeight" + std::to_string(i + 2)] = {100};
    }
    b.add(dmgTdyn, "LootItemTable_DynWeight", dt);
    dmt.strings["lootName1"] = {dmgTdyn}; dmt.numbers["lootWeight1"] = {100};
    b.add(dmgMt, "LootMasterTable", dmt);
    mat.strings["description"] = {"tagBrain"};
    b.add(brainMat, "QuestItem", mat);
    alt.strings["reagentBaseTag"] = {"tagAltarAether"};
    alt.strings["reagentBaseBaseName"] = {brainMat};
    alt.strings["masterTableOverrideList"] = {dmgMt};
    b.add(altarRec, "AscendantAltarFormula", alt);

    // 5) 盾牌格挡、种族克制、圣物阶位、不可交易、飞升词缀残留修复、套装展开与 N件套
    constexpr auto shieldPath = "records/items/gearweapons/shields/syn_shield.dbr";
    auto sh = item("tagShield", 94);
    sh.numbers["blockAbsorption"] = {70};
    sh.numbers["blockRecoveryTime"] = {1.2};
    sh.strings["racialBonusRace"] = {"Race004"};
    sh.numbers["racialBonusPercentDamage"] = {15};
    sh.numbers["untradeable"] = {1};
    b.add(shieldPath, "WeaponArmor_Shield", sh);

    constexpr auto relicPath = "records/items/gearrelic/syn_relic.dbr";
    auto rl = item("tagRelic", 90);
    rl.strings["artifactClassification"] = {"Divine"};
    b.add(relicPath, "ItemArtifact", rl);

    constexpr auto ascPath = "records/items/lootaffixes/ascended/syn_ad301a.dbr";
    Fields asc;
    asc.numbers["augmentSkillLevel1"] = {6};
    asc.numbers["augmentSkillLevel2"] = {6};
    asc.numbers["characterDefensiveAbility"] = {40};
    b.add(ascPath, "LootRandomizer", asc);

    constexpr auto modTarget = "records/skills/playerclass01/syn_whirl.dbr";
    constexpr auto modSkill = "records/skills/itemskills/syn_set_mod.dbr";
    constexpr auto setRec = "records/items/lootsets/syn_set.dbr";
    Fields skT, skM, stF;
    skT.strings["skillDisplayName"] = {"tagSkillMod"};
    b.add(modTarget, "Skill_Attack", skT);
    skM.numbers["characterOffensiveAbility"] = {80};
    b.add(modSkill, "Skill_Modifier", skM);
    stF.strings["setName"] = {"tagSetName"};
    stF.numbers["characterDefensiveAbility"] = {0, 0, 50, 50, 100};
    stF.strings["modifiedSkillName1"] = {modTarget};
    stF.strings["modifierSkillName1"] = {modSkill};
    b.add(setRec, "ItemSet", stF);

    const auto catalog = b.finish();
    const auto findEntry = [&](std::string_view p) -> const Entry* {
        for (const auto& e : catalog.entries) if (e.path == p) return &e;
        return nullptr;
    };
    const auto hasSrc = [&](std::string_view target, std::string_view label, std::string_view namePart) {
        for (const auto& s : catalog.sources) {
            if (s.target != target || s.label != label) continue;
            const auto it = catalog.sourceNames.find(s.record);
            const auto nm = it == catalog.sourceNames.end() ? std::string_view(s.label) : std::string_view(it->second);
            if (nm.find(namePart) != nm.npos) return true;
        }
        return false;
    };

    // 验证空白模板底材被过滤
    CHECK(findEntry("records/items/gearweapons/axe1h/d000_axe.dbr") == nullptr);

    // 验证复仇双装表溯源 + MI 标记 + dropInfo + 噪音排除
    const auto* eLegA2 = findEntry(legA2);
    CHECK(eLegA2 != nullptr && (eLegA2->flags & Flag::Monster) != 0);
    CHECK(hasSrc(legA2, "怪物", "合成复仇首领"));
    CHECK(hasSrc(legA2, "碎境", "碎境复仇战利品宝箱"));
    CHECK(hasSrc(legA2, "试炼场", "试炼场复仇战利品宝箱"));
    CHECK(!hasSrc(legA2, "掉落表", "装备掉落表"));
    CHECK(!hasSrc(legA2, "游戏记录", "城镇铁匠学徒"));
    CHECK(!hasSrc(legA2, "怪物", "召唤幻影"));
    if (eLegA2) {
        CHECK(eLegA2->dropInfo.find("必出稀有词缀（双稀有 5%）") != std::string::npos);
        CHECK(eLegA2->dropInfo.find("专属同池占比 50%") != std::string::npos);
        CHECK(eLegA2->dropInfo.find("怪物 Lv95+ 独占该档池") != std::string::npos);
    }

    // 验证派系商店（含声望阶位）、一次性宝箱、随机蓝图、飞升祭坛
    CHECK(hasSrc(legB1, "派系", "合成派系军需官 · 崇拜"));
    CHECK(hasSrc(chestItem, "锻造配方", "设计图：随机锻造剑"));
    CHECK(hasSrc(chestItem, "容器", "一次性宝箱 · 合成祭品箱"));
    CHECK(hasSrc(worldAxe, "飞升祭坛", "虚化属性装备掉落几率提升 · 献祭合成脑物质"));

    // 验证新属性 + 飞升词缀残留修复 + 套装展开与 N件套
    const auto* eShield = findEntry(shieldPath);
    CHECK(eShield != nullptr);
    if (eShield) {
        const auto hasProp = [&](std::string_view key, std::string_view label, std::string_view val) {
            return std::any_of(eShield->properties.begin(), eShield->properties.end(), [&](const auto& p) {
                return p.key == key && p.label == label && p.value == val;
            });
        };
        CHECK(hasProp("blockAbsorption", "格挡伤害吸收", ""));
        CHECK(hasProp("blockRecoveryTime", "格挡恢复时间", "1.2 秒"));
        CHECK(hasProp("racialBonusPercentDamage", "对冥煞伤害加成", ""));
        CHECK(hasProp("untradeable", "交易限制", "不可交易"));
        CHECK(std::none_of(eShield->properties.begin(), eShield->properties.end(),
                           [](const auto& p) { return p.key == "racialBonusRace"; }));
    }
    const auto* eRelic = findEntry(relicPath);
    CHECK(eRelic != nullptr && std::any_of(eRelic->properties.begin(), eRelic->properties.end(),
          [](const auto& p) { return p.key == "artifactClassification" && p.value == "神话圣物"; }));

    const auto* eAsc = findEntry(ascPath);
    CHECK(eAsc != nullptr && eAsc->name == "飞升词缀 · 防御能力");
    if (eAsc)
        CHECK(std::none_of(eAsc->properties.begin(), eAsc->properties.end(),
                           [](const auto& p) { return p.key.find("augmentSkillLevel") != std::string::npos; }));

    const auto setIt = catalog.sets.find(setRec);
    CHECK(setIt != catalog.sets.end());
    if (setIt != catalog.sets.end()) {
        const auto& sp = setIt->second;
        CHECK(std::any_of(sp.begin(), sp.end(), [](const auto& p) {
            return p.label == "3件套 · 防御能力" && p.range.low == 50;
        }));
        CHECK(std::none_of(sp.begin(), sp.end(), [](const auto& p) {
            return p.label == "4件套 · 防御能力";
        }));
        CHECK(std::any_of(sp.begin(), sp.end(), [](const auto& p) {
            return p.label == "5件套 · 防御能力" && p.range.low == 100;
        }));
        CHECK(std::any_of(sp.begin(), sp.end(), [](const auto& p) {
            return p.label == "技能修正效果 · 旋风斩 · 攻击能力";
        }));
        CHECK(std::none_of(sp.begin(), sp.end(), [](const auto& p) {
            return p.value == "技能获得下列修正效果";
        }));
    }

    // 验证 SQLite readLinks 跨多张 tdyn 合并去重 + 语义词缀池名 + dropInfo 读写
    Database db;
    CHECK(db.open(":memory:") && db.replace(catalog, "semantics-fixture"));
    Query q;
    q.selection = legA2;
    Page page;
    CHECK(db.read(q, page));
    CHECK(page.detail.dropInfo.find("必出稀有词缀") != std::string::npos);
    CHECK(page.relationTotal == 1 && page.links.size() == 1);
    if (!page.links.empty()) {
        CHECK(page.links.front().tableName == "高阶稀有护甲通用前缀池");
        CHECK(page.links.front().sourceName == "合成复仇首领掉落池");
    }
}

bool hasHan(std::string_view text) {
    for (size_t i = 0; i + 2 < text.size(); ++i) {
        const auto a = static_cast<unsigned char>(text[i]);
        const auto b = static_cast<unsigned char>(text[i + 1]);
        const auto c = static_cast<unsigned char>(text[i + 2]);
        if ((a & 0xf0) == 0xe0 && (b & 0xc0) == 0x80 && (c & 0xc0) == 0x80) {
            const auto code = ((a & 15) << 12) | ((b & 63) << 6) | (c & 63);
            if ((code >= 0x3400 && code <= 0x9fff) || (code >= 0xf900 && code <= 0xfaff))
                return true;
        }
    }
    return false;
}

bool rawReference(std::string_view value) {
    const auto lower = canonical(value);
    return lower.find("records/") != lower.npos || lower.find(".dbr") != lower.npos ||
           (lower.size() > 3 && lower.compare(0, 3, "tag") == 0 &&
            lower.find_first_of(" \n\t") == lower.npos);
}

void testChineseCoverage(const Catalog& catalog) {
    struct Missing {
        size_t count = 0;
        std::string sample, record;
    };
    std::map<std::string, Missing> missing;
    const auto note = [&](std::string issue, const std::string& value, const std::string& record) {
        auto& row = missing[std::move(issue)];
        if (row.count++ == 0 || record < row.record) {
            row.sample = value.substr(0, 160);
            row.record = record;
        }
    };
    size_t cells = 0, unnamed = 0;
    const auto inspect = [&](std::string key, const std::string& value, const std::string& record, bool label) {
        if (value.empty()) {
            if (label || key.substr(0, std::string_view("条目名称 ").size()) == "条目名称 ")
                note(std::move(key), "空值", record);
            return;
        }
        ++cells;
        const auto visible = gdia::text::stripColorCodes(value);
        if (visible == "未命名技能") ++unnamed;
        bool localized = hasHan(visible);
        if (label) {
            std::string_view parts = visible;
            size_t sep;
            while ((sep = parts.find(" · ")) != parts.npos) {
                if (!hasHan(parts.substr(0, sep))) localized = false;
                parts.remove_prefix(sep + std::string_view(" · ").size());
            }
            if (!hasHan(parts)) localized = false;
        } else if (visible.find_first_of("0123456789") != visible.npos &&
                   visible.find_first_not_of("0123456789 .,+-*/%()~[]\t") == visible.npos) {
            localized = true;
        }
        if (!localized || rawReference(visible) || visible.find("未识别") != visible.npos)
            note(std::move(key), visible, record);
    };
    const auto props = [&](const std::vector<Property>& properties, const std::string& record) {
        for (const auto& prop : properties) {
            inspect("属性标签 " + prop.key, prop.label, record, true);
            if (!prop.numeric && !prop.value.empty()) inspect("属性值 " + prop.key, prop.value, record, false);
        }
    };
    for (const auto& entry : catalog.entries) {
        inspect("条目名称 " + std::string(kindLabel(entry.kind, entry.grade)), entry.name, entry.path, false);
        inspect("条目说明", entry.description, entry.path, false);
        inspect("装备档位", entry.style, entry.path, false);
        props(entry.properties, entry.path);
    }
    for (const auto& [path, properties] : catalog.sets) props(properties, path);
    const auto sourceText = [&](const char* section, const std::string& path) {
        const auto name = catalog.sourceNames.find(path);
        inspect(section, name == catalog.sourceNames.end() ? path : name->second, path, true);
    };
    for (const auto& source : catalog.sources) {
        inspect("来源类别", source.label, source.record, true);
        sourceText("资料来源", source.record);
    }
    for (const auto& scope : catalog.scopes) {
        inspect("词缀来源类别", scope.label, scope.source, true);
        sourceText("词缀来源", scope.source);
    }
    for (const auto& relation : catalog.pools) {
        sourceText("词缀池掉落来源", relation.source);
        sourceText("词缀池名称", relation.table);
    }

    size_t total = 0;
    for (const auto& [key, row] : missing) {
        total += row.count;
        std::printf("漏译\t%s\t%zu\t%s\t%s\n", key.c_str(), row.count, row.sample.c_str(), row.record.c_str());
    }
    std::printf("简体中文全库检查：检查 %zu 个文本字段，%zu 个缺失类型，%zu 处漏译\n",
                cells, missing.size(), total);
    std::printf("原资料缺少可用名称、显示为未命名技能：%zu 处\n", unnamed);
    CHECK(cells > 100000 && missing.empty() && unnamed == 0);
}

void testFiles(const char* path) {
    const auto start = std::chrono::steady_clock::now();
    Catalog catalog;
    if (!loadCatalog(path, "ZH", {}, catalog)) { CHECK(false && "不能读取本机 ARZ / ARC"); return; }
    const auto scanned = std::chrono::steady_clock::now();
    int base = 0, prefixCount = 0, suffixCount = 0, special = 0, chinese = 0, mi = 0, set = 0, awakened = 0;
    for (const auto& item : catalog.entries) {
        if (item.kind == Kind::Base) ++base;
        else if (item.kind == Kind::Prefix) ++prefixCount;
        else if (item.kind == Kind::Suffix) ++suffixCount;
        else ++special;
        for (const unsigned char byte : item.name) if (byte >= 0xe4 && byte <= 0xe9) { ++chinese; break; }
        if (item.flags & Flag::Monster) ++mi;
        if (item.flags & Flag::Awakened) ++awakened;
        if (!item.set.empty()) ++set;
    }
    std::printf("本机资料：底材=%d 前缀=%d 后缀=%d 特殊/专属=%d 含中文=%d MI=%d 套装件=%d 觉醒=%d "
                "词缀池=%zu 池内词缀=%zu 来源=%zu\n", base, prefixCount, suffixCount, special,
                chinese, mi, set, awakened, catalog.pools.size(), catalog.members.size(), catalog.sources.size());
    CHECK(base > 2000 && prefixCount > 2000 && suffixCount > 2000 && special > 100);
    CHECK(chinese > 1000 && mi > 100 && set > 100);
    CHECK(awakened > 100 && catalog.sets.size() > 100 && !catalog.scopes.empty());
    CHECK(catalog.pools.size() > 1000 && catalog.members.size() > 1000);
    const auto namedSource = [&](const std::string& record, std::string_view fallback) {
        const auto it = catalog.sourceNames.find(record);
        return it != catalog.sourceNames.end() && it->second != fallback;
    };
    CHECK(std::count_if(catalog.sources.begin(), catalog.sources.end(), [&](const auto& source) {
        return source.label == "锻造配方" && namedSource(source.record, "装备锻造配方");
    }) > 50);
    CHECK(std::count_if(catalog.sources.begin(), catalog.sources.end(), [&](const auto& source) {
        return source.monster && namedSource(source.record, "怪物");
    }) > 100);
    CHECK(std::any_of(catalog.scopes.begin(), catalog.scopes.end(), [&](const auto& scope) {
        return scope.label == "铁匠" && namedSource(scope.source, "未命名铁匠");
    }));

    // 针对本机全库核验关键语义修复：亚历山大复仇 MI 溯源、消除无意义兜底与沙盒污染、套装展开与飞升词缀
    const auto aleks = std::find_if(catalog.entries.begin(), catalog.entries.end(), [](const auto& e) {
        return e.path == "records/items/gearlegs/b101e_legs.dbr";
    });
    CHECK(aleks != catalog.entries.end());
    if (aleks != catalog.entries.end()) {
        CHECK((aleks->flags & Flag::Monster) != 0);
        CHECK(!aleks->dropInfo.empty() && aleks->dropInfo.find("必出稀有词缀") != std::string::npos);
        bool hasNemesisMob = false, hasSr = false, hasGenericLoot = false;
        for (const auto& s : catalog.sources) {
            if (s.target != aleks->path) continue;
            const auto it = catalog.sourceNames.find(s.record);
            const auto nm = it == catalog.sourceNames.end() ? s.label : it->second;
            if (s.label == "怪物" && nm.find("亚历山大") != std::string::npos) hasNemesisMob = true;
            if (s.label == "碎境") hasSr = true;
            if (nm == "装备掉落表") hasGenericLoot = true;
        }
        CHECK(hasNemesisMob && hasSr && !hasGenericLoot);
    }
    size_t gameRecSources = 0, sandboxSources = 0, bareMerchantSources = 0, genericDropSources = 0;
    size_t factionSources = 0, containerSources = 0, srSources = 0, crSources = 0, altarSources = 0, worldSources = 0;
    for (const auto& s : catalog.sources) {
        if (s.label == "游戏记录") ++gameRecSources;
        if (s.record.find("/sandbox/") != std::string::npos || s.record.find("/test") != std::string::npos)
            ++sandboxSources;
        const auto it = catalog.sourceNames.find(s.record);
        const auto nm = it == catalog.sourceNames.end() ? s.label : it->second;
        if (s.label == "商人" && nm == "商人") ++bareMerchantSources;
        if (nm == "装备掉落表") ++genericDropSources;
        if (s.label == "派系") ++factionSources;
        if (s.label == "容器") ++containerSources;
        if (s.label == "碎境") ++srSources;
        if (s.label == "试炼场") ++crSources;
        if (s.label == "飞升祭坛") ++altarSources;
        if (s.label == "世界掉落") ++worldSources;
    }
    size_t unnamedBases = 0, bogusAscended = 0, unexpandedSetMods = 0;
    for (const auto& e : catalog.entries) {
        if (e.name.find("未命名底材") != std::string::npos) ++unnamedBases;
        if (e.kind == Kind::Ascended && e.name == "飞升词缀 · 技能等级加成") ++bogusAscended;
    }
    for (const auto& [_, props] : catalog.sets)
        for (const auto& p : props)
            if (p.value == "技能获得下列修正效果") ++unexpandedSetMods;
    std::printf("全库语义门禁：游戏记录=%zu 沙盒=%zu 裸商人=%zu 兜底掉落表=%zu | "
                "派系=%zu 容器=%zu 碎境=%zu 试炼场=%zu 飞升祭坛=%zu 世界掉落=%zu | "
                "未命名底材=%zu 误命名飞升=%zu 未展开套装修正=%zu\n",
                gameRecSources, sandboxSources, bareMerchantSources, genericDropSources,
                factionSources, containerSources, srSources, crSources, altarSources, worldSources,
                unnamedBases, bogusAscended, unexpandedSetMods);
    CHECK(gameRecSources == 0 && sandboxSources == 0 && bareMerchantSources == 0 && genericDropSources < 200);
    CHECK(factionSources > 500 && containerSources >= 20 && srSources > 100 &&
          altarSources > 1000 && worldSources > 1000);
    CHECK(unnamedBases == 0 && bogusAscended == 0 && unexpandedSetMods == 0);

    testChineseCoverage(catalog);

    // 对本机全库同步运行英文（EN）模式门禁：验证切英文后图鉴装备/词缀/套装全部属性均无硬编码中文泄漏，且无裸占位符/内部路径。
    Catalog enCatalog;
    if (loadCatalog(path, "EN", {}, enCatalog)) {
        size_t enProps = 0, hanLeak = 0, rawLeak = 0;
        std::string sampleHan, sampleRaw;
        auto inspectEn = [&](const std::vector<Property>& props, const std::string& rec) {
            for (const auto& p : props) {
                ++enProps;
                const auto lbl = gdia::text::stripColorCodes(p.label);
                const auto val = gdia::text::stripColorCodes(p.value);
                if (hasHan(lbl) || hasHan(val)) {
                    if (++hanLeak <= 5) {
                        std::printf("英文漏中文\t%s\t%s\t%s\t%s\n", p.key.c_str(), lbl.c_str(), val.c_str(),
                                    rec.c_str());
                    }
                    if (sampleHan.empty()) sampleHan = p.key + "=" + lbl + " | " + val;
                }
                if (lbl.empty() || lbl.find("{%") != std::string::npos || val.find("{%") != std::string::npos ||
                    rawReference(lbl) || (!p.numeric && rawReference(val))) {
                    if (++rawLeak <= 5) {
                        std::printf("英文裸占位\t%s\t%s\t%s\t%s\n", p.key.c_str(), lbl.c_str(), val.c_str(),
                                    rec.c_str());
                    }
                    if (sampleRaw.empty()) sampleRaw = p.key + "=" + lbl + " | " + val;
                }
            }
        };
        for (const auto& e : enCatalog.entries) inspectEn(e.properties, e.path);
        for (const auto& [sp, ps] : enCatalog.sets) inspectEn(ps, sp);
        std::printf("英文全库属性检查：检查 %zu 条属性，中文泄漏=%zu 处，裸占位/内部键=%zu 处\n",
                    enProps, hanLeak, rawLeak);
        CHECK(enProps > 50000 && hanLeak == 0 && rawLeak == 0);
    } else {
        CHECK(false && "不能以 EN 语言读取本机 ARZ / ARC");
    }

    Database db;
    CHECK(db.open(":memory:") && db.replace(catalog, "local-fixture"));
    const auto indexed = std::chrono::steady_clock::now();
    Query q;
    Page page;
    CHECK(db.read(q, page) && page.total > 500 && !page.types.empty());
    q.filter.pageKind = 2;
    q.filter.slot = "戒指";
    CHECK(db.read(q, page) && page.total > 50 && !page.selected.path.empty() && !page.links.empty());
    q = {};
    q.filter.pageKind = 3;
    q.filter.kind = static_cast<int>(Kind::Ascended);
    q.filter.slot = "戒指";
    CHECK(db.read(q, page) && page.total > 20 && !page.applicable.empty() && !page.sources.empty());
    std::printf("本机资料离线测试：解析 %.2fs，建库 %.2fs，查询 %.2fs\n",
                std::chrono::duration<double>(scanned - start).count(),
                std::chrono::duration<double>(indexed - scanned).count(),
                std::chrono::duration<double>(std::chrono::steady_clock::now() - indexed).count());
}

}  // namespace

void testZipAndModTagFallback() {
    // 1) ZH 模式下解析到纯英文 MOD 标签时保留原译文而非吞为空
    Tags modTags;
    addTags(modTags, "tagModBlade=Obsidian Cleaver\n");
    Builder zhBuilder(modTags, true);
    Fields f = item("tagModBlade", 50);
    zhBuilder.add("records/items/gearweapons/swords1h/mod_01.dbr", "WeaponMelee_Sword", f);
    const Catalog modCat = zhBuilder.finish();
    CHECK(modCat.entries.size() == 1 && modCat.entries[0].name == "Obsidian Cleaver");

    // 2) 构造含 Store(0) 与 Fixed-Huffman Deflate(8) 两个 .txt 条目的合成 ZIP，验证 arc::scanZipText
    auto push16 = [](std::vector<uint8_t>& v, uint16_t x) {
        v.push_back(static_cast<uint8_t>(x & 0xff));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xff));
    };
    auto push32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (8 * i)) & 0xff));
    };
    struct ZipPart {
        std::string name;
        uint16_t method;
        std::vector<uint8_t> comp;
        uint32_t uncompSize;
        uint32_t offset = 0;
    };
    const std::string storeText = "tagA=星火\n";
    // "tagB=OK\n" 的原始 Deflate（uncompressed block: BFINAL=1, BTYPE=00 + len/nlen + raw bytes）
    const std::string deflText = "tagB=OK\n";
    std::vector<uint8_t> deflPayload;
    deflPayload.push_back(0x01);  // BFINAL=1, BTYPE=00
    push16(deflPayload, static_cast<uint16_t>(deflText.size()));
    push16(deflPayload, static_cast<uint16_t>(~static_cast<uint16_t>(deflText.size())));
    deflPayload.insert(deflPayload.end(), deflText.begin(), deflText.end());

    // 额外测试固定哈夫曼块（BTYPE=01）：编码 ASCII "AB" + EOB(256)
    // Fixed Huffman 0..143: 8-bit reversed code = rev8(0x30 + sym); EOB 256: 7-bit 0000000
    // 'A'(65) -> 0x30+65 = 0x71 = 01110001 -> reversed LSB-first: 10001110
    // 'B'(66) -> 0x30+66 = 0x72 = 01110010 -> reversed LSB-first: 01001110
    // Bit stream (LSB-first): BFINAL=1, BTYPE=01 (1, 1, 0), 'A'(1,0,0,0,1,1,1,0), 'B'(0,1,0,0,1,1,1,0), EOB(0x00 x7)
    std::vector<uint8_t> fixedPayload;
    {
        uint32_t bits = 0;
        int nbits = 0;
        auto emit = [&](uint32_t val, int n) {
            bits |= (val << nbits);
            nbits += n;
            while (nbits >= 8) {
                fixedPayload.push_back(static_cast<uint8_t>(bits & 0xff));
                bits >>= 8;
                nbits -= 8;
            }
        };
        auto emitFixedLit = [&](uint8_t ch) {
            uint32_t code = 0x30u + ch;
            for (int b = 7; b >= 0; --b) emit((code >> b) & 1u, 1);
        };
        emit(1, 1);  // BFINAL
        emit(1, 2);  // BTYPE = 01 (fixed Huffman)
        const std::string fixedStr = "tagC=Hi\n";
        for (char c : fixedStr) emitFixedLit(static_cast<uint8_t>(c));
        emit(0, 7);  // EOB (256 -> 7 zero bits)
        if (nbits > 0) fixedPayload.push_back(static_cast<uint8_t>(bits & 0xff));
    }

    std::vector<ZipPart> parts = {
        {"tags_store.txt", 0, std::vector<uint8_t>(storeText.begin(), storeText.end()), static_cast<uint32_t>(storeText.size())},
        {"tags_raw.txt", 8, deflPayload, static_cast<uint32_t>(deflText.size())},
        {"tags_fixed.txt", 8, fixedPayload, 8u},
    };
    std::vector<uint8_t> zip;
    for (auto& p : parts) {
        p.offset = static_cast<uint32_t>(zip.size());
        push32(zip, 0x04034b50u);
        push16(zip, 20);
        push16(zip, 0);
        push16(zip, p.method);
        push16(zip, 0);
        push16(zip, 0);
        push32(zip, 0);
        push32(zip, static_cast<uint32_t>(p.comp.size()));
        push32(zip, p.uncompSize);
        push16(zip, static_cast<uint16_t>(p.name.size()));
        push16(zip, 0);
        zip.insert(zip.end(), p.name.begin(), p.name.end());
        zip.insert(zip.end(), p.comp.begin(), p.comp.end());
    }
    const uint32_t cdOff = static_cast<uint32_t>(zip.size());
    for (const auto& p : parts) {
        push32(zip, 0x02014b50u);
        push16(zip, 20);
        push16(zip, 20);
        push16(zip, 0);
        push16(zip, p.method);
        push16(zip, 0);
        push16(zip, 0);
        push32(zip, 0);
        push32(zip, static_cast<uint32_t>(p.comp.size()));
        push32(zip, p.uncompSize);
        push16(zip, static_cast<uint16_t>(p.name.size()));
        push16(zip, 0);
        push16(zip, 0);
        push16(zip, 0);
        push16(zip, 0);
        push32(zip, 0);
        push32(zip, p.offset);
        zip.insert(zip.end(), p.name.begin(), p.name.end());
    }
    const uint32_t cdSize = static_cast<uint32_t>(zip.size()) - cdOff;
    push32(zip, 0x06054b50u);
    push16(zip, 0);
    push16(zip, 0);
    push16(zip, static_cast<uint16_t>(parts.size()));
    push16(zip, static_cast<uint16_t>(parts.size()));
    push32(zip, cdSize);
    push32(zip, cdOff);
    push16(zip, 0);

    char tmpBuf[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tmpBuf);
    const std::string zipPath = std::string(tmpBuf) + "gdib-zip-test-" + std::to_string(GetCurrentProcessId()) + ".zip";
    {
        std::ofstream ofs(zipPath, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(zip.data()), static_cast<std::streamsize>(zip.size()));
    }
    std::map<std::string, std::string> got;
    const bool ok = gdia::arc::scanZipText(zipPath, [&](std::string_view name, std::string_view text) {
        got[std::string(name)] = std::string(text);
    });
    DeleteFileA(zipPath.c_str());
    CHECK(ok);
    CHECK(got["tags_store.txt"] == storeText);
    CHECK(got["tags_raw.txt"] == deflText);
    CHECK(got["tags_fixed.txt"] == "tagC=Hi\n");
}

void testStatRangeAccuracy() {
    Tags tags;
    addTags(tags, "tagWep=测试匕首\ntagArm=测试护手\ntagShd=测试盾牌\ntagPet=测试头盔\ntagSet=测试套装\n"
                  "tagSkillA=火焰打击\ntagMastA=爆破专家\ntagRaceUndead=亡灵\n");
    Builder b(tags, true);

    Fields skillA;
    skillA.strings["skillDisplayName"] = {"tagSkillA"};
    b.add("records/skills/playerclass02/firestrike.dbr", "Skill_AttackWeapon", skillA);
    Fields mastA;
    mastA.strings["skillDisplayName"] = {"tagMastA"};
    b.add("records/skills/playerclass02/classtraining_class02.dbr", "Skill_Mastery", mastA);

    // 1) 武器：offensiveBase* 固定、附加元素点伤按 (min, spread) 缩放、全伤/降抗/护穿/控制不缩放、Skill 浮动无 min-1
    Fields wep;
    wep.strings["itemNameTag"] = {"tagWep"};
    wep.strings["itemClassification"] = {"Legendary"};
    wep.numbers["levelRequirement"] = {94};
    wep.numbers["itemLevel"] = {94};
    wep.numbers["attributeScalePercent"] = {45};
    wep.numbers["lootRandomizerJitter"] = {0};  // 底材恒用 20%，不应被 0 覆盖
    wep.numbers["offensiveBasePoisonMin"] = {33};
    wep.numbers["offensiveBasePoisonMax"] = {40};
    wep.numbers["offensiveFireMin"] = {10};
    wep.numbers["offensiveFireMax"] = {20};
    wep.numbers["offensivePoisonModifier"] = {200};
    wep.numbers["offensiveTotalDamageModifier"] = {100};  // NonScaling
    wep.numbers["offensivePierceRatioMin"] = {100};       // 固定 100%
    wep.numbers["offensiveTotalResistanceReductionAbsoluteMin"] = {25};  // OffReduc 不缩放
    wep.numbers["offensiveTotalResistanceReductionAbsoluteDurationMin"] = {3};
    wep.numbers["offensiveStunMin"] = {2};                // OffReflex 不缩放
    wep.numbers["skillCooldownReduction"] = {4};          // Jitter.Skill: trunc(4*0.2)=0 -> 固定 4
    wep.numbers["characterIncreasedExperience"] = {40};   // 固定不浮动
    wep.numbers["characterSpellCastSpeedModifier"] = {18};
    wep.numbers["characterDefensiveAbility"] = {55};
    wep.numbers["racialBonusPercentDamage"] = {15};
    wep.strings["augmentSkillName1"] = {"records/skills/playerclass02/firestrike.dbr"};
    wep.numbers["augmentSkillLevel1"] = {3};
    wep.strings["augmentMasteryName1"] = {"records/skills/playerclass02/classtraining_class02.dbr"};
    wep.numbers["augmentMasteryLevel1"] = {1};
    b.add("records/items/gearweapons/caster/syn_dagger.dbr", "WeaponMelee_Dagger", wep);

    // 2) 防具：基础护甲/回蓝/最大抗固定，DoT 乘以 DurationMin，DoT 持续时间加成按 attributeScalePercent 缩放，转化用浮点浮动
    Fields arm;
    arm.strings["itemNameTag"] = {"tagArm"};
    arm.strings["itemClassification"] = {"Legendary"};
    arm.numbers["levelRequirement"] = {94};
    arm.numbers["itemLevel"] = {94};
    arm.numbers["attributeScalePercent"] = {40};
    arm.numbers["defensiveProtection"] = {1105};
    arm.numbers["characterManaRegen"] = {7.5};
    arm.numbers["defensiveFireMaxResist"] = {5};
    arm.numbers["offensiveSlowPoisonMin"] = {20};
    arm.numbers["offensiveSlowPoisonDurationMin"] = {5};
    arm.numbers["offensiveSlowPoisonDurationModifier"] = {30};
    arm.strings["conversionInType"] = {"Physical"};
    arm.strings["conversionOutType"] = {"Fire"};
    arm.numbers["conversionPercentage"] = {15};
    b.add("records/items/gearhands/syn_hands.dbr", "ArmorProtective_Hands", arm);

    // 3) 盾牌：基础格挡几率/格挡值/格挡吸收及物理基础点伤不浮动不缩放
    Fields shd;
    shd.strings["itemNameTag"] = {"tagShd"};
    shd.strings["itemClassification"] = {"Legendary"};
    shd.numbers["levelRequirement"] = {94};
    shd.numbers["defensiveBlockChance"] = {35};
    shd.numbers["defensiveBlock"] = {944};
    shd.numbers["blockAbsorption"] = {100};
    shd.numbers["offensivePhysicalMin"] = {120};
    shd.numbers["offensivePhysicalMax"] = {160};
    shd.numbers["offensiveBaseLightningMin"] = {65};
    shd.numbers["attributeScalePercent"] = {40};
    b.add("records/items/gearweapons/shields/syn_shield.dbr", "WeaponArmor_Shield", shd);

    // 4) 宠物加成（不限于 /petbonus/ 路径）：继承父装备 jitter，转化浮点浮动且封顶 100%
    Fields petRec;
    petRec.numbers["offensiveTotalDamageModifier"] = {80};
    petRec.numbers["characterAttackSpeedModifier"] = {8};
    petRec.strings["conversionInType"] = {"Physical"};
    petRec.strings["conversionOutType"] = {"Chaos"};
    petRec.numbers["conversionPercentage"] = {100};
    b.add("records/skills/custommod/syn_minion.dbr", "PetBonus", petRec);
    Fields helm;
    helm.strings["itemNameTag"] = {"tagPet"};
    helm.strings["itemClassification"] = {"Legendary"};
    helm.strings["petBonusName"] = {"records/skills/custommod/syn_minion.dbr"};
    helm.numbers["levelRequirement"] = {94};
    helm.numbers["defensiveProtection"] = {933};
    b.add("records/items/gearhead/syn_helm.dbr", "ArmorProtective_Head", helm);

    // 5) 套装多档字符串属性保留 "N件套 · " 前缀与种族合并保留前缀
    Fields setRec;
    setRec.strings["setName"] = {"tagSet"};
    setRec.strings["racialBonusRace"] = {"tagRaceUndead"};
    setRec.numbers["racialBonusPercentDamage"] = {0, 12, 12};
    setRec.strings["petBonusName"] = {"", "", "records/skills/custommod/syn_minion.dbr"};
    b.add("records/items/lootsets/syn_set.dbr", "ItemSet", setRec);

    const Catalog cat = b.finish();
    auto findProp = [&](std::string_view path, std::string_view key) -> const Property* {
        for (const auto& e : cat.entries) {
            if (e.path != path) continue;
            for (const auto& p : e.properties)
                if (p.key == key) return &p;
        }
        return nullptr;
    };
    auto checkRange = [&](std::string_view path, std::string_view key, double lo, double hi) {
        const auto* p = findProp(path, key);
        CHECK(p != nullptr && p->numeric && std::abs(p->range.low - lo) < 1e-4 && std::abs(p->range.high - hi) < 1e-4);
    };

    // 武器基础点伤合并为 33 – 40
    const auto* basePoi = findProp("records/items/gearweapons/caster/syn_dagger.dbr", "offensiveBasePoisonMin");
    CHECK(basePoi != nullptr && basePoi->value == "33 – 40" && basePoi->range.low == 33 && basePoi->range.high == 40);
    // 武器附加火焰点伤 10..20 (jitter 20%, scale 45%):
    // jMin=[8,12] -> scaledMin=[11,17]; jSpread(10)=[8,12] unscaled -> max=[19,29]
    checkRange("records/items/gearweapons/caster/syn_dagger.dbr", "offensiveFireMin", 11, 29);
    checkRange("records/items/gearweapons/caster/syn_dagger.dbr", "offensivePoisonModifier", 232, 348);
    // 全伤不缩放: 100 ± 20% = [80, 120]
    checkRange("records/items/gearweapons/caster/syn_dagger.dbr", "offensiveTotalDamageModifier", 80, 120);
    // 护甲穿透固定 100%
    checkRange("records/items/gearweapons/caster/syn_dagger.dbr", "offensivePierceRatioMin", 100, 100);
    // 固定降抗不缩放: 25 ± 20% = [20, 30] 且附带持续 3 秒
    const auto* rr = findProp("records/items/gearweapons/caster/syn_dagger.dbr", "offensiveTotalResistanceReductionAbsoluteMin");
    CHECK(rr != nullptr && rr->range.low == 20 && rr->range.high == 30 && rr->value.find("持续 3 秒") != std::string::npos);
    // Skill 浮动无 min-1 钳制: 4 固定为 [4, 4]；经验加成固定为 [40, 40]
    checkRange("records/items/gearweapons/caster/syn_dagger.dbr", "skillCooldownReduction", 4, 4);
    checkRange("records/items/gearweapons/caster/syn_dagger.dbr", "characterIncreasedExperience", 40, 40);
    checkRange("records/items/gearweapons/caster/syn_dagger.dbr", "characterSpellCastSpeedModifier", 15, 21);
    checkRange("records/items/gearweapons/caster/syn_dagger.dbr", "characterDefensiveAbility", 44, 66);
    checkRange("records/items/gearweapons/caster/syn_dagger.dbr", "racialBonusPercentDamage", 15, 15);
    // +技能 / +专精合并为单行可读词条
    const auto* augS = findProp("records/items/gearweapons/caster/syn_dagger.dbr", "augmentSkillLevel1");
    CHECK(augS != nullptr && augS->label == "技能加成 · 火焰打击" && augS->value == "+3");
    const auto* augM = findProp("records/items/gearweapons/caster/syn_dagger.dbr", "augmentMasteryLevel1");
    CHECK(augM != nullptr && augM->label == "专精全技能 · 爆破专家" && augM->value == "+1");

    // 护手：DoT 20/s (jitter 20%, scale 40%) -> jMin=[16,24] -> scaled=[22,33] -> ×5秒 = [110, 165]
    checkRange("records/items/gearhands/syn_hands.dbr", "defensiveProtection", 1105, 1105);
    checkRange("records/items/gearhands/syn_hands.dbr", "characterManaRegen", 7.5, 7.5);
    checkRange("records/items/gearhands/syn_hands.dbr", "defensiveFireMaxResist", 5, 5);
    const auto* dotPoi = findProp("records/items/gearhands/syn_hands.dbr", "offensiveSlowPoisonMin");
    CHECK(dotPoi != nullptr && dotPoi->range.low == 110 && dotPoi->range.high == 165 &&
          dotPoi->value.find("持续 5 秒") != std::string::npos);
    checkRange("records/items/gearhands/syn_hands.dbr", "offensiveSlowPoisonDurationModifier", 33, 50);
    // 转化使用浮点乘法浮动: 15 * [0.8, 1.2] = [12, 18]
    const auto* conv = findProp("records/items/gearhands/syn_hands.dbr", "conversionPercentage");
    CHECK(conv != nullptr && conv->label == "伤害转化（物理 → 火焰）" &&
          std::abs(conv->range.low - 12.0) < 1e-4 && std::abs(conv->range.high - 18.0) < 1e-4);

    // 盾牌：格挡与物理点伤均固定
    checkRange("records/items/gearweapons/shields/syn_shield.dbr", "defensiveBlockChance", 35, 35);
    checkRange("records/items/gearweapons/shields/syn_shield.dbr", "defensiveBlock", 944, 944);
    checkRange("records/items/gearweapons/shields/syn_shield.dbr", "blockAbsorption", 100, 100);
    checkRange("records/items/gearweapons/shields/syn_shield.dbr", "offensivePhysicalMin", 120, 160);
    checkRange("records/items/gearweapons/shields/syn_shield.dbr", "offensiveBaseLightningMin", 65, 65);

    // 宠物加成（非 /petbonus/ 路径）成功展开并继承父装备 20% 浮动
    checkRange("records/items/gearhead/syn_helm.dbr", "defensiveProtection", 933, 933);
    checkRange("records/items/gearhead/syn_helm.dbr", "petBonusName.offensiveTotalDamageModifier", 64, 96);
    checkRange("records/items/gearhead/syn_helm.dbr", "petBonusName.characterAttackSpeedModifier", 7, 9);
    checkRange("records/items/gearhead/syn_helm.dbr", "petBonusName.conversionPercentage", 80, 100);

    // 套装 2件套种族加成与 3件套宠物展开均保留 "N件套 · " 前缀
    const auto setIt = cat.sets.find("records/items/lootsets/syn_set.dbr");
    CHECK(setIt != cat.sets.end());
    if (setIt != cat.sets.end()) {
        bool hasSetRace = false, hasSetPet = false;
        for (const auto& p : setIt->second) {
            if (p.label == "2件套 · 对亡灵伤害加成") hasSetRace = true;
            if (p.label.find("3件套 · 宠物加成") != std::string::npos) hasSetPet = true;
        }
        CHECK(hasSetRace && hasSetPet);
    }

    // 验证纯文件解析后的总 DoT 数值可直接被图鉴区间筛选命中（110~165 命中 [120, 150]）
    Database db;
    CHECK(db.open(":memory:") && db.replace(cat, "stat_acc"));
    Query q;
    q.filter.showHidden = true;
    q.filter.stat = "毒素伤害";
    q.filter.withRange = true;
    q.filter.low = 120;
    q.filter.high = 150;
    Page page;
    CHECK(db.read(q, page) && page.total == 1);
}

void testMultiLanguageTagsUi() {
    // 1) 英文 tags_ui.txt + tags_items.txt 完整驱动：零中文残留、复合属性全部采用游戏原生模板
    Tags enTags;
    addTags(enTags,
            "tagItemName=Mythical Flameblade\n"
            "tagSkillCadence=Cadence\n"
            "tagClassSoldier=Soldier\n"
            "tagChthonic=Chthonics\n"
            "tagSetName=Flame Set\n"
            "tagCharOffensiveAbility={%+.0f0} {^E}Offensive Ability\n"
            "tagCharLifeRegen={%+.1f0} {^E}Health Regenerated per second\n"
            "DamageFire={%t0} {^E}Fire Damage\n"
            "DamageModifierFire={%+.0f0}% {^E}Fire Damage\n"
            "DefenseFire={%.0f0}% {^E}Fire Resistance\n"
            "DefenseFireMaxResist={%+.0f0}% {^E}Max Fire Resistance\n"
            "SkillCooldownReduction=+{%.0f0}% {^E}Skill Cooldown Reduction\n"
            "tagDamageConversion={%.0f0}% {^E}{%s1} converted to {%s2}\n"
            "tagConversionPhysical=Physical Damage\n"
            "tagConversionFire=Fire Damage\n"
            "ItemSkillIncrement={+%d0} {^E}to {%s1}\n"
            "ItemMasteryIncrement={+%d0} {^E}to all skills in {%s1}\n"
            "RacialBonusPercentDamage={%+.0f0}% {^E}Damage to {%s1}\n"
            "tagSetItems=({%d0}) Set\n"
            "tagSeconds={^E}Seconds\n"
            "tagPerSecond=per Second\n"
            "DamageSingleFormatTime={^E}over {^H}{%.1f0} {^E}Seconds\n"
            "tagChanceOf={%.1f0}% {^E}{Chance of {^H}\n"
            "tagAutoSkillCondition07=({%d0}% Chance on Attack)\n"
            "tagCharLevel=Level {%d0}\n"
            "tagUntradeable=Untradeable\n"
            "tagItemGrantSkill=Grants Skill:\n"
            // 模拟未来资料片新增属性（未在 C++ 中硬编码，纯靠规律探测自动命中 tags_ui.txt）
            "tagCharAstralFocus={%+.0f0}% {^E}Astral Focus\n"
            "DefenseVoid={%.0f0}% {^E}Void Resistance\n");

    Builder enBuilder(enTags, false);
    Fields ctrl;
    ctrl.strings["triggerType"] = {"AttackEnemy"};
    ctrl.numbers["chanceToRun"] = {25};
    enBuilder.add("records/controllers/itemskills/cast_on_attack.dbr", "Skill", ctrl);

    Fields sk;
    sk.strings["skillDisplayName"] = {"tagSkillCadence"};
    enBuilder.add("records/skills/playerclass01/cadence.dbr", "Skill_Attack", sk);
    Fields mas;
    mas.strings["skillDisplayName"] = {"tagClassSoldier"};
    enBuilder.add("records/skills/playerclass01/classtree_soldier.dbr", "Skill_Mastery", mas);

    Fields item;
    item.strings["itemNameTag"] = {"tagItemName"};
    item.strings["itemClassification"] = {"Legendary"};
    item.strings["itemSetName"] = {"records/items/lootsets/hier_set.dbr"};
    item.numbers["levelRequirement"] = {94};
    item.numbers["characterOffensiveAbility"] = {100};
    item.numbers["characterLifeRegen"] = {12.5};
    item.numbers["offensiveFireModifier"] = {80};
    item.numbers["defensiveFire"] = {30};
    item.numbers["defensiveFireMaxResist"] = {5};
    item.numbers["skillCooldownReduction"] = {10};
    item.numbers["offensiveStunMin"] = {1.5};
    item.numbers["offensiveStunChance"] = {15};
    item.numbers["conversionPercentage"] = {30};
    item.strings["conversionInType"] = {"Physical"};
    item.strings["conversionOutType"] = {"Fire"};
    item.strings["augmentSkillName1"] = {"records/skills/playerclass01/cadence.dbr"};
    item.numbers["augmentSkillLevel1"] = {2};
    item.strings["augmentMasteryName1"] = {"records/skills/playerclass01/classtree_soldier.dbr"};
    item.numbers["augmentMasteryLevel1"] = {1};
    item.strings["racialBonusRace"] = {"Chthonic"};
    item.numbers["racialBonusPercentDamage"] = {12};
    item.strings["itemSkillAutoController"] = {"records/controllers/itemskills/cast_on_attack.dbr"};
    item.strings["itemSkillLevelEq"] = {"12"};
    item.numbers["untradeable"] = {1};
    enBuilder.add("records/items/gearweapons/swords1h/en_sword.dbr", "WeaponMelee_Sword", item);

    Fields set;
    set.strings["setName"] = {"tagSetName"};
    set.numbers["defensiveFire"] = {0, 25, 25};
    enBuilder.add("records/items/lootsets/en_set.dbr", "ItemSet", set);

    const Catalog enCat = enBuilder.finish();
    CHECK(enCat.entries.size() == 1);
    auto findEn = [&](std::string_view key) -> const Property* {
        for (const auto& p : enCat.entries.front().properties)
            if (p.key == key) return &p;
        return nullptr;
    };
    for (const auto& p : enCat.entries.front().properties) {
        CHECK(!hasHan(p.label) && !hasHan(p.value));
    }
    CHECK(findEn("characterOffensiveAbility") && findEn("characterOffensiveAbility")->label == "Offensive Ability");
    CHECK(findEn("characterLifeRegen") && findEn("characterLifeRegen")->value.find("per Second") != std::string::npos);
    CHECK(findEn("defensiveFire") && findEn("defensiveFire")->label == "Fire Resistance");
    CHECK(findEn("defensiveFireMaxResist") && findEn("defensiveFireMaxResist")->label == "Max Fire Resistance");
    CHECK(findEn("skillCooldownReduction") && findEn("skillCooldownReduction")->label == "Skill Cooldown Reduction");
    CHECK(findEn("conversionPercentage") &&
          findEn("conversionPercentage")->label == "Physical Damage converted to Fire Damage");
    CHECK(findEn("augmentSkillLevel1") && findEn("augmentSkillLevel1")->label == "to Cadence");
    CHECK(findEn("augmentMasteryLevel1") && findEn("augmentMasteryLevel1")->label == "to all skills in Soldier");
    CHECK(findEn("racialBonusPercentDamage") && findEn("racialBonusPercentDamage")->label == "Damage to Chthonics");
    CHECK(findEn("itemSkillAutoController") && findEn("itemSkillAutoController")->value == "25% Chance on Attack");
    CHECK(findEn("itemSkillLevelEq") && findEn("itemSkillLevelEq")->value == "Level 12");
    CHECK(findEn("untradeable") && findEn("untradeable")->label == "Untradeable" &&
          findEn("untradeable")->value == "Untradeable");
    CHECK(findEn("offensiveStunMin") &&
          findEn("offensiveStunMin")->value.find("15% Chance of") != std::string::npos &&
          findEn("offensiveStunMin")->value.find("Seconds") != std::string::npos);
    const auto enSetIt = enCat.sets.find("records/items/lootsets/en_set.dbr");
    CHECK(enSetIt != enCat.sets.end() && !enSetIt->second.empty() &&
          enSetIt->second.front().label == "(2) Set · Fire Resistance");

    // 2) 未来资料片新增字段自动探测 & 未知字段英文驼峰可读化
    CHECK(propertyLabel("characterAstralFocus", enTags, false) == "Astral Focus");
    CHECK(propertyLabel("defensiveVoid", enTags, false) == "Void Resistance");
    CHECK(propertyLabel("offensiveQuantumFluxMin", enTags, false) == "Offensive Quantum Flux");

    // 3) 第三方语言（德语）验证：代码里零德语硬编码，直接跟随德语 tags_ui.txt 输出
    Tags deTags;
    addTags(deTags,
            "tagCharOffensiveAbility={%+.0f0} {^E}Angriffsqualität\n"
            "DefenseFire={%.0f0}% {^E}Feuerwiderstand\n"
            "tagSetItems=({%d0}) Set\n");
    CHECK(propertyLabel("characterOffensiveAbility", deTags, false) == "Angriffsqualität");
    CHECK(propertyLabel("defensiveFire", deTags, false) == "Feuerwiderstand");
    CHECK(formatSetPrefix(4, deTags, false) == "(4) Set · ");
}

void testPropertyHierarchyGrouping() {
    // 1) 装备同时含基础属性 + 战宠加成 + 两条技能修正 + 赋予技能（含等级、触发、说明与冷却/伤害）
    Tags zhTags;
    addTags(zhTags,
            "tagItemName=神话烈焰之刃\n"
            "tagSkillMeteor=流星雨\n"
            "tagSkillMeteorDesc=召唤炽热流星轰击目标区域。\n"
            "tagSkillStrike=火焰打击\n"
            "tagSkillPox=血瘟疫\n"
            "tagSetName=烈焰套装\n"
            "tagSetDesc=古代烈焰法师遗留的武装。\n"
            "tagCharOffensiveAbility={%+.0f0} {^E}攻击能力\n"
            "DamageFire={%t0} {^E}火焰伤害\n"
            "DamageLife={%t0} {^E}活力伤害\n"
            "DefenseFire={%.0f0}% {^E}火焰抗性\n"
            "CooldownTime={^E}技能冷却时间\n"
            "ManaCost={^E}能量消耗\n"
            "tagItemGrantSkill=授予技能：\n"
            "tagItemSkillModified={^E}至 {^Z}{%s0}\n"
            "tagPetBonusNameAllPets=所有战宠加成\n"
            "tagCharAttackSpeedModifier={%+.0f0}% {^E}攻击速度\n"
            "tagAutoSkillCondition07=(攻击时有 {%d0}% 的几率施放该技能)\n"
            "tagSetItems=({%d0}) 套装\n"
            "tagSeconds={^E}秒\n"
            "tagCharLevel={%d0} 级\n");

    Builder b(zhTags, true);
    Fields ctrl;
    ctrl.strings["triggerType"] = {"AttackEnemy"};
    ctrl.numbers["chanceToRun"] = {25};
    b.add("records/controllers/itemskills/on_atk.dbr", "Skill", ctrl);

    Fields skGrant;
    skGrant.strings["skillDisplayName"] = {"tagSkillMeteor"};
    skGrant.strings["skillBaseDescription"] = {"tagSkillMeteorDesc"};
    skGrant.numbers["offensiveLifeMin"] = {180};
    skGrant.numbers["skillCooldownTime"] = {3.5};
    skGrant.numbers["skillManaCost"] = {50};
    b.add("records/skills/itemskills/meteor.dbr", "Skill_Attack", skGrant);

    Fields skT1, skT2, skM1, skM2, petSk;
    skT1.strings["skillDisplayName"] = {"tagSkillStrike"};
    b.add("records/skills/playerclass02/firestrike.dbr", "Skill_Attack", skT1);
    skT2.strings["skillDisplayName"] = {"tagSkillPox"};
    b.add("records/skills/playerclass03/bloodypox.dbr", "Skill_Attack", skT2);
    skM1.numbers["offensiveFireMin"] = {45};
    b.add("records/skills/itemskills/mod_strike.dbr", "Skill_Modifier", skM1);
    skM2.numbers["offensiveLifeMin"] = {60};
    b.add("records/skills/itemskills/mod_pox.dbr", "Skill_Modifier", skM2);
    petSk.numbers["characterAttackSpeedModifier"] = {12};
    b.add("records/creatures/petbonus/pet_fast.dbr", "", petSk);

    Fields item;
    item.strings["itemNameTag"] = {"tagItemName"};
    item.strings["itemClassification"] = {"Legendary"};
    item.strings["itemSetName"] = {"records/items/lootsets/hier_set.dbr"};
    item.numbers["levelRequirement"] = {94};
    item.numbers["characterOffensiveAbility"] = {80};
    item.strings["itemSkillName"] = {"records/skills/itemskills/meteor.dbr"};
    item.strings["itemSkillAutoController"] = {"records/controllers/itemskills/on_atk.dbr"};
    item.strings["itemSkillLevelEq"] = {"12"};
    item.strings["petBonusName"] = {"records/creatures/petbonus/pet_fast.dbr"};
    item.numbers["petBonusLevel"] = {1};
    item.strings["modifiedSkillName1"] = {"records/skills/playerclass02/firestrike.dbr"};
    item.strings["modifierSkillName1"] = {"records/skills/itemskills/mod_strike.dbr"};
    item.strings["modifiedSkillName2"] = {"records/skills/playerclass03/bloodypox.dbr"};
    item.strings["modifierSkillName2"] = {"records/skills/itemskills/mod_pox.dbr"};
    b.add("records/items/gearweapons/swords1h/hier_sword.dbr", "WeaponMelee_Sword", item);

    // 2) 套装：2 件套基础属性 + 3 件套战宠 + 4 件套技能修正与赋予技能（含标量 itemSkillLevel）
    Fields set;
    set.strings["setName"] = {"tagSetName"};
    set.strings["setDescription"] = {"tagSetDesc"};
    set.numbers["defensiveFire"] = {0, 30, 30, 30};
    set.strings["petBonusName"] = {"", "", "records/creatures/petbonus/pet_fast.dbr", ""};
    set.strings["modifiedSkillName1"] = {"", "", "", "records/skills/playerclass02/firestrike.dbr"};
    set.strings["modifierSkillName1"] = {"", "", "", "records/skills/itemskills/mod_strike.dbr"};
    set.strings["itemSkillName"] = {"", "", "", "records/skills/itemskills/meteor.dbr"};
    set.strings["itemSkillLevelEq"] = {"10"};
    set.strings["itemSkillAutoController"] = {"records/controllers/itemskills/on_atk.dbr"};
    b.add("records/items/lootsets/hier_set.dbr", "ItemSet", set);

    const Catalog cat = b.finish();
    CHECK(cat.entries.size() == 1);
    // itemSetName 保留在原始 properties 供过滤器与“套装组件与奖励”首行读取，不出现在装备属性范围分组中
    CHECK(std::any_of(cat.entries.front().properties.begin(), cat.entries.front().properties.end(),
                      [](const Property& p) { return p.key == "itemSetName" && p.value == "烈焰套装"; }));
    const auto sections = groupProperties(cat.entries.front().properties, false);
    // 期望 5 个顶层分组：Base（不含 itemSetName） + PetBonus + 2 个 SkillModifier + GrantedSkill
    CHECK(sections.size() == 5);
    if (sections.size() == 5) {
        CHECK(sections[0].kind == PropertySectionKind::Base && sections[0].items.size() == 1 &&
              sections[0].items[0].label == "攻击能力");

        CHECK(sections[1].kind == PropertySectionKind::PetBonus && sections[1].title == "所有战宠加成" &&
              sections[1].subtitle.empty() && sections[1].items.size() == 1 &&
              sections[1].items[0].label == "攻击速度");

        CHECK(sections[2].kind == PropertySectionKind::SkillModifier && sections[2].title == "至 火焰打击" &&
              sections[2].items.size() == 1 && sections[2].items[0].label == "火焰伤害");
        CHECK(sections[3].kind == PropertySectionKind::SkillModifier && sections[3].title == "至 血瘟疫" &&
              sections[3].items.size() == 1 && sections[3].items[0].label == "活力伤害");

        const auto& sk = sections[4];
        CHECK(sk.kind == PropertySectionKind::GrantedSkill);
        CHECK(sk.title == "授予技能：流星雨");
        CHECK(sk.subtitle == "12 级 · 攻击时有 25% 的几率施放该技能");
        CHECK(sk.description == "召唤炽热流星轰击目标区域。");
        CHECK(sk.items.size() == 3);
        // 技能冷却/能量消耗排在伤害前面，且子属性不含 "授予技能 · " 前缀
        if (sk.items.size() == 3) {
            CHECK(sk.items[0].label == "技能冷却时间");
            CHECK(sk.items[1].label == "能量消耗");
            CHECK(sk.items[2].label == "活力伤害");
        }
    }

    // 校验套装分层：套装说明 + (2) 套装 + (3) 套装 + (3)内战宠 + (4) 套装 + (4)内技能修正 + (4)内赋予技能（合并了标量 Lv10 与触发条件）
    const auto setIt = cat.sets.find("records/items/lootsets/hier_set.dbr");
    CHECK(setIt != cat.sets.end());
    if (setIt != cat.sets.end()) {
        const auto setSecs = groupProperties(setIt->second, true);
        CHECK(setSecs.size() == 7);
        if (setSecs.size() == 7) {
            CHECK(setSecs[0].kind == PropertySectionKind::Base &&
                  setSecs[0].description == "古代烈焰法师遗留的武装。");
            CHECK(setSecs[1].kind == PropertySectionKind::SetTier && setSecs[1].tier == 2 &&
                  setSecs[1].title == "(2) 套装" && setSecs[1].items.size() == 1 &&
                  setSecs[1].items[0].label == "火焰抗性");
            CHECK(setSecs[2].kind == PropertySectionKind::SetTier && setSecs[2].tier == 3 &&
                  setSecs[2].title == "(3) 套装");
            CHECK(setSecs[3].kind == PropertySectionKind::PetBonus && setSecs[3].tier == 3 &&
                  setSecs[3].indent == 1 && setSecs[3].title == "所有战宠加成" &&
                  setSecs[3].items.size() == 1 && setSecs[3].items[0].label == "攻击速度");
            CHECK(setSecs[4].kind == PropertySectionKind::SetTier && setSecs[4].tier == 4 &&
                  setSecs[4].title == "(4) 套装");
            CHECK(setSecs[5].kind == PropertySectionKind::SkillModifier && setSecs[5].tier == 4 &&
                  setSecs[5].indent == 1 && setSecs[5].title == "至 火焰打击" &&
                  setSecs[5].items.size() == 1 && setSecs[5].items[0].label == "火焰伤害");
            CHECK(setSecs[6].kind == PropertySectionKind::GrantedSkill && setSecs[6].tier == 4 &&
                  setSecs[6].indent == 1 && setSecs[6].title == "授予技能：流星雨" &&
                  setSecs[6].subtitle == "10 级 · 攻击时有 25% 的几率施放该技能" &&
                  setSecs[6].description == "召唤炽热流星轰击目标区域。");
        }
    }
}

int main(int argc, char** argv) {
    testModel();
    testDatabase();
    testLocalizedDetails();
    testSourceGraphAndSemantics();
    testZipAndModTagFallback();
    testStatRangeAccuracy();
    testMultiLanguageTagsUi();
    testPropertyHierarchyGrouping();
    if (argc > 1) testFiles(argv[1]);
    std::printf("图鉴测试：通过 %d，失败 %d\n", passed, failed);
    return failed ? 1 : 0;
}
