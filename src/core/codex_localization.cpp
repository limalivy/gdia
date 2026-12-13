#include "core/codex_localization.h"

#include <cstdlib>
#include <sstream>
#include <unordered_map>

#include "core/codex_model.h"

namespace gdia::codex {
namespace {

using Labels = std::unordered_map<std::string_view, std::string_view>;

std::string_view labelOf(const Labels& labels, std::string_view key) {
    const auto found = labels.find(key);
    return found == labels.end() ? std::string_view{} : found->second;
}

bool takePrefix(std::string_view& text, std::string_view prefix) {
    if (text.substr(0, prefix.size()) != prefix) return false;
    text.remove_prefix(prefix.size());
    return true;
}

constexpr std::pair<std::string_view, std::string_view> damageTypes[] = {
    {"Physical", "物理"}, {"Fire", "火焰"}, {"Cold", "冰冷"}, {"Lightning", "闪电"},
    {"Poison", "酸性"}, {"Acid", "酸性"}, {"Pierce", "穿刺"}, {"Life", "活力"},
    {"Aether", "以太"}, {"Chaos", "混乱"}, {"Elemental", "元素"}, {"Bleeding", "流血"},
};

std::string damageStat(std::string_view key) {
    std::string_view kind, prefix;
    if (takePrefix(key, "offensive")) kind = "伤害";
    else if (takePrefix(key, "defensive")) kind = "抗性";
    else if (takePrefix(key, "retaliation")) kind = "反击伤害";
    else return {};

    if (takePrefix(key, "Base")) prefix = "基础";
    else if (takePrefix(key, "Bonus")) prefix = "附加";
    const auto combine = [&](std::string_view type, std::string_view suffix, bool useKind = true) {
        return std::string(prefix) + std::string(type) + (useKind ? std::string(kind) : "") + std::string(suffix);
    };
    static const Labels tails = {
        {"Min", "下限"}, {"Max", "上限"}, {"Modifier", "加成"}, {"Chance", "几率"},
        {"ModifierChance", "加成触发几率"}, {"DurationMin", "持续时间下限"},
        {"DurationMax", "持续时间上限"}, {"DurationModifier", "持续时间加成"},
        {"MaxResist", "上限"}, {"Resistance", ""}, {"ResistanceChance", "生效几率"},
        {"Global", "全局应用"}, {"XOR", "互斥设置"},
    };
    static const Labels effects = {
        {"Freeze", "冻结"}, {"Stun", "眩晕"}, {"Petrify", "石化"}, {"Confusion", "混乱控制"},
        {"Fear", "恐惧"}, {"Knockdown", "击倒"}, {"Sleep", "睡眠"}, {"Trap", "定身"},
        {"Convert", "策反"}, {"Taunt", "嘲讽"}, {"Disruption", "技能打断"},
        {"SlowAttackSpeed", "降低攻击速度"}, {"SlowRunSpeed", "降低移动速度"}, {"SlowTotalSpeed", "降低总速度"},
        {"SlowDefensiveAbility", "降低防御能力"}, {"SlowOffensiveAbility", "降低攻击能力"},
        {"SlowDefensiveReduction", "降低护甲"}, {"Fumble", "近战攻击失误"},
        {"ProjectileFumble", "投射物攻击失误"}, {"ManaBurnDrain", "能量燃烧"}, {"LifeLeech", "攻击伤害转为生命"},
        {"SlowManaLeach", "能量吸取"}, {"SlowLifeLeach", "生命吸取"}, {"PercentCurrentLife", "生命百分比削减"},
        {"TotalDamageReductionPercent", "降低目标伤害"}, {"TotalResistanceReductionAbsolute", "降低所有抗性（固定值）"},
        {"TotalResistanceReductionPercent", "降低所有抗性（百分比）"},
        {"ElementalResistanceReductionAbsolute", "降低元素抗性（固定值）"},
        {"ElementalResistanceReductionPercent", "降低元素抗性（百分比）"},
        {"PhysicalReductionPercent", "降低物理抗性（百分比）"},
        {"CrowdControl", "控制效果"},
    };
    const auto tailOf = [&](std::string_view stem) {
        if (key.substr(0, stem.size()) != stem) return key;
        return key.substr(stem.size());
    };
    for (const auto& [stem, name] : effects) {
        const auto tail = tailOf(stem);
        const auto suf = tails.find(tail);
        if (tail.size() == key.size() || (!tail.empty() && suf == tails.end())) continue;
        const auto value = tail.empty() || tail == "Min" ? std::string_view{} : suf->second;
        if (kind == "抗性") return combine(name, "抗性" + std::string(value), false);
        if (kind == "反击伤害") return "反击施加" + combine(name, value, false);
        return combine(name, value, false);
    }
    const auto findDamage = [&](std::string_view stem, std::string_view name) -> std::string {
        const auto tail = tailOf(stem);
        if (tail.size() == key.size()) return {};
        if (kind == "抗性") {
            if (tail == "Duration") return combine(name, "持续时间缩减", false);
            if (tail == "DurationModifier") return combine(name, "持续时间抗性加成", false);
            if (stem == "Poison") name = "酸性与毒素";
        }
        if (tail.empty()) return combine(name, {});
        const auto found = tails.find(tail);
        return found == tails.end() ? std::string{} : combine(name, found->second);
    };
    for (const auto& [stem, name] : damageTypes)
        if (auto label = findDamage(stem, name); !label.empty()) return label;
    for (const auto& [stem, name] : {std::pair{"SlowPhysical", "创伤"}, {"SlowFire", "燃烧"},
             {"SlowCold", "霜燃"}, {"SlowLightning", "电击"}, {"SlowLife", "活力衰减"},
             {"SlowPoison", "毒素"}, {"SlowBleeding", "流血"}})
        if (auto label = findDamage(stem, name); !label.empty()) return label;
    return {};
}

}  // namespace

std::string propertyLabel(std::string_view key) {
    static const Labels exact = {
        {"characterLife", "生命"}, {"characterLifeModifier", "生命加成"}, {"characterMana", "能量"},
        {"characterStrength", "体格"}, {"characterDexterity", "灵巧"}, {"characterIntelligence", "精神"},
        {"characterOffensiveAbility", "攻击能力"}, {"characterDefensiveAbility", "防御能力"},
        {"characterAttackSpeedModifier", "攻击速度"}, {"characterRunSpeedModifier", "移动速度"},
        {"characterSpellCastSpeedModifier", "施法速度"}, {"characterTotalSpeedModifier", "总速度"},
        {"characterLifeRegen", "生命恢复"}, {"characterManaRegen", "能量恢复"},
        {"characterBaseAttackSpeed", "基础攻击速度"}, {"characterBaseAttackSpeedTag", "基础攻击速度"},
        {"characterArmorStrengthReqReduction", "护甲体格需求降低"},
        {"characterAttackSpeedMaxModifier", "攻击速度上限加成"}, {"characterConstitutionModifier", "体质储备加成"},
        {"characterDefensiveAbilityModifier", "防御能力加成"}, {"characterOffensiveAbilityModifier", "攻击能力加成"},
        {"characterDefensiveBlockRecoveryReduction", "盾牌格挡恢复时间缩短"},
        {"characterDeflectProjectile", "偏转投射物几率"}, {"characterDodgePercent", "近战闪避几率"},
        {"characterDexterityModifier", "灵巧加成"}, {"characterIntelligenceModifier", "精神加成"},
        {"characterStrengthModifier", "体格加成"}, {"characterEnergyAbsorptionPercent", "吸收敌人法术能量"},
        {"characterGlobalReqReduction", "装备属性需求降低"}, {"characterHealIncreasePercent", "治疗效果加成"},
        {"characterIncreasedExperience", "经验获取加成"}, {"characterLevelReqReduction", "装备等级需求降低"},
        {"characterHuntingDexterityReqReduction", "远程武器灵巧需求降低"},
        {"characterMeleeDexterityReqReduction", "近战武器灵巧需求降低"},
        {"characterMeleeIntelligenceReqReduction", "近战武器精神需求降低"},
        {"characterMeleeStrengthReqReduction", "近战武器体格需求降低"},
        {"characterWeaponStrengthReqReduction", "武器体格需求降低"},
        {"characterLifeMultModifier", "生命乘数加成"}, {"characterLifeRegenModifier", "生命恢复加成"},
        {"characterLightRadius", "照明半径"}, {"characterManaLimitReserve", "保留能量"},
        {"characterManaModifier", "能量加成"}, {"characterManaRegenModifier", "能量恢复加成"},
        {"characterRunSpeedMaxModifier", "移动速度上限加成"}, {"characterSpellCastSpeedMaxModifier", "施法速度上限加成"},
        {"defensiveProtection", "护甲"}, {"defensiveProtectionModifier", "护甲加成"},
        {"defensiveProtectionChance", "护甲加成生效几率"}, {"defensiveBonusProtection", "额外护甲"},
        {"defensiveBlock", "格挡"}, {"defensiveBlockAmount", "格挡量"}, {"defensiveBlockAmountModifier", "格挡伤害量加成"},
        {"defensiveBlockChance", "盾牌格挡几率"}, {"defensiveBlockModifier", "盾牌格挡加成"},
        {"defensiveAbsorptionModifier", "伤害吸收加成"}, {"defensiveAllResistance", "所有抗性"},
        {"defensiveAllMaxResist", "所有抗性上限"}, {"defensiveReflect", "伤害反弹"},
        {"defensivePercentReflectionResistance", "反射伤害减免"}, {"defensiveTotalSpeedResistance", "减速抗性"},
        {"offensiveCritDamageModifier", "暴击伤害"}, {"offensivePierceRatioMin", "护甲穿透"},
        {"offensiveTotalDamageModifier", "全伤害加成"}, {"offensiveTotalDamageModifierChance", "全伤害加成触发几率"},
        {"offensiveDamageMultModifier", "伤害乘数加成"}, {"offensiveGlobalChance", "全局生效几率"},
        {"retaliationDamageMultModifier", "反击伤害乘数加成"}, {"retaliationDamagePct", "附加反击伤害比例"},
        {"retaliationTotalDamageModifier", "全反击伤害加成"}, {"retaliationTotalDamageModifierChance", "全反击伤害加成触发几率"},
        {"strengthRequirement", "体格需求"}, {"dexterityRequirement", "灵巧需求"},
        {"intelligenceRequirement", "精神需求"}, {"armorProtection", "护甲"},
        {"blockAbsorption", "格挡伤害吸收"}, {"blockRecoveryTime", "格挡恢复时间"},
        {"racialBonusPercentDamage", "对特定种族伤害加成"}, {"racialBonusPercentDefense", "来自特定种族伤害降低"},
        {"racialBonusAbsoluteDamage", "对特定种族附加伤害"}, {"racialBonusAbsoluteDefense", "来自特定种族伤害减免"},
        {"racialBonusRace", "克制种族"}, {"untradeable", "交易限制"}, {"artifactClassification", "圣物阶位"},
        {"itemSkillName", "赋予技能"}, {"itemSkillAutoController", "技能触发条件"}, {"itemSkillLevelEq", "赋予技能等级"},
        {"petBonusName", "宠物加成"}, {"petBonusLevel", "宠物加成等级"}, {"augmentAllLevel", "所有技能等级加成"},
        {"skillCooldownTime", "技能冷却"}, {"skillActiveDuration", "技能持续时间"},
        {"skillCooldownReduction", "技能冷却缩减"}, {"skillCooldownReductionChance", "冷却缩减生效几率"},
        {"skillChargeDuration", "充能持续时间"}, {"skillChargeLevel", "充能等级"}, {"skillChargeMultipliers", "充能倍率"},
        {"skillChargeTime", "充能时间"}, {"skillChargeTimeRanged", "远程充能时间"},
        {"skillComboChargeDuration", "连击层数持续时间"}, {"skillComboChargeLevel", "连击层数"},
        {"skillComboChargeSpendReduction", "连击层数消耗减少"}, {"skillActiveLifeCost", "激活时生命消耗"},
        {"skillActiveManaCost", "激活时能量消耗"}, {"skillLifeBonus", "技能提供的生命值"},
        {"skillLifeBonusBuffDuration", "生命加成持续时间"}, {"skillLifePercent", "技能提供的生命比例"},
        {"skillLifePercentBuffDuration", "生命比例加成持续时间"}, {"skillManaBonus", "技能提供的能量"},
        {"skillManaPercent", "技能提供的能量比例"}, {"skillManaCost", "技能能量消耗"},
        {"skillManaCostReduction", "技能能量消耗降低"}, {"skillMaxLevel", "技能最高等级"},
        {"skillTier", "技能阶位"}, {"skillUltimateLevel", "技能终极等级"},
        {"skillChanceWeight", "技能选择权重"},
        {"skillProjectileAngle", "投射物发射角度"}, {"skillProjectileHitTimeToLive", "命中后投射物存续时间"},
        {"skillProjectileMaximumNumber", "投射物数量上限"}, {"skillProjectileMissTimeToLive", "未命中投射物存续时间"},
        {"skillProjectileNumber", "投射物数量"}, {"skillProjectileSpeedModifier", "投射物速度加成"},
        {"skillProjectileTargetGroundOnly", "投射物仅指向地面"}, {"skillTargetAngle", "技能目标角度"},
        {"skillTargetInterval", "技能命中间隔"}, {"skillTargetNumber", "技能目标数量"}, {"skillTargetRadius", "技能作用半径"},
        {"weaponDamagePct", "武器伤害占比"}, {"projectileLaunchNumber", "发射投射物数量"},
        {"projectileLaunchRotation", "投射物发射偏角"},
        {"refreshCooldownAmount", "缩短技能冷却时间"}, {"refreshCooldownChance", "缩短冷却触发几率"},
        {"refreshCooldownSkill", "缩短冷却的技能"}, {"refreshCooldownTrigger", "缩短冷却触发条件"},
        {"refreshDurationAmount", "延长技能持续时间"}, {"refreshDurationChance", "延长持续时间触发几率"},
        {"refreshDurationSkill", "延长持续时间的技能"}, {"refreshDurationTrigger", "延长持续时间触发条件"},
    };
    if (const auto label = labelOf(exact, key); !label.empty()) return std::string(label);
    const auto stem = key.substr(0, key.find_last_not_of("0123456789") + 1);
    static const Labels numbered = {
        {"modifiedSkillName", "修正的技能"}, {"modifierSkillName", "技能修正效果"},
        {"augmentSkillName", "加成的技能"}, {"augmentMasteryName", "加成的专精"},
        {"augmentSkillLevel", "技能等级加成"}, {"augmentMasteryLevel", "专精等级加成"},
        {"conversionInType", "转化前伤害类型"}, {"conversionOutType", "转化后伤害类型"},
        {"conversionPercentage", "伤害转化比例"},
    };
    if (const auto label = labelOf(numbered, stem); !label.empty()) return std::string(label);
    return damageStat(key);
}

std::string_view damageTypeLabel(std::string_view type) {
    for (const auto& [name, label] : damageTypes) if (name == type) return label;
    if (type == "Stun") return "眩晕";
    return {};
}

std::string_view artifactClassLabel(std::string_view type) {
    if (type == "Lesser") return "强化圣物";
    if (type == "Greater") return "超凡圣物";
    if (type == "Divine") return "神话圣物";
    return {};
}

std::string affixPoolName(std::string_view path) {
    const auto slash = path.find_last_of('/');
    auto stem = slash == path.npos ? path : path.substr(slash + 1);
    if (stem.size() > 4 && stem.substr(stem.size() - 4) == ".dbr") stem.remove_suffix(4);
    const auto contains = [&](std::string_view part) { return path.find(part) != path.npos; };
    const auto hasStem = [&](std::string_view part) { return stem.find(part) != stem.npos; };

    if (contains("/ascended/")) {
        std::string slot;
        if (hasStem("accessory")) slot = "饰品";
        else if (hasStem("armor")) slot = "护甲";
        else if (hasStem("shield")) slot = "盾牌";
        else if (hasStem("offhand")) slot = "副手";
        else if (hasStem("1hmelee") || hasStem("onehandmelee")) slot = "单手近战";
        else if (hasStem("2hmelee") || hasStem("twohandmelee")) slot = "双手近战";
        else if (hasStem("1hranged") || hasStem("onehandranged")) slot = "单手远程";
        else if (hasStem("2hranged") || hasStem("twohandranged")) slot = "双手远程";
        std::string theme;
        if (hasStem("mastery")) theme = "专精";
        else if (hasStem("defense")) theme = "防御";
        else if (hasStem("offense") || hasStem("damage")) theme = "进攻";
        else if (hasStem("pet")) theme = "宠物";
        else if (hasStem("retal")) theme = "反击";
        return slot + theme + "飞升词缀池";
    }
    if (contains("/completionrelics/")) {
        std::string tier;
        if (hasStem("tier1")) tier = "一阶";
        else if (hasStem("tier2")) tier = "二阶";
        else if (hasStem("tier3")) tier = "三阶";
        std::string role;
        if (hasStem("offense")) role = "进攻";
        else if (hasStem("defense")) role = "防御";
        else if (hasStem("caster")) role = "法系";
        else if (hasStem("pet")) role = "宠物";
        return "圣物" + tier + role + "完成奖励池";
    }
    if (contains("/completion/")) {
        if (hasStem("armor")) return "护甲镶嵌物完成奖励池";
        if (hasStem("weapon")) return "武器镶嵌物完成奖励池";
        if (hasStem("ringsamulets")) return "首饰镶嵌物完成奖励池";
        if (hasStem("chest")) return "胸甲镶嵌物完成奖励池";
        return "镶嵌物完成奖励池";
    }
    if (contains("/crafting/")) return "铁匠锻造奖励池";

    const bool isPrefix = contains("/prefix/") || contains("/prefixunique/") || stem.substr(0, 6) == "prefix";
    const bool isSuffix = contains("/suffix/") || contains("/suffixunique/") || stem.substr(0, 6) == "suffix";
    if (!isPrefix && !isSuffix) return "词缀随机表";

    std::string quality;
    if (hasStem("prefixd") || hasStem("suffixd") || contains("unique")) quality = "专属";
    else if (hasStem("prefixb02") || hasStem("suffixb02")) quality = "高阶稀有";
    else if (hasStem("prefixb") || hasStem("suffixb")) quality = "稀有";
    else if (hasStem("prefixa02") || hasStem("suffixa02")) quality = "高阶魔法";
    else if (hasStem("prefixa") || hasStem("suffixa")) quality = "魔法";

    std::string scope;
    if (hasStem("armor_legs") || hasStem("_legs")) scope = "腿甲";
    else if (hasStem("armor_head") || hasStem("_head")) scope = "头盔";
    else if (hasStem("armor_chest") || hasStem("_chest") || hasStem("torso")) scope = "胸甲";
    else if (hasStem("armor_shoulders") || hasStem("_shoulder")) scope = "护肩";
    else if (hasStem("armor_hands") || hasStem("_hands")) scope = "手套";
    else if (hasStem("armor_feet") || hasStem("_feet")) scope = "靴子";
    else if (hasStem("armor_waist") || hasStem("_waist")) scope = "腰带";
    else if (hasStem("armor_all") || hasStem("_armor") || hasStem("_ar")) scope = "护甲通用";
    else if (hasStem("shield") || hasStem("_sh")) scope = "盾牌";
    else if (hasStem("offhand") || hasStem("focus") || hasStem("caster")) scope = "法系副手";
    else if (hasStem("jewelry") || hasStem("accessory") || hasStem("_je") || hasStem("ring") || hasStem("amulet") || hasStem("medal")) scope = "饰品";
    else if (hasStem("melee2h") || hasStem("2h")) scope = "双手武器";
    else if (hasStem("ranged") || hasStem("gun")) scope = "远程武器";
    else if (hasStem("melee") || hasStem("weapon") || hasStem("we1h") || hasStem("_we")) scope = "武器";

    std::string theme;
    if (hasStem("resistslow")) theme = "抗减速";
    else if (hasStem("resist")) theme = "抗性";
    else if (hasStem("pet")) theme = "宠物";
    else if (hasStem("retal") || hasStem("reflect")) theme = "反击";
    else if (hasStem("ability")) theme = "攻防能力";
    else if (hasStem("attribute")) theme = "基础属性";
    else if (hasStem("damage") || hasStem("off_")) theme = "伤害";
    else if (hasStem("base")) theme = "基础";

    const std::string kind = isPrefix ? "前缀池" : "后缀池";
    const std::string result = quality + scope + theme + kind;
    return result.empty() ? "词缀随机表" : result;
}

std::string_view triggerLabel(std::string_view event) {
    static const Labels events = {
        {"OnEquip", "装备时"}, {"OnKill", "击杀敌人时"}, {"LowHealth", "生命值过低时"}, {"LowMana", "能量过低时"},
        {"AttackEnemy", "攻击命中时"}, {"AttackEnemyCrit", "攻击造成暴击时"}, {"Block", "格挡时"},
        {"HitByEnemy", "被敌人击中时"}, {"HitByMelee", "被近战攻击击中时"}, {"HitByProjectile", "被投射物击中时"},
        {"HitByCrit", "受到暴击时"}, {"CastBuff", "施放增益技能时"}, {"CastDebuf", "施放减益技能时"},
    };
    return labelOf(events, event);
}

std::string triggerDescription(const Fields& fields) {
    const auto event = fields.str("triggerType");
    const auto label = triggerLabel(event);
    if (label.empty()) return {};
    std::ostringstream text;
    const auto limit = fields.num("triggerParam");
    if (limit > 0 && (event == "LowHealth" || event == "LowMana"))
        text << (event == "LowHealth" ? "生命值" : "能量") << "低于" << limit << "%时";
    else
        text << label;
    const auto chance = fields.num("chanceToRun");
    if (chance > 0) text << "，有" << chance << "%几率";
    static const Labels targets = {
        {"Self", "对自身施放"}, {"Ally", "对友方施放"}, {"Enemy", "对敌人施放"}, {"EnemyLocation", "在敌人位置施放"},
    };
    const auto targetType = fields.str("targetType");
    const auto target = labelOf(targets, targetType);
    if (!targetType.empty() && target.empty()) return {};
    text << (target.empty() ? "触发" : target);
    return text.str();
}

int skillLevelFromEquation(std::string_view equation, int itemLevel) {
    std::string compact;
    for (const auto ch : canonical(equation))
        if (ch != '(' && ch != ')' && ch != ' ' && ch != '\t') compact += ch;
    int base = 0;
    std::string_view expression = compact;
    if (takePrefix(expression, "itemlevel/4+") || takePrefix(expression, "itemlevel*.25+"))
        base = itemLevel / 4;
    if (expression.empty() || expression.find_first_not_of("0123456789") != expression.npos ||
        expression.size() > 3) return 0;
    const auto level = base + std::atoi(expression.data());
    return level > 0 && level <= 200 ? level : 0;
}

bool containsHan(std::string_view text) {
    for (size_t i = 0; i + 2 < text.size(); ++i) {
        const auto a = static_cast<unsigned char>(text[i]);
        const auto b = static_cast<unsigned char>(text[i + 1]);
        const auto c = static_cast<unsigned char>(text[i + 2]);
        if ((a & 0xf0) == 0xe0 && (b & 0xc0) == 0x80 && (c & 0xc0) == 0x80) {
            const auto code = ((a & 15) << 12) | ((b & 63) << 6) | (c & 63);
            if ((code >= 0x3400 && code <= 0x9fff) || (code >= 0xf900 && code <= 0xfaff)) return true;
        }
    }
    return false;
}

}  // namespace gdia::codex
