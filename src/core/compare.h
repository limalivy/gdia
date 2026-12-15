#pragma once
// 同款装备的属性对比，按显示文本对齐各列。
//
//   1. 保留卡片上除名称外的非空行（剥颜色码、压空白），保持原顺序。
//   2. 行的身份 = 把数值抹掉后的文字骨架（lineKey）。用序列对齐（Needleman–Wunsch 式）
//      把各件对齐到参考件（行数最多那件），允许跳行插空槽 —— 某件多一条属性时只占一个新槽，
//      不会把它后面每一行都串位。
//   3. 标记完全相同的行，供界面切换差异视图。
//   4. 差异行里，每件取该属性的"强度值"（范围取均值、词缀括号取实际 roll 值、单值取本身），
//      按显式语义方向判定最优（默认越高越优，冷却/恢复时间/明确减益类越低越优，严格单调）。
//   5. 只有一件拥有的属性 → 灰显 + "仅 #N"，不参与最优判定。
//
#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

#include "core/item.h"

namespace gdia {
namespace compare {

struct Row {
    std::string label;                // 左侧属性名（剥掉数值的骨架；取不到时用首格文本）
    std::vector<std::string> cells;   // 每件在该行上的文本，缺行 = 空串
    bool consistent = false;          // 每件都有且文字全同
    bool isHeader = false;            // 分段标题行（如技能名/镶嵌物/附魔/宠物加成，用于差异视图上下文保留）
    int onlyIdx = -1;                 // 只有一件拥有该属性 → 该件下标，否则 -1
    std::vector<uint8_t> best;        // 每件是否该行最优（1/0），长度 = 件数
};

struct Summary {
    size_t differences = 0;
    size_t exclusive = 0;
    size_t ranked = 0;
    int candidate = -1;              // 最优项次数唯一领先的原列下标
};

// 行签名：去掉中括号范围、数值抹成 #、% 变 @、清掉标点。
// （与 IAGrim 的 lineKey 同规则；不能直接用 query::lineKey，那个保留标点。）
std::string alignKey(const std::string& text);

// 一行属性的"强度代表值"：词缀 [lo-hi] 取括号外实际值；前置 a-b 范围取均值；单值取本身。
// 返回 false = 取不到（纯文字 / 需求 / 要求 / 耗能 / 保留能量），该格不参与最优比较。
bool rankValue(const std::string& text, double& out);

// 构建对比表。items 顺序即列顺序（#1..#N）。少于 2 件时返回空表。
std::vector<Row> buildRows(const std::vector<const ItemRecord*>& items);

Summary summarize(const std::vector<Row>& rows);

// 按某一行的属性值给各列排序：返回**列顺序**（元素 = 原列下标）。
// 按行下标排序，避免重名属性行选错；取不到数值的列一律沉底。
std::vector<int> sortColumns(const std::vector<Row>& rows, size_t rowIndex, bool desc);

}  // namespace compare
}  // namespace gdia
