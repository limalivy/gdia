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
constexpr uint32_t kNormalClass = 3;
constexpr uint32_t kLegendaryClass = 7;
bool isNameClass(uint32_t cls);

// 名称行的 textClass；没有就按普通（3，GD 1.3.1.2）
uint32_t rarityOf(const ItemRecord& r);

struct Color {
    float r, g, b;
    float a = 1.0f;
};

struct GameTextSpan {
    std::string_view text;
    const Color* color;   // 空指针使用整行样式的默认颜色
    explicit operator bool() const { return !text.empty(); }
};

// 逐段读取游戏富文本，输出可见字符、换行和内嵌颜色。
class GameText {
public:
    explicit GameText(std::string_view raw) : remaining_(raw) {}
    GameTextSpan next();

private:
    std::string_view remaining_;
    const Color* color_ = nullptr;
};

// 转成游戏中可见的纯文本，并去掉首尾空白。
std::string stripColorCodes(const std::string& s);

// 大小写不敏感的 contains（空串恒真）
bool containsCI(std::string_view hay, std::string_view needle);

}  // namespace text
}  // namespace gdia
