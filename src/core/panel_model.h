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

// 数值筛选的默认边界：任一侧仍等于默认值 → 该侧不启用
constexpr int kStatMinDefault = -999999;
constexpr int kStatMaxDefault = 999999;

// 影响筛选结果的输入（string_view 指向 UI 的输入缓冲区，不拷贝）
struct Query {
    std::string_view search;
    std::string_view statName;
    int statMin = kStatMinDefault;   // 默认值 = 不启用该侧边界
    int statMax = kStatMaxDefault;
    int type = 0;            // 0=全部，>0 为 types 下标+1
    bool rar[5] = {true, true, true, true, true};   // 普通/魔法/稀有/史诗/传奇
    bool socketedOnly = false;
    bool ascendedOnly = false;
    uint32_t pinnedId = 0;    // 固定件跳过镶嵌和飞升筛选
    int levelMin = 0;
    int levelMax = 100;
    bool hardcore = false;   // 只看当前模式：false=普通，true=专家（HC）
    int sort = 0;            // 0=等级降序 1=等级升序 2=名称 3=最近入库
};

struct Row {
    const ItemRecord* it = nullptr;
    std::string label;       // "Lv94 名称"：预生成，保留名称里的颜色码
    uint32_t rarityClass = 3;   // 没有内嵌颜色时使用的文本类
    uint32_t labelLines = 1;
};

struct GroupedRows {
    std::vector<uint32_t> ids;  // 每组代表件，顺序沿用查询结果
    std::unordered_map<uint32_t, std::vector<uint32_t>> members;  // 仅存多件组，含代表件
};

// items 按编号升序。只合并已经通过筛选的记录，固定件始终独立显示。
GroupedRows groupMatches(const ItemList& items, const std::vector<uint32_t>& ids,
                         uint32_t pinnedId, bool sortByCount);

// 列表模式（不合并同类装备）：每件装备单独占一行，members 始终为空；
// sortByCount 为 true 时按同款件数与堆叠量降序展开单件，其余情况保持 ids 原序。
GroupedRows ungroupedMatches(const ItemList& items, const std::vector<uint32_t>& ids,
                             bool sortByCount);

// 类型下拉和筛选使用同一个类型解析函数。离线调用默认按目录判断。
using TypeLabelResolver = std::string_view (*)(const ItemRecord&);
void buildTypes(const std::vector<ItemRecord>& items, bool hardcore, std::vector<std::string>& out,
                TypeLabelResolver typeLabel = query::typeLabelOf);
void buildTypes(const ItemList& items, bool hardcore, std::vector<std::string>& out,
                TypeLabelResolver typeLabel = query::typeLabelOf);

// 状态与固定标记全部位于长装备名之前；不截断 UTF-8 名称。
std::string itemLabel(const ItemRecord& item, bool pinned = false);

// 纯函数：按筛选条件与排序生成行列表
std::vector<Row> compute(const std::vector<ItemRecord>& items,
                         const std::vector<std::string>& types, const Query& q,
                         TypeLabelResolver typeLabel = query::typeLabelOf);
std::vector<Row> compute(const ItemList& items,
                         const std::vector<std::string>& types, const Query& q,
                         TypeLabelResolver typeLabel = query::typeLabelOf);

}  // namespace panel
}  // namespace gdia
