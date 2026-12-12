#pragma once
// 拼音搜索支持：汉字 → 无声调拼音，供搜索框按「全拼」或「首字母」匹配。
// 纯 core 层（只用字符串与静态表），不依赖平台头。
#include <string>
#include <string_view>

namespace gdia {
namespace py {

// UTF-8 文本 → 全拼串：汉字转拼音，ASCII 字母转小写，其余（数字/标点/空格）丢弃。
//   "克鲁斯的护符" → "kelusidehufu"
std::string full(const std::string& utf8);

// UTF-8 文本 → 首字母串：每个汉字取拼音首字母，ASCII 字母保留小写。
//   "克鲁斯的护符" → "klsdhf"
std::string initials(const std::string& utf8);
bool canMatch(std::string_view token);
bool matches(const std::string& displayName, std::string_view token);

}  // namespace py
}  // namespace gdia
