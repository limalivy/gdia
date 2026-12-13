#include "core/codex_model.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <tuple>
#include <unordered_set>

#include "core/codex_localization.h"
#include "core/pinyin.h"
#include "core/query.h"
#include "core/text.h"

namespace gdia::codex {
namespace {

bool starts(std::string_view v, std::string_view prefix) {
    return v.substr(0, prefix.size()) == prefix;
}

bool has(std::string_view v, std::string_view part) { return v.find(part) != v.npos; }

bool equipmentClass(std::string_view cls) {
    return starts(cls, "ArmorProtective_") || starts(cls, "ArmorJewelry_") ||
           starts(cls, "WeaponMelee_") || starts(cls, "WeaponHunting_") ||
           starts(cls, "WeaponArmor_") || cls == "ItemArtifact";
}

bool recordPath(std::string_view value) {
    return value.size() > 12 && value.substr(value.size() - 4) == ".dbr";
}

bool controllerPath(std::string_view path) {
    return has(path, "/controllers/") && has(path, "/itemskills/");
}

bool sandboxOrTestPath(std::string_view path) {
    for (auto token : {"/sandbox/", "/test/", "/test_", "testdummy", "blueprint_test_",
                       "testmerchant", "solaeltest", "questtest"})
        if (has(path, token)) return true;
    return false;
}

bool hiddenPath(std::string_view path) {
    if (sandboxOrTestPath(path)) return true;
    for (auto dir : {"/enemygear/", "/creatures/", "/transmutes/", "/questitems/", "/fx/", "/broken/"})
        if (has(path, dir)) return true;
    return false;
}

bool isChestLootTable(std::string_view path, std::string_view cls) {
    return cls.empty() && (has(path, "/chestloottables/") || has(path, "/questchestloottables/") ||
                           has(path, "/loottable_oneshotchest"));
}

bool isFactionMarket(std::string_view path, std::string_view cls) {
    return cls.empty() && has(path, "/merchants/factiontables/_merchanttbl_");
}

bool isFactionTier(std::string_view path, std::string_view cls) {
    return cls.empty() && has(path, "/merchants/factiontables/") && !isFactionMarket(path, cls);
}

bool isMerchantTable(std::string_view path, std::string_view cls) {
    return starts(cls, "Market") || (cls.empty() && has(path, "/merchants/"));
}

bool isChestContainer(std::string_view path, std::string_view cls) {
    return cls == "FixedItemContainer" || cls == "FixedItemBlastContainer" ||
           (cls == "Destructible" && (has(path, "/lootchests/") || has(path, "chest")));
}

Kind affixKind(std::string_view path) {
    if (has(path, "/prefixunique/")) return Kind::UniquePrefix;
    if (has(path, "/suffixunique/")) return Kind::UniqueSuffix;
    if (has(path, "/prefix/")) return Kind::Prefix;
    if (has(path, "/suffix/")) return Kind::Suffix;
    if (has(path, "/ascended/")) return Kind::Ascended;
    if (has(path, "/crafting/")) return Kind::Craft;
    if (has(path, "/completionrelics/")) return Kind::Relic;
    if (has(path, "/completion/")) return Kind::Component;
    return Kind::Base;
}

int rarity(std::string_view value) {
    if (value == "Magical") return 1;
    if (value == "Rare") return 2;
    if (value == "Epic") return 3;
    if (value == "Legendary") return 4;
    return 0;
}

const char* sourceLabel(std::string_view cls, std::string_view path) {
    if (cls == "Monster") return "怪物";
    if (cls == "ItemArtifactFormula") return "锻造配方";
    if (cls == "NpcCrafter") return "铁匠";
    if (cls == "AscendantAltarFormula") return "飞升祭坛";
    if (has(path, "/factiontables/") || has(path, "merchantfaction_") || has(path, "/faction")) return "派系";
    if (cls == "NpcMerchant" || starts(cls, "Market") || has(path, "/merchants/") || has(path, "/vendors/")) return "商人";
    if (has(path, "survivalchest") || has(path, "/survival") || has(path, "/crucible")) return "试炼场";
    if (has(path, "/shatteredrealm") || has(path, "/endlessdungeon")) return "碎境";
    if (isChestContainer(path, cls) || isChestLootTable(path, cls)) return "容器";
    if (starts(cls, "Quest") || has(path, "/quests/")) return "任务";
    if (starts(cls, "Loot") || cls == "LevelTable") return "掉落表";
    return "游戏记录";
}

bool tableClass(std::string_view path, std::string_view cls) {
    return starts(cls, "LootItemTable") || cls == "LootMasterTable" ||
           cls == "LootRandomizerTable" || cls == "LevelTable" ||
           isChestLootTable(path, cls) || isMerchantTable(path, cls);
}

bool sourceClass(std::string_view cls, std::string_view path) {
    return tableClass(path, cls) || cls == "Monster" || cls == "NpcMerchant" ||
           isChestContainer(path, cls) || cls == "ItemArtifactFormula" || cls == "NpcCrafter" ||
           cls == "AscendantAltarFormula" || starts(cls, "Quest") || has(path, "/quests/");
}

bool populatedCombo(const Fields& f) {
    for (const char* field : {"noPrefixNoSuffix", "bothPrefixSuffix", "prefixOnly", "suffixOnly",
                             "rarePrefixOnly", "rareSuffixOnly", "rareBothPrefixSuffix",
                             "normalPrefixRareSuffix", "rarePrefixNormalSuffix"})
        if (f.numbers.count(field)) return true;
    return false;
}

bool numericalKey(std::string_view key) {
    for (auto prefix : {"character", "offensive", "defensive", "retaliation", "skill", "augment",
                        "modifiedSkill", "conversion", "petBonus", "strengthRequirement",
                        "dexterityRequirement", "intelligenceRequirement", "armorProtection", "weaponDamagePct",
                        "blockAbsorption", "blockRecoveryTime", "racialBonusPercentDamage",
                        "racialBonusPercentDefense", "racialBonusAbsoluteDamage", "racialBonusAbsoluteDefense",
                        "untradeable", "projectileLaunchNumber", "projectileLaunchRotation",
                        "refreshCooldownAmount", "refreshCooldownChance", "refreshDurationAmount",
                        "refreshDurationChance"})
        if (starts(key, prefix)) return true;
    return false;
}

bool referenceKey(std::string_view key) {
    for (auto prefix : {"itemSkill", "modifiedSkill", "modifierSkill", "augmentSkill", "augmentMastery", "petBonus",
                        "conversion", "racialBonusRace", "artifactClassification",
                        "refreshCooldownSkill", "refreshDurationSkill",
                        "refreshCooldownTrigger", "refreshDurationTrigger"})
        if (starts(key, prefix)) return true;
    return false;
}

bool fixed(std::string_view key, bool weapon) {
    if (key == "characterBaseAttackSpeed" || key == "blockRecoveryTime" || key == "untradeable" ||
        has(key, "ReqReduction") || has(key, "Requirement") ||
        starts(key, "augment") || has(key, "DamageMultiplier")) return true;
    if (!weapon) return false;
    for (auto name : {"Physical", "Fire", "Cold", "Lightning", "Poison", "Acid", "Pierce",
                      "Life", "Aether", "Chaos", "Elemental", "Bleeding"}) {
        const auto stem = std::string("offensive") + name;
        if (key == stem + "Min" || key == stem + "Max") return true;
    }
    return false;
}

bool scaled(std::string_view key) {
    if (!starts(key, "offensive")) return false;
    for (auto fragment : {"CritDamage", "LifeLeech", "Influence", "Reflex", "Fumble", "Disruption",
                          "SlowDefensive", "SlowOffensive", "SlowResistance", "SlowTotalDamage",
                          "Reduced", "Duration", "Chance"})
        if (has(key, fragment)) return false;
    return true;
}

void readProperties(Entry& entry, const Fields& f, bool weapon, bool isSet = false) {
    for (const auto& [key, values] : f.numbers) {
        if (!numericalKey(key)) continue;
        // 模板中常残留无对应技能/专精名称的 augmentSkillLevelN / augmentMasteryLevelN，忽略以免污染属性与命名。
        if (starts(key, "augmentSkillLevel") &&
            f.str("augmentSkillName" + key.substr(std::string_view("augmentSkillLevel").size())).empty()) continue;
        if (starts(key, "augmentMasteryLevel") &&
            f.str("augmentMasteryName" + key.substr(std::string_view("augmentMasteryLevel").size())).empty()) continue;
        auto label = propertyLabel(key);
        if (label.empty()) label = "未识别属性";
        if (key == "untradeable") {
            if (!values.empty() && values[0] != 0)
                entry.properties.push_back({key, label, "不可交易", {}, false, 0, 1});
            continue;
        }
        double previousSetValue = 0;
        bool hasPreviousSetValue = false;
        for (size_t i = 0; i < values.size(); ++i) {
            const auto value = values[i];
            if (!value) continue;
            // 套装奖励数组下标 i 对应 (i + 1) 件套，后续档位若与前一件数完全一致则属延续生效而非新增。
            if (isSet && values.size() > 1 && hasPreviousSetValue && std::abs(value - previousSetValue) < 1e-6)
                continue;
            previousSetValue = value;
            hasPreviousSetValue = true;
            const bool isFixed = fixed(key, weapon);
            const bool speed = (starts(key, "character") && has(key, "Speed") && !isFixed) ||
                               key == "blockRecoveryTime";
            const auto jitter = isFixed ? 0.0 : starts(key, "skill") ? std::min(50.0, entry.jitter) : entry.jitter;
            const auto range = rollRange(value, jitter, !isFixed && scaled(key) ? entry.scale : 0, !speed);
            auto propLabel = label;
            if (isSet && values.size() > 1)
                propLabel = std::to_string(i + 1) + "件套 · " + propLabel;
            entry.properties.push_back({key + (values.size() > 1 ? "[" + std::to_string(i + 1) + "]" : ""),
                                        std::move(propLabel), {}, range, true, i, values.size()});
            if (starts(key, "defensiveBlock")) entry.flags |= Flag::Shield;
        }
    }
    for (const auto& [key, values] : f.strings) {
        if (!referenceKey(key) && key != "characterBaseAttackSpeedTag") continue;
        if (key == "refreshCooldownTrigger" && f.str("refreshCooldownSkill").empty() &&
            f.num("refreshCooldownAmount") == 0 && f.num("refreshCooldownChance") == 0) continue;
        if (key == "refreshDurationTrigger" && f.str("refreshDurationSkill").empty() &&
            f.num("refreshDurationAmount") == 0 && f.num("refreshDurationChance") == 0) continue;
        auto label = propertyLabel(key);
        if (label.empty()) label = "未识别属性";
        for (size_t i = 0; i < values.size(); ++i) {
            if (values[i].empty() || values[i] == "CharacterAttackSpeedAverage") continue;
            // 未选中的伤害类型保留模板里的候选枚举列表。
            if (starts(key, "conversion") && has(values[i], ";")) continue;
            entry.properties.push_back({key + (values.size() > 1 ? "[" + std::to_string(i + 1) + "]" : ""),
                                        label, values[i], {}, false, i, values.size()});
        }
    }
    std::sort(entry.properties.begin(), entry.properties.end(),
              [](const auto& a, const auto& b) { return a.key < b.key; });
}

Band band(const Fields& f, const std::string& prefix, const std::string& suffix, size_t i) {
    return {static_cast<int>(f.num(prefix + "LevelMin" + suffix, 0, i)),
            static_cast<int>(f.num(prefix + "LevelMax" + suffix, 0, i)),
            f.num(prefix + "Weight" + suffix, 0, i)};
}

}  // namespace

std::string_view Fields::str(const std::string& key, size_t i) const {
    const auto it = strings.find(key);
    return it != strings.end() && i < it->second.size() ? std::string_view(it->second[i]) : std::string_view{};
}

double Fields::num(const std::string& key, double fallback, size_t i) const {
    const auto it = numbers.find(key);
    return it != numbers.end() && i < it->second.size() ? it->second[i] : fallback;
}

std::string canonical(std::string_view value) {
    std::string result(value);
    for (auto& c : result) {
        if (c == '\\') c = '/';
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return result;
}

std::string cleanName(std::string_view value) {
    std::string name = text::stripColorCodes(std::string(value));
    for (size_t pos = 0; (pos = name.find('[', pos)) != name.npos;) {
        const auto token = std::string_view(name).substr(pos, 4);
        if (token == "[ms]" || token == "[fs]" || token == "[mp]" || token == "[fp]" ||
            token == "[ns]" || token == "[np]") {
            if (pos) { name.resize(pos); break; }
            name.erase(pos, 4);
        } else {
            ++pos;
        }
    }
    return text::stripColorCodes(name);
}

void addTags(Tags& tags, std::string_view buffer) {
    if (starts(buffer, "\xef\xbb\xbf")) buffer.remove_prefix(3);
    while (!buffer.empty()) {
        const size_t end = buffer.find('\n');
        auto line = buffer.substr(0, end);
        buffer.remove_prefix(end == buffer.npos ? buffer.size() : end + 1);
        const auto equals = line.find('=');
        if (equals == line.npos || !equals || starts(line, "//") || starts(line, "#")) continue;
        if (line.back() == '\r') line.remove_suffix(1);
        if (equals + 1 < line.size())
            tags[canonical(line.substr(0, equals))] = line.substr(equals + 1);
    }
}

std::string translate(const Tags& tags, std::string_view key) {
    const auto it = tags.find(canonical(key));
    return it == tags.end() ? std::string(key) : it->second;
}

const char* kindLabel(Kind kind, int grade) {
    switch (kind) {
    case Kind::Base: return "底材";
    case Kind::Prefix: return grade == 2 ? "稀有前缀" : "魔法前缀";
    case Kind::Suffix: return grade == 2 ? "稀有后缀" : "魔法后缀";
    case Kind::UniquePrefix: return "专属前缀";
    case Kind::UniqueSuffix: return "专属后缀";
    case Kind::Ascended: return "飞升词缀";
    case Kind::Craft: return "铁匠奖励";
    case Kind::Relic: return "圣物完成奖励";
    case Kind::Component: return "镶嵌物完成奖励";
    }
    return "";
}

const char* slotLabel(Slot slot) {
    switch (slot) {
    case Slot::Prefix: return "魔法前缀池";
    case Slot::RarePrefix: return "稀有前缀池";
    case Slot::Suffix: return "魔法后缀池";
    case Slot::RareSuffix: return "稀有后缀池";
    case Slot::Relic: return "完成奖励池";
    case Slot::Ascended: return "飞升词缀";
    }
    return "";
}

bool wantsRecord(std::string_view path, std::string_view cls) {
    if (sandboxOrTestPath(path)) return false;
    return equipmentClass(cls) || cls == "LootRandomizer" || sourceClass(cls, path) ||
           starts(cls, "Skill") || cls == "ItemSet" || has(path, "/lootsets/") ||
           cls == "ItemAscensionFormula" || cls == "ItemRelic" || starts(cls, "PetBonus") ||
           (cls == "QuestItem" && has(path, "/crafting/materials/")) ||
           starts(path, "records/skills/") || controllerPath(path);
}

Interval rollRange(double value, double jitter, double scale, bool integral) {
    const float base = static_cast<float>(value);
    const float pct = static_cast<float>(jitter);
    float lo = base, hi = base;
    if (base && pct > 0) {
        if (integral) {
            float delta = std::trunc(base * pct * 0.01f);
            if (delta == 0) delta = 1;
            lo = base - delta;
            hi = base + delta;
            if (std::abs(lo) < 1) lo = base;
            if (std::abs(hi) < 1) hi = base;
        } else {
            const float delta = base * (pct * 0.01f);
            lo = std::max(0.0f, base - delta);
            hi = std::max(0.0f, base + delta);
        }
    }
    const auto factor = static_cast<float>(scale);
    lo += std::trunc(lo * factor * 0.01f);
    hi += std::trunc(hi * factor * 0.01f);
    return {std::min(lo, hi), std::max(lo, hi)};
}

bool isPreviewProperty(const TextLine& line) {
    return !text::isNameClass(line.cls) && line.cls != 2 && line.cls != 17 && line.cls != 20 &&
           !text::stripColorCodes(line.text).empty();
}

std::vector<TextLine> removeBaseline(std::vector<TextLine> lines, const std::vector<TextLine>& baseline) {
    std::vector<bool> used(baseline.size());
    std::vector<TextLine> result;
    for (auto& line : lines) {
        if (!isPreviewProperty(line)) continue;
        size_t i = 0;
        for (; i < baseline.size(); ++i) {
            if (!used[i] && baseline[i].cls == line.cls && baseline[i].text == line.text) {
                used[i] = true;
                break;
            }
        }
        if (i == baseline.size()) result.push_back(std::move(line));
    }
    return result;
}

std::string searchText(std::string_view name) {
    const std::string cleaned(name);
    return canonical(cleaned) + "\n" + py::full(cleaned) + "\n" + py::initials(cleaned);
}

std::string Builder::localizedTag(std::string_view tag) const {
    if (tag.empty()) return {};
    auto result = translate(tags_, tag);
    if (!simplifiedChinese_) {
        if (result == tag && starts(canonical(tag), "tag") && tag.find(' ') == tag.npos) return {};
        return result;
    }
    if (containsHan(result)) return result;
    const auto key = canonical(tag);
    if (key == "taggdx3itemsetc301desc")
        return "洛科尔曾是莫格卓根的萨满，绝望之中却投向了更黑暗的力量。他立下血契，将部族的命运永远系于冥神。";
    return {};
}

std::string Builder::localizedSkillName(std::string_view path) const {
    auto key = canonical(path);
    for (unsigned depth = 0; depth < 12 && !key.empty(); ++depth) {
        const auto named = skillNames_.find(key);
        if (named != skillNames_.end() && !named->second.empty()) return named->second;
        const auto link = skillLinks_.find(key);
        if (link == skillLinks_.end() || link->second == key) break;
        key = link->second;
    }
    // 这些旧记录没有挂载名称字段，文本包仍提供对应的正式技能名。
    static constexpr std::pair<std::string_view, std::string_view> skillTags[] = {
        {"records/skills/itemskills/componentskills/compb_diamond_arcanerage.dbr", "tagItemSkillM015Name"},
        {"records/skills/itemskills/componentskills/compb_diamond_primalrage.dbr", "tagItemSkillM016Name"},
        {"records/skills/nonplayerskillsgdx2/bossskills/final/p1_gazeofkorvaak.dbr", "tagGDX2EnemySkillD04"},
    };
    for (const auto& [record, tag] : skillTags)
        if (key == record) return cleanName(localizedTag(tag));
    return {};
}

void Builder::localizeProperty(Property& prop, int itemLevel) const {
    if (prop.value.empty() || prop.key == "untradeable") return;
    const auto raw = std::move(prop.value);
    if (starts(prop.key, "itemSkillAutoController")) {
        const auto found = controllers_.find(canonical(raw));
        prop.value = found == controllers_.end() ? "未识别的技能触发条件" : found->second;
    } else if (starts(prop.key, "itemSkillLevelEq")) {
        const int level = skillLevelFromEquation(raw, itemLevel);
        prop.value = level ? std::to_string(level) + " 级" : "随装备等级变化";
    } else if (starts(prop.key, "conversionInType") || starts(prop.key, "conversionOutType")) {
        const auto type = damageTypeLabel(raw);
        prop.value = type.empty() ? "未识别的伤害类型" : std::string(type);
    } else if (prop.key == "artifactClassification") {
        const auto label = artifactClassLabel(raw);
        prop.value = label.empty() ? "未识别的圣物阶位" : std::string(label);
    } else if (starts(prop.key, "racialBonusRace")) {
        auto race = cleanName(localizedTag("tag" + raw));
        if (race.empty()) race = cleanName(localizedTag(raw));
        prop.value = race.empty() ? "特定种族" : std::move(race);
    } else if (prop.key == "refreshCooldownTrigger" || prop.key == "refreshDurationTrigger") {
        std::string_view events = raw;
        while (!events.empty()) {
            const auto end = events.find(';');
            const auto event = triggerLabel(events.substr(0, end));
            if (!event.empty()) {
                if (!prop.value.empty()) prop.value += "、";
                prop.value += event;
            }
            if (end == events.npos) break;
            events.remove_prefix(end + 1);
        }
        if (prop.value.empty()) prop.value = "未识别的技能触发条件";
    } else if (recordPath(canonical(raw))) {
        prop.value = localizedSkillName(raw);
        if (prop.value.empty()) {
            if (starts(prop.key, "petBonusName")) prop.value = "宠物获得下列属性加成";
            else if (starts(prop.key, "modifierSkillName")) prop.value = "技能获得下列修正效果";
            else prop.value = "未命名技能";
        }
    } else if (auto localized = localizedTag(raw); !localized.empty()) {
        prop.value = std::move(localized);
    } else {
        prop.value = "未识别的属性值";
    }
}

void Builder::expandProperties(std::vector<Property>& props, int itemLevel, int skillLevel) const {
    std::vector<Property> extra;
    std::unordered_map<std::string, std::string> targets;
    for (const auto& prop : props)
        if (starts(prop.key, "modifiedSkillName"))
            targets.emplace(prop.key.substr(std::string_view("modifiedSkillName").size()), localizedSkillName(prop.value));
    std::string raceName;
    for (auto& prop : props) {
        if (prop.value.empty()) continue;
        const auto raw = canonical(prop.value);
        if (prop.key != "setDescription" && prop.key != "skillBaseDescription")
            localizeProperty(prop, itemLevel);
        if (starts(prop.key, "racialBonusRace") && !prop.value.empty()) {
            if (!raceName.empty() && raceName.find(prop.value) == raceName.npos) raceName += " / ";
            if (raceName.find(prop.value) == raceName.npos) raceName += prop.value;
        }
        const bool granted = starts(prop.key, "itemSkillName");
        const bool modifier = starts(prop.key, "modifierSkillName");
        const bool petBonus = starts(prop.key, "petBonusName");
        if (granted || modifier || petBonus) {
            auto category = prop.label;
            if (modifier) {
                const auto target = targets.find(prop.key.substr(std::string_view("modifierSkillName").size()));
                if (target != targets.end() && !target->second.empty()) {
                    category += " · " + target->second;
                    // 同一编号的目标技能已经显示，保留具体修正属性。
                    prop.value.clear();
                }
            }
            const size_t level = granted ? static_cast<size_t>(std::max(1, skillLevel)) : 1;
            auto node = raw;
            size_t added = 0;
            std::unordered_set<std::string> seenSkills, seenProperties;
            for (unsigned depth = 0; depth < 8 && seenSkills.insert(node).second; ++depth) {
                const auto detail = skillDetails_.find(node);
                if (detail != skillDetails_.end()) for (auto sub : detail->second) {
                    if (sub.valueIndex + 1 != std::min(level, sub.valueCount) ||
                        !seenProperties.insert(sub.key).second) continue;
                    if (sub.key != "skillBaseDescription") localizeProperty(sub, itemLevel);
                    sub.key = prop.key + "." + sub.key;
                    sub.label = category + " · " + sub.label;
                    extra.push_back(std::move(sub));
                    ++added;
                }
                const auto link = skillLinks_.find(node);
                if (link == skillLinks_.end()) break;
                node = link->second;
            }
            // 已展开宠物子属性时移除占位的"宠物获得下列属性加成"，避免重复噪音。
            if (petBonus && added > 0 && prop.value == "宠物获得下列属性加成") prop.value.clear();
            if (modifier && added > 0 && prop.value == "技能获得下列修正效果") prop.value.clear();
        }
    }
    bool mergedRace = false;
    if (!raceName.empty()) {
        for (auto& prop : props) {
            if (!prop.numeric) continue;
            if (starts(prop.key, "racialBonusPercentDamage")) {
                prop.label = "对" + raceName + "伤害加成";
                mergedRace = true;
            } else if (starts(prop.key, "racialBonusPercentDefense")) {
                prop.label = "来自" + raceName + "伤害降低";
                mergedRace = true;
            } else if (starts(prop.key, "racialBonusAbsoluteDamage")) {
                prop.label = "对" + raceName + "附加伤害";
                mergedRace = true;
            } else if (starts(prop.key, "racialBonusAbsoluteDefense")) {
                prop.label = "来自" + raceName + "伤害减免";
                mergedRace = true;
            }
        }
    }
    props.erase(std::remove_if(props.begin(), props.end(), [&](const auto& p) {
        if ((starts(p.key, "modifierSkillName") || starts(p.key, "petBonusName")) && p.value.empty()) return true;
        if (mergedRace && starts(p.key, "racialBonusRace")) return true;
        return false;
    }), props.end());
    props.insert(props.end(), std::make_move_iterator(extra.begin()), std::make_move_iterator(extra.end()));
}

void Builder::add(std::string path, std::string_view cls, const Fields& f) {
    if (sandboxOrTestPath(path)) return;
    if (cls == "QuestItem" && has(path, "/crafting/materials/")) {
        auto name = cleanName(localizedTag(f.str("description")));
        if (!name.empty()) materialNames_.emplace(std::move(path), std::move(name));
        return;
    }
    const bool scopedSource = cls == "ItemAscensionFormula" || cls == "NpcCrafter" || cls == "ItemRelic";
    const bool referencedSource = sourceClass(cls, path);
    if (scopedSource || referencedSource) addSourceName(path, cls, f);
    if (scopedSource)
        addScopes(path, cls, f);
    if (cls == "AscendantAltarFormula") {
        auto effect = cleanName(localizedTag(f.str("reagentBaseTag")));
        auto reagent = canonical(f.str("reagentBaseBaseName"));
        if (!effect.empty() || !reagent.empty())
            altarInfo_.emplace(path, std::pair{std::move(effect), std::move(reagent)});
    }
    if (controllerPath(path)) {
        auto description = triggerDescription(f);
        if (!description.empty()) controllers_.emplace(std::move(path), std::move(description));
    } else if (equipmentClass(cls) || cls == "LootRandomizer") {
        addEquipment(std::move(path), cls, f);
    } else if (cls == "LootRandomizerTable") {
        addMembers(path, f);
    } else if (starts(cls, "LootItemTable")) {
        addPools(path, f);
        addReferences(path, cls, f);
        // 记录词缀组合权重与底材权重，用于生成面向玩家的掉落机制摘要。
        DropMeta meta;
        meta.noAffix = f.num("noPrefixNoSuffix");
        meta.magicOnly = f.num("prefixOnly") + f.num("suffixOnly") + f.num("bothPrefixSuffix");
        meta.oneRare = f.num("rarePrefixOnly") + f.num("rareSuffixOnly") +
                       f.num("normalPrefixRareSuffix") + f.num("rarePrefixNormalSuffix");
        meta.bothRare = f.num("rareBothPrefixSuffix");
        for (const auto& [key, values] : f.strings) {
            if (!starts(key, "lootName")) continue;
            const auto suffix = key.substr(8);
            for (size_t i = 0; i < values.size(); ++i) {
                const double w = f.num("lootWeight" + suffix, 1, i);
                const auto target = canonical(values[i]);
                if (w > 0 && recordPath(target)) meta.items.emplace_back(target, w);
            }
        }
        if (!meta.items.empty()) dropTables_.emplace(path, std::move(meta));
    } else if (cls == "LevelTable") {
        addReferences(path, cls, f);
        const auto recIt = f.strings.find("records");
        if (recIt != f.strings.end()) {
            std::vector<LevelEntry> entries;
            for (size_t i = 0; i < recIt->second.size(); ++i) {
                const auto target = canonical(recIt->second[i]);
                if (!recordPath(target)) continue;
                entries.push_back({target, static_cast<int>(f.num("levels", 0, i))});
            }
            if (!entries.empty()) levelTables_.emplace(path, std::move(entries));
        }
    } else if (referencedSource) {
        addReferences(path, cls, f);
    } else if (cls == "ItemSet" || has(path, "/lootsets/")) {
        auto tag = f.str("setName");
        if (tag.empty()) tag = f.str("description");
        if (tag.empty()) tag = f.str("itemSetName");
        if (!tag.empty()) setNames_[path] = cleanName(localizedTag(tag));
        Entry set;
        readProperties(set, f, false, true);
        if (const auto desc = f.str("setDescription"); !desc.empty()) {
            auto localized = localizedTag(desc);
            if (!localized.empty())
                set.properties.insert(set.properties.begin(), {"setDescription", "套装说明", std::move(localized), {}, false});
        }
        out_.sets.emplace(path, std::move(set.properties));
    } else if (starts(cls, "Skill") || starts(cls, "PetBonus") || starts(path, "records/skills/")) {
        auto tag = f.str("skillDisplayName");
        if (tag.empty()) tag = f.str("description");
        if (!tag.empty()) skillNames_[path] = cleanName(localizedTag(tag));
        for (const char* key : {"buffSkillName", "petSkillName", "skillName"}) {
            const auto link = canonical(f.str(key));
            if (recordPath(link)) {
                skillLinks_[path] = link;
                break;
            }
        }
        if (has(path, "/itemskills") || has(path, "petbonus") || cls == "Skill_Modifier") {
            Entry skill;
            readProperties(skill, f, false);
            auto desc = localizedTag(f.str("skillBaseDescription"));
            if (!desc.empty())
                skill.properties.insert(skill.properties.begin(), {"skillBaseDescription", "技能说明",
                                         std::move(desc), {}, false});
            if (!skill.properties.empty()) skillDetails_.emplace(path, std::move(skill.properties));
        }
    }
}

void Builder::addSourceName(const std::string& path, std::string_view cls, const Fields& f) {
    // 派系军需官优先展示派系商店头衔（如"黑色军团军需官"），比单人NPC名更清晰。
    if (cls == "NpcMerchant" && has(path, "merchantfaction_")) {
        auto title = cleanName(localizedTag(f.str("professionTag")));
        if (!title.empty()) {
            out_.sourceNames.emplace(path, std::move(title));
            return;
        }
    }
    for (const char* field : {"description", "itemNameTag", "nameTag", "professionTag"}) {
        const auto value = f.str(field);
        if (recordPath(canonical(value))) continue;
        auto name = cleanName(localizedTag(value));
        if (!name.empty()) {
            if (isChestContainer(path, cls) && has(path, "/oneshotchests/"))
                name = "一次性宝箱 · " + name;
            out_.sourceNames.emplace(path, std::move(name));
            return;
        }
    }

    // 数据表和部分系统配方没有显示名称，用记录类型和结构化语义描述。
    std::string name;
    if (cls == "ItemAscensionFormula") {
        for (const auto& [suffix, quality] : {std::pair{"_legendary.dbr", "传奇"}, {"_epic.dbr", "史诗"},
                 {"_rare.dbr", "稀有"}, {"_magical.dbr", "魔法"}, {"_common.dbr", "普通"}}) {
            const std::string_view token(suffix);
            if (path.size() >= token.size() && path.compare(path.size() - token.size(), token.size(), token) == 0) {
                name = quality;
                break;
            }
        }
        name += "装备";
        if (has(path, "reroll_")) name += "飞升词缀重掷配方";
        else if (has(path, "randomroll_")) name += "随机飞升配方";
        else name += "飞升配方";
    } else if (cls == "NpcCrafter") {
        name = "未命名铁匠";
    } else if (cls == "ItemRelic") {
        name = "未命名镶嵌物";
    } else if (cls == "LootRandomizerTable") {
        name = affixPoolName(path);
    } else if (cls == "LootMasterTable") {
        name = "综合掉落表";
    } else if (starts(cls, "LootItemTable")) {
        const std::string_view region = sourceLabel(cls, path);
        if (region == "碎境" || region == "试炼场") name = region;
        name += "装备掉落表";
    } else if (cls == "LevelTable") {
        name = "等级分组表";
    } else if (isMerchantTable(path, cls)) {
        name = "商人货品表";
    }
    if (!name.empty()) out_.sourceNames.emplace(path, std::move(name));
}

void Builder::addEquipment(std::string path, std::string_view cls, const Fields& f) {
    Entry entry;
    const bool base = cls != "LootRandomizer";
    entry.kind = base ? Kind::Base : affixKind(path);
    if (!base && entry.kind == Kind::Base) return;
    auto tag = f.str(base ? "itemNameTag" : "lootRandomizerName");
    if (tag.empty()) tag = f.str("description");
    const auto classification = f.str("itemClassification");
    if (classification == "Broken" || classification == "Quest") return;
    entry.grade = rarity(classification);
    entry.level = static_cast<int>(f.num("levelRequirement"));
    entry.itemLevel = static_cast<int>(f.num("itemLevel"));
    entry.jitter = f.num("lootRandomizerJitter", base ? 20 : 0);
    entry.scale = f.num(base ? "attributeScalePercent" : "lootRandomizerScale");
    const auto skillLevel = skillLevelFromEquation(f.str("itemSkillLevelEq"), entry.itemLevel);
    if (skillLevel) entry.skillLevel = skillLevel;
    entry.path = std::move(path);
    entry.icon = f.str(cls == "ItemArtifact" ? "artifactBitmap" : "bitmap");
    entry.style = localizedTag(f.str("itemStyleTag"));
    entry.description = localizedTag(f.str("itemText"));
    entry.set = canonical(f.str("itemSetName"));
    const bool weapon = base && (starts(cls, "WeaponMelee_") || starts(cls, "WeaponHunting_"));
    readProperties(entry, f, weapon);
    if (base) {
        ItemRecord item;
        item.baseRecord = entry.path;
        entry.slot = cls == "ItemArtifact" ? "圣物" : query::typeLabelOf(item, cls);
        const auto set = f.str("setName");
        if (entry.set.empty()) entry.set = canonical(set);
        if (has(entry.path, "/ascended/") || has(entry.path, "/awakened/") ||
            has(canonical(f.str("itemStyleTag")), "awaken") || has(canonical(f.str("itemStyleTag")), "ascend"))
            entry.flags |= Flag::Awakened;
        const auto takeCarrier = [&](Carrier carrier, double score) {
            const auto index = static_cast<size_t>(carrier);
            if (score < carrierScores_[index] ||
                (score == carrierScores_[index] && entry.path < out_.carriers[index])) {
                out_.carriers[index] = entry.path;
                carrierScores_[index] = score;
            }
        };
        const double score = entry.properties.size() + 10000 * std::abs(entry.scale) + 10 * entry.grade;
        const bool backer = has(entry.path, "/transmutes/") && has(entry.path, "medal_backer");
        if ((cls == "ArmorJewelry_Ring" || cls == "ArmorJewelry_Medal") &&
            (backer || !hiddenPath(entry.path)) && entry.grade == 0)
            takeCarrier(Carrier::General, score);
        if (cls == "WeaponArmor_Shield" && !hiddenPath(entry.path)) takeCarrier(Carrier::Shield, score);
        if (cls == "ItemArtifact" && !hiddenPath(entry.path)) takeCarrier(Carrier::Relic, score);
    }
    if (hiddenPath(entry.path) || (base && tag.empty())) return;
    entry.name = cleanName(localizedTag(tag));
    if (entry.name.empty() && simplifiedChinese_ && base) {
        const auto key = canonical(tag);
        if (key == "taggdx3weaponmelee2hb319") entry.name = "混沌巨人的双手斧";
        if (key == "taggdx3weaponmelee2hb320") entry.name = "拉那卡茶的双手剑";
        if (key == "taggdx3weaponswordb304" || key == "taggdx3weaponswordb305")
            entry.name = "战骨骷髅的单手剑";
    }
    // 过滤开发商预留的空白模板底材（如 BASE BLANK LEGENDARY AXE、无任何语言译文的占位 tag）。
    if (base && entry.name.empty()) {
        const auto fileDesc = canonical(f.str("FileDescription"));
        const bool deadTag = translate(tags_, tag) == tag && starts(canonical(tag), "tag") && tag.find(' ') == tag.npos;
        if (has(fileDesc, "base blank") || (simplifiedChinese_ && deadTag)) return;
    }
    if (entry.name.empty() && !simplifiedChinese_) {
        entry.name = cleanName(f.str("FileDescription"));
        if (entry.name.empty()) entry.name = text::baseName(entry.path);
    }
    entry.family = (tag.empty() ? entry.path : canonical(tag)) + "|" + entry.slot + "|" +
                   std::to_string(static_cast<int>(entry.kind)) + "|" + std::to_string(entry.grade);
    if (base) {
        for (const char* key : {"bonusTableName", "ascendantTableName", "ascendantOverride", "ascendantName"}) {
            const auto ref = canonical(f.str(key));
            if (!recordPath(ref)) continue;
            const auto slot = key == std::string_view("bonusTableName") ? Slot::Relic : Slot::Ascended;
            out_.pools.push_back({entry.path, ref, entry.path, slot, {0, 0, 1}});
            if (affixKind(ref) != Kind::Base && !has(ref, "table"))
                out_.members.push_back({ref, ref, {0, 0, 1}});
        }
    }
    out_.entries.push_back(std::move(entry));
}

void Builder::addMembers(const std::string& path, const Fields& f) {
    for (const auto& [key, values] : f.strings) {
        if (!starts(key, "randomizerName")) continue;
        const auto suffix = key.substr(14);
        for (size_t i = 0; i < values.size(); ++i) {
            const auto name = canonical(values[i]);
            auto limits = band(f, "randomizer", suffix, i);
            if (recordPath(name) && limits.weight > 0) out_.members.push_back({path, name, limits});
        }
    }
}

void Builder::addPools(const std::string& path, const Fields& f) {
    const bool combo = populatedCombo(f);
    const auto any = [&](auto a, auto b, auto c, auto d) {
        return !combo || f.num(a) > 0 || f.num(b) > 0 || f.num(c) > 0 || f.num(d) > 0;
    };
    struct Column { const char* field; Slot slot; bool enabled; };
    const Column columns[] = {
        {"prefixTable", Slot::Prefix, any("prefixOnly", "bothPrefixSuffix", "normalPrefixRareSuffix", "")},
        {"rarePrefixTable", Slot::RarePrefix, any("rarePrefixOnly", "rareBothPrefixSuffix", "rarePrefixNormalSuffix", "")},
        {"suffixTable", Slot::Suffix, any("suffixOnly", "bothPrefixSuffix", "rarePrefixNormalSuffix", "")},
        {"rareSuffixTable", Slot::RareSuffix, any("rareSuffixOnly", "rareBothPrefixSuffix", "normalPrefixRareSuffix", "")},
    };
    std::vector<Pool> pools;
    for (const auto& [key, values] : f.strings) {
        for (const auto& column : columns) {
            const auto stem = std::string(column.field) + "Name";
            if (!column.enabled || !starts(key, stem)) continue;
            for (size_t i = 0; i < values.size(); ++i) {
                auto limits = band(f, column.field, key.substr(stem.size()), i);
                const auto name = canonical(values[i]);
                if (limits.weight > 0 && recordPath(name))
                    pools.push_back({{}, name, path, column.slot, limits});
            }
        }
    }
    if (pools.empty()) return;
    for (const auto& [key, values] : f.strings) {
        if (!starts(key, "lootName")) continue;
        for (size_t i = 0; i < values.size(); ++i) {
            if (f.num("lootWeight" + key.substr(8), 1, i) <= 0 || !recordPath(canonical(values[i]))) continue;
            for (auto pool : pools) {
                pool.base = canonical(values[i]);
                out_.pools.push_back(std::move(pool));
            }
        }
    }
}

void Builder::addReferences(const std::string& path, std::string_view cls, const Fields& f) {
    // 不可掉落装备的怪物（召唤物、剧情演示怪等）不作为装备来源。
    if (cls == "Monster" && f.num("dropItems", 1) <= 0) return;

    const auto label = sourceLabel(cls, path);
    const bool isTable = tableClass(path, cls);
    const bool isMonster = cls == "Monster";
    const auto pushRef = [&](std::string_view raw) {
        const auto target = canonical(raw);
        if (recordPath(target) && !sandboxOrTestPath(target))
            out_.sources.push_back({target, path, label, isMonster, isTable});
    };

    if (isFactionMarket(path, cls)) {
        static constexpr std::pair<const char*, const char*> tiers[] = {
            {"friendlyNormalTable", "友善"},
            {"respectedNormalTable", "尊敬"},
            {"honoredNormalTable", "崇敬"},
            {"reveredNormalTable", "崇拜"},
        };
        for (const auto& [field, tierName] : tiers) {
            const auto it = f.strings.find(field);
            if (it == f.strings.end()) continue;
            for (const auto& val : it->second) {
                const auto target = canonical(val);
                if (!recordPath(target) || sandboxOrTestPath(target)) continue;
                factionTier_.emplace(target, tierName);
                out_.sources.push_back({target, path, "派系", false, true});
            }
        }
        return;
    }

    for (const auto& [key, values] : f.strings) {
        if (cls == "ItemArtifactFormula" && key != "artifactName" && key != "forcedRandomArtifactName") continue;
        if (cls == "AscendantAltarFormula" && key != "masterTableOverrideList") continue;
        if (cls == "NpcMerchant" && key != "marketFileName") continue;
        if (isChestContainer(path, cls) && key != "lootTable") continue;
        if (cls == "LevelTable" && key != "records") continue;
        if (isFactionTier(path, cls) && key != "marketStaticItems" && !(starts(key, "market") && has(key, "Table"))) continue;
        if (isMerchantTable(path, cls) && !isFactionTier(path, cls) &&
            key != "marketStaticItems" && !(starts(key, "market") && has(key, "Table"))) continue;
        if (starts(cls, "Loot") && !starts(key, "lootName")) continue;
        if (isChestLootTable(path, cls) && !(starts(key, "loot") && has(key, "Name"))) continue;
        if (cls == "Monster" && !starts(key, "loot")) continue;

        for (size_t i = 0; i < values.size(); ++i) {
            if (starts(key, "lootName") && f.num("lootWeight" + key.substr(8), 1, i) <= 0) continue;
            if (isChestLootTable(path, cls)) {
                const auto pos = key.find("Name");
                if (pos != key.npos) {
                    const auto wKey = key.substr(0, pos) + "Weight" + key.substr(pos + 4);
                    if (f.num(wKey, 1, i) <= 0) continue;
                }
            }
            pushRef(values[i]);
        }
    }
}

void Builder::addScopes(const std::string& path, std::string_view cls, const Fields& f) {
    const bool crafter = cls == "NpcCrafter";
    if (crafter ? has(path, "/sandbox/") || has(path, "/test/") : hiddenPath(path)) return;
    if (cls == "NpcCrafter" || cls == "ItemRelic") {
        auto ref = canonical(f.str(crafter ? "enhancementTable" : "bonusTableName"));
        if (recordPath(ref))
            out_.scopes.push_back({std::move(ref), path, crafter ? "" : "镶嵌物", crafter ? "铁匠" : "镶嵌物"});
        return;
    }
    struct Group {
        std::string_view key;
        std::initializer_list<const char*> types;
    };
    const Group groups[] = {
        {"accessory", {"ArmorJewelry_Ring", "ArmorJewelry_Medal", "ArmorJewelry_Amulet"}},
        {"armor", {"ArmorProtective_Head", "ArmorProtective_Hands", "ArmorProtective_Feet",
                   "ArmorProtective_Legs", "ArmorProtective_Chest", "ArmorProtective_Waist", "ArmorProtective_Shoulders"}},
        {"offhand", {"WeaponArmor_Offhand"}},
        {"oneHandMelee", {"WeaponMelee_Dagger", "WeaponMelee_Mace", "WeaponMelee_Axe",
                        "WeaponMelee_Scepter", "WeaponMelee_Sword"}},
        {"oneHandRanged", {"WeaponHunting_Ranged1h"}},
        {"twoHandMelee", {"WeaponMelee_Sword2h", "WeaponMelee_Mace2h", "WeaponMelee_Axe2h", "WeaponMelee_Spear2h"}},
        {"twoHandRanged", {"WeaponHunting_Ranged2h"}},
        {"shield", {"WeaponArmor_Shield"}},
    };
    for (const auto& [key, refs] : f.strings) {
        for (const auto& group : groups) {
            const auto rest = std::string_view(key).substr(std::min(key.size(), group.key.size()));
            if (!starts(key, group.key) || !starts(rest, "Tables")) continue;
            const auto weight = rest == "TablesMastery" ? f.num("masteryWeight") : f.num("affixWeight");
            if (weight <= 0) continue;
            for (const auto& raw : refs) {
                const auto ref = canonical(raw);
                if (!recordPath(ref)) continue;
                for (const auto* type : group.types)
                    out_.scopes.push_back({ref, path, std::string(query::typeLabelOf({}, type)), "飞升配方"});
            }
        }
    }
}

Catalog Builder::finish() {
    // 1) 为飞升祭坛定向配方合成正式中文名（如 "闪电属性装备掉落几率提升 · 献祭虚灵的信件"）。
    for (const auto& [altar, info] : altarInfo_) {
        std::string name = info.first;
        const auto mat = materialNames_.find(info.second);
        if (mat != materialNames_.end() && !mat->second.empty()) {
            if (!name.empty()) name += " · 献祭" + mat->second;
            else name = "飞升祭坛 · 献祭" + mat->second;
        }
        if (!name.empty()) out_.sourceNames[altar] = std::move(name);
    }

    const auto rawSources = std::move(out_.sources);
    std::unordered_map<std::string, Entry*> entries;
    std::unordered_map<std::string, std::vector<const Source*>> refs;
    std::unordered_map<std::string, std::vector<std::string_view>> children;
    for (const auto& source : rawSources) {
        refs[source.target].push_back(&source);
        children[source.record].push_back(source.target);
    }
    for (auto& [_, incoming] : refs)
        std::sort(incoming.begin(), incoming.end(), [](auto a, auto b) {
            return std::tie(a->label, a->record) < std::tie(b->label, b->record);
        });

    // 2) 统计每个中间表可达的不同底材族数量（最多追踪到 5，>=5 视为中大型共享池）。
    //    这样像亚历山大（皮护腿 + 马裤，2 个底材族）等复仇/Boss 双装表可继续向上溯源，
    //    同时避免把全服通用大池挂到普通小怪身上。
    constexpr size_t kNarrowFamilyLimit = 4;
    struct TableScope {
        std::vector<std::string_view> families;
        bool wide = false;
    };
    std::unordered_map<std::string, TableScope> tableScopes;
    std::vector<std::string> scopeQueue;
    std::unordered_set<std::string> inScopeQueue;
    const auto enqueueScope = [&](const std::string& rec) {
        if (inScopeQueue.insert(rec).second) scopeQueue.push_back(rec);
    };
    for (auto& entry : out_.entries) {
        entries.emplace(entry.path, &entry);
        if (entry.kind == Kind::Base) {
            tableScopes[entry.path].families.push_back(entry.family);
            enqueueScope(entry.path);
        }
    }
    for (size_t i = 0; i < scopeQueue.size(); ++i) {
        const auto at = scopeQueue[i];
        inScopeQueue.erase(at);
        const auto next = refs.find(at);
        if (next == refs.end()) continue;
        const auto cur = tableScopes[at];
        for (const auto* source : next->second) {
            if (!source->table) continue;
            auto& dst = tableScopes[source->record];
            if (dst.wide) continue;
            bool changed = false;
            if (cur.wide) {
                dst.wide = true;
                dst.families.clear();
                changed = true;
            } else {
                for (auto fam : cur.families) {
                    if (std::find(dst.families.begin(), dst.families.end(), fam) != dst.families.end()) continue;
                    if (dst.families.size() >= kNarrowFamilyLimit) {
                        dst.wide = true;
                        dst.families.clear();
                        changed = true;
                        break;
                    }
                    dst.families.push_back(fam);
                    changed = true;
                }
            }
            if (changed) enqueueScope(source->record);
        }
    }
    const auto isNarrowTable = [&](const std::string& rec) {
        const auto it = tableScopes.find(rec);
        return it != tableScopes.end() && !it->second.wide && !it->second.families.empty();
    };

    // 3) 预计算每张中间表能通向哪些高阶玩法渠道（飞升祭坛 / 碎境 / 试炼场 / 世界掉落）。
    enum HighChannel : unsigned {
        ChWorld = 1,
        ChSR = 2,
        ChSRNemesis = 4,
        ChCrucible = 8,
        ChCrucibleNemesis = 16,
    };
    std::unordered_map<std::string, unsigned> tableChannels;
    std::unordered_map<std::string, std::vector<std::string>> tableAltars;
    const auto propagateChannel = [&](const std::string& start, unsigned bit) {
        tableChannels[start] |= bit;
        std::vector<std::string> q{start};
        std::unordered_set<std::string> vis{start};
        for (size_t i = 0; i < q.size(); ++i) {
            const auto ch = children.find(q[i]);
            if (ch == children.end()) continue;
            for (const auto childView : ch->second) {
                const std::string child(childView);
                if (entries.count(child)) continue;
                if ((tableChannels[child] & bit) == bit) continue;
                tableChannels[child] |= bit;
                if (vis.insert(child).second) q.push_back(child);
            }
        }
    };
    for (const auto& [altar, _] : altarInfo_) {
        std::vector<std::string> q{altar};
        std::unordered_set<std::string> vis{altar};
        for (size_t i = 0; i < q.size(); ++i) {
            const auto ch = children.find(q[i]);
            if (ch == children.end()) continue;
            for (const auto childView : ch->second) {
                const std::string child(childView);
                if (entries.count(child)) continue;
                auto& list = tableAltars[child];
                if (std::find(list.begin(), list.end(), altar) == list.end()) list.push_back(altar);
                if (vis.insert(child).second) q.push_back(child);
            }
        }
    }
    std::unordered_set<std::string> rootSeeds;
    for (const auto& s : rawSources) {
        if (s.table) {
            if (has(s.record, "mt_monsterinfrequents_nemesis")) {
                if (has(s.record, "/endlessdungeon/")) propagateChannel(s.record, ChSRNemesis);
                else propagateChannel(s.record, ChCrucibleNemesis);
            }
            continue;
        }
        if (!rootSeeds.insert(s.record).second) continue;
        if (s.label == "碎境" || has(s.record, "/endlessdungeon/lootchests/")) {
            propagateChannel(s.record, ChSR);
        } else if (s.label == "试炼场" || has(s.record, "survivalchest")) {
            propagateChannel(s.record, ChCrucible);
        } else if (s.label == "怪物" || s.label == "容器") {
            // 仅把挂载到常规大池（非专属表）的世界怪物/宝箱归入世界随机掉落。
            const auto ch = children.find(s.record);
            if (ch != children.end()) {
                for (const auto childView : ch->second) {
                    const std::string child(childView);
                    if (!entries.count(child) && !isNarrowTable(child)) {
                        tableChannels[child] |= ChWorld;
                        propagateChannel(child, ChWorld);
                    }
                }
            }
        }
    }

    // 虚拟聚合来源记录，统一登记清晰中文名。
    constexpr const char* kRecWorld = "virtual:source/world_drop";
    constexpr const char* kRecSR = "virtual:source/shattered_realm";
    constexpr const char* kRecSRNemesis = "virtual:source/shattered_realm_nemesis";
    constexpr const char* kRecCrucible = "virtual:source/crucible";
    constexpr const char* kRecCrucibleNemesis = "virtual:source/crucible_nemesis";
    out_.sourceNames.emplace(kRecWorld, "全地图随机掉落");
    out_.sourceNames.emplace(kRecSR, "碎境奖励宝箱");
    out_.sourceNames.emplace(kRecSRNemesis, "碎境复仇战利品宝箱");
    out_.sourceNames.emplace(kRecCrucible, "试炼场奖励宝箱");
    out_.sourceNames.emplace(kRecCrucibleNemesis, "试炼场复仇战利品宝箱");

    const auto sourceDisplayName = [&](const std::string& record, const std::string& label, const Entry& item) {
        const auto found = out_.sourceNames.find(record);
        if (found != out_.sourceNames.end() && !found->second.empty()) return found->second;
        if (label == "锻造配方") return item.name.empty() ? std::string("装备锻造配方") : item.name + "配方";
        return label;
    };

    // 4) 为每件底材按图谱精确收集去重后的语义来源，同时精准恢复复仇/Boss MI 标记。
    std::vector<Source> sources;
    std::unordered_map<std::string, std::string> narrowTableOwner;
    for (auto& entry : out_.entries) {
        if (entry.kind != Kind::Base) continue;
        const auto immediate = refs.find(entry.path);
        if (immediate == refs.end()) {
            entry.flags |= Flag::Unreferenced;
            continue;
        }
        struct Node {
            std::string path;
            bool narrowPath = true;
            std::string factionTier;
        };
        std::vector<Node> queue{{entry.path, true, {}}};
        std::unordered_set<std::string> visited{entry.path};
        std::unordered_set<std::string> seenDisplay;
        std::unordered_map<std::string, unsigned> labelCounts;
        std::vector<Source> itemSources;
        std::vector<const Source*> fallbackTables;
        unsigned highFlags = 0;
        std::vector<std::string> altarHits;

        const auto addUniqueSource = [&](std::string record, std::string label, bool monster, const std::string& forcedName = {}) {
            if (!forcedName.empty()) out_.sourceNames[record] = forcedName;
            const auto name = forcedName.empty() ? sourceDisplayName(record, label, entry) : forcedName;
            const auto dedupKey = label + "|" + name;
            if (!seenDisplay.insert(dedupKey).second) return;
            if (labelCounts[label]++ >= 16) return;
            itemSources.push_back({entry.path, std::move(record), std::move(label), monster, false});
        };

        for (size_t n = 0; n < queue.size() && n < 160; ++n) {
            const auto cur = queue[n];
            const auto next = refs.find(cur.path);
            if (next == refs.end()) continue;
            for (const auto* source : next->second) {
                if (n == 0 && source->table) fallbackTables.push_back(source);

                // 终端节点（非中间表）
                if (!source->table) {
                    if (source->label == "碎境" || has(source->record, "/endlessdungeon/lootchests/")) {
                        highFlags |= ChSR;
                        continue;
                    }
                    if (source->label == "试炼场" || has(source->record, "survivalchest")) {
                        highFlags |= ChCrucible;
                        continue;
                    }
                    if (source->label == "飞升祭坛") {
                        if (std::find(altarHits.begin(), altarHits.end(), source->record) == altarHits.end())
                            altarHits.push_back(source->record);
                        continue;
                    }
                    if (source->label == "派系" || !cur.factionTier.empty()) {
                        auto baseName = sourceDisplayName(source->record, "派系", entry);
                        if (!cur.factionTier.empty()) {
                            auto compositeRec = source->record + "#" + cur.factionTier;
                            addUniqueSource(std::move(compositeRec), "派系", false, baseName + " · " + cur.factionTier);
                        } else {
                            addUniqueSource(source->record, "派系", false, baseName);
                        }
                        continue;
                    }
                    if (source->label == "商人" || source->label == "锻造配方" || source->label == "铁匠" ||
                        source->label == "任务") {
                        addUniqueSource(source->record, source->label, false);
                        continue;
                    }
                    // 怪物和宝箱仅当经由专属/小型路径（或直接引用）时计为专属来源，避免大池乱挂小怪。
                    if (cur.narrowPath) {
                        addUniqueSource(source->record, source->label, source->monster);
                        if (source->monster && entry.grade == 2) entry.flags |= Flag::Monster;
                        if (n > 0 && isNarrowTable(cur.path)) {
                            const auto ownerName = sourceDisplayName(source->record, source->label, entry);
                            narrowTableOwner.try_emplace(cur.path, ownerName);
                        }
                    } else if (source->monster || source->label == "容器") {
                        highFlags |= ChWorld;
                    }
                    continue;
                }

                // 中间表节点：区分专属小型表、商人/蓝图桥接表、大型共享池。
                std::string nextTier = cur.factionTier;
                if (const auto tIt = factionTier_.find(source->record); tIt != factionTier_.end())
                    nextTier = tIt->second;

                const bool narrow = isNarrowTable(source->record);
                const bool merchantBridge = isMerchantTable(source->record, "");
                const bool craftBridge = has(source->record, "_craft_") || has(source->record, "craft_");
                if (narrow || merchantBridge || craftBridge) {
                    const auto visitKey = source->record + "|" + nextTier;
                    if (visited.insert(visitKey).second)
                        queue.push_back({source->record, cur.narrowPath && narrow, nextTier});
                    continue;
                }

                // 大型共享池：不再展开到成百上千只普通怪物，直接汇总其高阶玩法来源，
                // 但若它直接被某商人/配方引用则顺手检查一层直接商人/配方。
                if (const auto chIt = tableChannels.find(source->record); chIt != tableChannels.end())
                    highFlags |= chIt->second;
                if (const auto alIt = tableAltars.find(source->record); alIt != tableAltars.end()) {
                    for (const auto& a : alIt->second)
                        if (std::find(altarHits.begin(), altarHits.end(), a) == altarHits.end())
                            altarHits.push_back(a);
                }
                if (const auto up = refs.find(source->record); up != refs.end()) {
                    for (const auto* parent : up->second) {
                        if (parent->label == "锻造配方" || parent->label == "商人" || parent->label == "派系") {
                            if (parent->table) {
                                const auto visitKey = parent->record + "|" + nextTier;
                                if (visited.insert(visitKey).second) queue.push_back({parent->record, false, nextTier});
                            } else {
                                addUniqueSource(parent->record, parent->label, false);
                            }
                        }
                    }
                }
            }
        }

        if (highFlags & ChWorld) addUniqueSource(kRecWorld, "世界掉落", false);
        if (highFlags & ChSRNemesis) addUniqueSource(kRecSRNemesis, "碎境", false);
        else if (highFlags & ChSR) addUniqueSource(kRecSR, "碎境", false);
        if (highFlags & ChCrucibleNemesis) addUniqueSource(kRecCrucibleNemesis, "试炼场", false);
        else if (highFlags & ChCrucible) addUniqueSource(kRecCrucible, "试炼场", false);
        for (const auto& altar : altarHits) addUniqueSource(altar, "飞升祭坛", false);

        // 仅当完全没有溯源到任何终端或高阶玩法来源时，保留直接掉落表记录作为兜底。
        if (itemSources.empty()) {
            for (const auto* tbl : fallbackTables)
                addUniqueSource(tbl->record, tbl->label, false);
        }
        sources.insert(sources.end(), std::make_move_iterator(itemSources.begin()),
                       std::make_move_iterator(itemSources.end()));
    }
    out_.sources = std::move(sources);

    // 5) 充分利用 LootItemTable + LevelTable 生成面向玩家的掉落机制摘要 (dropInfo)。
    std::unordered_map<std::string, std::vector<std::pair<std::string, int>>> tdynToLevels;
    for (const auto& [ltPath, list] : levelTables_) {
        for (size_t i = 0; i < list.size(); ++i)
            tdynToLevels[list[i].record].emplace_back(ltPath, list[i].minLevel);
    }
    const auto formatPct = [](double ratio) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.3g%%", ratio * 100.0);
        return std::string(buf);
    };
    for (auto& entry : out_.entries) {
        if (entry.kind != Kind::Base) continue;
        const auto immediate = refs.find(entry.path);
        if (immediate == refs.end()) continue;
        std::vector<std::string> narrowTables, otherTables;
        for (const auto* src : immediate->second) {
            if (!dropTables_.count(src->record)) continue;
            if (isNarrowTable(src->record)) narrowTables.push_back(src->record);
            else if (!has(src->record, "/damagetables/")) otherTables.push_back(src->record);
        }
        const auto& chosen = !narrowTables.empty() ? narrowTables : otherTables;
        if (chosen.empty()) continue;

        std::vector<std::string> parts;
        // 5a) 词缀保底与双稀有概率（取最具代表性的第一张表）
        const auto& meta = dropTables_.at(chosen.front());
        const double totalCombo = meta.noAffix + meta.magicOnly + meta.oneRare + meta.bothRare;
        if (totalCombo > 0) {
            if (meta.noAffix >= totalCombo - 1e-6) {
                parts.push_back("固定底材（无随机词缀）");
            } else if (meta.noAffix <= 1e-6 && meta.magicOnly <= 1e-6 && (meta.oneRare + meta.bothRare) > 0) {
                if (meta.bothRare > 0)
                    parts.push_back("必出稀有词缀（双稀有 " + formatPct(meta.bothRare / totalCombo) + "）");
                else
                    parts.push_back("必出稀有词缀");
            } else if (meta.bothRare > 0) {
                parts.push_back("可出稀有词缀（单稀 " + formatPct(meta.oneRare / totalCombo) +
                                " · 双稀 " + formatPct(meta.bothRare / totalCombo) + "）");
            }
        }
        // 5b) 专属表同池权重占比（2~4 family 专属池）
        if (!narrowTables.empty()) {
            double totalW = 0, selfW = 0;
            std::vector<std::string> peers;
            for (const auto& [itemPath, w] : meta.items) {
                const auto it = entries.find(itemPath);
                if (it == entries.end()) continue;
                totalW += w;
                if (it->second->family == entry.family) {
                    selfW += w;
                } else if (!it->second->name.empty() &&
                           std::find(peers.begin(), peers.end(), it->second->name) == peers.end()) {
                    peers.push_back(it->second->name);
                }
            }
            if (totalW > 0 && selfW > 0 && selfW < totalW - 1e-6 && !peers.empty()) {
                std::string share = "专属同池占比 " + formatPct(selfW / totalW) + "（与" + peers.front();
                if (peers.size() > 1) share += "等" + std::to_string(peers.size()) + "件";
                share += "共享）";
                parts.push_back(std::move(share));
            }
            // 5c) LevelTable 掉落怪物等级段（从专属 LevelTable 汇总）
            int minStart = 9999, exclusiveStart = 0;
            for (const auto& tbl : narrowTables) {
                const auto ltIt = tdynToLevels.find(tbl);
                if (ltIt == tdynToLevels.end()) continue;
                const auto& dm = dropTables_.at(tbl);
                bool onlyThisTier = true;
                for (const auto& [p, _] : dm.items) {
                    const auto eit = entries.find(p);
                    if (eit != entries.end() && eit->second->family == entry.family && eit->second->level != entry.level) {
                        onlyThisTier = false;
                        break;
                    }
                }
                for (const auto& [ltPath, lv] : ltIt->second) {
                    if (!isNarrowTable(ltPath) || lv <= 0) continue;
                    minStart = std::min(minStart, lv);
                    if (onlyThisTier && lv > 1)
                        exclusiveStart = exclusiveStart ? std::min(exclusiveStart, lv) : lv;
                }
            }
            if (exclusiveStart > 1) {
                parts.push_back("怪物 Lv" + std::to_string(exclusiveStart) + "+ 独占该档池");
            } else if (minStart > 1 && minStart < 9999) {
                parts.push_back("怪物 Lv" + std::to_string(minStart) + "+ 掉落池");
            }
        }
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i) entry.dropInfo += " · ";
            entry.dropInfo += parts[i];
        }
    }

    // 6) 统一展开底材/词缀与套装的技能、修正、宠物加成与种族克制属性。
    for (auto& entry : out_.entries) {
        expandProperties(entry.properties, entry.itemLevel, entry.skillLevel);
        const auto set = setNames_.find(entry.set);
        if (set != setNames_.end() && !set->second.empty())
            entry.properties.push_back({"itemSetName", "套装", set->second, {}, false});
        if (entry.name.empty()) {
            if (entry.kind == Kind::Base) {
                entry.name = "未命名底材 · " + entry.slot;
            } else {
                entry.name = kindLabel(entry.kind, entry.grade);
                const auto named = std::find_if(entry.properties.begin(), entry.properties.end(), [](const auto& p) {
                    return (starts(p.key, "augmentSkillName") || starts(p.key, "modifiedSkillName") ||
                            starts(p.key, "augmentMasteryName") || starts(p.key, "itemSkillName")) &&
                           !p.value.empty() && p.value != "未命名技能";
                });
                if (named != entry.properties.end()) {
                    entry.name += " · " + named->value;
                } else {
                    const auto stat = std::find_if(entry.properties.begin(), entry.properties.end(), [](const auto& p) {
                        return p.numeric && !starts(p.label, "未识别") && !starts(p.key, "skillMaxLevel");
                    });
                    if (stat != entry.properties.end()) {
                        entry.name += " · " + stat->label;
                    } else {
                        const auto other = std::find_if(entry.properties.begin(), entry.properties.end(), [](const auto& p) {
                            return !p.label.empty() && !starts(p.label, "未识别");
                        });
                        if (other != entry.properties.end()) entry.name += " · " + other->label;
                    }
                }
            }
        }
    }
    for (auto& [_, set] : out_.sets) expandProperties(set, 0, 1);

    out_.pools.erase(std::remove_if(out_.pools.begin(), out_.pools.end(),
                     [&](const auto& pool) { return !entries.count(pool.base); }), out_.pools.end());
    out_.members.erase(std::remove_if(out_.members.begin(), out_.members.end(),
                       [&](const auto& member) { return !entries.count(member.affix); }), out_.members.end());

    // 7) 丰富 pool.source 与 pool.table（词缀池）的语义中文名，尽量消除 "装备掉落表" / "词缀随机表" 兜底。
    //    将专属终端归属名沿专属子表（mt -> lt -> tdyn）向下传播，使掉落池 tooltip 显示具体怪物/宝箱归属。
    std::vector<std::string> ownerQueue;
    for (const auto& [tbl, _] : narrowTableOwner) ownerQueue.push_back(tbl);
    for (size_t i = 0; i < ownerQueue.size(); ++i) {
        const auto cur = ownerQueue[i];
        const auto owner = narrowTableOwner.at(cur);
        const auto ch = children.find(cur);
        if (ch == children.end()) continue;
        for (const auto childView : ch->second) {
            const std::string child(childView);
            if (!isNarrowTable(child)) continue;
            if (narrowTableOwner.try_emplace(child, owner).second) ownerQueue.push_back(child);
        }
    }
    for (const auto& scope : out_.scopes) {
        const auto sName = out_.sourceNames.find(scope.source);
        if (sName == out_.sourceNames.end() || sName->second.empty()) continue;
        if (scope.label == "铁匠")
            out_.sourceNames[scope.table] = sName->second + "奖励池";
        else if (scope.label == "镶嵌物")
            out_.sourceNames[scope.table] = sName->second + "完成奖励池";
    }
    for (const auto& [tbl, owner] : narrowTableOwner) {
        if (!owner.empty()) out_.sourceNames[tbl] = owner + "掉落池";
    }
    for (const auto& source : out_.sources) {
        if (out_.sourceNames.count(source.record)) continue;
        if (source.label == "锻造配方") {
            const auto item = entries.find(source.target);
            out_.sourceNames.emplace(source.record, item == entries.end() ? "装备锻造配方" : item->second->name + "配方");
        } else {
            out_.sourceNames.emplace(source.record, source.label);
        }
    }
    for (const auto& pool : out_.pools) {
        if (const auto item = entries.find(pool.source); item != entries.end()) {
            out_.sourceNames[pool.source] = item->second->name;
        } else if (auto it = out_.sourceNames.find(pool.source);
                   it == out_.sourceNames.end() || it->second == "装备掉落表" || it->second == "碎境装备掉落表") {
            const unsigned ch = tableChannels.count(pool.source) ? tableChannels[pool.source] : 0;
            if (ch & ChSRNemesis) out_.sourceNames[pool.source] = "碎境复仇掉落池";
            else if (ch & ChSR) out_.sourceNames[pool.source] = "碎境装备掉落池";
            else if (ch & ChCrucible) out_.sourceNames[pool.source] = "试炼场装备掉落池";
            else if (tableAltars.count(pool.source)) out_.sourceNames[pool.source] = "飞升祭坛定向掉落池";
            else if (ch & ChWorld) out_.sourceNames[pool.source] = "全地图随机掉落池";
            else out_.sourceNames.try_emplace(pool.source, "装备掉落表");
        }
        auto poolName = affixPoolName(pool.table);
        out_.sourceNames.try_emplace(pool.table, poolName.empty() ? "词缀随机表" : std::move(poolName));
    }

    std::unordered_map<std::string_view, int> tierLevels;
    for (const auto& member : out_.members) {
        if (member.band.low <= 0) continue;
        auto [it, inserted] = tierLevels.emplace(member.affix, member.band.low);
        if (!inserted) it->second = std::min(it->second, member.band.low);
    }
    for (const auto& [path, level] : tierLevels) {
        auto& item = *entries.at(std::string(path));
        if (!item.level) item.level = level;
    }
    return std::move(out_);
}

}  // namespace gdia::codex
