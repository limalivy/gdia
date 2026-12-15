#pragma once

#include <string>
#include <string_view>

#include "core/codex_model.h"

namespace gdia::codex {

// 优先从游戏当前语言包（tags_ui.txt / tags_items.txt 等）按规则与映射提取属性名，
// 缺失时再按语言回退（简体中文回退中文表，其他语言回退英文或驼峰可读名）。
std::string propertyLabel(std::string_view key, const Tags& tags, bool preferChinese = false);
std::string damageTypeLabel(std::string_view type, const Tags& tags, bool preferChinese = false);
std::string artifactClassLabel(std::string_view type, const Tags& tags, bool preferChinese = false);
std::string triggerLabel(std::string_view event, const Tags& tags, bool preferChinese = false);
std::string triggerDescription(const Fields& fields, const Tags& tags, bool preferChinese = false);

// 基于游戏语言包模板格式化复合属性文案与语言相关单位。
std::string formatDamageConversionLabel(std::string_view inType, std::string_view outType, const Tags& tags,
                                        bool preferChinese = false);
std::string formatSetPrefix(size_t pieces, const Tags& tags, bool preferChinese = false);
std::string formatAugmentSkillLabel(std::string_view skillName, const Tags& tags, bool preferChinese = false);
std::string formatAugmentMasteryLabel(std::string_view masteryName, const Tags& tags, bool preferChinese = false);
std::string formatSkillModifierLabel(std::string_view skillName, const Tags& tags, bool preferChinese = false);
std::string formatRacialLabel(std::string_view propKey, std::string_view raceName, const Tags& tags,
                              bool preferChinese = false);
std::string formatChancePrefix(std::string_view chanceText, const Tags& tags, bool preferChinese = false);
std::string formatDurationSuffix(std::string_view durText, const Tags& tags, bool preferChinese = false);
std::string formatLevelValue(int level, const Tags& tags, bool preferChinese = false);
std::string localizedUnit(std::string_view key, const Tags& tags, bool preferChinese = false);
std::string localizedUiTerm(std::string_view tagKey, const Tags& tags, std::string_view fallbackEn,
                            std::string_view fallbackZh, bool preferChinese = false);

// 词缀池名称（供中文图鉴面板来源列展示）。
std::string affixPoolName(std::string_view path);
int skillLevelFromEquation(std::string_view equation, int itemLevel);
bool containsHan(std::string_view text);

}  // namespace gdia::codex
