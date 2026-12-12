#include "core/panel_model.h"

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

auto groupFields(const ItemRecord& r) {
    return std::tie(r.baseRecord, r.prefixRecord, r.suffixRecord, r.modifierRecord, r.materiaRecord,
                    r.relicBonus, r.enchantmentRecord, r.transmuteRecord, r.ascendant1, r.ascendant2,
                    r.mod, r.level, r.enchantmentLevel, r.var1, r.materiaCombines, r.hardcore, r.returnState);
}

struct GroupHash {
    size_t operator()(const ItemRecord* item) const {
        size_t value = item->stackSize > 0;
        auto mix = [&](const auto& field) {
            value ^= std::hash<std::decay_t<decltype(field)>>{}(field) + 0x9e3779b9 +
                     (value << 6) + (value >> 2);
        };
        std::apply([&](const auto&... fields) { (mix(fields), ...); }, groupFields(*item));
        return value;
    }
};

struct GroupEqual {
    bool operator()(const ItemRecord* a, const ItemRecord* b) const {
        return (a->stackSize > 0) == (b->stackSize > 0) && groupFields(*a) == groupFields(*b);
    }
};

// 关键词：空格分词，全部命中才算。范围 = 显示名 + 各条记录路径 + 每一行属性文本
bool textMatches(const ItemRecord& it, const Query& q) {
    if (q.search.empty()) return true;
    std::string hay = it.name;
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
bool statMatches(const ItemRecord& it, const Query& q) {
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
std::vector<Row> computeImpl(const Container& items, const std::vector<std::string>& types, const Query& q,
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
        if (q.type > 0 && (size_t)q.type <= types.size() &&
            typeLabel(it) != types[(size_t)q.type - 1])
            continue;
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
                      [](const Row& a, const Row& b) { return a.it->name < b.it->name; });
            break;
        default:   // 最近入库
            std::sort(rows.begin(), rows.end(),
                      [](const Row& a, const Row& b) { return a.it->id > b.it->id; });
            break;
    }
    return rows;
}

}  // namespace

GroupedRows groupMatches(const ItemList& items, const std::vector<uint32_t>& ids,
                         uint32_t pinnedId, bool sortByCount) {
    GroupedRows out;
    struct Group { uint32_t id; uint64_t count; };
    std::vector<Group> groups;
    std::unordered_map<const ItemRecord*, size_t, GroupHash, GroupEqual> index;
    groups.reserve(ids.size());
    for (uint32_t id : ids) {
        const auto found = std::lower_bound(items.begin(), items.end(), id,
                                    [](const ItemPtr& r, uint32_t key) { return r->id < key; });
        if (found == items.end() || (*found)->id != id) continue;
        const ItemRecord& r = **found;
        const uint32_t count = std::max(1u, r.stackSize);
        if (id == pinnedId || r.returnState != ReturnState::Available || r.baseRecord.empty()) {
            groups.push_back({id, count});
            continue;
        }
        const auto [slot, inserted] = index.emplace(&r, groups.size());
        if (inserted) {
            groups.push_back({id, count});
        } else {
            auto& group = groups[slot->second];
            auto& members = out.members[group.id];
            if (members.empty()) members.push_back(group.id);
            members.push_back(id);
            group.count += count;
        }
    }
    if (sortByCount) {
        std::stable_sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) {
            return a.count > b.count;
        });
    }
    out.ids.reserve(groups.size());
    for (const auto& group : groups) out.ids.push_back(group.id);
    return out;
}

void buildTypes(const std::vector<ItemRecord>& items, bool hardcore, std::vector<std::string>& out,
                TypeLabelResolver typeLabel) {
    buildTypesImpl(items, hardcore, out, typeLabel);
}

void buildTypes(const ItemList& items, bool hardcore, std::vector<std::string>& out,
                TypeLabelResolver typeLabel) {
    buildTypesImpl(items, hardcore, out, typeLabel);
}

std::string itemLabel(const ItemRecord& item, bool pinned) {
    std::string label = pinned ? "[已固定] " : "";
    if (item.returnState != ReturnState::Available) label += "[已取回] ";
    char level[24];
    snprintf(level, sizeof(level), "Lv%-3u ", item.level);
    return label + level + text::displayName(item);
}

std::vector<Row> compute(const std::vector<ItemRecord>& items,
                         const std::vector<std::string>& types, const Query& q,
                         TypeLabelResolver typeLabel) {
    return computeImpl(items, types, q, typeLabel);
}

std::vector<Row> compute(const ItemList& items,
                         const std::vector<std::string>& types, const Query& q,
                         TypeLabelResolver typeLabel) {
    return computeImpl(items, types, q, typeLabel);
}

}  // namespace panel
}  // namespace gdia
