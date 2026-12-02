#pragma once
// 存储端口：core 层只声明“需要什么”，实现全部在平台层（store.cpp）。
// 这里只出现纯类型，不 include 任何平台头。
#include <cstdint>
#include <string>
#include <vector>

#include "core/item.h"

namespace gdia {

// ---- items.gsv（本体）
bool storeInit(const std::string& dir);            // 打开/创建；失败时内存模式仍可跑
int storeLoadAll(std::vector<ItemRecord>& out);    // 读全部有效块，返回件数
uint32_t storeAppend(ItemRecord& r);               // 分配 id + 写一块；返回 id（0 = 失败）
bool storeRemove(uint32_t id);                     // 释放槽位（取回或删除时调用）
const std::string& storePath();

// ---- items.desc.db（描述缓存，可重建）
bool descFill(std::vector<ItemRecord>& items, std::string& stamp);   // 填 name/lines/level/bitmap
bool descRebuild(const std::vector<ItemRecord>& items, const std::string& stamp);
bool descUpsert(const ItemRecord& r, const std::string& stamp);      // 增量写一条（捕获时）
bool descDelete(uint32_t id);                                        // 删一条（取回或删除时）
const std::string& descPath();

}  // namespace gdia
