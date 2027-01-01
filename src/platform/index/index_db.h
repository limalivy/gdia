#pragma once
#include <cstdint>
#include <string>

namespace gdia::store_detail {
struct IndexScope {
    std::string path;
    uint64_t vaultId = 0;
    bool complete = false;  // 只读预览可能仅有部分装备，不能据此删除索引行
};

void descOpen(IndexScope scope, bool reset = false);
void descShutdown();
}  // namespace gdia::store_detail
