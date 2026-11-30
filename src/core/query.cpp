#include "core/query.h"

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

bool parseLineValue(const std::string& s, double& lo, double& hi) {
    // 中括号及其后面的浮动范围提示不参与比较
    const size_t cut = s.find('[');
    const std::string t = (cut == std::string::npos) ? s : s.substr(0, cut);

    size_t i = 0;
    while (i < t.size() && !(t[i] >= '0' && t[i] <= '9')) ++i;
    if (i >= t.size()) return false;

    // 首个数字前若紧跟 '-'，视为负值
    const bool neg = (i > 0 && t[i - 1] == '-');

    size_t j = i;
    while (j < t.size() && ((t[j] >= '0' && t[j] <= '9') || t[j] == '.')) ++j;
    double a = atof(t.c_str() + i);
    if (neg) a = -a;

    // "-数字" 紧跟其后 → 区间（如 69-113）
    if (j < t.size() && t[j] == '-' && j + 1 < t.size() && t[j + 1] >= '0' && t[j + 1] <= '9') {
        size_t m = j + 1;
        while (m < t.size() && ((t[m] >= '0' && t[m] <= '9') || t[m] == '.')) ++m;
        const double b = atof(t.c_str() + j + 1);
        lo = (a < b) ? a : b;
        hi = (a < b) ? b : a;
        return true;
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
