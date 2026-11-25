#include "core/query.h"

#include <cstdlib>

#include "core/text.h"

namespace gdia {
namespace query {

std::string typeKeyOf(const ItemRecord& it) {
    static const char kPrefix[] = "records/items/";
    const std::string& p = it.baseRecord;
    const size_t a = p.find(kPrefix);
    if (a == std::string::npos) return std::string("其他");
    const size_t b = a + sizeof(kPrefix) - 1;
    const size_t s1 = p.find('/', b);
    if (s1 == std::string::npos) return p.substr(b);
    const size_t b2 = s1 + 1;
    const size_t s2 = p.find('/', b2);
    if (s2 == std::string::npos) return p.substr(b2);
    return p.substr(b2, s2 - b2);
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
