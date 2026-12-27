#pragma once
// 拼音搜索支持：汉字 → 无声调拼音，供搜索框按「全拼」或「首字母」匹配。
// 纯 core 层（只用字符串与静态表），不依赖平台头。
#include <string_view>

namespace gdia {
namespace py {

bool canMatch(std::string_view token);
bool matches(std::string_view displayName, std::string_view token);

}  // namespace py
}  // namespace gdia
