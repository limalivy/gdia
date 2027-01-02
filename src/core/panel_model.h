#pragma once
// 面板的“视图模型”：把库存 + 筛选条件算成一份只读的行列表。
// 纯函数，不碰 ImGui/全局状态；UI 只负责画 rows 和收集动作。
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/item.h"
#include "core/query.h"

namespace gdia {
namespace panel {

struct GroupedRows {
    std::vector<uint32_t> ids;  // 每组代表件，顺序沿用查询结果
    std::unordered_map<uint32_t, std::vector<uint32_t>> members;  // 仅存多件组，含代表件
};

// items 按编号升序。只合并已经通过筛选的记录，固定件与已取回补删中的记录独立显示；
// 待入仓（Queued）仍与同款可用装备保留在同组内，方便缩略图模式连续取回多件。
GroupedRows groupMatches(const ItemList& items, const std::vector<uint32_t>& ids,
                         uint32_t pinnedId, bool sortByCount);

// 列表模式（不合并同类装备）：每件装备单独占一行，members 始终为空；
// sortByCount 为 true 时按同款件数与堆叠量降序展开单件，其余情况保持 ids 原序。
GroupedRows ungroupedMatches(const ItemList& items, const std::vector<uint32_t>& ids,
                             bool sortByCount);

// 状态与固定标记全部位于长装备名之前；不截断 UTF-8 名称。
std::string itemLabel(const ItemRecord& item, bool pinned = false);

}  // namespace panel
}  // namespace gdia
