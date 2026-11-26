#pragma once
// 装备文本工具：record 路径 → 基础名、显示名、稀有度、GD 颜色码剥离。
// 纯函数，不碰游戏/平台/UI。
#include <cstdint>
#include <string>
#include <string_view>

#include "core/item.h"

namespace gdia {
namespace text {

// ".../a12_sword2h001.dbr" → "a12_sword2h001"；空串 → "(空)"
std::string baseName(const std::string& record);

// 基础物品 + 词缀位置，例如 "a12_sword2h001 +ao011c_acid_09 +a038d_off_dmg"
std::string composeName(const ItemRecord& r);

// 优先取游戏的名称行；旧缓存名称可回退，缺描述时才用记录路径。
std::string displayName(const ItemRecord& r);

// GAME::GameTextClass 里哪些算“名称行”（稀有度也取自它）
bool isNameClass(uint32_t cls);

// 名称行的 textClass；没有就按普通（3，GD 1.3.1.2）
uint32_t rarityOf(const ItemRecord& r);

// 剥掉 GD 内嵌的 ^X 颜色码并去掉首尾空白
std::string stripColorCodes(const std::string& s);

// 大小写不敏感的 contains（空串恒真）
bool containsCI(const std::string& hay, std::string_view needle);

}  // namespace text
}  // namespace gdia
