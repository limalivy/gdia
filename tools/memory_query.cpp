#include "memory_query.h"

#include <algorithm>
#include <cstdio>
#include <tuple>
#include <unordered_set>

#include "core/query.h"
#include "core/pinyin.h"
#include "core/text.h"

namespace gdia {
namespace panel {
namespace {
bool textMatches(const ItemRecord& it, const DescQueryParams& q) {
    if (q.search.empty()) return true;
    std::string hay = text::displayName(it);
    hay += '\n';
    hay += it.baseRecord;
    hay += '\n';
    hay += it.prefixRecord;
    hay += '\n';
    hay += it.suffixRecord;
    hay += '\n';
    for (const auto& l : it.lines) {
        hay += l.text;
        hay += '\n';
    }
    const char* s = q.search.data();
    const char* end = s + q.search.size();
    while (s < end) {
        while (s < end && *s == ' ') ++s;
        if (s >= end) break;
        const char* e = s;
        while (e < end && *e != ' ') ++e;
        const std::string tok(s, e - s);
        if (!text::containsCI(hay, tok) && !py::matches(text::displayName(it), tok)) return false;
        s = e;
    }
    return true;
}

// 属性数值门槛：同一行既要含关键词，数值又要落在 [statMin, statMax] 内（区间有交集即命中）
bool statMatches(const ItemRecord& it, const DescQueryParams& q) {
    if (q.statName.empty()) return true;
    // 上下限仍是默认值 → 不做数值过滤，只按关键词
    const bool rangeActive = (q.statMin != kStatMinDefault) || (q.statMax != kStatMaxDefault);

    for (const auto& l : it.lines) {
        const std::string clean = text::stripColorCodes(l.text);
        if (!text::containsCI(clean, q.statName)) continue;
        if (!rangeActive) return true;

        double lo = 0, hi = 0;
        if (!query::parseLineValue(clean, lo, hi)) continue;   // 这一行没有数字 → 无法比较，跳过
        // 区间**有交集**即命中：[lo,hi] 与 [下限,上限] 相交
        //   单值时退化为 下限 <= v <= 上限
        if (lo <= (double)q.statMax && hi >= (double)q.statMin) return true;
    }
    return false;
}

const ItemRecord& derefItem(const ItemRecord& r) { return r; }
const ItemRecord& derefItem(const ItemPtr& p) { return *p; }

template <typename Container>
void buildTypesImpl(const Container& items, bool hardcore, std::vector<std::string>& out,
                    TypeLabelResolver typeLabel) {
    out.clear();
    // 同一 baseRecord 一定对应同一装备类型，去重后 50 万件只需解析约 1.4 万次 ARZ classOf
    std::unordered_set<std::string_view> seenBase;
    std::unordered_set<std::string_view> seenLabel;
    seenBase.reserve(16384);
    for (const auto& elem : items) {
        const ItemRecord& it = derefItem(elem);
        if (it.hardcore != hardcore) continue;
        if (!it.baseRecord.empty() && !seenBase.insert(it.baseRecord).second) continue;
        const auto label = typeLabel(it);
        if (seenLabel.insert(label).second) out.emplace_back(label);
    }
    std::sort(out.begin(), out.end());
}

template <typename Container>
std::vector<Row> computeImpl(const Container& items, const DescQueryParams& q,
                             TypeLabelResolver typeLabel) {
    std::vector<Row> rows;
    rows.reserve(items.size());

    bool allRar = true;
    for (bool b : q.rar)
        if (!b) allRar = false;

    for (const auto& elem : items) {
        const ItemRecord& it = derefItem(elem);
        if (it.hardcore != q.hardcore) continue;   // 普通/专家库存互不可见
        if ((int)it.level < q.levelMin || (int)it.level > q.levelMax) continue;
        if (!allRar && !q.rar[query::rarityIndex(it)]) continue;
        if (!q.typeLabel.empty() && typeLabel(it) != q.typeLabel) continue;
        if (q.pinnedId == 0 || it.id != q.pinnedId) {
            if (q.socketedOnly && it.materiaRecord.empty()) continue;
            if (q.ascendedOnly && it.ascendant1.empty() && it.ascendant2.empty()) continue;
        }
        if (!textMatches(it, q)) continue;
        if (!statMatches(it, q)) continue;

        Row row;
        row.it = &it;
        row.label = itemLabel(it);
        row.rarityClass = text::rarityOf(it);
        text::GameText label(row.label);
        while (const auto span = label.next())
            if (span.text == "\n") ++row.labelLines;
        rows.push_back(std::move(row));
    }

    switch (q.sort) {
        case 4:
        case 0:   // 等级降序
            std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
                if (a.it->level != b.it->level) return a.it->level > b.it->level;
                return a.it->id > b.it->id;
            });
            break;
        case 1:   // 等级升序
            std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
                if (a.it->level != b.it->level) return a.it->level < b.it->level;
                return a.it->id > b.it->id;
            });
            break;
        case 2:   // 名称
            std::sort(rows.begin(), rows.end(),
                      [](const Row& a, const Row& b) {
                          const auto x = text::displayName(*a.it);
                          const auto y = text::displayName(*b.it);
                          return x == y ? a.it->id < b.it->id : x < y;
                      });
            break;
        default:   // 最近入库
            std::sort(rows.begin(), rows.end(),
                      [](const Row& a, const Row& b) { return a.it->id > b.it->id; });
            break;
    }
    return rows;
}

}  // namespace
void buildTypes(const std::vector<ItemRecord>& items, bool hardcore, std::vector<std::string>& out,
                TypeLabelResolver typeLabel) {
    buildTypesImpl(items, hardcore, out, typeLabel);
}

void buildTypes(const ItemList& items, bool hardcore, std::vector<std::string>& out,
                TypeLabelResolver typeLabel) {
    buildTypesImpl(items, hardcore, out, typeLabel);
}

std::vector<Row> compute(const std::vector<ItemRecord>& items,
                         const DescQueryParams& q,
                         TypeLabelResolver typeLabel) {
    return computeImpl(items, q, typeLabel);
}

std::vector<Row> compute(const ItemList& items,
                         const DescQueryParams& q,
                         TypeLabelResolver typeLabel) {
    return computeImpl(items, q, typeLabel);
}

}  // namespace panel
}  // namespace gdia
