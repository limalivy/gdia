#include "core/panel_model.h"

#include <algorithm>
#include <cstdio>
#include <tuple>
#include <unordered_set>

#include "core/query.h"
#include "core/text.h"

namespace gdia {
namespace panel {
namespace {

auto groupFields(const ItemRecord& r) {
    return std::tie(r.baseRecord, r.prefixRecord, r.suffixRecord, r.modifierRecord, r.materiaRecord,
                    r.relicBonus, r.enchantmentRecord, r.transmuteRecord, r.ascendant1, r.ascendant2,
                    r.level, r.enchantmentLevel, r.var1, r.materiaCombines, r.hardcore, r.returnState);
}

struct GroupHash {
    size_t operator()(const ItemRecord* item) const {
        // stackSize == 0 与 stackSize == 1 语义等价（均为单件），仅区分真正堆叠(>1)物品
        size_t value = (item->stackSize > 1) ? 1u : 0u;
        auto mix = [&](const auto& field) {
            value ^= std::hash<std::decay_t<decltype(field)>>{}(field) + 0x9e3779b9 +
                     (value << 6) + (value >> 2);
        };
        std::apply([&](const auto&... fields) { (mix(fields), ...); }, groupFields(*item));
        mix(normalizeModName(item->mod));
        return value;
    }
};

struct GroupEqual {
    bool operator()(const ItemRecord* a, const ItemRecord* b) const {
        return (a->stackSize > 1) == (b->stackSize > 1) && groupFields(*a) == groupFields(*b) &&
               sameModName(a->mod, b->mod);
    }
};

// 关键词：空格分词，全部命中才算。范围 = 显示名 + 各条记录路径 + 每一行属性文本
}  // namespace

GroupedRows groupMatches(const ItemList& items, const std::vector<uint32_t>& ids,
                         uint32_t pinnedId, bool sortByCount) {
    GroupedRows out;
    struct Group { uint32_t id; uint64_t memberCount; uint64_t totalUnits; };
    std::vector<Group> groups;
    std::unordered_map<const ItemRecord*, size_t, GroupHash, GroupEqual> index;
    groups.reserve(ids.size());
    for (uint32_t id : ids) {
        const auto found = std::lower_bound(items.begin(), items.end(), id,
                                    [](const ItemPtr& r, uint32_t key) { return r->id < key; });
        if (found == items.end() || (*found)->id != id) continue;
        const ItemRecord& r = **found;
        const uint32_t units = std::max(1u, r.stackSize);
        if (id == pinnedId || r.returnState != ReturnState::Available || r.baseRecord.empty()) {
            groups.push_back({id, 1, units});
            continue;
        }
        const auto [slot, inserted] = index.emplace(&r, groups.size());
        if (inserted) {
            groups.push_back({id, 1, units});
        } else {
            auto& group = groups[slot->second];
            auto& members = out.members[group.id];
            if (members.empty()) members.push_back(group.id);
            members.push_back(id);
            ++group.memberCount;
            group.totalUnits += units;
        }
    }
    if (sortByCount) {
        // 优先按组内装备件数（与 UI 的 xN 徽章口径一致）降序，件数相同时再按堆叠总量降序
        std::stable_sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) {
            if (a.memberCount != b.memberCount) return a.memberCount > b.memberCount;
            return a.totalUnits > b.totalUnits;
        });
    }
    out.ids.reserve(groups.size());
    for (const auto& group : groups) out.ids.push_back(group.id);
    return out;
}

GroupedRows ungroupedMatches(const ItemList& items, const std::vector<uint32_t>& ids,
                             bool sortByCount) {
    GroupedRows out;
    if (!sortByCount) {
        out.ids = ids;
        return out;
    }
    const GroupedRows grouped = groupMatches(items, ids, 0, true);
    out.ids.reserve(ids.size());
    for (uint32_t repId : grouped.ids) {
        if (const auto it = grouped.members.find(repId); it != grouped.members.end()) {
            out.ids.insert(out.ids.end(), it->second.begin(), it->second.end());
        } else {
            out.ids.push_back(repId);
        }
    }
    return out;
}

std::string itemLabel(const ItemRecord& item, bool pinned) {
    std::string label = pinned ? "[已固定] " : "";
    if (item.returnState == ReturnState::Queued) label += "[待入仓] ";
    else if (item.returnState == ReturnState::Returned) label += "[已取回] ";
    char level[24];
    snprintf(level, sizeof(level), "Lv%-3u ", item.level);
    return label + level + text::displayName(item);
}

}  // namespace panel
}  // namespace gdia
