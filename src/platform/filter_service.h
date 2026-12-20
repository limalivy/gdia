#pragma once
// 装备过滤平台服务：JSON 持久化、普通/专家隔离的仓库库存缓存、图鉴 SQLite 联动查询与最近掉落诊断。

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/codex_model.h"
#include "core/filter_model.h"

namespace gdia::filter_svc {

struct EntryPreview {
    std::string path;
    std::string title;
    std::string meta;
    std::string icon;
    int grade = 0;
    int level = 0;
    std::vector<codex::Property> properties;
};

struct SetInfo {
    std::string path;
    std::string name;
    std::string search;
    int pieceCount = 0;
};

struct BaseTierInfo {
    std::string path;
    std::string family;
    std::string name;
    std::string style;
    std::string icon;
    std::string slot;
    int level = 0;
    int grade = 0;
    int flags = 0;
};

struct BaseSearchItem {
    std::string family;
    std::string path;      // 最高档位代表路径
    std::string name;
    std::string style;
    std::string icon;
    std::string slot;
    int minLevel = 0;
    int maxLevel = 0;
    int grade = 0;
    int tiers = 1;
    int flags = 0;
};

struct AffixTierInfo {
    std::string path;
    int level = 0;
};

struct AffixFamilyOption {
    std::string family;
    std::string name;
    std::string search;
    std::string preview;
    int grade = 0;
    filter::AffixSlot slot = filter::AffixSlot::Prefix;
    std::vector<AffixTierInfo> tiers;
};

struct StatHint {
    std::string statId;
    double minVal = 0.0;
    double maxVal = 0.0;
    bool hasRange = false;
    bool fromBase = false;
    bool fromAffix = false;
};

struct DropEvalRecord {
    uint32_t objectId = 0;
    bool hardcore = false;
    std::string basePath;
    std::string displayName;
    std::string affixSummary;
    int reqLevel = 0;
    bool matched = false;
    bool fromPrecision = false;
    uint64_t ruleId = 0;
    filter::FilterAction action;
};

enum class ConfigLoadStatus : uint8_t {
    Ok = 0,
    DefaultCreated = 1,
    ParseErrorBackedUp = 2,
    IoErrorBlocked = 3,
    BackupFailed = 4,
    UnsupportedVersion = 5,
};

struct ConfigPersistenceStatus {
    ConfigLoadStatus loadStatus = ConfigLoadStatus::Ok;
    bool writeBlocked = false;
    std::string loadNotice;
    bool saveFailed = false;
    std::string saveNotice;
    bool dirtyPending = false;
};

struct RuntimeSnapshot {
    bool enabled = false;
    uint64_t filterVersion = 0;
    uint64_t syncedLibVersion = 0;
    std::shared_ptr<const filter::CompiledProfile> compiled;
    std::shared_ptr<const filter::AffixStatIndex> affixIndex;
    bool sourceBound = false;
    std::string sourceMod;
};

// 初始化配置目录并加载 filter_rules.json（可重复调用用于离线测试切换目录）
void init(const std::string& dir);
std::string configFilePath();
ConfigPersistenceStatus persistenceStatus();
bool retryLoadConfig();
void allowOverwriteAfterIoError();

// ---- 配置读写（线程安全）
bool isEnabled();
uint64_t filterVersion();
filter::FilterConfig configSnapshot(uint64_t* outVersion = nullptr);
bool updateConfig(const std::function<void(filter::FilterConfig&)>& mutator);
// 仅立即更新内存生效并标记延迟落盘（避免渲染线程敲键同步刷盘）；expectedVersion!=0 时执行版本校验防止 Lost Update
bool updateConfigMemory(const std::function<void(filter::FilterConfig&)>& mutator, uint64_t expectedVersion = 0);
void flushPendingSave(bool force = false);
std::shared_ptr<const filter::CompiledProfile> compiledProfile();
RuntimeSnapshot runtimeSnapshot();

// ---- 图鉴词缀属性索引与多语言名称缓存（随 codex.db 重建自动刷新，兼容切换汉化包）
bool setRuntimeCatalogStamp(const std::string& stamp);
bool refreshCodexIndexIfNeeded(const std::string& codexDbPath, uint64_t codexEpoch);
bool loadCodexIndexFromPath(const std::string& codexDbPath);  // 显式加载（含离线测试）
std::shared_ptr<const filter::AffixStatIndex> affixStatIndex();
uint64_t codexIndexEpoch();

// 动态按当前语言/汉化包解析名称（未就绪时回退规则缓存名）
std::string localizedEntryName(std::string_view canonicalPath, std::string_view fallback);
std::string localizedEntryIcon(std::string_view canonicalPath);
std::string localizedSetName(std::string_view setPath, std::string_view fallback);

// ---- 普通 / 专家（HC）与 MOD 严格隔离的同底材仓库数量与副本索引
void syncStashCounts();
int stashCountSameBase(std::string_view canonicalBase, bool hardcore, std::string_view mod = {});
std::vector<std::shared_ptr<const ItemRecord>> stashItemsSameBase(std::string_view canonicalBase,
                                                                  bool hardcore,
                                                                  std::string_view mod = {});

// ---- 图鉴 SQLite 只读联动查询（供过滤编辑 UI 使用）
std::vector<SetInfo> listSets(const std::string& codexDbPath);
std::vector<BaseSearchItem> searchBaseItems(const std::string& codexDbPath, const std::string& query, int limit = 80);
std::vector<BaseTierInfo> listBaseTiers(const std::string& codexDbPath, const std::string& family);
std::vector<BaseTierInfo> listBaseTiersByPath(const std::string& codexDbPath, const std::string& basePath);
bool lookupBaseInfo(const std::string& codexDbPath, const std::string& basePath, BaseTierInfo& out);
bool lookupAffixInfo(const std::string& codexDbPath, const std::string& affixPath, AffixFamilyOption& out);
std::vector<AffixFamilyOption> listAffixesForBases(const std::string& codexDbPath,
                                                   const std::vector<std::string>& basePaths,
                                                   filter::AffixSlot slotFilter);
std::vector<StatHint> listStatHintsForBases(const std::string& codexDbPath,
                                            const std::vector<std::string>& basePaths);
bool loadEntryPreview(const std::string& codexDbPath, const std::string& entryPath, EntryPreview& out);

// ---- 最近掉落评估诊断记录（供玩家在面板查看命中原因，普通/专家模式隔离）
void recordDropEval(const DropEvalRecord& rec);
std::vector<DropEvalRecord> recentDropEvals(bool hardcore);
std::vector<DropEvalRecord> recentDropEvals();
void clearDropEvals();
void clearDropEvals(bool hardcore);

}  // namespace gdia::filter_svc
