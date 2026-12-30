#pragma once
// 存储端口：core 层只声明“需要什么”，实现全部在平台层（store.cpp）。
// 这里只出现纯类型，不 include 任何平台头。
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/item.h"

namespace gdia {

// 装备类型标签解析回调（运行期由 bridge 注入 ARZ Class 解析，离线默认按路径目录）
using DescTypeResolver = std::string_view (*)(const ItemRecord&);

struct DescQueryParams {
    std::string search;
    std::string statName;
    int statMin = -999999;
    int statMax = 999999;
    std::string typeLabel;   // 空 = 全部
    bool rar[5] = {true, true, true, true, true};
    bool socketedOnly = false;
    bool ascendedOnly = false;
    uint32_t pinnedId = 0;
    int levelMin = 0;
    int levelMax = 100;
    bool hardcore = false;
    int sort = 0;            // 0=等级降序 1=等级升序 2=名称 3=最近入库
};

struct DescQueryRow {
    uint32_t id = 0;
    uint32_t level = 0;
    uint32_t rarityClass = 3;
    uint32_t labelLines = 1;
    std::string name;
};

enum class DescQueryError : uint8_t {
    None = 0,
    Missing,         // 缓存文件缺失（例如被手动删除）
    BusyOrLocked,    // 缓存文件被外部程序占用或锁定
    CorruptOrBad,    // 缓存文件损坏或 schema 不合法
    IdentityBlocked, // 启动时缓存身份同步与自动重建均失败
    IoOrOther,       // 其他读写/权限错误
};

struct DescQueryIdsResult {
    bool ok = false;
    bool interrupted = false;
    DescQueryError error = DescQueryError::None;
    int sqliteRc = 0;
    size_t modeCount = 0;
    std::vector<uint32_t> ids;
};

// ---- items.gsv（本体）
bool storeInit(const std::string& dir);            // 打开/创建；失败时内存模式仍可跑
int storeLoadAll(std::vector<ItemRecord>& out);    // 读全部有效块，返回件数
uint32_t storeAppend(ItemRecord& r);               // 分配 id + 写一块；返回 id（0 = 失败）
bool storeRemove(uint32_t id);                     // 释放槽位（取回或删除时调用）
const std::string& storePath();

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
bool descListTypes(bool hardcore, std::vector<std::string>& outTypes, size_t* modeCount = nullptr);
bool descQueryIds(const DescQueryParams& params, DescQueryIdsResult& out);
bool descFetchRows(const std::vector<uint32_t>& ids, std::vector<DescQueryRow>& outRows);
bool descLoadLines(uint32_t id, std::vector<TextLine>& outLines);
void descInterruptQuery();
void descCloseQueryConn();
const std::string& descPath();

}  // namespace gdia
