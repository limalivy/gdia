// 装备存储：items.gsv（本体，稳定字段）+ items.desc.db（描述缓存，可重建）。
// 格式规范见 docs/store-format.md；这里只放接口，实现全部在 store.cpp。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace gdia {

struct ItemRecord;   // 定义在 gdia.h

// ---- items.gsv
bool storeInit(const std::string& dir);            // 打开/创建；失败时内存模式仍可跑
int storeLoadAll(std::vector<ItemRecord>& out);    // 读全部有效块，返回件数
uint32_t storeAppend(ItemRecord& r);               // 分配 id + 写一块；返回 id（0 = 失败）
bool storeRemove(uint32_t id);                     // 释放槽位（取回时调用）
const std::string& storePath();

// ---- items.desc.db
bool descFill(std::vector<ItemRecord>& items, std::string& stamp);   // 填 name/lines/level/bitmap
bool descRebuild(const std::vector<ItemRecord>& items, const std::string& stamp);
const std::string& descPath();

}  // namespace gdia
