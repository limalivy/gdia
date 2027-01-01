#pragma once

#include <algorithm>
#include <vector>
#include "core/store_port.h"

namespace {
std::vector<gdia::ItemRecord> g_fakeStored;
uint32_t g_fakeNextId = 1;
bool g_fakeRemoveFails = false;
bool g_fakeDescUpsertFails = false;
}

// 库存用内存存储替身，验证状态通知时不打开玩家数据文件。
namespace gdia {
uint32_t storeAppend(ItemRecord& r) { r.id = g_fakeNextId++; g_fakeStored.push_back(r); return r.id; }
bool storeRemove(uint32_t id) {
    if (g_fakeRemoveFails) return false;
    auto it = std::find_if(g_fakeStored.begin(), g_fakeStored.end(),
                           [id](const auto& r) { return r.id == id; });
    if (it == g_fakeStored.end()) return false;
    g_fakeStored.erase(it);
    return true;
}
bool descFill(std::vector<ItemRecord>&, std::string& stamp) { stamp = "offline"; return true; }
bool descUpsert(const ItemRecord&, const std::string&) { return !g_fakeDescUpsertFails; }
bool descDelete(uint32_t) { return true; }
}
