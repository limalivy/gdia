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
    std::vector<TextLine> nativeLines;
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
    std::string basePath;
    std::string displayName;
    int reqLevel = 0;
    bool matched = false;
    bool fromPrecision = false;
    uint64_t ruleId = 0;
    filter::FilterAction action;
};

// 初始化配置目录并加载 filter_rules.json（可重复调用用于离线测试切换目录）
void init(const std::string& dir);
std::string configFilePath();

// ---- 配置读写（线程安全）
bool isEnabled();
uint64_t filterVersion();
filter::FilterConfig configSnapshot();
bool updateConfig(const std::function<void(filter::FilterConfig&)>& mutator);
std::shared_ptr<const filter::CompiledProfile> compiledProfile();

// ---- 图鉴词缀属性索引与多语言名称缓存（随 codex.db 重建自动刷新，兼容切换汉化包）
void refreshCodexIndexIfNeeded(const std::string& codexDbPath, uint64_t codexEpoch);
void loadCodexIndexFromPath(const std::string& codexDbPath);  // 显式加载（含离线测试）
std::shared_ptr<const filter::AffixStatIndex> affixStatIndex();
uint64_t codexIndexEpoch();

// 动态按当前语言/汉化包解析名称（未就绪时回退规则缓存名）
std::string localizedEntryName(std::string_view canonicalPath, std::string_view fallback);
std::string localizedEntryIcon(std::string_view canonicalPath);
std::string localizedSetName(std::string_view setPath, std::string_view fallback);

// ---- 普通 / 专家（HC）严格隔离的同底材仓库数量与副本索引
void syncStashCounts();
int stashCountSameBase(std::string_view canonicalBase, bool hardcore);
std::vector<std::shared_ptr<const ItemRecord>> stashItemsSameBase(std::string_view canonicalBase, bool hardcore);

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

// ---- 最近掉落评估诊断记录（供玩家在面板查看命中原因）
void recordDropEval(const DropEvalRecord& rec);
std::vector<DropEvalRecord> recentDropEvals();
void clearDropEvals();

}  // namespace gdia::filter_svc
