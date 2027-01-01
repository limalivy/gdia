#pragma once
// 存储端口：core 层只声明“需要什么”，实现全部在平台层（store_vault.cpp / index/）。
// 这里只出现纯类型，不 include 任何平台头。
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/item.h"

namespace gdia {

// 装备类型标签解析回调（运行期由 world_resources 注入 ARZ Class 解析，离线默认按路径目录）
using DescTypeResolver = std::string_view (*)(const ItemRecord&);

// ---- vault_*.{gsv,wal}（装备本体单条增删，仅由 core/library.cpp 调用）
uint32_t storeAppend(ItemRecord& r);               // 分配 id + 写一条；返回 id（0 = 失败）
bool storeRemove(uint32_t id);                     // 释放槽位（取回或删除时调用）

enum class DescRebuildFailReason : uint8_t {
    None = 0,
    StaleRejected,
    OpenTempFailed,
    WriteFailed,
    ReplaceFailed,
};

struct DescRebuildInfo {
    bool staleRejected = false;      // 异步重建期间因并发入库/删除/切库而主动放弃覆盖
    bool allDetailsPresent = false;  // 重建后的全部装备均具备非空属性文本
    std::string effectiveStamp;      // 实际写入 meta.data_stamp 的指纹（保留旧健康指纹时非空）
    DescRebuildFailReason failReason = DescRebuildFailReason::None;
};

// ---- items.desc.db（描述缓存与 SQLite 查询引擎，可重建）
void descSetTypeResolver(DescTypeResolver resolver);
bool descFill(std::vector<ItemRecord>& items, std::string& stamp);   // 同步/升级 schema=2，填轻量元数据（不再常驻 lines）
bool descRebuild(const ItemList& items, const std::string& stamp, bool keepUnrefreshed = false,
                 DescRebuildInfo* infoOut = nullptr);
bool descRebuildStartAsync(std::shared_ptr<const ItemList> items, const std::string& stamp, bool keepUnrefreshed = false);
bool descRebuildPoll(bool& running, bool& ok, double* elapsedMs = nullptr, DescRebuildInfo* infoOut = nullptr);
bool descUpsert(const ItemRecord& r, const std::string& stamp);      // 增量写一条（捕获时）
bool descDelete(uint32_t id);                                        // 删一条（取回或删除时）
const std::string& descPath();

}  // namespace gdia
