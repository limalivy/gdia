#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <string>

#include "core/text.h"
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
    const auto lines = removeBaseline({{5, "词缀戒指"}, {19, "+4 体格"}, {19, "+4 体格"},
                                       {20, "等级 80"}, {19, "赋予技能"}}, {{19, "+4 体格"}});
    CHECK(lines.size() == 2 && lines.front().text == "+4 体格" && lines.back().text == "赋予技能");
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

    std::vector<PreviewTask> tasks;
    CHECK(db.pending(prefix, 1, tasks) && tasks.size() == 1 && tasks.front().kind == Kind::Prefix);
    const std::vector<std::pair<std::string, std::vector<gdia::TextLine>>> previews{
        {prefix, {{19, "+100% 火焰伤害 [100 - 125]"}}}};
    CHECK(!db.writePreviews("stale", previews));
    CHECK(db.writePreviews("example", previews));
    q.filter.stat = "火焰伤害";
    q.filter.withRange = true; q.filter.low = 121; q.filter.high = 122;
    CHECK(db.read(q, page) && page.total == 1 && page.preview.size() == 1 && page.previewed == 1);
    CHECK(!db.read(q, page, nullptr, [] { return true; }) && db.read(q, page));
    tasks.clear();
    CHECK(db.pending(prefix, 1, tasks) && tasks.empty());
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
    base.strings["modifiedSkillName1"] = {wrapper};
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
    CHECK(hasProperty("itemSkillName.offensiveBaseFireMin[3]", "赋予技能 · 基础火焰伤害下限", ""));
    CHECK(hasProperty("modifiedSkillName1", "修正的技能", "合成技能"));
    CHECK(hasProperty("modifierSkillName1.characterOffensiveAbilityModifier", "技能修正效果 · 合成技能 · 攻击能力加成", ""));
    CHECK(hasProperty("modifierSkillName1.refreshCooldownTrigger", "技能修正效果 · 合成技能 · 缩短冷却触发条件",
                      "攻击命中时、攻击造成暴击时"));
    CHECK(hasProperty("modifierSkillName1.conversionInType", "技能修正效果 · 合成技能 · 转化前伤害类型", "眩晕"));
    CHECK(std::none_of(localized.properties.begin(), localized.properties.end(),
                       [](const auto& p) {
                           return p.key == "modifierSkillName1" || p.key == "itemSkillName.conversionInType" ||
                                  p.key == "itemSkillName.conversionOutType" || p.key == "itemSkillName.refreshDurationTrigger";
                       }));
    CHECK(hasProperty("conversionInType2", "转化前伤害类型", "火焰"));
    CHECK(hasProperty("conversionOutType2", "转化后伤害类型", "冰冷"));
    CHECK(hasProperty("conversionPercentage2", "伤害转化比例", ""));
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
        CHECK(hasProp("blockRecoveryTime", "格挡恢复时间", ""));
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
    CHECK(!catalog.carriers[0].empty() && !catalog.carriers[1].empty() && !catalog.carriers[2].empty());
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

int main(int argc, char** argv) {
    testModel();
    testDatabase();
    testLocalizedDetails();
    testSourceGraphAndSemantics();
    if (argc > 1) testFiles(argv[1]);
    std::printf("图鉴测试：通过 %d，失败 %d\n", passed, failed);
    return failed ? 1 : 0;
}
