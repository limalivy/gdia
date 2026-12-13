#pragma once

#include <string>
#include <string_view>

namespace gdia::codex {

struct Fields;

// 未登记的字段由调用方保留诊断信息，不能把内部字段名当作显示文本。
std::string propertyLabel(std::string_view key);
std::string_view damageTypeLabel(std::string_view type);
std::string_view artifactClassLabel(std::string_view type);
std::string_view triggerLabel(std::string_view event);
std::string triggerDescription(const Fields& fields);
std::string affixPoolName(std::string_view path);
int skillLevelFromEquation(std::string_view equation, int itemLevel);
bool containsHan(std::string_view text);

}  // namespace gdia::codex
