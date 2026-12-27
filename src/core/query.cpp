#include "core/query.h"

#include <charconv>
#include <cmath>
#include <cstdlib>

#include "core/text.h"

namespace gdia {
namespace query {
namespace {

struct ItemTypeLabel {
    std::string_view recordClass;
    std::string_view folder;
    std::string_view label;
};

// Class 与装备部位的对应关系参考 iagd 的 SlotTranslator。
constexpr ItemTypeLabel kItemTypes[] = {
    {"ArmorProtective_Head", "gearhead", "头盔"},
    {"ArmorProtective_Hands", "gearhands", "手套"},
    {"ArmorProtective_Feet", "gearfeet", "靴子"},
    {"ArmorProtective_Legs", "gearlegs", "腿甲"},
    {"ArmorProtective_Chest", "geartorso", "胸甲"},
    {"ArmorProtective_Waist", "waist", "腰带"},
    {"ArmorProtective_Shoulders", "gearshoulders", "护肩"},
    {"ArmorJewelry_Medal", "medals", "勋章"},
    {"ArmorJewelry_Ring", "rings", "戒指"},
    {"ArmorJewelry_Amulet", "necklaces", "项链"},
    {"WeaponMelee_Dagger", "", "匕首"},
    {"WeaponMelee_Mace", "blunt1h", "单手锤"},
    {"WeaponMelee_Axe", "axe1h", "单手斧"},
    {"WeaponMelee_Scepter", "", "权杖"},
    {"WeaponMelee_Sword", "swords1h", "单手剑"},
    {"WeaponMelee_Sword2h", "", "双手剑"},
    {"WeaponMelee_Mace2h", "", "双手锤"},
    {"WeaponMelee_Axe2h", "", "双手斧"},
    {"WeaponMelee_Spear2h", "", "双手矛"},
    {"WeaponHunting_Ranged1h", "guns1h", "单手远程武器"},
    {"WeaponHunting_Ranged2h", "guns2h", "双手远程武器"},
    {"WeaponArmor_Offhand", "focus", "副手"},
    {"WeaponArmor_Shield", "shields", "盾牌"},
    {"ItemRelic", "components", "镶嵌物"},
    {"ItemArtifact", "", "遗物"},
    {"ItemFactionBooster", "", "卷轴"},
    {"ItemFactionWarrant", "", "通缉令"},
    {"ItemEnchantment", "", "增幅药剂"},
    {"", "caster", "法系武器"},
    {"", "melee2h", "双手近战武器"},
    {"", "chest", "胸甲"},
};

}  // namespace

std::string_view typeLabelOf(const ItemRecord& it, std::string_view recordClass) {
    if (!recordClass.empty()) {
        for (const auto& entry : kItemTypes)
            if (recordClass == entry.recordClass) return entry.label;
    }

    const auto file = it.baseRecord.find_last_of("/\\");
    if (file == std::string::npos || file == 0) return "其他";
    const auto parent = it.baseRecord.find_last_of("/\\", file - 1);
    const auto start = parent == std::string::npos ? 0 : parent + 1;
    const std::string folder = it.baseRecord.substr(start, file - start);
    if (!folder.empty()) {
        for (const auto& entry : kItemTypes)
            if (folder.size() == entry.folder.size() && text::containsCI(folder, entry.folder))
                return entry.label;
    }
    return "其他";
}

namespace {

bool isAsciiDigit(char c) { return c >= '0' && c <= '9'; }

size_t skipAsciiSpaces(const std::string& s, size_t pos) {
    while (pos < s.size() && s[pos] == ' ') ++pos;
    return pos;
}

size_t skipPercentAndSpaces(const std::string& s, size_t pos) {
    pos = skipAsciiSpaces(s, pos);
    return pos < s.size() && s[pos] == '%' ? skipAsciiSpaces(s, pos + 1) : pos;
}

}  // namespace

size_t readNumber(const std::string& s, size_t pos) {
    size_t i = pos;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
    size_t digits = 0;
    while (i < s.size() && isAsciiDigit(s[i])) {
        ++i;
        ++digits;
    }
    // 支持千分位逗号（如 1,050 / 12,345.5），要求逗号后紧跟 3 位数字且不再连着第 4 位数字
    while (digits > 0 && i + 3 < s.size() && s[i] == ',' &&
           isAsciiDigit(s[i + 1]) && isAsciiDigit(s[i + 2]) && isAsciiDigit(s[i + 3]) &&
           (i + 4 >= s.size() || !isAsciiDigit(s[i + 4]))) {
        i += 4;
        digits += 3;
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && isAsciiDigit(s[i])) {
            ++i;
            ++digits;
        }
    }
    return digits ? (i - pos) : 0;
}

size_t rangeSecondStart(const std::string& s, size_t firstEnd) {
    const size_t sep = skipPercentAndSpaces(s, firstEnd);
    if (sep == s.size() || (s[sep] != '-' && s[sep] != '~')) return std::string::npos;
    const size_t second = skipAsciiSpaces(s, sep + 1);
    return readNumber(s, second) ? second : std::string::npos;
}

void removeRollHint(std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t open = s.find('[', pos);
        if (open == std::string::npos) break;
        const size_t close = s.find(']', open + 1);
        if (close == std::string::npos) break;
        const size_t first = skipAsciiSpaces(s, open + 1);
        const size_t length = readNumber(s, first);
        if (length) {
            const size_t second = rangeSecondStart(s, first + length);
            if (second != std::string::npos &&
                skipPercentAndSpaces(s, second + readNumber(s, second)) == close) {
                size_t eraseFrom = open;
                while (eraseFrom > 0 && s[eraseFrom - 1] == ' ') --eraseFrom;
                s.erase(eraseFrom, close - eraseFrom + 1);
                pos = eraseFrom;
                continue;
            }
        }
        pos = close + 1;
    }
}

bool readValue(const std::string& s, size_t pos, size_t length, double& value) {
    char buf[64];
    size_t outLen = 0;
    for (size_t i = 0; i < length; ++i) {
        const char c = s[pos + i];
        if (c == ',' || c == '+') continue;
        if (outLen + 1 >= sizeof(buf)) return false;
        buf[outLen++] = c;
    }
    if (outLen == 0) return false;
    buf[outLen] = '\0';
    auto res = std::from_chars(buf, buf + outLen, value);
    return res.ec == std::errc{} && res.ptr == buf + outLen && std::isfinite(value);
}

bool parseLineValue(const std::string& s, double& lo, double& hi) {
    // 剥离 [lo-hi] / [lo~hi] 浮动范围提示，保留普通文字括号
    std::string t = s;
    removeRollHint(t);

    size_t first = 0;
    while (first < t.size() && !readNumber(t, first)) ++first;
    const size_t length = readNumber(t, first);
    if (!length) return false;

    double a = 0.0;
    if (!readValue(t, first, length, a)) return false;

    const size_t second = rangeSecondStart(t, first + length);
    if (second != std::string::npos) {
        double b = 0.0;
        const size_t secondLen = readNumber(t, second);
        if (secondLen && readValue(t, second, secondLen, b)) {
            lo = (a < b) ? a : b;
            hi = (a < b) ? b : a;
            return true;
        }
    }
    lo = a;
    hi = a;
    return true;
}

int rarityIndex(const ItemRecord& it) {
    switch (text::rarityOf(it)) {
        case 4: return 1;
        case 5: return 2;
        case 6: return 3;
        case 7: return 4;
        default: return 0;
    }
}

}  // namespace query
}  // namespace gdia
