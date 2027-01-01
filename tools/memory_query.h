#pragma once
// 仅供沙盒与离线测试使用，按与 SQLite 相同的条件查询内存装备。
#include "core/panel_model.h"
#include "core/query_types.h"

namespace gdia::panel {
struct Row {
    const ItemRecord* it = nullptr;
    std::string label;       // "Lv94 名称"：预生成，保留名称里的颜色码
    uint32_t rarityClass = text::kNormalClass;   // 没有内嵌颜色时使用的文本类
    uint32_t labelLines = 1;
};

// 类型下拉和筛选使用同一个类型解析函数。离线调用默认按目录判断。
using TypeLabelResolver = std::string_view (*)(const ItemRecord&);
void buildTypes(const std::vector<ItemRecord>& items, bool hardcore, std::vector<std::string>& out,
                TypeLabelResolver typeLabel = query::typeLabelOf);
void buildTypes(const ItemList& items, bool hardcore, std::vector<std::string>& out,
                TypeLabelResolver typeLabel = query::typeLabelOf);

// 纯函数：按筛选条件与排序生成行列表
std::vector<Row> compute(const std::vector<ItemRecord>& items,
                         const DescQueryParams& q,
                         TypeLabelResolver typeLabel = query::typeLabelOf);
std::vector<Row> compute(const ItemList& items,
                         const DescQueryParams& q,
                         TypeLabelResolver typeLabel = query::typeLabelOf);


}  // namespace gdia::panel
