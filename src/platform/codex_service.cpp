#include "platform/codex_store.h"

#include <windows.h>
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

namespace gdia::codex {
namespace {

using Clock = std::chrono::steady_clock;
constexpr size_t kPreviewQueue = 48;

std::string currentLanguage() {
    wchar_t path[MAX_PATH]{};
    if (SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, SHGFP_TYPE_CURRENT, path) != S_OK) return "EN";
    const auto fileName = std::wstring(path) + L"\\My Games\\Grim Dawn\\Settings\\options.txt";
    FILE* file = _wfopen(fileName.c_str(), L"rb");
    if (!file) return "EN";
    char line[1024];
    std::string result = "EN";
    const std::pair<const char*, const char*> languages[] = {
        {"chinese", "ZH"}, {"simplified chinese", "ZH"}, {"czech", "CS"}, {"german", "DE"},
        {"spanish", "ES"}, {"french", "FR"}, {"italian", "IT"}, {"japanese", "JA"},
        {"korean", "KO"}, {"polish", "PL"}, {"portuguese", "PT"}, {"brazilian", "PT"},
        {"russian", "RU"}, {"vietnamese", "VI"},
    };
    while (fgets(line, sizeof(line), file)) {
        const auto option = canonical(line);
        if (option.compare(0, 8, "language") != 0) continue;
        const auto first = option.find('"'), last = option.rfind('"');
        if (first == option.npos || first == last) continue;
        const auto name = option.substr(first + 1, last - first - 1);
        for (const auto& [language, code] : languages) if (name == language) result = code;
        break;
    }
    fclose(file);
    return result;
}

bool localMod(const std::string& mod) {
    return !mod.empty() && mod != "." && mod != ".." &&
           mod.find_first_of("\\/:*?\"<>|") == std::string::npos;
}

void readTags(const std::string& path, Tags& tags) {
    arc::scanText(path, [&](std::string_view, std::string_view contents) {
        addTags(tags, contents);
    });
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
    std::string requestedPreview;
    std::string worldSource;
    std::deque<PreviewTask> jobs;
    std::unordered_set<std::string> inFlight;
    std::vector<std::pair<std::string, std::vector<TextLine>>> results;
    std::atomic<uint64_t> queryGeneration{0};
    bool opening = false, queryPending = false, started = false, canPreview = false, hasWorldSource = false;
    bool assetsChanged = false;
};

std::atomic<Bus*> g_bus{nullptr};

// GDIB 随游戏进程加载，钩子与查询线程均存活到进程退出。
Bus& bus() {
    static auto* instance = [] {
        auto* created = new Bus;
        g_bus.store(created, std::memory_order_release);
        return created;
    }();
    return *instance;
}

std::string makeStamp(const Config& config, const std::string& language) {
    return config.mod + "|" + language + "\n" + platform::buildCodexDataStamp();
}

bool sourceMatches(const Bus& b, const std::string& mod) {
    return b.hasWorldSource && b.worldSource == canonical(mod);
}

void worker(Bus& b) {
    std::unique_ptr<Database> db;
    Config active;
    std::string stamp;
    uint64_t epoch = 0, ownershipVersion = 0;
    int ownershipMode = -1;
    auto nextStamp = Clock::now() + std::chrono::seconds(5);
    auto nextFill = Clock::time_point{};
    for (;;) {
        Config config;
        Request request;
        std::string priority;
        decltype(b.results) results;
        bool opening, query, fill;
        uint64_t generation;
        {
            std::unique_lock<std::mutex> lock(b.mutex);
            const auto deadline = b.state.bulk && b.inFlight.size() < kPreviewQueue / 2 ?
                                  std::min(nextStamp, nextFill) : nextStamp;
            b.event.wait_until(lock, deadline, [&] {
                return b.opening || b.queryPending || !b.results.empty() || !b.requestedPreview.empty() ||
                       (b.state.bulk && b.inFlight.size() < kPreviewQueue / 2 && Clock::now() >= nextFill);
            });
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
            priority.swap(b.requestedPreview);
            results.swap(b.results);
            fill = b.state.bulk && b.inFlight.size() < kPreviewQueue / 2 && Clock::now() >= nextFill;
        }
        if (opening) {
            const auto started = Clock::now();
            active = std::move(config);
            const auto lang = currentLanguage();
            stamp = makeStamp(active, lang);
            db = std::make_unique<Database>();
            bool ok = db->open(active.cacheDir + "\\codex.db");
            if (ok && (active.rebuild || !db->matches(stamp))) {
                Catalog catalog;
                ok = loadCatalog(active.root, lang, active.mod, catalog) &&
                     stamp == makeStamp(active, currentLanguage()) && db->replace(catalog, stamp);
                if (ok)
                    logf("图鉴：索引完成，%zu 条图鉴记录，%zu 个词缀池引用，%zu 个池内条目，%.0fms",
                         catalog.entries.size(), catalog.pools.size(), catalog.members.size(),
                         std::chrono::duration<double, std::milli>(Clock::now() - started).count());
            }
            ownershipMode = -1;
            if (!ok) {
                db.reset();
                logf("图鉴：读取资料或写入本地图鉴索引失败");
            }
            {
                std::lock_guard<std::mutex> lock(b.mutex);
                if (epoch == b.state.epoch) {
                    b.state.status = ok ? Status::Ready : Status::Error;
                    b.queryPending = ok;
                }
            }
            nextStamp = Clock::now() + std::chrono::seconds(5);
            continue;
        }
        if (Clock::now() >= nextStamp) {
            nextStamp = Clock::now() + std::chrono::seconds(5);
            if (db && stamp != makeStamp(active, currentLanguage())) {
                std::lock_guard<std::mutex> lock(b.mutex);
                if (epoch == b.state.epoch) {
                    b.state.outdated = true;
                    b.assetsChanged = true;
                    b.canPreview = false;
                    b.state.bulk = false;
                    b.jobs.clear();
                    b.inFlight.clear();
                }
            }
        }
        if (!db) continue;

        bool written = false;
        if (!results.empty()) {
            written = db->writePreviews(stamp, results);
            std::lock_guard<std::mutex> lock(b.mutex);
            if (epoch != b.state.epoch) continue;
            for (const auto& entry : results) b.inFlight.erase(entry.first);
            if (written) {
                ++b.state.revision;
            } else {
                b.state.bulk = false;
                b.jobs.clear();
                b.inFlight.clear();
                b.canPreview = false;
                logf("图鉴：原生范围写入未完成");
            }
        }
        if (!priority.empty() || fill) {
            if (fill) nextFill = Clock::now() + std::chrono::milliseconds(150);
            std::vector<PreviewTask> jobs;
            bool ok = priority.empty() || db->pending(priority, 1, jobs);
            size_t count = jobs.size();
            if (ok && fill) ok = db->pending({}, kPreviewQueue, jobs);
            std::lock_guard<std::mutex> lock(b.mutex);
            if (epoch != b.state.epoch || b.state.outdated || !b.canPreview ||
                !sourceMatches(b, b.config.mod)) continue;
            if (!ok) b.state.bulk = false;
            if (!ok || !b.state.bulk) jobs.resize(count);
            for (size_t i = 0; i < jobs.size() && b.inFlight.size() < kPreviewQueue; ++i) {
                auto& job = jobs[i];
                if (!b.inFlight.insert(job.path).second) continue;
                job.epoch = epoch;
                if (i < count) b.jobs.push_front(std::move(job));
                else b.jobs.push_back(std::move(job));
            }
            if (fill && jobs.size() == count && b.inFlight.empty()) b.state.bulk = false;
        }
        if ((!query && !written) || !request.seq) continue;
        const int mode = request.hardcore ? 1 : 0;
        bool ok = true;
        if (ownershipMode != mode || ownershipVersion != request.version) {
            const auto items = lib::snapshot(&ownershipVersion);
            static const ItemList empty;
            ok = db->setOwnership(items ? *items : empty, request.hardcore);
            if (ok) ownershipMode = mode;
        }
        auto page = std::make_shared<Page>();
        ok = ok && db->read(request.query, *page, &stamp, [&] {
            return b.queryGeneration.load(std::memory_order_relaxed) != generation;
        });
        std::lock_guard<std::mutex> lock(b.mutex);
        if (epoch != b.state.epoch || request.seq != b.request.seq) continue;
        if (!ok) {
            b.state.status = Status::Error;
            b.state.bulk = false;
            b.jobs.clear();
            b.inFlight.clear();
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
    std::vector<std::string> dirs{root};
    for (const auto& dir : platform::expansionDirs(root)) dirs.push_back(root + "\\" + dir);
    const auto localized = root + "\\resources\\Text_" + language + ".arc";
    for (const auto& dir : dirs) readTags(dir + "\\resources\\Text_EN.arc", tags);
    if (language != "EN") {
        readTags(localized, tags);
        for (size_t i = 1; i < dirs.size(); ++i) readTags(dirs[i] + "\\resources\\Text_" + language + ".arc", tags);
    }
    for (const auto& dir : overlays) {
        readTags(root + "\\" + dir + "\\resources\\Text_EN.arc", tags);
        if (language != "EN") readTags(root + "\\" + dir + "\\resources\\Text_" + language + ".arc", tags);
    }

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
    WIN32_FIND_DATAA entry{};
    const auto base = root + "\\mods\\";
    HANDLE search = FindFirstFileA((base + "*").c_str(), &entry);
    if (search == INVALID_HANDLE_VALUE) return mods;
    do {
        if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !localMod(entry.cFileName)) continue;
        const auto dbPath = base + entry.cFileName + "\\database\\*.arz";
        WIN32_FIND_DATAA file{};
        HANDLE database = FindFirstFileA(dbPath.c_str(), &file);
        if (database != INVALID_HANDLE_VALUE) {
            mods.emplace_back(entry.cFileName);
            FindClose(database);
        }
    } while (FindNextFileA(search, &entry));
    FindClose(search);
    std::sort(mods.begin(), mods.end());
    return mods;
}

State state() {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    return b.state;
}

bool catalogStarted() {
    return g_bus.load(std::memory_order_acquire) != nullptr;
}

void setWorldSource(std::string mod) {
    auto& b = bus();
    mod = canonical(mod);
    if (mod == "main" || mod == "grimdawn" || mod == "grim dawn" || mod == "campaign") mod.clear();
    std::lock_guard<std::mutex> lock(b.mutex);
    if (b.hasWorldSource && b.worldSource == mod) return;
    b.hasWorldSource = true;
    b.worldSource = std::move(mod);
    if (sourceMatches(b, b.config.mod)) return;
    b.state.bulk = false;
    b.requestedPreview.clear();
    for (const auto& job : b.jobs) b.inFlight.erase(job.path);
    b.jobs.clear();
}

bool sameWorldSource(const std::string& mod) {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    return b.canPreview && sourceMatches(b, mod);
}

void openCatalog(const std::string& root, const std::string& cacheDir, bool rebuild, const std::string& mod) {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    if (!rebuild && b.state.status != Status::Idle && b.config.mod == mod) return;
    if (root.empty() || cacheDir.empty()) return;
    b.config = {root, cacheDir, localMod(mod) ? mod : std::string{}, rebuild};
    b.queryGeneration.fetch_add(1, std::memory_order_relaxed);
    b.state = {Status::Loading, 0, b.state.epoch + 1, 0, false, false, {}};
    b.canPreview = !b.assetsChanged;
    b.opening = true;
    b.jobs.clear();
    b.inFlight.clear();
    b.results.clear();
    b.requestedPreview.clear();
    if (!b.started) {
        b.started = true;
        std::thread(worker, std::ref(b)).detach();
    }
    b.event.notify_one();
}

void requestPage(Query query, uint64_t seq, uint64_t version, bool hardcore) {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    b.request = {std::move(query), seq, version, hardcore};
    b.queryGeneration.fetch_add(1, std::memory_order_relaxed);
    b.queryPending = true;
    b.event.notify_one();
}

void requestPreview(const std::string& path) {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    if (b.state.status != Status::Ready || !b.canPreview || b.state.outdated ||
        !sourceMatches(b, b.config.mod)) return;
    b.requestedPreview = path;
    if (auto job = std::find_if(b.jobs.begin(), b.jobs.end(), [&](const auto& t) { return t.path == path; });
        job != b.jobs.end()) std::rotate(b.jobs.begin(), job, std::next(job));
    b.event.notify_one();
}

void enableBulk(bool enabled) {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    b.state.bulk = enabled && b.canPreview && b.state.status == Status::Ready && !b.state.outdated &&
                   sourceMatches(b, b.config.mod);
    if (!b.state.bulk) {
        for (const auto& job : b.jobs) b.inFlight.erase(job.path);
        b.jobs.clear();
    }
    b.event.notify_one();
}

bool bulkActive() {
    auto* b = g_bus.load(std::memory_order_acquire);
    if (!b) return false;
    std::lock_guard<std::mutex> lock(b->mutex);
    return b->state.bulk;
}

bool previewPending() {
    auto* b = g_bus.load(std::memory_order_acquire);
    if (!b) return false;
    std::lock_guard<std::mutex> lock(b->mutex);
    return !b->jobs.empty();
}

bool takePreview(PreviewTask& task, unsigned maxObjects) {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    if (b.jobs.empty() || b.jobs.front().objects() > maxObjects || !sourceMatches(b, b.config.mod)) return false;
    task = std::move(b.jobs.front());
    b.jobs.pop_front();
    return true;
}

void finishPreview(PreviewTask task, std::vector<TextLine> lines) {
    auto& b = bus();
    std::lock_guard<std::mutex> lock(b.mutex);
    if (task.epoch != b.state.epoch || b.state.outdated) return;
    b.results.emplace_back(std::move(task.path), std::move(lines));
    b.event.notify_one();
}

}  // namespace gdia::codex
