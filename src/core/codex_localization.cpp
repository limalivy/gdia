#include "core/codex_localization.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <unordered_map>

#include "core/codex_model.h"
#include "core/text.h"

namespace gdia::codex {
namespace {

using Labels = std::unordered_map<std::string_view, std::string_view>;

std::string_view labelOf(const Labels& labels, std::string_view key) {
    const auto found = labels.find(key);
    return found == labels.end() ? std::string_view{} : found->second;
}

bool startsWith(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool takePrefix(std::string_view& text, std::string_view prefix) {
    if (!startsWith(text, prefix)) return false;
    text.remove_prefix(prefix.size());
    return true;
}

std::string trimWhitespace(std::string_view s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return std::string(s.substr(b, e - b));
}

std::string collapseSpaces(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    bool prevSpace = false;
    for (char ch : s) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (!out.empty() && !prevSpace) out.push_back(' ');
            prevSpace = true;
        } else {
            out.push_back(ch);
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// 解析并替换 Grim Dawn 文本模板中的色码（{^E} / ^E）与格式化占位符（{%+.0f0}、{%s1}、{%d0}、{%.1f0 {^E}Meter %s1} 等）。
std::string substituteTemplate(std::string_view raw, std::string_view a0 = {}, std::string_view a1 = {},
                               std::string_view a2 = {}) {
    const std::array<std::string_view, 3> args = {a0, a1, a2};
    std::string s = text::stripColorCodes(std::string(raw));
    std::string out;
    out.reserve(s.size() + a0.size() + a1.size() + a2.size());

    auto parseFormatAt = [&](size_t pos, size_t& endPos, int& argIdx) -> bool {
        size_t p = pos;
        if (p < s.size() && (s[p] == '+' || s[p] == '-')) ++p;
        if (p >= s.size() || s[p] != '%') return false;
        ++p;
        while (p < s.size() && (s[p] == '+' || s[p] == '-' || s[p] == '.' || s[p] == '_' ||
                                (s[p] >= '0' && s[p] <= '9'))) {
            ++p;
        }
        if (p >= s.size()) return false;
        const char spec = s[p];
        if (spec != 'd' && spec != 'f' && spec != 'g' && spec != 's' && spec != 't' && spec != 'z' && spec != 'a')
            return false;
        ++p;
        if (p < s.size() && s[p] >= '0' && s[p] <= '9') {
            argIdx = s[p] - '0';
            ++p;
        } else {
            argIdx = -1;
        }
        endPos = p;
        return true;
    };

    for (size_t i = 0; i < s.size();) {
        if (s[i] == '{' || s[i] == '}') {
            ++i;
            continue;
        }
        size_t endPos = 0;
        int argIdx = -1;
        if ((s[i] == '%' || ((s[i] == '+' || s[i] == '-') && i + 1 < s.size() && s[i + 1] == '%')) &&
            parseFormatAt(i, endPos, argIdx)) {
            const bool emptyArg = (argIdx < 0 || argIdx >= 3 || args[static_cast<size_t>(argIdx)].empty());
            if (!emptyArg) {
                out.append(args[static_cast<size_t>(argIdx)]);
            } else {
                // 占位符为空时，顺带吞掉紧跟其后的孤立 '%'（例如 "{%.0f0}% Fire Resistance"）
                if (endPos < s.size() && s[endPos] == '%') ++endPos;
                // 若前面刚写入了孤立的前缀符号（例如 "-{%.0f0}%" 或 "+{%.0f0}%"），顺带回退
                while (!out.empty() && (out.back() == '+' || out.back() == '-')) {
                    if (out.size() >= 2 && out[out.size() - 2] != ' ') break;
                    out.pop_back();
                }
            }
            i = endPos;
            continue;
        }
        out.push_back(s[i++]);
    }
    return collapseSpaces(out);
}

// 将 tags_ui.txt 的展示模板裁剪为干净的属性名称标签（保留当前语言原汁原味词条）。
std::string cleanLabelFromTemplate(std::string_view raw, std::string_view a0 = {}, std::string_view a1 = {},
                                   std::string_view a2 = {}) {
    std::string out = substituteTemplate(raw, a0, a1, a2);
    // 清理残余前导/尾随标点与孤立百分号
    auto trimNoise = [&]() {
        bool changed = true;
        while (changed && !out.empty()) {
            changed = false;
            out = trimWhitespace(out);
            while (!out.empty() && (out.front() == '%' || out.front() == '+' || out.front() == '-' ||
                                    out.front() == ':' || out.front() == ',')) {
                out.erase(out.begin());
                out = trimWhitespace(out);
                changed = true;
            }
            while (!out.empty() && (out.back() == ':' || out.back() == ',' || out.back() == '+' ||
                                    out.back() == '-')) {
                out.pop_back();
                out = trimWhitespace(out);
                changed = true;
            }
            if (startsWith(out, "()")) {
                out.erase(0, 2);
                changed = true;
            }
            if (endsWith(out, "()")) {
                out.resize(out.size() - 2);
                changed = true;
            }
            if (endsWith(out, "：")) {
                out.resize(out.size() - std::string_view("：").size());
                changed = true;
            }
            if (startsWith(out, "：")) {
                out.erase(0, std::string_view("：").size());
                changed = true;
            }
        }
    };
    trimNoise();

    // 清理因剥离占位符留下的残余虚词（仅当后面仍有实际词条内容时裁剪）
    auto stripLeadWord = [&](std::string_view pfx) {
        if (out.size() > pfx.size() && startsWith(out, pfx)) {
            out.erase(0, pfx.size());
            out = trimWhitespace(out);
        }
    };
    auto stripTrailWord = [&](std::string_view suf) {
        if (out.size() > suf.size() && endsWith(out, suf)) {
            out.resize(out.size() - suf.size());
            out = trimWhitespace(out);
        }
    };
    stripLeadWord("of ");
    stripLeadWord("to ");
    stripLeadWord("second ");
    stripLeadWord("seconds ");
    stripLeadWord("点");
    stripLeadWord("的");
    stripLeadWord("秒");
    stripLeadWord("枚");
    stripLeadWord("度");
    stripTrailWord(" by");
    stripTrailWord(" for");
    trimNoise();
    return out;
}

// 查 Tags 中的原始词条（按 canonical 小写键），返回空串表示未找到。
std::string_view rawTag(const Tags& tags, std::string_view tagKey) {
    if (tagKey.empty() || tags.empty()) return {};
    const auto it = tags.find(canonical(tagKey));
    if (it == tags.end() || it->second.empty()) return {};
    return it->second;
}

// 查 Tags 并按模板提取干净标签；preferChinese=true 时要求结果含中文（防止 Text_ZH 缺词条时漏出 Layer1 英文）。
std::string lookupTagLabel(const Tags& tags, std::string_view tagKey, bool preferChinese,
                           std::string_view a0 = {}, std::string_view a1 = {}, std::string_view a2 = {}) {
    const auto raw = rawTag(tags, tagKey);
    if (raw.empty()) return {};
    std::string label = cleanLabelFromTemplate(raw, a0, a1, a2);
    if (label.empty()) return {};
    if (preferChinese && !containsHan(label)) return {};
    return label;
}

std::string lookupFirstTagLabel(const Tags& tags, std::initializer_list<std::string_view> candidates,
                                bool preferChinese) {
    for (const auto key : candidates) {
        if (auto label = lookupTagLabel(tags, key, preferChinese); !label.empty()) return label;
    }
    return {};
}

// 将未知驼峰 DBR 字段名转换为可读英文（例如 "offensiveQuantumFluxMin" -> "Offensive Quantum Flux"），
// 用于新资料片新增未知字段且语言包无对应 tag 时的非中文友好展示。
std::string humanizeDbrKey(std::string_view key) {
    if (endsWith(key, "Min") && key.size() > 3 && !endsWith(key, "DurationMin")) key.remove_suffix(3);
    while (!key.empty() && key.back() >= '0' && key.back() <= '9') key.remove_suffix(1);
    std::string out;
    out.reserve(key.size() + 8);
    for (size_t i = 0; i < key.size(); ++i) {
        const char c = key[i];
        if (c == '_' || c == '.') {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
            continue;
        }
        const bool upper = (c >= 'A' && c <= 'Z');
        if (i == 0) {
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        } else {
            const char prev = key[i - 1];
            const bool prevLower = (prev >= 'a' && prev <= 'z');
            const bool nextLower = (i + 1 < key.size() && key[i + 1] >= 'a' && key[i + 1] <= 'z');
            if (upper && (prevLower || (prev >= 'A' && prev <= 'Z' && nextLower))) {
                if (!out.empty() && out.back() != ' ') out.push_back(' ');
            }
            out.push_back(c);
        }
    }
    return collapseSpaces(out);
}

// ------------------------------------------------------------------ 简体中文兜底表（仅当 preferChinese=true 且语言包缺该词条时生效）

constexpr std::pair<std::string_view, std::string_view> kDamageTypesZh[] = {
    {"Physical", "物理"}, {"Fire", "火焰"}, {"Cold", "冰冷"}, {"Lightning", "闪电"},
    {"Poison", "酸性"}, {"Acid", "酸性"}, {"Pierce", "穿刺"}, {"Life", "活力"},
    {"Vitality", "活力"}, {"Aether", "虚化"}, {"Chaos", "混乱"}, {"Elemental", "元素"},
    {"Bleeding", "流血"}, {"Stun", "晕眩"},
};

constexpr std::pair<std::string_view, std::string_view> kDotDurationZh[] = {
    {"Physical", "创伤"}, {"Fire", "燃烧"}, {"Cold", "霜燃"},
    {"Lightning", "触电"}, {"Life", "活力衰减"}, {"Poison", "毒素"},
    {"Bleeding", "流血"}, {"Aether", "虚化"}, {"Chaos", "混乱"},
};

std::string fallbackDamageStatZh(std::string_view key) {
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
        {"Min", ""}, {"Max", "上限"}, {"Modifier", "加成"}, {"Chance", "几率"},
        {"ModifierChance", "加成触发几率"}, {"DurationMin", "持续时间"},
        {"DurationMax", "持续时间上限"}, {"DurationModifier", "持续时间加成"},
        {"Duration", "持续时间缩减"},
        {"MaxResist", "上限"}, {"Resistance", ""}, {"ResistanceChance", "生效几率"},
        {"Global", "全局应用"}, {"XOR", "互斥设置"},
    };
    static const Labels effects = {
        {"Freeze", "冻结"}, {"Stun", "晕眩"}, {"Petrify", "石化"}, {"Confusion", "混乱控制"},
        {"Fear", "恐惧"}, {"Knockdown", "击倒"}, {"Sleep", "睡眠"}, {"Trap", "禁锢"},
        {"Convert", "策反"}, {"Taunt", "嘲讽"}, {"Disruption", "技能打断"},
        {"SlowAttackSpeed", "降低攻击速度"}, {"SlowRunSpeed", "降低移动速度"},
        {"SlowTotalSpeed", "降低总速度"}, {"SlowSpellCastSpeed", "降低施法速度"},
        {"SlowDefensiveAbility", "降低防御能力"}, {"SlowOffensiveAbility", "降低攻击能力"},
        {"SlowDefensiveReduction", "降低护甲"}, {"Fumble", "近战攻击失误"},
        {"ProjectileFumble", "投射物攻击失误"}, {"ManaBurnDrain", "能量燃烧"}, {"ManaBurn", "能量燃烧"},
        {"LifeLeech", "攻击伤害转为生命"},
        {"SlowManaLeach", "能量吸取"}, {"SlowLifeLeach", "生命吸取"}, {"PercentCurrentLife", "生命百分比削减"},
        {"TotalDamageReductionPercent", "降低目标伤害（百分比）"},
        {"TotalDamageReductionAbsolute", "降低目标伤害（固定值）"},
        {"TotalResistanceReductionAbsolute", "降低所有抗性（固定值）"},
        {"TotalResistanceReductionPercent", "降低所有抗性（百分比）"},
        {"ElementalResistanceReductionAbsolute", "降低元素抗性（固定值）"},
        {"ElementalResistanceReductionPercent", "降低元素抗性（百分比）"},
        {"PhysicalResistanceReductionAbsolute", "降低物理抗性（固定值）"},
        {"PhysicalResistanceReductionPercent", "降低物理抗性（百分比）"},
        {"PhysicalReductionPercent", "降低目标物理伤害（百分比）"},
        {"ElementalReductionPercent", "降低目标元素伤害（百分比）"},
        {"CrowdControl", "控制效果"},
    };
    const auto tailOf = [&](std::string_view stem) {
        if (!startsWith(key, stem)) return key;
        return key.substr(stem.size());
    };
    for (const auto& [stem, name] : effects) {
        const auto tail = tailOf(stem);
        const auto suf = tails.find(tail);
        if (tail.size() == key.size() || (!tail.empty() && suf == tails.end())) continue;
        const auto value = tail.empty() || tail == "Min" ? std::string_view{} : suf->second;
        if (kind == "抗性") {
            if (tail == "Duration") return combine(name, "持续时间缩减", false);
            if (tail == "DurationModifier") return combine(name, "持续时间抗性加成", false);
            return combine(name, "抗性" + std::string(value), false);
        }
        if (kind == "反击伤害") return "反击施加" + combine(name, value, false);
        return combine(name, value, false);
    }
    const auto findDamage = [&](std::string_view stem, std::string_view name) -> std::string {
        const auto tail = tailOf(stem);
        if (tail.size() == key.size()) return {};
        if (kind == "抗性") {
            if (tail == "Duration" || tail == "DurationModifier") {
                std::string_view dotName = name;
                for (const auto& [ds, dn] : kDotDurationZh) {
                    if (ds == stem) { dotName = dn; break; }
                }
                return combine(dotName, tail == "Duration" ? "持续时间缩减" : "持续时间抗性加成", false);
            }
            if (stem == "Poison") name = "酸性与毒素";
        }
        if (tail.empty()) return combine(name, {});
        const auto found = tails.find(tail);
        return found == tails.end() ? std::string{} : combine(name, found->second);
    };
    for (const auto& [stem, name] : kDamageTypesZh)
        if (auto label = findDamage(stem, name); !label.empty()) return label;
    for (const auto& [stem, name] : {std::pair{"SlowPhysical", "创伤"}, {"SlowFire", "燃烧"},
             {"SlowCold", "霜燃"}, {"SlowLightning", "触电"}, {"SlowLife", "活力衰减"},
             {"SlowPoison", "毒素"}, {"SlowBleeding", "流血"}, {"SlowPierce", "穿刺持续"},
             {"SlowAether", "虚化持续"}, {"SlowChaos", "混乱持续"}})
        if (auto label = findDamage(stem, name); !label.empty()) return label;
    return {};
}

std::string fallbackPropertyZh(std::string_view key) {
    static const Labels exact = {
        {"characterLife", "生命"}, {"characterLifeModifier", "生命加成"}, {"characterMana", "能量"},
        {"characterStrength", "体格"}, {"characterDexterity", "灵巧"}, {"characterIntelligence", "精神"},
        {"characterOffensiveAbility", "攻击能力"}, {"characterDefensiveAbility", "防御能力"},
        {"characterAttackSpeed", "基础攻击速度"}, {"characterRunSpeed", "基础移动速度"},
        {"characterSpellCastSpeed", "基础施法速度"},
        {"characterAttackSpeedModifier", "攻击速度"}, {"characterRunSpeedModifier", "移动速度"},
        {"characterSpellCastSpeedModifier", "施法速度"}, {"characterTotalSpeedModifier", "总速度"},
        {"characterLifeRegen", "生命恢复"}, {"characterManaRegen", "能量恢复"},
        {"characterBaseAttackSpeed", "基础攻击速度"}, {"characterBaseAttackSpeedTag", "基础攻击速度"},
        {"characterArmorStrengthReqReduction", "护甲体格需求降低"},
        {"characterArmorDexterityReqReduction", "护甲灵巧需求降低"},
        {"characterArmorIntelligenceReqReduction", "护甲精神需求降低"},
        {"characterJewelryStrengthReqReduction", "饰品体格需求降低"},
        {"characterJewelryDexterityReqReduction", "饰品灵巧需求降低"},
        {"characterJewelryIntelligenceReqReduction", "饰品精神需求降低"},
        {"characterShieldStrengthReqReduction", "盾牌体格需求降低"},
        {"characterShieldDexterityReqReduction", "盾牌灵巧需求降低"},
        {"characterShieldIntelligenceReqReduction", "盾牌精神需求降低"},
        {"characterHuntingStrengthReqReduction", "远程武器体格需求降低"},
        {"characterHuntingDexterityReqReduction", "远程武器灵巧需求降低"},
        {"characterHuntingIntelligenceReqReduction", "远程武器精神需求降低"},
        {"characterMeleeStrengthReqReduction", "近战武器体格需求降低"},
        {"characterMeleeDexterityReqReduction", "近战武器灵巧需求降低"},
        {"characterMeleeIntelligenceReqReduction", "近战武器精神需求降低"},
        {"characterWeaponStrengthReqReduction", "武器体格需求降低"},
        {"characterWeaponDexterityReqReduction", "武器灵巧需求降低"},
        {"characterWeaponIntelligenceReqReduction", "武器精神需求降低"},
        {"characterWeapon2HStrengthReqReduction", "双手武器体格需求降低"},
        {"characterWeapon2HDexterityReqReduction", "双手武器灵巧需求降低"},
        {"characterWeapon2HIntelligenceReqReduction", "双手武器精神需求降低"},
        {"characterAttackSpeedMaxModifier", "攻击速度上限加成"},
        {"characterConstitution", "体质"}, {"characterConstitutionModifier", "体质储备加成"},
        {"characterDefensiveAbilityModifier", "防御能力加成"}, {"characterOffensiveAbilityModifier", "攻击能力加成"},
        {"characterDefensiveBlockRecoveryReduction", "盾牌格挡恢复时间缩短"},
        {"characterDeflectProjectile", "偏转投射物几率"}, {"characterDodgePercent", "近战闪避几率"},
        {"characterDexterityModifier", "灵巧加成"}, {"characterIntelligenceModifier", "精神加成"},
        {"characterStrengthModifier", "体格加成"}, {"characterEnergyAbsorptionPercent", "吸收敌人法术能量"},
        {"characterGlobalReqReduction", "装备属性需求降低"}, {"characterHealIncreasePercent", "治疗效果加成"},
        {"characterIncreasedExperience", "经验获取加成"}, {"characterIncreasedGold", "铁币获取加成"},
        {"characterLevelReqReduction", "装备等级需求降低"}, {"characterModifierPoints", "属性点加成"},
        {"characterLifeMultModifier", "生命乘数加成"}, {"characterLifeRegenModifier", "生命恢复加成"},
        {"characterLightRadius", "照明半径"}, {"characterManaLimitReserve", "保留能量"},
        {"characterManaLimitReserveModifier", "保留能量比例"},
        {"characterManaModifier", "能量加成"}, {"characterManaRegenModifier", "能量恢复加成"},
        {"characterRunSpeedMaxModifier", "移动速度上限加成"}, {"characterSpellCastSpeedMaxModifier", "施法速度上限加成"},
        {"defensiveProtection", "护甲"}, {"defensiveProtectionModifier", "护甲加成"},
        {"defensiveProtectionChance", "护甲加成生效几率"}, {"defensiveBonusProtection", "额外护甲"},
        {"defensiveBlock", "盾牌格挡值"}, {"defensiveBlockAmount", "格挡量"}, {"defensiveBlockAmountModifier", "格挡伤害量加成"},
        {"defensiveBlockChance", "盾牌格挡几率"}, {"defensiveBlockModifier", "盾牌格挡几率加成"},
        {"defensiveAbsorptionModifier", "护甲吸收"}, {"defensiveAllResistance", "所有抗性"},
        {"defensiveAllMaxResist", "所有抗性上限"}, {"defensiveReflect", "伤害反弹"},
        {"defensiveReflectModifier", "伤害反弹加成"},
        {"defensivePercentReflectionResistance", "反射伤害减免"}, {"defensiveTotalSpeedResistance", "减速抗性"},
        {"offensiveCritDamageModifier", "暴击伤害"}, {"offensivePierceRatioMin", "护甲穿透"},
        {"offensiveTotalDamageModifier", "全伤害加成"}, {"offensiveTotalDamageModifierChance", "全伤害加成触发几率"},
        {"offensiveDamageMultModifier", "伤害乘数加成"}, {"offensiveGlobalChance", "全局生效几率"},
        {"retaliationDamageMultModifier", "反击伤害乘数加成"}, {"retaliationDamagePct", "附加反击伤害比例"},
        {"retaliationTotalDamageModifier", "全反击伤害加成"}, {"retaliationTotalDamageModifierChance", "全反击伤害加成触发几率"},
        {"retaliationGlobalChance", "反击全局生效几率"},
        {"strengthRequirement", "体格需求"}, {"dexterityRequirement", "灵巧需求"},
        {"intelligenceRequirement", "精神需求"}, {"armorProtection", "护甲"},
        {"blockAbsorption", "格挡伤害吸收"}, {"blockRecoveryTime", "格挡恢复时间"},
        {"racialBonusPercentDamage", "对特定种族伤害加成"}, {"racialBonusPercentDefense", "来自特定种族伤害降低"},
        {"racialBonusAbsoluteDamage", "对特定种族附加伤害"}, {"racialBonusAbsoluteDefense", "来自特定种族伤害减免"},
        {"racialBonusRace", "克制种族"}, {"untradeable", "交易限制"}, {"artifactClassification", "圣物阶位"},
        {"itemSkillName", "赋予技能"}, {"itemSkillAutoController", "技能触发条件"},
        {"itemSkillLevelEq", "赋予技能等级"}, {"itemSkillLevel", "赋予技能等级"},
        {"petBonusName", "宠物加成"}, {"petBonusLevel", "宠物加成等级"},
        {"petLimit", "召唤上限"}, {"petBurstSpawn", "单次召唤数量"},
        {"sparkChance", "连锁弹射几率"}, {"sparkGap", "连锁弹射范围"}, {"sparkMaxNumber", "连锁目标数量"},
        {"piercingProjectile", "投射物穿透"}, {"projectilePiercingChance", "投射物穿透几率"},
        {"projectileExplosionRadius", "投射物爆炸半径"},
        {"augmentAllLevel", "所有技能等级加成"},
        {"skillCooldownTime", "技能冷却"}, {"skillActiveDuration", "技能持续时间"},
        {"skillCooldownReduction", "技能冷却缩减"}, {"skillCooldownReductionChance", "冷却缩减生效几率"},
        {"skillCooldownReductionModifier", "技能冷却缩减加成"},
        {"skillChargeDuration", "充能持续时间"}, {"skillChargeLevel", "充能等级"}, {"skillChargeMultipliers", "充能倍率"},
        {"skillChargeTime", "充能时间"}, {"skillChargeTimeRanged", "远程充能时间"},
        {"skillComboChargeDuration", "连击层数持续时间"}, {"skillComboChargeLevel", "连击层数"},
        {"skillComboChargeSpendReduction", "连击层数消耗减少"}, {"skillActiveLifeCost", "激活时生命消耗"},
        {"skillActiveManaCost", "激活时能量消耗"}, {"skillLifeBonus", "技能提供的生命值"},
        {"skillLifeBonusBuffDuration", "生命加成持续时间"}, {"skillLifePercent", "技能提供的生命比例"},
        {"skillLifePercentBuffDuration", "生命比例加成持续时间"}, {"skillManaBonus", "技能提供的能量"},
        {"skillManaPercent", "技能提供的能量比例"}, {"skillManaCost", "技能能量消耗"},
        {"skillManaCostReduction", "技能能量消耗降低"}, {"skillManaCostReductionModifier", "技能能量消耗降低加成"},
        {"skillMaxLevel", "技能最高等级"},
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
    return fallbackDamageStatZh(key);
}

// ------------------------------------------------------------------ 官方 tags_ui.txt 规则推导与映射

// 拆解 offensive* / defensive* / retaliation* 为官方 tags_ui.txt 候选 tag 列表并查词
std::string resolveCombatTagLabel(std::string_view key, const Tags& tags, bool preferChinese) {
    enum class Kind { None, Off, Def, Ret };
    Kind kind = Kind::None;
    std::string_view rest = key;
    if (takePrefix(rest, "offensive")) kind = Kind::Off;
    else if (takePrefix(rest, "defensive")) kind = Kind::Def;
    else if (takePrefix(rest, "retaliation")) kind = Kind::Ret;
    else return {};

    bool isBase = false, isBonus = false;
    if (kind == Kind::Off) {
        if (takePrefix(rest, "Base")) isBase = true;
        else if (takePrefix(rest, "Bonus")) isBonus = true;
    }

    // 分离尾部修饰词
    std::string_view tail;
    for (std::string_view cand : {"DurationModifier", "ModifierChance", "ResistanceChance",
                                  "DurationMin", "DurationMax", "MaxResist",
                                  "Resistance", "Duration", "Modifier", "Chance", "Min", "Max"}) {
        if (endsWith(rest, cand) && rest.size() > cand.size()) {
            tail = cand;
            rest.remove_suffix(cand.size());
            break;
        }
    }

    bool isSlow = false;
    if ((kind == Kind::Off || kind == Kind::Ret) && startsWith(rest, "Slow") && rest.size() > 4) {
        isSlow = true;
        rest.remove_prefix(4);
    }

    // 常见别名归一化（DBR 名称与 tags_ui.txt 键的细微差异）
    const auto normalizedType = [&](std::string_view t) -> std::string {
        if (t == "ManaBurnDrain") return "ManaDrain";
        if (t == "ManaBurn") return "ManaDrain";
        if (t == "LifeLeech") return "LifeLeech";
        return std::string(t);
    };
    const std::string t = normalizedType(rest);

    auto tryTag = [&](const std::string& tagName) -> std::string {
        return lookupTagLabel(tags, tagName, preferChinese);
    };

    if (kind == Kind::Off) {
        if (isBase && (tail.empty() || tail == "Min" || tail == "Max")) {
            if (t == "Life") {
                if (auto s = tryTag("tagDamageBaseVitality"); !s.empty()) return s;
            }
            if (auto s = tryTag("tagDamageBase" + t); !s.empty()) return s;
            if (auto s = tryTag("DamageBase" + t); !s.empty()) return s;
            if (auto s = tryTag("Damage" + t); !s.empty()) return s;
        }
        if (isBonus && (tail.empty() || tail == "Min" || tail == "Max")) {
            if (auto s = tryTag("DamageBonus" + t); !s.empty()) return s;
            if (auto s = tryTag("Damage" + t); !s.empty()) return s;
        }
        if (isSlow) {
            if (tail == "Modifier") {
                if (auto s = tryTag("DamageDurationModifier" + t); !s.empty()) return s;
            } else if (tail.empty() || tail == "Min" || tail == "Max") {
                if (auto s = tryTag("DamageDuration" + t); !s.empty()) return s;
            }
        }
        if (tail == "Modifier") {
            if (auto s = tryTag("DamageModifier" + t); !s.empty()) return s;
            if (auto s = tryTag("tagDamageModifier" + t); !s.empty()) return s;
        }
        if (tail == "DurationModifier") {
            if (auto s = tryTag("DamageDurationModifier" + t); !s.empty()) return s;
            if (auto s = tryTag("DamageModifier" + t); !s.empty()) return s;
        }
        if (tail.empty() || tail == "Min" || tail == "Max") {
            if (auto s = tryTag("Damage" + t); !s.empty()) return s;
            if (auto s = tryTag("tagDamage" + t); !s.empty()) return s;
            if (auto s = tryTag("DamageDuration" + t); !s.empty()) return s;
        }
        if (tail == "Chance" || tail == "ModifierChance") {
            const std::string base = (tail == "ModifierChance")
                                         ? tryTag(isSlow ? "DamageDurationModifier" + t : "DamageModifier" + t)
                                         : tryTag(isSlow ? "DamageDuration" + t : "Damage" + t);
            if (!base.empty()) {
                const auto ch = lookupTagLabel(tags, "SkillActivationChance", preferChinese);
                if (!ch.empty()) return base + " (" + ch + ")";
                return base;
            }
        }
        return {};
    }

    if (kind == Kind::Def) {
        if (tail == "MaxResist") {
            if (auto s = tryTag("Defense" + t + "MaxResist"); !s.empty()) return s;
            if (auto s = tryTag("tagDefense" + t + "MaxResist"); !s.empty()) return s;
        }
        if (tail == "DurationModifier") {
            if (auto s = tryTag("Defense" + t + "DurationModifier"); !s.empty()) return s;
        }
        if (tail == "Duration") {
            if (auto s = tryTag("Defense" + t + "Duration"); !s.empty()) return s;
        }
        if (tail == "Modifier") {
            if (auto s = tryTag("Defense" + t + "Modifier"); !s.empty()) return s;
            if (auto s = tryTag("tagDefense" + t + "Modifier"); !s.empty()) return s;
        }
        if (tail.empty() || tail == "Resistance" || tail == "Min" || tail == "Max") {
            if (auto s = tryTag("Defense" + t); !s.empty()) return s;
            if (auto s = tryTag("tagDefense" + t); !s.empty()) return s;
            if (auto s = tryTag("Defense" + t + "Resistance"); !s.empty()) return s;
            // 处理 defensiveSlowLifeLeach / defensiveSlowManaLeach -> DefenseLifeLeach / DefenseManaLeach
            if (startsWith(t, "Slow") && t.size() > 4) {
                const std::string sub = t.substr(4);
                if (auto s = tryTag("Defense" + sub); !s.empty()) return s;
            }
        }
        return {};
    }

    // Kind::Ret
    if (isSlow) {
        if (tail == "Modifier") {
            if (auto s = tryTag("RetaliationDurationModifier" + t); !s.empty()) return s;
        } else if (tail.empty() || tail == "Min" || tail == "Max") {
            if (auto s = tryTag("RetaliationDuration" + t); !s.empty()) return s;
        }
    }
    if (tail == "Modifier") {
        if (auto s = tryTag("RetaliationModifier" + t); !s.empty()) return s;
        if (auto s = tryTag("tagRetaliationModifier" + t); !s.empty()) return s;
    }
    if (tail.empty() || tail == "Min" || tail == "Max") {
        if (auto s = tryTag("Retaliation" + t); !s.empty()) return s;
        if (auto s = tryTag("tagRetaliation" + t); !s.empty()) return s;
    }
    return {};
}

// 将精确 DBR 字段映射到官方 tags_ui.txt 词条名（语言无关，不含任何中文/英文硬编码文案）
std::string resolveExactTagLabel(std::string_view key, const Tags& tags, bool preferChinese) {
    // 需求类（使用官方 MeetsRequirement = "Required {%s0}: {%.0f1}" / "需要{%s0}：{%.0f1}"）
    if (key == "strengthRequirement" || key == "dexterityRequirement" || key == "intelligenceRequirement") {
        const std::string_view attrTag =
            key == "strengthRequirement" ? "Strength" : (key == "dexterityRequirement" ? "Dexterity" : "Intelligence");
        const auto attr = lookupTagLabel(tags, attrTag, preferChinese);
        if (!attr.empty()) {
            if (auto req = lookupTagLabel(tags, "MeetsRequirement", preferChinese, attr); !req.empty()) return req;
        }
    }

    static const Labels directTagMap = {
        {"characterDexterity", "tagCharAttribute01"},
        {"characterStrength", "tagCharAttribute02"},
        {"characterIntelligence", "tagCharAttribute03"},
        {"characterLife", "tagCharAttribute04"},
        {"characterMana", "tagCharAttribute05"},
        {"characterDexterityModifier", "tagCharAttribute01Modifier"},
        {"characterStrengthModifier", "tagCharAttribute02Modifier"},
        {"characterIntelligenceModifier", "tagCharAttribute03Modifier"},
        {"characterLifeModifier", "tagCharAttribute04Modifier"},
        {"characterManaModifier", "tagCharAttribute05Modifier"},
        {"characterLifeMultModifier", "tagCharAttribute04Modifier"},
        {"characterDeflectProjectile", "tagCharDeflectProjectiles"},
        {"characterGlobalReqReduction", "tagCharItemGlobalReduction"},
        {"characterHealIncreasePercent", "tagCharPercentHealIncreaseModifier"},
        {"characterBaseAttackSpeed", "tagCharStatsAttackSpeed"},
        {"characterBaseAttackSpeedTag", "tagCharStatsAttackSpeed"},
        {"characterModifierPoints", "AttributePointFormat"},
        {"defensiveProtection", "DefenseAbsorptionProtection"},
        {"armorProtection", "DefenseAbsorptionProtection"},
        {"defensiveBonusProtection", "DefenseAbsorptionProtectionBonus"},
        {"defensiveProtectionModifier", "DefenseProtectionModifier"},
        {"defensiveAbsorptionModifier", "DefenseAbsorptionModifier"},
        {"defensiveBlock", "DefenseBlock"},
        {"defensiveBlockAmount", "DefenseBlock"},
        {"defensiveBlockChance", "tagCharStatsBlockChance"},
        {"defensiveBlockModifier", "DefenseBlockModifier"},
        {"defensiveBlockAmountModifier", "DefenseBlockAmountModifier"},
        {"blockAbsorption", "ShieldBlockAbsorption"},
        {"blockRecoveryTime", "ShieldBlockRecoveryTime"},
        {"defensivePercentReflectionResistance", "DefenseReflectResist"},
        {"defensiveTotalSpeedResistance", "tagTotalSpeedResistance"},
        {"defensiveAllResistance", "DefenseAllResistance"},
        {"defensiveAllMaxResist", "DefenseAllMaxResist"},
        {"defensiveReflect", "DefenseReflect"},
        {"defensiveReflectModifier", "DefenseReflectModifier"},
        {"offensivePierceRatioMin", "DamageBasePierceRatio"},
        {"offensiveLifeLeechMin", "DamageLifeLeech"},
        {"offensiveCritDamageModifier", "tagDamageModifierCritDamage"},
        {"offensiveTotalDamageModifier", "tagDamageModifierTotalDamage"},
        {"offensiveDamageMultModifier", "tagDamageModifierDamageMult"},
        {"offensiveGlobalChance", "GlobalChanceOfAllTag"},
        {"retaliationTotalDamageModifier", "tagRetaliationModifierTotalDamage"},
        {"retaliationDamageMultModifier", "tagRetaliationModifierDamageMult"},
        {"retaliationGlobalChance", "GlobalChanceOfAllTag"},
        {"augmentAllLevel", "ItemAllSkillIncrement"},
        {"itemSkillName", "tagItemGrantSkill"},
        {"petBonusName", "tagPetBonusNameAllPets"},
        {"petLimit", "SkillPetLimit"},
        {"petBurstSpawn", "SkillPetBurstSpawn"},
        {"weaponDamagePct", "SkillWeaponDamageFormat"},
        {"skillCooldownTime", "CooldownTime"},
        {"skillActiveDuration", "ActiveDuration"},
        {"skillManaCost", "ManaCost"},
        {"skillActiveLifeCost", "ActiveLifeCost"},
        {"skillActiveManaCost", "ActiveManaCost"},
        {"skillTargetRadius", "TargetRadius"},
        {"skillTargetAngle", "TargetAngle"},
        {"skillTargetNumber", "TargetNumber"},
        {"skillTargetInterval", "Interval"},
        {"skillProjectileNumber", "ProjectileLaunchNumber"},
        {"projectileLaunchNumber", "ProjectileLaunchNumber"},
        {"projectileLaunchRotation", "ProjectileLaunchRotation"},
        {"skillProjectileAngle", "ProjectileLaunchRotation"},
        {"projectileExplosionRadius", "ExplosionRadius"},
        {"piercingProjectile", "ProjectilePiercingChance"},
        {"projectilePiercingChance", "ProjectilePiercingChance"},
        {"sparkMaxNumber", "tagSparkMaxNumber"},
        {"sparkChance", "tagSparkMaxNumberChance"},
        {"sparkGap", "TargetRange"},
        {"skillChargeDuration", "SkillChargeDuration"},
        {"skillChargeLevel", "SkillChargeMax"},
        {"skillChargeMultipliers", "SkillChargeFactor"},
        {"skillCooldownReduction", "SkillCooldownReduction"},
        {"skillCooldownReductionModifier", "SkillCooldownReductionModifier"},
        {"skillManaCostReduction", "SkillManaCostReduction"},
        {"skillManaCostReductionModifier", "SkillManaCostReductionModifier"},
        {"skillProjectileSpeedModifier", "SkillProjectileSpeedModifier"},
        {"skillChanceWeight", "SkillChanceWeight"},
        {"skillLifeBonus", "SkillLifeBonus"},
        {"skillManaBonus", "SkillManaBonus"},
        {"skillLifePercent", "SkillLifePercent"},
        {"skillManaPercent", "SkillManaPercent"},
        {"refreshCooldownAmount", "tagSkillRefreshBaseSkillTime"},
        {"untradeable", "tagUntradeable"},
        {"racialBonusPercentDamage", "RacialBonusPercentDamage"},
        {"racialBonusPercentDefense", "RacialBonusPercentDefense"},
        {"racialBonusAbsoluteDamage", "RacialBonusAbsoluteDamage"},
        {"racialBonusAbsoluteDefense", "RacialBonusAbsoluteDefense"},
    };
    if (const auto tagKey = labelOf(directTagMap, key); !tagKey.empty()) {
        if (auto label = lookupTagLabel(tags, tagKey, preferChinese); !label.empty()) return label;
    }

    // 规律探测：character<Rest> -> tagChar<Rest>（覆盖全部 24 条需求降低、速度、攻防能力、体质、经验、光照等及未来新字段）
    if (startsWith(key, "character") && key.size() > 9) {
        const std::string rest(key.substr(9));
        if (auto label = lookupTagLabel(tags, "tagChar" + rest, preferChinese); !label.empty()) return label;
    }

    // 规律探测：skill<Rest> -> Skill<Rest> / <Rest> / tagSkill<Rest>
    if (startsWith(key, "skill") && key.size() > 5) {
        const std::string rest(key.substr(5));
        if (auto label = lookupFirstTagLabel(tags, {"Skill" + rest, rest, "tagSkill" + rest}, preferChinese);
            !label.empty()) {
            return label;
        }
    }

    // 通用规律探测：直接查 tag<Key> / <Key>（覆盖未来资料片新加的同名 UI tag）
    if (auto label = lookupFirstTagLabel(tags, {"tag" + std::string(key), std::string(key)}, preferChinese);
        !label.empty()) {
        return label;
    }

    return {};
}

// 触发事件到官方 tags_items.txt 的 tagAutoSkillCondition01..12 映射
std::string_view triggerConditionTag(std::string_view event) {
    static const Labels map = {
        {"LowHealth", "tagAutoSkillCondition01"},
        {"LowMana", "tagAutoSkillCondition02"},
        {"HitByEnemy", "tagAutoSkillCondition03"},
        {"HitByMelee", "tagAutoSkillCondition04"},
        {"HitByProjectile", "tagAutoSkillCondition05"},
        {"CastBuff", "tagAutoSkillCondition06"},
        {"AttackEnemy", "tagAutoSkillCondition07"},
        {"OnEquip", "tagAutoSkillCondition08"},
        {"HitByCrit", "tagAutoSkillCondition09"},
        {"AttackEnemyCrit", "tagAutoSkillCondition10"},
        {"Block", "tagAutoSkillCondition11"},
        {"OnKill", "tagAutoSkillCondition12"},
    };
    return labelOf(map, event);
}

std::string formatCompactNum(double v) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.4g", v);
    return buf;
}

}  // namespace

std::string propertyLabel(std::string_view key, const Tags& tags, bool preferChinese) {
    if (auto label = resolveExactTagLabel(key, tags, preferChinese); !label.empty()) return label;
    if (auto label = resolveCombatTagLabel(key, tags, preferChinese); !label.empty()) return label;

    // 带编号的通用字段（augmentSkillLevel1 / modifierSkillName1 / conversionPercentage2 等）
    const auto stem = key.substr(0, key.find_last_not_of("0123456789") + 1);
    if (stem != key) {
        if (stem == "augmentSkillLevel" || stem == "augmentSkillName") {
            if (auto label = lookupTagLabel(tags, "ItemSkillIncrement", preferChinese); !label.empty()) return label;
        } else if (stem == "augmentMasteryLevel" || stem == "augmentMasteryName") {
            if (auto label = lookupTagLabel(tags, "ItemMasteryIncrement", preferChinese); !label.empty()) return label;
        } else if (stem == "modifierSkillName" || stem == "modifiedSkillName") {
            if (auto label = lookupTagLabel(tags, "tagItemSkillModified", preferChinese); !label.empty()) return label;
        }
    }

    if (preferChinese) {
        if (auto zh = fallbackPropertyZh(key); !zh.empty()) return zh;
        // 若简体中文表也没有，尝试退回任意语言的 tags_ui.txt（例如新资料片尚未汉化的 tag）
        if (auto any = resolveExactTagLabel(key, tags, false); !any.empty()) return any;
        if (auto any = resolveCombatTagLabel(key, tags, false); !any.empty()) return any;
    }

    // 非中文环境下，少量官方 tags_ui.txt 未定义的技能/物品元字段提供可读英文
    static const Labels fallbackEn = {
        {"itemSkillLevel", "Granted Skill Level"},
        {"itemSkillLevelEq", "Granted Skill Level"},
        {"itemSkillAutoController", "Skill Trigger"},
        {"artifactClassification", "Relic Tier"},
        {"retaliationDamagePct", "Retaliation Damage Added to Attack"},
        {"racialBonusRace", "Racial Target"},
        {"petBonusLevel", "Pet Bonus Level"},
        {"modifierSkillName", "Skill Modifier"},
        {"modifiedSkillName", "Modified Skill"},
        {"augmentSkillLevel", "Skill Bonus"},
        {"augmentMasteryLevel", "Mastery Bonus"},
        {"augmentSkillName", "Bonus Skill"},
        {"augmentMasteryName", "Bonus Mastery"},
        {"conversionInType", "Conversion Source"},
        {"conversionOutType", "Conversion Target"},
        {"conversionPercentage", "Damage Conversion"},
        {"characterIncreasedGold", "Iron Bits Gained"},
        {"defensiveProtectionChance", "Armor Chance"},
        {"skillCooldownReductionChance", "Skill Cooldown Reduction Chance"},
        {"skillComboChargeDuration", "Combo Charge Duration"},
        {"skillComboChargeLevel", "Combo Charge Level"},
        {"skillComboChargeSpendReduction", "Combo Charge Spend Reduction"},
        {"skillChargeTime", "Charge Time"},
        {"skillChargeTimeRanged", "Ranged Charge Time"},
        {"skillMaxLevel", "Max Skill Level"},
        {"skillTier", "Skill Tier"},
        {"skillUltimateLevel", "Ultimate Skill Level"},
        {"skillProjectileMaximumNumber", "Max Projectiles"},
        {"skillProjectileHitTimeToLive", "Projectile Hit Lifetime"},
        {"skillProjectileMissTimeToLive", "Projectile Miss Lifetime"},
        {"skillProjectileTargetGroundOnly", "Target Ground Only"},
        {"skillLifeBonusBuffDuration", "Health Bonus Duration"},
        {"skillLifePercentBuffDuration", "Health Percent Duration"},
        {"refreshCooldownChance", "Cooldown Reduction Chance"},
        {"refreshCooldownSkill", "Cooldown Reduced Skill"},
        {"refreshCooldownTrigger", "Cooldown Reduction Trigger"},
        {"refreshDurationAmount", "Duration Extension"},
        {"refreshDurationChance", "Duration Extension Chance"},
        {"refreshDurationSkill", "Duration Extended Skill"},
        {"refreshDurationTrigger", "Duration Extension Trigger"},
        {"offensiveTotalDamageModifierChance", "All Damage Chance"},
        {"retaliationTotalDamageModifierChance", "All Retaliation Damage Chance"},
    };
    if (const auto en = labelOf(fallbackEn, key); !en.empty()) return std::string(en);
    if (stem != key) {
        if (const auto en = labelOf(fallbackEn, stem); !en.empty()) return std::string(en);
    }
    return humanizeDbrKey(key);
}

std::string damageTypeLabel(std::string_view type, const Tags& tags, bool preferChinese) {
    std::string norm(type);
    if (norm == "Acid") norm = "Poison";
    else if (norm == "Vitality") norm = "Life";

    // 优先使用官方 tagConversion<Type> 与 tagQualifyingDamage<Type>
    if (auto label = lookupFirstTagLabel(tags, {"tagConversion" + norm, "tagQualifyingDamage" + norm}, preferChinese);
        !label.empty()) {
        return label;
    }
    if (preferChinese) {
        for (const auto& [name, label] : kDamageTypesZh)
            if (name == type || name == norm) return std::string(label);
    }
    return std::string(type);
}

std::string artifactClassLabel(std::string_view type, const Tags& tags, bool preferChinese) {
    std::string_view tagKey;
    std::string_view zhFallback, enFallback;
    if (type == "Lesser") { tagKey = "tagCraftingRelicsTier01"; zhFallback = "强化圣物"; enFallback = "Empowered Relic"; }
    else if (type == "Greater") { tagKey = "tagCraftingRelicsTier02"; zhFallback = "超凡圣物"; enFallback = "Transcendent Relic"; }
    else if (type == "Divine") { tagKey = "tagCraftingRelicsTier03"; zhFallback = "神话圣物"; enFallback = "Mythical Relic"; }
    else return {};

    if (auto label = lookupTagLabel(tags, tagKey, preferChinese); !label.empty()) return label;
    return std::string(preferChinese ? zhFallback : enFallback);
}

std::string triggerLabel(std::string_view event, const Tags& tags, bool preferChinese) {
    if (const auto tagKey = triggerConditionTag(event); !tagKey.empty()) {
        if (auto label = lookupTagLabel(tags, tagKey, preferChinese); !label.empty()) {
            // 剥去外层括号
            if (label.size() >= 2 && label.front() == '(' && label.back() == ')')
                label = trimWhitespace(std::string_view(label).substr(1, label.size() - 2));
            if (!label.empty()) return label;
        }
    }
    if (preferChinese) {
        static const Labels eventsZh = {
            {"OnEquip", "装备时"}, {"OnKill", "击杀敌人时"}, {"LowHealth", "生命值过低时"}, {"LowMana", "能量过低时"},
            {"AttackEnemy", "攻击命中时"}, {"AttackEnemyCrit", "攻击造成暴击时"}, {"Block", "格挡时"},
            {"HitByEnemy", "被敌人击中时"}, {"HitByMelee", "被近战攻击击中时"}, {"HitByProjectile", "被投射物击中时"},
            {"HitByCrit", "受到暴击时"}, {"CastBuff", "施放增益技能时"}, {"CastDebuf", "施放减益技能时"},
        };
        if (const auto s = labelOf(eventsZh, event); !s.empty()) return std::string(s);
    }
    static const Labels eventsEn = {
        {"OnEquip", "Active while Equipped"}, {"OnKill", "On Enemy Death"}, {"LowHealth", "On Low Health"},
        {"LowMana", "On Low Energy"}, {"AttackEnemy", "On Attack"}, {"AttackEnemyCrit", "On Critical Attack"},
        {"Block", "On Block"}, {"HitByEnemy", "When Hit"}, {"HitByMelee", "When Hit by Melee"},
        {"HitByProjectile", "When Hit by Ranged"}, {"HitByCrit", "When Hit by a Critical"},
        {"CastBuff", "When Casting a Buff"}, {"CastDebuf", "When Casting a Debuff"},
    };
    if (const auto s = labelOf(eventsEn, event); !s.empty()) return std::string(s);
    return {};
}

std::string triggerDescription(const Fields& fields, const Tags& tags, bool preferChinese) {
    const auto event = fields.str("triggerType");
    if (event.empty()) return {};
    const double chance = fields.num("chanceToRun");
    const double limit = fields.num("triggerParam");
    const std::string chanceStr = chance > 0 ? formatCompactNum(chance) : "100";
    const std::string limitStr = limit > 0 ? formatCompactNum(limit) : "";

    // 优先直接使用游戏官方 tags_items.txt 的 tagAutoSkillCondition01..12 模板
    if (const auto tagKey = triggerConditionTag(event); !tagKey.empty()) {
        const auto raw = rawTag(tags, tagKey);
        if (!raw.empty()) {
            std::string desc = substituteTemplate(raw, chanceStr, limitStr);
            if (desc.size() >= 2 && desc.front() == '(' && desc.back() == ')')
                desc = trimWhitespace(std::string_view(desc).substr(1, desc.size() - 2));
            if (!desc.empty() && (!preferChinese || containsHan(desc))) return desc;
        }
    }

    // 回退路径（如 CastDebuf 等官方无独立 tagAutoSkillCondition 编号的事件或离线小 fixture）
    const auto label = triggerLabel(event, tags, preferChinese);
    if (label.empty()) return {};
    std::ostringstream text;
    if (preferChinese) {
        if (limit > 0 && (event == "LowHealth" || event == "LowMana"))
            text << (event == "LowHealth" ? "生命值" : "能量") << "低于" << limitStr << "%时";
        else
            text << label;
        if (chance > 0) text << "，有" << chanceStr << "%几率";
        static const Labels targetsZh = {
            {"Self", "对自身施放"}, {"Ally", "对友方施放"}, {"Enemy", "对敌人施放"}, {"EnemyLocation", "在敌人位置施放"},
        };
        const auto targetType = fields.str("targetType");
        const auto target = labelOf(targetsZh, targetType);
        text << (target.empty() ? "触发" : target);
    } else {
        if (chance > 0) text << chanceStr << "% Chance ";
        text << label;
        if (limit > 0 && (event == "LowHealth" || event == "LowMana"))
            text << " (<" << limitStr << "%)";
    }
    return text.str();
}

std::string formatDamageConversionLabel(std::string_view inType, std::string_view outType, const Tags& tags,
                                        bool preferChinese) {
    const std::string inLbl = damageTypeLabel(inType, tags, preferChinese);
    const std::string outLbl = damageTypeLabel(outType, tags, preferChinese);
    if (auto tmpl = lookupTagLabel(tags, "tagDamageConversion", preferChinese, "", inLbl, outLbl); !tmpl.empty()) {
        return tmpl;
    }
    if (preferChinese) return "伤害转化（" + inLbl + " → " + outLbl + "）";
    return inLbl + " converted to " + outLbl;
}

std::string formatSetPrefix(size_t pieces, const Tags& tags, bool preferChinese) {
    const std::string num = std::to_string(pieces);
    if (const auto raw = rawTag(tags, "tagSetItems"); !raw.empty()) {
        std::string s = substituteTemplate(raw, num);
        if (!s.empty() && (!preferChinese || containsHan(s))) return s + " · ";
    }
    return preferChinese ? (num + "件套 · ") : ("(" + num + ") Set · ");
}

std::string formatAugmentSkillLabel(std::string_view skillName, const Tags& tags, bool preferChinese) {
    if (const auto raw = rawTag(tags, "ItemSkillIncrement"); !raw.empty()) {
        std::string s = substituteTemplate(raw, "", skillName);
        if (!s.empty() && (!preferChinese || containsHan(s))) return s;
    }
    return preferChinese ? ("技能加成 · " + std::string(skillName)) : ("to " + std::string(skillName));
}

std::string formatAugmentMasteryLabel(std::string_view masteryName, const Tags& tags, bool preferChinese) {
    if (const auto raw = rawTag(tags, "ItemMasteryIncrement"); !raw.empty()) {
        std::string s = substituteTemplate(raw, "", masteryName);
        if (!s.empty() && (!preferChinese || containsHan(s))) return s;
    }
    return preferChinese ? ("专精全技能 · " + std::string(masteryName)) : ("to all skills in " + std::string(masteryName));
}

std::string formatSkillModifierLabel(std::string_view skillName, const Tags& tags, bool preferChinese) {
    if (const auto raw = rawTag(tags, "tagItemSkillModified"); !raw.empty()) {
        std::string s = substituteTemplate(raw, skillName);
        if (!s.empty() && (!preferChinese || containsHan(s))) return s;
    }
    return preferChinese ? ("技能修正效果 · " + std::string(skillName)) : ("Skill Modifier · " + std::string(skillName));
}

std::string formatRacialLabel(std::string_view propKey, std::string_view raceName, const Tags& tags,
                              bool preferChinese) {
    std::string_view tagKey;
    if (startsWith(propKey, "racialBonusPercentDamage")) tagKey = "RacialBonusPercentDamage";
    else if (startsWith(propKey, "racialBonusPercentDefense")) tagKey = "RacialBonusPercentDefense";
    else if (startsWith(propKey, "racialBonusAbsoluteDamage")) tagKey = "RacialBonusAbsoluteDamage";
    else if (startsWith(propKey, "racialBonusAbsoluteDefense")) tagKey = "RacialBonusAbsoluteDefense";
    if (!tagKey.empty()) {
        if (auto label = lookupTagLabel(tags, tagKey, preferChinese, "", raceName); !label.empty()) return label;
    }
    if (preferChinese) {
        if (startsWith(propKey, "racialBonusPercentDamage")) return "对" + std::string(raceName) + "伤害加成";
        if (startsWith(propKey, "racialBonusPercentDefense")) return "来自" + std::string(raceName) + "伤害降低";
        if (startsWith(propKey, "racialBonusAbsoluteDamage")) return "对" + std::string(raceName) + "附加伤害";
        if (startsWith(propKey, "racialBonusAbsoluteDefense")) return "来自" + std::string(raceName) + "伤害减免";
    }
    if (startsWith(propKey, "racialBonusPercentDefense") || startsWith(propKey, "racialBonusAbsoluteDefense"))
        return "Less Damage from " + std::string(raceName);
    return "Damage to " + std::string(raceName);
}

std::string formatChancePrefix(std::string_view chanceText, const Tags& tags, bool preferChinese) {
    if (const auto raw = rawTag(tags, "tagChanceOf"); !raw.empty()) {
        std::string s = substituteTemplate(raw, chanceText);
        if (!s.empty() && (!preferChinese || containsHan(s))) return s + " ";
    }
    return preferChinese ? (std::string(chanceText) + "% 几率 ") : (std::string(chanceText) + "% Chance of ");
}

std::string formatDurationSuffix(std::string_view durText, const Tags& tags, bool preferChinese) {
    if (const auto raw = rawTag(tags, "DamageSingleFormatTime"); !raw.empty()) {
        std::string s = substituteTemplate(raw, durText);
        if (!s.empty() && (!preferChinese || containsHan(s))) {
            return preferChinese ? ("（" + s + "）") : (" (" + s + ")");
        }
    }
    return preferChinese ? ("（持续 " + std::string(durText) + " 秒）")
                         : (" (over " + std::string(durText) + " Seconds)");
}

std::string formatLevelValue(int level, const Tags& tags, bool preferChinese) {
    if (level <= 0) {
        if (auto s = lookupTagLabel(tags, "tagSkillSumLVL", preferChinese); !s.empty()) return s;
        return preferChinese ? "随装备等级变化" : "Scales with Item Level";
    }
    const std::string num = std::to_string(level);
    if (const auto raw = rawTag(tags, "tagCharLevel"); !raw.empty()) {
        std::string s = substituteTemplate(raw, num);
        if (!s.empty() && (!preferChinese || containsHan(s))) return s;
    }
    return preferChinese ? (num + " 级") : ("Level " + num);
}

std::string localizedUnit(std::string_view key, const Tags& tags, bool preferChinese) {
    const std::string_view base = propertyUnit(key);
    if (base.empty() || base == "%" || base == "°") return std::string(base);
    if (base == " 秒") {
        if (auto sec = lookupTagLabel(tags, "tagSeconds", preferChinese); !sec.empty()) return " " + sec;
        return preferChinese ? " 秒" : " Seconds";
    }
    if (base == "/秒") {
        if (auto ps = lookupTagLabel(tags, "tagPerSecond", preferChinese); !ps.empty()) {
            return preferChinese ? ("/" + ps) : (" " + ps);
        }
        return preferChinese ? "/秒" : " per Second";
    }
    if (base == " 米") {
        if (auto m = lookupTagLabel(tags, "SkillDistanceFormat", preferChinese); !m.empty()) return " " + m;
        return preferChinese ? " 米" : " m";
    }
    if (base == " 次/秒") {
        if (preferChinese) return " 次/秒";
        if (auto aps = lookupTagLabel(tags, "tagAttackSpeed", false); !aps.empty()) return " " + aps;
        return " Attacks per Second";
    }
    return std::string(base);
}

std::string localizedUiTerm(std::string_view tagKey, const Tags& tags, std::string_view fallbackEn,
                            std::string_view fallbackZh, bool preferChinese) {
    if (auto s = lookupTagLabel(tags, tagKey, preferChinese); !s.empty()) return s;
    return std::string(preferChinese ? fallbackZh : fallbackEn);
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

int skillLevelFromEquation(std::string_view equation, int itemLevel) {
    std::string compact;
    for (const auto ch : canonical(equation))
        if (ch != '(' && ch != ')' && ch != ' ' && ch != '\t') compact += ch;
    if (compact.empty()) return 0;

    // 轻量四则表达式解析（支持 itemlevel / 常数 / + - * /，覆盖 (itemLevel*0.25)+1、itemLevel/4、1+itemLevel/5 等常见方程）
    size_t pos = 0;
    auto parseNum = [&](double& out) -> bool {
        if (compact.compare(pos, 9, "itemlevel") == 0) {
            pos += 9;
            out = static_cast<double>(itemLevel);
            return true;
        }
        const size_t start = pos;
        bool dot = false;
        while (pos < compact.size() && ((compact[pos] >= '0' && compact[pos] <= '9') || (!dot && compact[pos] == '.'))) {
            if (compact[pos] == '.') dot = true;
            ++pos;
        }
        if (pos == start) return false;
        out = std::atof(compact.substr(start, pos - start).c_str());
        return true;
    };
    auto parseTerm = [&](double& out) -> bool {
        if (!parseNum(out)) return false;
        while (pos < compact.size() && (compact[pos] == '*' || compact[pos] == '/')) {
            const char op = compact[pos++];
            double rhs = 0;
            if (!parseNum(rhs)) return false;
            if (op == '*') out *= rhs;
            else if (rhs != 0.0) out /= rhs;
            else return false;
        }
        return true;
    };
    double val = 0;
    if (!parseTerm(val)) return 0;
    while (pos < compact.size() && (compact[pos] == '+' || compact[pos] == '-')) {
        const char op = compact[pos++];
        double rhs = 0;
        if (!parseTerm(rhs)) return false;
        val = (op == '+') ? (val + rhs) : (val - rhs);
    }
    if (pos != compact.size()) return 0;
    const int level = static_cast<int>(val);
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
