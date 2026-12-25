#pragma once

#include <cstdint>
#include <functional>
#include <memory>

#include "core/codex_model.h"

struct sqlite3;

namespace gdia::codex {

constexpr int kPageSize = 100;
constexpr int kCatalogSchema = 12;  // 重新解析带数据库根前缀的技能引用和测试服中文词条
std::string runtimeCatalogStamp(const std::string& mod);

struct Filters {
    int pageKind = 0; // 0 底材，1 前缀，2 后缀，3 特殊
    int grade = -1, kind = -1, minLevel = 0, maxLevel = 500, sort = 0;
    int flags = 0;
    bool unowned = false, showHidden = false, grouped = true;
    std::string name, slot, stat, feature;
    bool withRange = false;
    double low = -1e9, high = 1e9;
    int page = 0;
};

struct Row {
    std::string path, name, slot, icon, family, style;
    Kind kind = Kind::Base;
    int level = 0, grade = 0, flags = 0, owned = 0;
    int tiers = 1, lowest = 0, highest = 0;
};

struct Link {
    Row row;
    Slot slot = Slot::Prefix;
    Band band;
    double memberWeight = 0;
    std::string sourceName, tableName;
};

struct Query {
    Filters filter;
    std::string selection;
    int relationPage = 0, relationSlot = -1;
    int tierCompare = 0; // 对照档位起始行，从 1 开始
};

struct SourceRow {
    std::string record, label, name;
};

struct Page {
    int pageKind = 0;
    int total = 0, relationTotal = 0;
    std::vector<Row> rows, tiers, setPieces;
    std::vector<SourceRow> sources;
    std::vector<Property> setProperties;
    std::vector<Link> links;
    std::vector<std::string> types, applicable;
    Entry detail;
    Row selected;
    std::vector<std::pair<Row, std::vector<Property>>> tierProperties;
};

// 单连接，仅由创建者线程调用。缓存从事务提交点起对读者可见。
class Database {
public:
    Database() = default;
    ~Database();
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    bool open(const std::string& path);
    void close();
    bool matches(const std::string& stamp) const;
    bool replace(const Catalog& catalog, const std::string& stamp);
    bool setOwnership(const ItemList& items, bool hardcore, const std::string& mod = {});
    bool read(const Query& query, Page& page, const std::string* stamp = nullptr,
              const std::function<bool()>& cancelled = {}) const;

private:
    bool readPage(const Query& query, Page& page) const;
    sqlite3* db_ = nullptr;
};

// 只读取安装目录的 ARZ、文本 ARC。原版及资料片本体按游戏覆盖顺序合并。
bool loadCatalog(const std::string& root, const std::string& language,
                 const std::string& mod, Catalog& result);

enum class Status { Idle, Loading, Ready, Error };

struct State {
    Status status = Status::Idle;
    uint64_t seq = 0, epoch = 0;
    bool outdated = false;
    std::shared_ptr<const Page> page;
};

State state();
bool catalogStarted();
void setOnCatalogReady(std::function<void(const std::string& dbPath, uint64_t epoch)> cb);
void shutdown();
void openCatalog(const std::string& gameDir, const std::string& cacheDir, bool rebuild = false,
                 const std::string& mod = {});
// 由游戏主线程写入当前 Engine.dll::LocalizationManager 的语言名与本地化路径快照（线程安全）。
void setRuntimeLanguage(std::string rawName, std::string locPath);
std::vector<std::string> installedMods(const std::string& gameDir);
void requestPage(Query query, uint64_t seq, uint64_t dataVersion, bool hardcore);

}  // namespace gdia::codex
