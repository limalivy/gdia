#include "platform/codex_store.h"

#include <windows.h>
#include <share.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>

#include "core/library.h"
#include "platform/arc.h"
#include "platform/arz.h"
#include "platform/log.h"
#include "platform/paths.h"
#include "platform/win_utf8.h"

namespace gdia::codex {
namespace {

using Clock = std::chrono::steady_clock;

struct LanguagePref {
    std::string code = "EN";
    std::string rawName;
    std::string locPath;
};

std::mutex g_runtimeLangMutex;
bool g_hasRuntimeLang = false;
LanguagePref g_runtimeLang;

std::string codeFromLanguageName(std::string_view rawName) {
    const std::pair<const char*, const char*> languages[] = {
        {"english", "EN"},
        {"chinese", "ZH"}, {"simplified chinese", "ZH"}, {"traditional chinese", "ZH"},
        {"czech", "CS"}, {"čeština", "CS"},
        {"german", "DE"}, {"deutsch", "DE"},
        {"spanish", "ES"}, {"español", "ES"},
        {"french", "FR"}, {"français", "FR"},
        {"italian", "IT"}, {"italiano", "IT"},
        {"japanese", "JA"}, {"日本語", "JA"},
        {"korean", "KO"}, {"한국어", "KO"},
        {"polish", "PL"}, {"polski", "PL"},
        {"portuguese", "PT"}, {"português", "PT"}, {"brazilian", "PT"},
        {"russian", "RU"}, {"русский", "RU"},
        {"vietnamese", "VI"}, {"tiếng việt", "VI"},
    };
    const auto name = canonical(rawName);
    for (const auto& [language, code] : languages) {
        if (name == language) return code;
    }
    if (name.find("chinese") != name.npos || name.find("中文") != name.npos ||
        name.find("简") != name.npos || name.find("繁") != name.npos ||
        name.find("汉化") != name.npos || name.find("漢化") != name.npos) {
        return "ZH";
    }
    return "EN";
}

std::string codeFromLocPath(std::string_view locPath) {
    const std::string low = canonical(locPath);
    if (low.size() >= 7 && low.compare(0, 5, "text_") == 0) {
        std::string tail = low.substr(5);
        if (tail.size() > 4 && tail.compare(tail.size() - 4, 4, ".arc") == 0) tail.resize(tail.size() - 4);
        if (tail.size() >= 2 && tail.size() <= 4) {
            bool allAlpha = true;
            for (char& ch : tail) {
                if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
                else { allAlpha = false; break; }
            }
            if (allAlpha) return tail;
        }
    }
    return {};
}

LanguagePref currentLanguagePref() {
    {
        std::lock_guard<std::mutex> lock(g_runtimeLangMutex);
        if (g_hasRuntimeLang) return g_runtimeLang;
    }
    LanguagePref pref;
    wchar_t path[MAX_PATH]{};
    if (SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, SHGFP_TYPE_CURRENT, path) != S_OK) return pref;
    const auto fileName = std::wstring(path) + L"\\My Games\\Grim Dawn\\Settings\\options.txt";
    FILE* file = _wfopen(fileName.c_str(), L"rb");
    if (!file) return pref;
    char line[1024];
    while (fgets(line, sizeof(line), file)) {
        std::string_view sv(line);
        while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
        const auto option = canonical(sv);
        if (option.compare(0, 8, "language") != 0) continue;
        if (option.size() > 8 && option[8] != ' ' && option[8] != '\t' && option[8] != '=') continue;
        const auto first = sv.find('"'), last = sv.rfind('"');
        if (first == sv.npos || first == last) continue;
        pref.rawName = std::string(sv.substr(first + 1, last - first - 1));
        pref.code = codeFromLanguageName(pref.rawName);
        break;
    }
    fclose(file);
    return pref;
}

std::string wideToUtf8(const wchar_t* ws) {
    return platform::win_utf8::toUtf8(ws);
}

bool readFileUtf8(const std::string& path, std::string& out) {
    const std::wstring w = platform::pathToWide(path);
    FILE* f = w.empty() ? nullptr : _wfsopen(w.c_str(), L"rb", _SH_DENYNO);
    if (!f) return false;
    _fseeki64(f, 0, SEEK_END);
    const int64_t sz = _ftelli64(f);
    if (sz < 0 || sz > 32LL * 1024 * 1024) { fclose(f); return false; }
    _fseeki64(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(sz));
    const bool ok = sz == 0 || fread(&out[0], 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

// 解析 language.def 中的 language= 值（剥离 UTF-8 BOM 并裁剪 '=' 两侧空白）
std::string parseLanguageDef(std::string_view contents) {
    if (contents.size() >= 3 && contents.compare(0, 3, "\xef\xbb\xbf") == 0) contents.remove_prefix(3);
    size_t p = 0;
    while (p < contents.size()) {
        size_t e = contents.find_first_of("\r\n", p);
        if (e == contents.npos) e = contents.size();
        std::string_view ln = contents.substr(p, e - p);
        while (!ln.empty() && (ln.front() == ' ' || ln.front() == '\t')) ln.remove_prefix(1);
        const auto eq = ln.find('=');
        if (eq != ln.npos) {
            std::string_view k = ln.substr(0, eq);
            while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.remove_suffix(1);
            if (canonical(k) == "language") {
                std::string_view val = ln.substr(eq + 1);
                while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
                while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.remove_suffix(1);
                return canonical(val);
            }
        }
        p = (e < contents.size() && contents[e] == '\r' && e + 1 < contents.size() && contents[e + 1] == '\n')
                ? (e + 2)
                : (e + 1);
    }
    return {};
}

// 文本文件叠加顺序：原版 tags_* 先加载，资料片 tagsgdx1/2/3 后覆盖
int tagFileOrder(std::string_view name) {
    const std::string low = canonical(name);
    if (low.find("tagsgdx3") != std::string::npos || low.find("foa/") != std::string::npos) return 30;
    if (low.find("tagsgdx2") != std::string::npos || low.find("fg/") != std::string::npos) return 20;
    if (low.find("tagsgdx1") != std::string::npos || low.find("aom/") != std::string::npos) return 10;
    return 0;
}

void applySortedTexts(std::vector<std::pair<std::string, std::string>>& texts, Tags& tags) {
    std::sort(texts.begin(), texts.end(), [](const auto& a, const auto& b) {
        const int oa = tagFileOrder(a.first), ob = tagFileOrder(b.first);
        return oa != ob ? oa < ob : canonical(a.first) < canonical(b.first);
    });
    for (const auto& [_, txt] : texts) addTags(tags, txt);
}

bool fileExists(const std::string& path) {
    const std::wstring w = platform::pathToWide(path);
    if (w.empty()) return false;
    const DWORD attr = GetFileAttributesW(w.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

void removeDbAndSidecars(const std::string& dbPath) {
    for (const char* suf : {"", "-wal", "-shm", "-journal"}) {
        const std::wstring w = platform::pathToWide(dbPath + suf);
        if (!w.empty()) DeleteFileW(w.c_str());
    }
}

bool localMod(const std::string& mod) {
    return !mod.empty() && mod != "." && mod != ".." &&
           mod.find_first_of("\\/:*?\"<>|") == std::string::npos;
}

bool readTags(const std::string& path, Tags& tags, bool required = false) {
    if (!fileExists(path)) return !required;
    return arc::scanText(path, [&](std::string_view, std::string_view contents) {
        addTags(tags, contents);
    });
}

// 扫描 <GameDir>\localization\*.zip 与解压目录 localization\<dir>\，匹配 options.txt 语言名并叠加词条
bool loadLocalizationZipTags(const std::string& root, const LanguagePref& pref, Tags& tags) {
    if (pref.rawName.empty()) return true;
    const std::string target = canonical(pref.rawName);
    if (target.empty()) return true;

    // 统一先转成 UTF-8 根路径，避免 CP_ACP 根路径与 UTF-8 文件名混拼乱码
    const std::string locDir = platform::pathToUtf8(root) + "\\localization";

    // 1) 压缩包形式：localization\*.zip（含英文彩虹补丁及社区汉化包）
    const std::wstring wpat = platform::pathToWide(locDir + "\\*.zip");
    if (!wpat.empty()) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            std::vector<std::string> zips;
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                const std::string nm = wideToUtf8(fd.cFileName);
                if (!nm.empty()) zips.push_back(locDir + "\\" + nm);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            std::sort(zips.begin(), zips.end());

            for (const auto& zp : zips) {
                std::string defLang;
                std::vector<std::pair<std::string, std::string>> texts;
                if (!arc::scanZipText(zp, [&](std::string_view entryName, std::string_view contents) {
                        const auto low = canonical(entryName);
                        if (low.size() >= 12 && low.substr(low.size() - 12) == "language.def") {
                            defLang = parseLanguageDef(contents);
                        } else if (low.size() >= 4 && low.substr(low.size() - 4) == ".txt") {
                            texts.emplace_back(std::string(entryName), std::string(contents));
                        }
                    })) {
                    continue;
                }
                if (!defLang.empty() && defLang == target) {
                    applySortedTexts(texts, tags);
                    logf("图鉴：已加载社区语言包 %s (%s, %zu 个文本文件)", zp.c_str(), pref.rawName.c_str(), texts.size());
                    return true;
                }
            }
        }
    }

    // 2) 解压目录形式：localization\<dir>\language.def + *.txt
    const std::wstring wdpat = platform::pathToWide(locDir + "\\*");
    if (!wdpat.empty()) {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(wdpat.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            std::vector<std::string> dirs;
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
                const std::string nm = wideToUtf8(fd.cFileName);
                if (!nm.empty()) dirs.push_back(locDir + "\\" + nm);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
            std::sort(dirs.begin(), dirs.end());

            for (const auto& dp : dirs) {
                std::string defContent;
                if (!readFileUtf8(dp + "\\language.def", defContent)) continue;
                if (parseLanguageDef(defContent) != target) continue;
                std::vector<std::pair<std::string, std::string>> texts;
                const std::wstring wtpat = platform::pathToWide(dp + "\\*.txt");
                WIN32_FIND_DATAW tfd{};
                HANDLE th = wtpat.empty() ? INVALID_HANDLE_VALUE : FindFirstFileW(wtpat.c_str(), &tfd);
                if (th != INVALID_HANDLE_VALUE) {
                    do {
                        if (tfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                        const std::string tnm = wideToUtf8(tfd.cFileName);
                        std::string body;
                        if (!tnm.empty() && readFileUtf8(dp + "\\" + tnm, body))
                            texts.emplace_back(tnm, std::move(body));
                    } while (FindNextFileW(th, &tfd));
                    FindClose(th);
                }
                applySortedTexts(texts, tags);
                logf("图鉴：已加载解压语言目录 %s (%s, %zu 个文本文件)", dp.c_str(), pref.rawName.c_str(), texts.size());
                return true;
            }
        }
    }
    return true;
}

struct Config {
    std::string root, cacheDir, mod;
    bool rebuild = false;
};

struct Request {
    Query query;
    uint64_t seq = 0, version = 0;
    bool hardcore = false;
};

struct Bus {
    std::mutex mutex;
    std::condition_variable event;
    Config config;
    Request request;
    State state;
    std::atomic<uint64_t> queryGeneration{0};
    std::function<void(const std::string&, uint64_t)> onCatalogReady;
    std::thread workerThread;
    bool opening = false, queryPending = false, started = false, stopping = false;
};

std::atomic<Bus*> g_bus{nullptr};

// GDIB 随游戏进程加载，Bus 堆分配避免进程退出时析构竞态；支持显式 shutdown() 优雅回收线程。
Bus& bus() {
    static auto* instance = [] {
        auto* created = new Bus;
        g_bus.store(created, std::memory_order_release);
        return created;
    }();
    return *instance;
}

std::string makeStamp(const Config& config, const LanguagePref& pref) {
    return config.mod + "|" + pref.code + "|" + canonical(pref.rawName) + "|" + canonical(pref.locPath) + "\n" +
           platform::buildCodexDataStamp();
}

void worker(Bus& b) {
    std::unique_ptr<Database> db;
    Config active;
    std::string stamp;
    uint64_t epoch = 0, ownershipVersion = 0;
    int ownershipMode = -1;
    auto nextStamp = Clock::now() + std::chrono::seconds(5);
    for (;;) {
        Config config;
        Request request;
        bool opening, query;
        uint64_t generation;
        {
            std::unique_lock<std::mutex> lock(b.mutex);
            b.event.wait_until(lock, nextStamp, [&] {
                return b.stopping || b.opening || b.queryPending;
            });
            if (b.stopping) break;
            opening = b.opening;
            b.opening = false;
            if (opening) {
                config = b.config;
                epoch = b.state.epoch;
            }
            query = b.queryPending && b.request.seq;
            b.queryPending = false;
            request = b.request;
            generation = b.queryGeneration.load(std::memory_order_relaxed);
        }
        if (opening) {
            const auto started = Clock::now();
            active = std::move(config);
            const auto pref = currentLanguagePref();
            stamp = makeStamp(active, pref);
            const std::string dbPath = active.cacheDir + "\\codex.db";
            db.reset();

            bool needRebuild = active.rebuild;
            bool ok = false;
            if (!needRebuild) {
                db = std::make_unique<Database>();
                if (db->open(dbPath) && db->matches(stamp)) {
                    ok = true;
                } else {
                    db.reset();
                    needRebuild = true;
                }
            }
            if (needRebuild) {
                Catalog catalog;
                const std::string tmpPath = dbPath + ".rebuild.tmp";
                removeDbAndSidecars(tmpPath);
                ok = loadCatalog(active.root, pref.code, active.mod, catalog) &&
                     stamp == makeStamp(active, currentLanguagePref());
                if (ok) {
                    auto tmpDb = std::make_unique<Database>();
                    ok = tmpDb->open(tmpPath) && tmpDb->replace(catalog, stamp);
                    tmpDb.reset();
                }
                if (ok) {
                    removeDbAndSidecars(dbPath);
                    const std::wstring wtmp = platform::pathToWide(tmpPath);
                    const std::wstring wdst = platform::pathToWide(dbPath);
                    ok = !wtmp.empty() && !wdst.empty() &&
                         MoveFileExW(wtmp.c_str(), wdst.c_str(),
                                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
                    removeDbAndSidecars(tmpPath);
                } else {
                    removeDbAndSidecars(tmpPath);
                }
                if (ok) {
                    db = std::make_unique<Database>();
                    ok = db->open(dbPath);
                }
                if (ok) {
                    logf("图鉴：索引完成，%zu 条图鉴记录，%zu 个词缀池引用，%zu 个池内条目，%.0fms",
                         catalog.entries.size(), catalog.pools.size(), catalog.members.size(),
                         std::chrono::duration<double, std::milli>(Clock::now() - started).count());
                }
            }
            ownershipMode = -1;
            ownershipVersion = 0;
            if (!ok) {
                db.reset();
                logf("图鉴：读取资料或写入本地图鉴索引失败");
            }
            std::function<void(const std::string&, uint64_t)> readyCb;
            {
                std::lock_guard<std::mutex> lock(b.mutex);
                if (epoch == b.state.epoch) {
                    b.state.status = ok ? Status::Ready : Status::Error;
                    b.queryPending = ok;
                    if (ok) readyCb = b.onCatalogReady;
                }
            }
            if (ok && readyCb) readyCb(dbPath, epoch);
            nextStamp = Clock::now() + std::chrono::seconds(5);
            continue;
        }
        if (Clock::now() >= nextStamp) {
            nextStamp = Clock::now() + std::chrono::seconds(5);
            if (db && stamp != makeStamp(active, currentLanguagePref())) {
                std::lock_guard<std::mutex> lock(b.mutex);
                if (epoch == b.state.epoch) {
                    b.state.outdated = true;
                }
            }
        }
        if (!db || !query || !request.seq) continue;
        const int mode = request.hardcore ? 1 : 0;
        bool ok = true;
        if (ownershipMode != mode || ownershipVersion < request.version) {
            uint64_t snapVer = 0;
            const auto items = lib::snapshot(&snapVer);
            static const ItemList empty;
            ok = db->setOwnership(items ? *items : empty, request.hardcore, active.mod);
            if (ok) {
                ownershipMode = mode;
                ownershipVersion = snapVer;
            }
        }
        auto page = std::make_shared<Page>();
        ok = ok && db->read(request.query, *page, &stamp, [&] {
            return b.queryGeneration.load(std::memory_order_relaxed) != generation;
        });
        std::lock_guard<std::mutex> lock(b.mutex);
        if (epoch != b.state.epoch || request.seq != b.request.seq) continue;
        if (!ok) {
            b.state.status = Status::Error;
            logf("图鉴：查询本地索引失败");
        } else if (request.seq == b.request.seq) {
            b.state.seq = request.seq;
            b.state.page = std::move(page);
        }
    }
}

}  // namespace

bool loadCatalog(const std::string& root, const std::string& language, const std::string& mod, Catalog& result) {
    Tags tags;
    std::vector<std::string> overlays;
    if (localMod(mod)) overlays.push_back("mods\\" + mod);
    std::vector<std::string> dirs;
    for (const auto& dir : platform::survivalDirs(root)) dirs.push_back(root + "\\" + dir);
    const size_t baseIdx = dirs.size();
    dirs.push_back(root);
    for (const auto& dir : platform::expansionDirs(root)) dirs.push_back(root + "\\" + dir);

    // 严格分层（对齐 IAGD ParsingService.cs）：
    // 第一层：全部英文回退（试炼场 -> 本体 -> 资料片 -> MOD Text_EN.arc），确保英文 MOD 不会覆盖后续本地化翻译
    for (size_t i = 0; i < dirs.size(); ++i) {
        if (!readTags(dirs[i] + "\\resources\\Text_EN.arc", tags, i == baseIdx)) return false;
    }
    // 测试服中文包尚未收录这些词条。只替换本体和资料片已有的英文回退，
    // 后续 Mod 英文、官方中文及社区语言包仍按原顺序覆盖，显式空值也保留。
    if (language == "ZH") {
        static constexpr std::pair<const char*, const char*> fallback[] = {
            {"taggdx3weaponmelee2hb319", "灭绝者长矛"},
            {"taggdx3weaponmelee2hb320", "碎霜之刃"},
            {"taggdx3weaponswordb304", "战骨黑刃"},
            {"taggdx3weaponswordb305", "战骨黑曜石之刃"},
            {"taggdx3headc304", "克鲁尔之冠"},
            {"taggdx3headd322", "克鲁尔的禁锢之冠"},
            {"taggdx3headd322desc", "“这位传奇的战骨兽人酋长试图摆脱死亡的束缚，却在死后戴上了枷锁。”"},
            {"taggdx3itemskilld381", "克鲁尔的仪式"},
            {"taggdx3itemskilld381desc", "克鲁尔的黑暗仪式让你的肉身重焕生机，但你的灵魂又将付出怎样的代价？"},
            {"tagrelicskillc003bdesc", "这门凶狠的技法让敌人血流不止，在痛苦中慢慢死去。^o将浴血用作默认武器攻击时，会造成额外伤害。"},
            {"taggdx2relicskillc201bdesc", "烈焰随你的攻击喷涌而出，焚尽沿途的一切。^o可由所有默认武器攻击触发。"},
            {"taggdx3itemawakenedsetc104name", "觉醒 法师领主"},
            {"taggdx3itemawakenedsetc106name", "觉醒 光明盛装"},
            {"taggdx3itemawakenedsetc203name", "觉醒 腐败之焰"},
            {"taggdx3npc_areah_52", "诗人玛拉塔斯卡"},
        };
        for (const auto& [key, value] : fallback) {
            auto it = tags.find(key);
            if (it != tags.end() && !it->second.empty()) it->second = value;
        }
    }
    for (const auto& dir : overlays) {
        if (!readTags(root + "\\" + dir + "\\resources\\Text_EN.arc", tags, false)) return false;
    }

    // 第二层：全部目标语言官方包（本体 -> DLC -> MOD Text_<lang>.arc）
    if (language != "EN") {
        for (const auto& d : dirs) {
            if (!readTags(d + "\\resources\\Text_" + language + ".arc", tags, false)) return false;
        }
        for (const auto& dir : overlays) {
            if (!readTags(root + "\\" + dir + "\\resources\\Text_" + language + ".arc", tags, false)) return false;
        }
    }

    // 第三层：社区语言包（localization\*.zip 与解压目录，含中文汉化及英文彩虹补丁），最高优先级叠加
    const auto pref = currentLanguagePref();
    if (pref.code == language) loadLocalizationZipTags(root, pref, tags);

    Builder builder(tags, language == "ZH");
    if (!arz::scan(root, overlays, [&](std::string_view name, std::string_view cls, const arz::RecordReader& read) {
            auto path = canonical(name);
            if (!wantsRecord(path, cls)) return;
            Fields fields;
            read([&](std::string_view key, std::string_view value, double number, bool textual, unsigned index) {
                const std::string field(key);
                if (textual) {
                    auto& values = fields.strings[field];
                    if (index >= values.size()) values.resize(index + 1);
                    values[index] = value;
                } else {
                    auto& values = fields.numbers[field];
                    if (index >= values.size()) values.resize(index + 1);
                    values[index] = number;
                }
            });
            builder.add(std::move(path), cls, fields);
        })) return false;
    result = builder.finish();
    return !result.entries.empty();
}

std::vector<std::string> installedMods(const std::string& root) {
    std::vector<std::string> mods;
    const std::string base = platform::pathToUtf8(root) + "\\mods\\";
    const std::wstring wpat = platform::pathToWide(base + "*");
    if (wpat.empty()) return mods;
    WIN32_FIND_DATAW entry{};
    HANDLE search = FindFirstFileW(wpat.c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) return mods;
    do {
        if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        const std::string nm = wideToUtf8(entry.cFileName);
        if (!localMod(nm)) continue;
        const std::wstring wdb = platform::pathToWide(base + nm + "\\database\\*.arz");
        WIN32_FIND_DATAW file{};
        HANDLE database = wdb.empty() ? INVALID_HANDLE_VALUE : FindFirstFileW(wdb.c_str(), &file);
        if (database != INVALID_HANDLE_VALUE) {
            mods.emplace_back(nm);
            FindClose(database);
        }
    } while (FindNextFileW(search, &entry));
    FindClose(search);
    std::sort(mods.begin(), mods.end());
    return mods;
}

State state() {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    return b.state;
}

std::string runtimeCatalogStamp(const std::string& mod) {
    return makeStamp(Config{"", "", mod, false}, currentLanguagePref());
}

bool catalogStarted() {
    return g_bus.load(std::memory_order_acquire) != nullptr;
}

void setOnCatalogReady(std::function<void(const std::string& dbPath, uint64_t epoch)> cb) {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    b.onCatalogReady = std::move(cb);
}

void shutdown() {
    Bus* b = g_bus.load(std::memory_order_acquire);
    if (!b) return;
    std::thread th;
    {
        std::lock_guard<std::mutex> lock(b->mutex);
        if (!b->started) return;
        b->stopping = true;
        b->queryGeneration.fetch_add(1, std::memory_order_relaxed);
        th = std::move(b->workerThread);
        b->started = false;
    }
    b->event.notify_all();
    if (th.joinable()) th.join();
}

void openCatalog(const std::string& root, const std::string& cacheDir, bool rebuild, const std::string& mod) {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    if (!rebuild && b.state.status != Status::Idle && b.config.mod == mod) return;
    if (root.empty() || cacheDir.empty()) return;
    b.config = {root, cacheDir, localMod(mod) ? mod : std::string{}, rebuild};
    b.queryGeneration.fetch_add(1, std::memory_order_relaxed);
    b.state = {Status::Loading, 0, b.state.epoch + 1, false, {}};
    b.opening = true;
    if (!b.started) {
        b.stopping = false;
        b.started = true;
        b.workerThread = std::thread(worker, std::ref(b));
    }
    b.event.notify_one();
}

void setRuntimeLanguage(std::string rawName, std::string locPath) {
    LanguagePref next;
    next.rawName = std::move(rawName);
    next.locPath = std::move(locPath);
    const std::string pathCode = codeFromLocPath(next.locPath);
    if (!pathCode.empty() && pathCode != "EN") {
        next.code = pathCode;
    } else {
        next.code = codeFromLanguageName(next.rawName);
    }
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(g_runtimeLangMutex);
        if (!g_hasRuntimeLang || g_runtimeLang.code != next.code ||
            g_runtimeLang.rawName != next.rawName || g_runtimeLang.locPath != next.locPath) {
            g_runtimeLang = next;
            g_hasRuntimeLang = true;
            changed = true;
        }
    }
    if (changed) {
        logf("图鉴：实时同步游戏语言 name='%s' path='%s' -> code=%s",
             next.rawName.c_str(), next.locPath.c_str(), next.code.c_str());
    }
}

void requestPage(Query query, uint64_t seq, uint64_t version, bool hardcore) {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    b.request = {std::move(query), seq, version, hardcore};
    b.queryGeneration.fetch_add(1, std::memory_order_relaxed);
    b.queryPending = true;
    b.event.notify_one();
}

}  // namespace gdia::codex
