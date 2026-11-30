#pragma once
// 搜索/筛选用的纯查询函数（不读全局状态、不碰 UI）。
#include <string>
#include <string_view>

#include "core/item.h"

namespace gdia {
namespace query {

// 优先使用数据库的 Class 字段。缺少可识别的类时从记录所在的目录判断。
std::string_view typeLabelOf(const ItemRecord& it, std::string_view recordClass);

inline std::string_view typeLabelOf(const ItemRecord& it) { return typeLabelOf(it, {}); }

// 从一行属性文本里取出“当前数值/数值区间”。
//   "69-113 物理伤害"          → [69, 113]
//   "+134% 流血伤害 [131-151]" → [134, 134]（中括号是浮动范围提示，不算当前值）
//   "-20% 火焰抗性"            → [-20, -20]
//   "每秒攻击 1.93 次"          → [1.93, 1.93]
// 返回 false 表示这一行没有数字（只有文字）。
bool parseLineValue(const std::string& s, double& lo, double& hi);

// 稀有度 → 0..4（普通/魔法/稀有/史诗/传奇）
int rarityIndex(const ItemRecord& it);

}  // namespace query
}  // namespace gdia
