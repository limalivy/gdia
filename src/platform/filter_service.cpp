#include "platform/filter_service.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <deque>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "sqlite3.h"

#include "core/codex_model.h"
#include "core/library.h"
#include "platform/log.h"

namespace gdia::filter_svc {
namespace {

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), &out[0], n);
    return out;
}

bool readFileUtf8(const std::string& path, std::string& out) {
    const std::wstring wpath = utf8ToWide(path);
    if (wpath.empty()) return false;
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 16 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    const BOOL ok = ReadFile(h, &out[0], static_cast<DWORD>(out.size()), &got, nullptr);
    CloseHandle(h);
    return ok && got == out.size();
}

bool writeFileAtomicUtf8(const std::string& path, const std::string& content) {
    const std::wstring wpath = utf8ToWide(path);
    if (wpath.empty()) return false;
    const std::wstring wtmp = wpath + L".tmp";
    HANDLE h = CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    if (ok) FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || written != content.size()) {
        DeleteFileW(wtmp.c_str());
        return false;
    }
    return MoveFileExW(wtmp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

// 轻量只读 SQLite 包装（仅用于读取 codex.db）
class RoDb {
public:
    explicit RoDb(const std::string& path) {
        if (path.empty()) return;
        if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            if (db_) sqlite3_close(db_);
            db_ = nullptr;
            return;
        }
        sqlite3_busy_timeout(db_, 1500);
    }
    ~RoDb() {
        if (db_) sqlite3_close(db_);
    }
    RoDb(const RoDb&) = delete;
    RoDb& operator=(const RoDb&) = delete;
    sqlite3* get() const { return db_; }
    explicit operator bool() const { return db_ != nullptr; }

private:
    sqlite3* db_ = nullptr;
};

class Stmt {
public:
    Stmt(sqlite3* db, const std::string& sql) {
        if (db && sqlite3_prepare_v2(db, sql.c_str(), -1, &st_, nullptr) != SQLITE_OK) {
            sqlite3_finalize(st_);
            st_ = nullptr;
        }
    }
    ~Stmt() { sqlite3_finalize(st_); }
    explicit operator bool() const { return st_ != nullptr; }
    void bindText(const std::string& s) { sqlite3_bind_text(st_, idx_++, s.c_str(), -1, SQLITE_TRANSIENT); }
    void bindInt(int v) { sqlite3_bind_int(st_, idx_++, v); }
    bool next() { return sqlite3_step(st_) == SQLITE_ROW; }
    int colInt(int c) const { return sqlite3_column_int(st_, c); }
    double colDouble(int c) const { return sqlite3_column_double(st_, c); }
    std::string colStr(int c) const {
        const auto* p = sqlite3_column_text(st_, c);
        return p ? reinterpret_cast<const char*>(p) : "";
    }

private:
    sqlite3_stmt* st_ = nullptr;
    int idx_ = 1;
};

filter::AffixSlot codexKindToSlot(int kind) {
    // codex::Kind: 1=Prefix, 2=Suffix, 3=UniquePrefix, 4=UniqueSuffix, 5=Ascended
    if (kind == 1 || kind == 3) return filter::AffixSlot::Prefix;
    if (kind == 2 || kind == 4) return filter::AffixSlot::Suffix;
    if (kind == 5) return filter::AffixSlot::Ascendant;
    return filter::AffixSlot::Any;
}

filter::AffixSlot codexSlotIntToAffixSlot(int slot) {
    // codex::Slot: 0=Prefix, 1=RarePrefix, 2=Suffix, 3=RareSuffix, 4=Relic, 5=Ascended
    if (slot == 0 || slot == 1) return filter::AffixSlot::Prefix;
    if (slot == 2 || slot == 3) return filter::AffixSlot::Suffix;
    if (slot == 5) return filter::AffixSlot::Ascendant;
    return filter::AffixSlot::Any;
}

struct ServiceState {
    std::mutex mu;
    std::string dir;
    std::string configPath;
    filter::FilterConfig config;
    std::shared_ptr<const filter::CompiledProfile> compiled;
    std::shared_ptr<const filter::AffixStatIndex> affixIndex;
    std::unordered_map<std::string, std::string> entryNames;  // canonical path -> localized display name
    std::unordered_map<std::string, std::string> entryIcons;  // canonical path -> icon path
    std::unordered_map<std::string, std::string> setNames;    // canonical setPath -> localized set name
    std::atomic<bool> enabled{false};
    std::atomic<uint64_t> version{1};
    std::atomic<uint64_t> loadedCodexEpoch{0};

    // 普通模式与专家（HC）模式严格分离的同底材库存计数与副本索引
    std::mutex stashMu;
    uint64_t syncedLibVersion = 0;
    std::unordered_map<std::string, int> normalCounts;
    std::unordered_map<std::string, int> hardcoreCounts;
    std::unordered_map<std::string, std::vector<std::shared_ptr<const ItemRecord>>> normalItemsByBase;
    std::unordered_map<std::string, std::vector<std::shared_ptr<const ItemRecord>>> hardcoreItemsByBase;

    // 最近掉落命中日志（环形缓冲）
    std::mutex evalMu;
    std::deque<DropEvalRecord> recentEvals;
};

ServiceState& svc() {
    static auto* s = new ServiceState;
    return *s;
}

void rebuildCompiledLocked(ServiceState& s) {
    auto cp = std::make_shared<filter::CompiledProfile>(
        filter::compileActiveProfile(s.config, s.affixIndex.get()));
    s.compiled = std::move(cp);
    s.enabled.store(s.config.enabled, std::memory_order_release);
    s.version.fetch_add(1, std::memory_order_acq_rel);
}

std::string buildDisplayName(const std::string& style, const std::string& name) {
    if (style.empty()) return name;
    if (name.empty()) return style;
    return style + " " + name;
}

}  // namespace

void init(const std::string& dir) {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.mu);
    s.dir = dir;
    s.configPath = dir.empty() ? "filter_rules.json" : (dir + "\\filter_rules.json");

    filter::FilterConfig loaded;
    std::string raw;
    if (readFileUtf8(s.configPath, raw) && filter::parseConfigJson(raw, loaded)) {
        s.config = std::move(loaded);
        logf("[filter] 已加载装备过滤配置: %s (enabled=%d, profiles=%zu)",
             s.configPath.c_str(), s.config.enabled ? 1 : 0, s.config.profiles.size());
    } else {
        s.config = filter::FilterConfig{};
        s.config.ensureValid();
        logf("[filter] 使用默认装备过滤配置（未找到或尚未创建 %s）", s.configPath.c_str());
    }
    rebuildCompiledLocked(s);
}

std::string configFilePath() {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.configPath;
}

bool isEnabled() { return svc().enabled.load(std::memory_order_acquire); }

uint64_t filterVersion() { return svc().version.load(std::memory_order_acquire); }

filter::FilterConfig configSnapshot() {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.config;
}

bool updateConfig(const std::function<void(filter::FilterConfig&)>& mutator) {
    auto& s = svc();
    std::string json;
    std::string path;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (mutator) mutator(s.config);
        s.config.ensureValid();
        rebuildCompiledLocked(s);
        json = filter::serializeConfigJson(s.config);
        path = s.configPath;
    }
    if (path.empty()) return true;
    const bool ok = writeFileAtomicUtf8(path, json);
    if (!ok) logf("[filter] WARN 写入过滤配置失败: %s", path.c_str());
    return ok;
}

std::shared_ptr<const filter::CompiledProfile> compiledProfile() {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.compiled;
}

void loadCodexIndexFromPath(const std::string& codexDbPath) {
    RoDb db(codexDbPath);
    if (!db) return;

    auto idx = std::make_shared<filter::AffixStatIndex>();
    std::unordered_map<std::string, std::string> names;
    std::unordered_map<std::string, std::string> icons;
    std::unordered_map<std::string, std::string> sets;

    // 1) 加载全部条目的家族映射与当前语言/汉化包本地化名称、图标
    {
        Stmt st(db.get(), "SELECT path, family, style, name, icon FROM entry ORDER BY lv, itemLv, path");
        if (!st) return;
        while (st.next()) {
            const std::string path = filter::canonicalPath(st.colStr(0));
            const std::string family = st.colStr(1);
            const std::string disp = buildDisplayName(st.colStr(2), st.colStr(3));
            const std::string icon = st.colStr(4);
            if (!family.empty() && !path.empty()) {
                idx->pathToFamily[path] = family;
                idx->familyToPaths[family].push_back(path);
            }
            if (!path.empty()) {
                if (!disp.empty()) names[path] = disp;
                if (!icon.empty()) icons[path] = icon;
            }
        }
    }

    // 2) 加载词缀 -> 规范 statId 倒排索引（供精准规则 AffixStat O(1) 判定）
    {
        Stmt st(db.get(),
                "SELECT p.path, p.key FROM prop p JOIN entry e ON e.path=p.path WHERE e.kind IN(1,2,3,4,5)");
        if (st) {
            while (st.next()) {
                const std::string path = filter::canonicalPath(st.colStr(0));
                const std::string key = st.colStr(1);
                const auto specs = filter::findStatsByDbrKey(key);
                if (!specs.empty()) {
                    auto& set = idx->affixToStats[path];
                    for (const auto* spec : specs) set.insert(spec->id);
                }
            }
        }
    }

    // 3) 加载全部套装当前语言/汉化包名称
    {
        Stmt st(db.get(),
                "SELECT e.setPath, coalesce(max(p.value), sn.name, e.setPath) "
                "FROM entry e "
                "LEFT JOIN prop p ON p.path=e.path AND p.key='itemSetName' "
                "LEFT JOIN source_name sn ON sn.record=e.setPath "
                "WHERE e.kind=0 AND e.setPath<>'' GROUP BY e.setPath");
        if (st) {
            while (st.next()) {
                const std::string sp = filter::canonicalPath(st.colStr(0));
                const std::string nm = st.colStr(1);
                if (!sp.empty() && !nm.empty()) sets[sp] = nm;
            }
        }
    }

    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.mu);
    const size_t affixCnt = idx->affixToStats.size();
    const size_t famCnt = idx->familyToPaths.size();
    s.affixIndex = std::move(idx);
    s.entryNames = std::move(names);
    s.entryIcons = std::move(icons);
    s.setNames = std::move(sets);
    rebuildCompiledLocked(s);
    logf("[filter] 图鉴联动索引已刷新: 词缀属性=%zu 家族=%zu 套装=%zu",
         affixCnt, famCnt, s.setNames.size());
}

void refreshCodexIndexIfNeeded(const std::string& codexDbPath, uint64_t codexEpoch) {
    if (codexEpoch == 0 || codexDbPath.empty()) return;
    auto& s = svc();
    if (s.loadedCodexEpoch.load(std::memory_order_acquire) == codexEpoch) return;
    loadCodexIndexFromPath(codexDbPath);
    s.loadedCodexEpoch.store(codexEpoch, std::memory_order_release);
}

std::shared_ptr<const filter::AffixStatIndex> affixStatIndex() {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.affixIndex;
}

uint64_t codexIndexEpoch() {
    return svc().loadedCodexEpoch.load(std::memory_order_acquire);
}

std::string localizedEntryName(std::string_view canonicalPath, std::string_view fallback) {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.mu);
    auto it = s.entryNames.find(std::string(canonicalPath));
    if (it != s.entryNames.end() && !it->second.empty()) return it->second;
    return std::string(fallback);
}

std::string localizedEntryIcon(std::string_view canonicalPath) {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.mu);
    auto it = s.entryIcons.find(std::string(canonicalPath));
    return it == s.entryIcons.end() ? std::string{} : it->second;
}

std::string localizedSetName(std::string_view setPath, std::string_view fallback) {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.mu);
    auto it = s.setNames.find(std::string(setPath));
    if (it != s.setNames.end() && !it->second.empty()) return it->second;
    return std::string(fallback);
}

void syncStashCounts() {
    auto& s = svc();
    const uint64_t curVer = lib::version();
    {
        std::lock_guard<std::mutex> lk(s.stashMu);
        if (s.syncedLibVersion == curVer && curVer != 0) return;
    }
    uint64_t snapVer = 0;
    auto snap = lib::snapshot(&snapVer);
    std::unordered_map<std::string, int> normal;
    std::unordered_map<std::string, int> hc;
    std::unordered_map<std::string, std::vector<std::shared_ptr<const ItemRecord>>> normalItems;
    std::unordered_map<std::string, std::vector<std::shared_ptr<const ItemRecord>>> hcItems;
    if (snap) {
        for (const auto& it : *snap) {
            if (!it || it->returnState != ReturnState::Available) continue;
            const std::string base = filter::canonicalPath(it->baseRecord);
            if (base.empty()) continue;
            // 普通与专家（HC）严格隔离，绝不混算
            if (it->hardcore) {
                ++hc[base];
                hcItems[base].push_back(it);
            } else {
                ++normal[base];
                normalItems[base].push_back(it);
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(s.stashMu);
        s.normalCounts = std::move(normal);
        s.hardcoreCounts = std::move(hc);
        s.normalItemsByBase = std::move(normalItems);
        s.hardcoreItemsByBase = std::move(hcItems);
        s.syncedLibVersion = snapVer;
    }
}

int stashCountSameBase(std::string_view canonicalBase, bool hardcore) {
    if (canonicalBase.empty()) return 0;
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.stashMu);
    const auto& tbl = hardcore ? s.hardcoreCounts : s.normalCounts;
    auto it = tbl.find(std::string(canonicalBase));
    return it == tbl.end() ? 0 : it->second;
}

std::vector<std::shared_ptr<const ItemRecord>> stashItemsSameBase(std::string_view canonicalBase, bool hardcore) {
    if (canonicalBase.empty()) return {};
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.stashMu);
    const auto& tbl = hardcore ? s.hardcoreItemsByBase : s.normalItemsByBase;
    auto it = tbl.find(std::string(canonicalBase));
    return it == tbl.end() ? std::vector<std::shared_ptr<const ItemRecord>>{} : it->second;
}

std::vector<SetInfo> listSets(const std::string& codexDbPath) {
    std::vector<SetInfo> out;
    RoDb db(codexDbPath);
    if (!db) return out;
    Stmt st(db.get(),
            "SELECT e.setPath, coalesce(max(p.value), sn.name, e.setPath), count(DISTINCT e.family) "
            "FROM entry e "
            "LEFT JOIN prop p ON p.path=e.path AND p.key='itemSetName' "
            "LEFT JOIN source_name sn ON sn.record=e.setPath "
            "WHERE e.kind=0 AND e.setPath<>'' "
            "GROUP BY e.setPath ORDER BY 2, 1");
    if (!st) return out;
    while (st.next()) {
        SetInfo info;
        info.path = filter::canonicalPath(st.colStr(0));
        info.name = st.colStr(1);
        info.search = codex::searchText(info.name) + "\n" + info.path;
        info.pieceCount = st.colInt(2);
        out.push_back(std::move(info));
    }
    return out;
}

std::vector<BaseSearchItem> searchBaseItems(const std::string& codexDbPath, const std::string& query, int limit) {
    std::vector<BaseSearchItem> out;
    RoDb db(codexDbPath);
    if (!db) return out;

    std::vector<std::string> tokens;
    std::istringstream iss(codex::canonical(query));
    for (std::string tok; iss >> tok;) tokens.push_back(std::move(tok));

    std::string where = " WHERE e.kind=0 AND (e.flags & 4)=0";
    for (size_t i = 0; i < tokens.size(); ++i) where += " AND instr(e.search,?)>0";

    const std::string sql =
        "SELECT g.family, g.path, g.name, g.style, g.icon, g.slot, g.minLv, g.maxLv, g.grade, g.tiers, g.flags "
        "FROM (SELECT e.*, "
        "  min(e.lv) OVER(PARTITION BY e.family) AS minLv, "
        "  max(e.lv) OVER(PARTITION BY e.family) AS maxLv, "
        "  count(*) OVER(PARTITION BY e.family) AS tiers, "
        "  row_number() OVER(PARTITION BY e.family ORDER BY e.lv DESC, e.itemLv DESC, e.path) AS rn "
        "  FROM entry e" + where + ") g "
        "WHERE g.rn=1 ORDER BY g.grade DESC, g.maxLv DESC, g.name LIMIT ?";

    Stmt st(db.get(), sql);
    if (!st) return out;
    for (const auto& t : tokens) st.bindText(t);
    st.bindInt(std::max(1, limit));
    while (st.next()) {
        BaseSearchItem item;
        item.family = st.colStr(0);
        item.path = filter::canonicalPath(st.colStr(1));
        item.name = st.colStr(2);
        item.style = st.colStr(3);
        item.icon = st.colStr(4);
        item.slot = st.colStr(5);
        item.minLevel = st.colInt(6);
        item.maxLevel = st.colInt(7);
        item.grade = st.colInt(8);
        item.tiers = st.colInt(9);
        item.flags = st.colInt(10);
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<BaseTierInfo> listBaseTiers(const std::string& codexDbPath, const std::string& family) {
    std::vector<BaseTierInfo> out;
    if (family.empty()) return out;
    RoDb db(codexDbPath);
    if (!db) return out;
    Stmt st(db.get(),
            "SELECT path, family, name, style, icon, slot, lv, grade, flags "
            "FROM entry WHERE kind=0 AND family=? ORDER BY lv, itemLv, path");
    if (!st) return out;
    st.bindText(family);
    while (st.next()) {
        BaseTierInfo t;
        t.path = filter::canonicalPath(st.colStr(0));
        t.family = st.colStr(1);
        t.name = st.colStr(2);
        t.style = st.colStr(3);
        t.icon = st.colStr(4);
        t.slot = st.colStr(5);
        t.level = st.colInt(6);
        t.grade = st.colInt(7);
        t.flags = st.colInt(8);
        out.push_back(std::move(t));
    }
    return out;
}

std::vector<BaseTierInfo> listBaseTiersByPath(const std::string& codexDbPath, const std::string& basePath) {
    const std::string cp = filter::canonicalPath(basePath);
    if (cp.empty()) return {};
    RoDb db(codexDbPath);
    if (!db) return {};
    Stmt st(db.get(),
            "SELECT path, family, name, style, icon, slot, lv, grade, flags "
            "FROM entry WHERE kind=0 AND family=(SELECT family FROM entry WHERE path=?) "
            "ORDER BY lv, itemLv, path");
    if (!st) return {};
    st.bindText(cp);
    std::vector<BaseTierInfo> out;
    while (st.next()) {
        BaseTierInfo t;
        t.path = filter::canonicalPath(st.colStr(0));
        t.family = st.colStr(1);
        t.name = st.colStr(2);
        t.style = st.colStr(3);
        t.icon = st.colStr(4);
        t.slot = st.colStr(5);
        t.level = st.colInt(6);
        t.grade = st.colInt(7);
        t.flags = st.colInt(8);
        out.push_back(std::move(t));
    }
    return out;
}

bool lookupBaseInfo(const std::string& codexDbPath, const std::string& basePath, BaseTierInfo& out) {
    const std::string cp = filter::canonicalPath(basePath);
    if (cp.empty()) return false;
    RoDb db(codexDbPath);
    if (!db) return false;
    Stmt st(db.get(),
            "SELECT path, family, name, style, icon, slot, lv, grade, flags FROM entry WHERE path=?");
    if (!st) return false;
    st.bindText(cp);
    if (!st.next()) return false;
    out.path = filter::canonicalPath(st.colStr(0));
    out.family = st.colStr(1);
    out.name = st.colStr(2);
    out.style = st.colStr(3);
    out.icon = st.colStr(4);
    out.slot = st.colStr(5);
    out.level = st.colInt(6);
    out.grade = st.colInt(7);
    out.flags = st.colInt(8);
    return true;
}

bool lookupAffixInfo(const std::string& codexDbPath, const std::string& affixPath, AffixFamilyOption& out) {
    const std::string cp = filter::canonicalPath(affixPath);
    if (cp.empty()) return false;
    RoDb db(codexDbPath);
    if (!db) return false;
    Stmt st(db.get(), "SELECT family, name, grade, kind FROM entry WHERE path=?");
    if (!st) return false;
    st.bindText(cp);
    if (!st.next()) return false;
    out = {};
    out.family = st.colStr(0);
    out.name = st.colStr(1);
    out.grade = st.colInt(2);
    out.slot = codexKindToSlot(st.colInt(3));
    out.search = codex::searchText(out.name) + "\n" + cp;

    Stmt tiers(db.get(), "SELECT path, lv FROM entry WHERE family=? ORDER BY lv, itemLv, path");
    if (tiers) {
        tiers.bindText(out.family);
        while (tiers.next()) {
            out.tiers.push_back({filter::canonicalPath(tiers.colStr(0)), tiers.colInt(1)});
        }
    }
    return true;
}

std::vector<AffixFamilyOption> listAffixesForBases(const std::string& codexDbPath,
                                                   const std::vector<std::string>& basePaths,
                                                   filter::AffixSlot slotFilter) {
    std::vector<AffixFamilyOption> out;
    RoDb db(codexDbPath);
    if (!db) return out;

    // 按家族聚合该装备池子中可出现的词缀（若该底材无池子，则回退按 slot 列出全部词缀）
    std::unordered_map<std::string, size_t> byFam;
    auto pushRow = [&](const std::string& path, const std::string& family, const std::string& name,
                       int grade, int lv, filter::AffixSlot slot) {
        if (slotFilter != filter::AffixSlot::Any && slot != slotFilter) return;
        const std::string key = family + "|" + std::to_string(static_cast<int>(slot));
        auto it = byFam.find(key);
        if (it == byFam.end()) {
            AffixFamilyOption opt;
            opt.family = family;
            opt.name = name;
            opt.grade = grade;
            opt.slot = slot;
            opt.search = codex::searchText(name) + "\n" + path;
            opt.tiers.push_back({path, lv});
            byFam[key] = out.size();
            out.push_back(std::move(opt));
        } else {
            auto& opt = out[it->second];
            opt.grade = std::max(opt.grade, grade);
            bool dup = false;
            for (const auto& t : opt.tiers) {
                if (t.path == path) { dup = true; break; }
            }
            if (!dup) opt.tiers.push_back({path, lv});
        }
    };

    if (!basePaths.empty()) {
        std::string inList;
        for (size_t i = 0; i < basePaths.size(); ++i) {
            if (i) inList += ",";
            inList += "?";
        }
        const std::string sql =
            "SELECT DISTINCT e.path, e.family, e.name, e.grade, e.lv, p.slot, e.kind "
            "FROM pool p "
            "JOIN member m ON m.tbl=p.tbl AND (p.hi=0 OR m.lo<=p.hi) AND (m.hi=0 OR p.lo<=m.hi) "
            "JOIN entry e ON e.path=m.affix "
            "WHERE p.base IN (" + inList + ") AND e.kind IN(1,2,3,4,5) "
            "ORDER BY e.grade DESC, e.name, e.lv";
        Stmt st(db.get(), sql);
        if (st) {
            for (const auto& bp : basePaths) st.bindText(filter::canonicalPath(bp));
            while (st.next()) {
                filter::AffixSlot sl = codexSlotIntToAffixSlot(st.colInt(5));
                if (sl == filter::AffixSlot::Any) sl = codexKindToSlot(st.colInt(6));
                pushRow(filter::canonicalPath(st.colStr(0)), st.colStr(1), st.colStr(2),
                        st.colInt(3), st.colInt(4), sl);
            }
        }
    }

    // 若装备池子为空（或仅查飞升词缀且池子未关联），回退到同类型全部词缀
    if (out.empty()) {
        const char* kindCond = "e.kind IN(1,2,3,4,5)";
        if (slotFilter == filter::AffixSlot::Prefix) kindCond = "e.kind IN(1,3)";
        else if (slotFilter == filter::AffixSlot::Suffix) kindCond = "e.kind IN(2,4)";
        else if (slotFilter == filter::AffixSlot::Ascendant) kindCond = "e.kind=5";

        Stmt st(db.get(),
                std::string("SELECT e.path, e.family, e.name, e.grade, e.lv, e.kind FROM entry e WHERE ") +
                kindCond + " ORDER BY e.grade DESC, e.name, e.lv");
        if (st) {
            while (st.next()) {
                pushRow(filter::canonicalPath(st.colStr(0)), st.colStr(1), st.colStr(2),
                        st.colInt(3), st.colInt(4), codexKindToSlot(st.colInt(5)));
            }
        }
    }

    // 为每组词缀补充简短属性预览（取最高档位前 3 条属性）
    for (auto& opt : out) {
        std::sort(opt.tiers.begin(), opt.tiers.end(), [](const AffixTierInfo& a, const AffixTierInfo& b) {
            return a.level != b.level ? a.level < b.level : a.path < b.path;
        });
        if (!opt.tiers.empty()) {
            Stmt ps(db.get(), "SELECT label FROM prop WHERE path=? AND numeric=1 ORDER BY pos LIMIT 3");
            if (ps) {
                ps.bindText(opt.tiers.back().path);
                while (ps.next()) {
                    const std::string lbl = ps.colStr(0);
                    if (lbl.empty()) continue;
                    if (!opt.preview.empty()) opt.preview += " / ";
                    opt.preview += lbl;
                }
            }
        }
    }
    return out;
}

std::vector<StatHint> listStatHintsForBases(const std::string& codexDbPath,
                                            const std::vector<std::string>& basePaths) {
    std::vector<StatHint> out;
    if (basePaths.empty()) return out;
    RoDb db(codexDbPath);
    if (!db) return out;

    std::unordered_map<std::string, size_t> byStat;
    auto mergeStat = [&](const char* statId, bool numeric, double lo, double hi, bool isBase) {
        auto it = byStat.find(statId);
        if (it == byStat.end()) {
            StatHint h;
            h.statId = statId;
            h.fromBase = isBase;
            h.fromAffix = !isBase;
            if (numeric) {
                h.hasRange = true;
                h.minVal = lo;
                h.maxVal = hi;
            }
            byStat[statId] = out.size();
            out.push_back(std::move(h));
        } else {
            auto& h = out[it->second];
            h.fromBase |= isBase;
            h.fromAffix |= !isBase;
            if (numeric) {
                if (!h.hasRange) {
                    h.hasRange = true;
                    h.minVal = lo;
                    h.maxVal = hi;
                } else {
                    h.minVal = std::min(h.minVal, lo);
                    h.maxVal = std::max(h.maxVal, hi);
                }
            }
        }
    };

    std::string inList;
    for (size_t i = 0; i < basePaths.size(); ++i) {
        if (i) inList += ",";
        inList += "?";
    }

    // 1) 底材自身属性与范围
    {
        Stmt st(db.get(),
                "SELECT key, numeric, lo, hi FROM prop WHERE path IN (" + inList + ")");
        if (st) {
            for (const auto& bp : basePaths) st.bindText(filter::canonicalPath(bp));
            while (st.next()) {
                const auto specs = filter::findStatsByDbrKey(st.colStr(0));
                const bool num = st.colInt(1) != 0;
                const double lo = st.colDouble(2);
                const double hi = st.colDouble(3);
                for (const auto* spec : specs) mergeStat(spec->id, num, lo, hi, true);
            }
        }
    }

    // 2) 该底材可用词缀池中的常见属性
    {
        Stmt st(db.get(),
                "SELECT DISTINCT pr.key, min(pr.lo), max(pr.hi), max(pr.numeric) "
                "FROM pool p "
                "JOIN member m ON m.tbl=p.tbl AND (p.hi=0 OR m.lo<=p.hi) AND (m.hi=0 OR p.lo<=m.hi) "
                "JOIN prop pr ON pr.path=m.affix "
                "WHERE p.base IN (" + inList + ") GROUP BY pr.key");
        if (st) {
            for (const auto& bp : basePaths) st.bindText(filter::canonicalPath(bp));
            while (st.next()) {
                const auto specs = filter::findStatsByDbrKey(st.colStr(0));
                const double lo = st.colDouble(1);
                const double hi = st.colDouble(2);
                const bool num = st.colInt(3) != 0;
                for (const auto* spec : specs) mergeStat(spec->id, num, lo, hi, false);
            }
        }
    }

    // 底材自带属性排在前面，方便一眼看到
    std::stable_sort(out.begin(), out.end(), [](const StatHint& a, const StatHint& b) {
        return (a.fromBase ? 1 : 0) > (b.fromBase ? 1 : 0);
    });
    return out;
}

bool loadEntryPreview(const std::string& codexDbPath, const std::string& entryPath, EntryPreview& out) {
    const std::string cp = filter::canonicalPath(entryPath);
    if (cp.empty()) return false;
    RoDb db(codexDbPath);
    if (!db) return false;

    Stmt meta(db.get(), "SELECT kind, style, name, slot, icon, grade, lv FROM entry WHERE path=?");
    if (!meta) return false;
    meta.bindText(cp);
    if (!meta.next()) return false;

    out = {};
    out.path = cp;
    const auto kind = static_cast<codex::Kind>(meta.colInt(0));
    out.title = buildDisplayName(meta.colStr(1), meta.colStr(2));
    const std::string slot = meta.colStr(3);
    out.icon = meta.colStr(4);
    out.grade = meta.colInt(5);
    out.level = meta.colInt(6);
    out.meta = (kind == codex::Kind::Base ? slot : std::string(codex::kindLabel(kind, out.grade)));
    if (out.level > 0) {
        if (!out.meta.empty()) out.meta += " · ";
        out.meta += "Lv" + std::to_string(out.level);
    }

    Stmt nat(db.get(), "SELECT cls, line FROM native WHERE path=? ORDER BY pos");
    if (nat) {
        nat.bindText(cp);
        while (nat.next()) {
            out.nativeLines.push_back({static_cast<uint32_t>(nat.colInt(0)), nat.colStr(1)});
        }
    }

    Stmt prop(db.get(), "SELECT key, label, value, numeric, lo, hi FROM prop WHERE path=? ORDER BY pos");
    if (prop) {
        prop.bindText(cp);
        while (prop.next()) {
            codex::Property p;
            p.key = prop.colStr(0);
            p.label = prop.colStr(1);
            p.value = prop.colStr(2);
            p.numeric = prop.colInt(3) != 0;
            p.range = {prop.colDouble(4), prop.colDouble(5)};
            out.properties.push_back(std::move(p));
        }
    }
    return true;
}

void recordDropEval(const DropEvalRecord& rec) {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.evalMu);
    for (auto it = s.recentEvals.begin(); it != s.recentEvals.end(); ++it) {
        if (rec.objectId != 0 && it->objectId == rec.objectId) {
            s.recentEvals.erase(it);
            break;
        }
    }
    s.recentEvals.push_front(rec);
    if (s.recentEvals.size() > 24) s.recentEvals.pop_back();
}

std::vector<DropEvalRecord> recentDropEvals() {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.evalMu);
    return {s.recentEvals.begin(), s.recentEvals.end()};
}

void clearDropEvals() {
    auto& s = svc();
    std::lock_guard<std::mutex> lk(s.evalMu);
    s.recentEvals.clear();
}

}  // namespace gdia::filter_svc
