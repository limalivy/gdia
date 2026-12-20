// 装备过滤业务编排层：缓存管理、帧初分片库存极值预计算、钩子决策路由。
// 所有游戏内存偏移、累加器布局、品质覆写与光柱清理均已收口至 src/game/ports/，
// 本文件严禁出现任何 kOff 偏移常量、裸内存强转或 game::api() 直调。
#include "game/filter_runtime.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/filter_model.h"
#include "core/library.h"
#include "game/abi/version_spec.h"
#include "game/ports/item_stats_port.h"
#include "game/ports/loot_visual_port.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/pickup_port.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"
#include "gdia.h"
#include "platform/filter_service.h"

namespace gdia::filter_rt {
namespace {

std::atomic<bool> g_hooksActive{false};
std::atomic<bool> g_loggedWrongThread{false};

thread_local bool t_inHookOverride = false;
thread_local bool t_inEvaluate = false;

struct ScopedBool {
    bool& flag;
    bool prev;
    explicit ScopedBool(bool& f) : flag(f), prev(f) { flag = true; }
    ~ScopedBool() { flag = prev; }
    ScopedBool(const ScopedBool&) = delete;
    ScopedBool& operator=(const ScopedBool&) = delete;
};

bool isGameUpdateThread() {
    const LONG tid = InterlockedCompareExchange(&g_updateTid, 0, 0);
    if (tid != 0 && static_cast<DWORD>(tid) == GetCurrentThreadId()) return true;
    if (tid != 0 && !g_loggedWrongThread.exchange(true, std::memory_order_relaxed)) {
        logf("[filter] WARN 过滤钩子在非更新线程被触发 (cur=%lu update=%ld)，已自动透传原版",
             static_cast<unsigned long>(GetCurrentThreadId()), static_cast<long>(tid));
    }
    return false;
}

struct ObjKey {
    uint32_t objId = 0;
    uintptr_t ptr = 0;
    bool operator==(const ObjKey& o) const { return objId == o.objId && ptr == o.ptr; }
};

struct ObjKeyHash {
    size_t operator()(const ObjKey& k) const noexcept {
        size_t h = std::hash<uint32_t>{}(k.objId);
        h ^= std::hash<uintptr_t>{}(k.ptr) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

struct StashPrecomputeTask {
    std::string baseRecord;
    std::string mod;
    bool hardcore = false;
    uint64_t libVer = 0;
    uint64_t filterVer = 0;
    size_t nextItemIdx = 0;
    std::vector<std::shared_ptr<const ItemRecord>> items;
    std::vector<const filter::StatSpec*> specs;
    std::vector<filter::StashStatBounds> partial;
    std::vector<size_t> failedCounts;  // 每个指标的读取失败件数：非零时绝不发布残缺极值
};

// 仅游戏主线程访问的缓存与光柱样式表（受 isGameUpdateThread() 严格保护）
struct RuntimeCache {
    uint64_t worldSessionEpoch = 0;
    long lastWorldAlive = 0;
    void* lastPlayer = nullptr;
    uint64_t filterVer = 0;
    uint64_t libVer = 0;
    uint64_t boundsGen = 0;
    bool hardcore = false;
    std::string activeMod;

    std::unordered_map<ObjKey, filter::FilterDecision, ObjKeyHash> evalByObj;
    std::unordered_map<ObjKey, filter::BeamStyle, ObjKeyHash> appliedBeam;
    std::unordered_map<ObjKey, uint64_t, ObjKeyHash> loggedSigByObj;
    std::unordered_map<std::string, filter::StashStatBounds> stashBoundsByBaseStat;
    std::unordered_map<std::string, float> stashItemStat;
    std::deque<StashPrecomputeTask> pendingTasks;
    std::unordered_set<std::string> queuedBases;

    void resetWorldSession() {
        ++worldSessionEpoch;
        evalByObj.clear();
        appliedBeam.clear();
        loggedSigByObj.clear();
        stashBoundsByBaseStat.clear();
        stashItemStat.clear();
        pendingTasks.clear();
        queuedBases.clear();
    }

    void validateEpoch(uint64_t fver, uint64_t lver, bool hc, const std::string& mod) {
        if (libVer != lver || hardcore != hc || activeMod != mod) {
            stashBoundsByBaseStat.clear();
            pendingTasks.clear();
            queuedBases.clear();
            if (hardcore != hc || activeMod != mod) stashItemStat.clear();
        }
        if (filterVer != fver || libVer != lver || hardcore != hc || activeMod != mod) {
            filterVer = fver;
            libVer = lver;
            hardcore = hc;
            activeMod = mod;
            evalByObj.clear();
        }
        if (evalByObj.size() > 4096) {
            size_t toDrop = evalByObj.size() / 2;
            for (auto it = evalByObj.begin(); it != evalByObj.end() && toDrop > 0; --toDrop) {
                it = evalByObj.erase(it);
            }
        }
        if (loggedSigByObj.size() > 4096) {
            size_t toDrop = loggedSigByObj.size() / 2;
            for (auto it = loggedSigByObj.begin(); it != loggedSigByObj.end() && toDrop > 0; --toDrop) {
                it = loggedSigByObj.erase(it);
            }
        }
        if (stashBoundsByBaseStat.size() > 2048) stashBoundsByBaseStat.clear();
        if (stashItemStat.size() > 16384) stashItemStat.clear();
    }

    void eraseObject(uint32_t objId, const void* item) {
        if (objId == 0) return;
        const ObjKey key{objId, reinterpret_cast<uintptr_t>(item)};
        evalByObj.erase(key);
        appliedBeam.erase(key);
        loggedSigByObj.erase(key);
    }
};

RuntimeCache& cache() {
    static RuntimeCache c;
    return c;
}

uint64_t decisionLogSignature(const filter::FilterDecision& d) {
    uint64_t sig = d.matched ? 1ULL : 0ULL;
    sig |= (d.fromPrecision ? 2ULL : 0ULL);
    sig |= (static_cast<uint64_t>(d.action.visibility) << 4);
    sig |= (static_cast<uint64_t>(d.action.beam) << 8);
    sig |= (static_cast<uint64_t>(d.action.minimap) << 12);
    sig |= (static_cast<uint64_t>(d.action.sound) << 16);
    sig ^= (d.matchedRuleId * 0x9e3779b97f4a7c15ULL);
    return sig;
}

// 单件库存属性缓存键绑定裸装内容摘要，避免冲突切库/恢复后同号不同件命中旧属性值
std::string stashItemStatCacheKey(const ItemRecord& rec, const char* statId) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](const void* data, size_t len) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
    };
    auto mixStr = [&](const std::string& s) {
        const uint32_t n = static_cast<uint32_t>(s.size());
        mix(&n, sizeof(n));
        if (!s.empty()) mix(s.data(), s.size());
    };
    const uint8_t hc = rec.hardcore ? 1u : 0u;
    mix(&hc, sizeof(hc));
    mix(&rec.seed, sizeof(rec.seed));
    mix(&rec.seedRerolls, sizeof(rec.seedRerolls));
    mix(&rec.affixRerolls, sizeof(rec.affixRerolls));
    mixStr(rec.baseRecord);
    mixStr(rec.prefixRecord);
    mixStr(rec.suffixRecord);
    mixStr(rec.modifierRecord);
    mixStr(rec.ascendant1);
    mixStr(rec.ascendant2);
    mixStr(rec.mod);
    char buf[64] = {};
    snprintf(buf, sizeof(buf), "%u|%016llx|", rec.id, static_cast<unsigned long long>(h));
    std::string out(buf);
    if (statId) out += statId;
    return out;
}

filter::StashStatBounds lookupOrQueueStashBounds(
    const std::string& canonicalBase,
    const filter::StatSpec& spec,
    bool hardcore,
    const std::string& activeMod,
    const filter::CompiledProfile* compiled,
    uint64_t filterVer,
    uint64_t libVer) {
    filter::StashStatBounds out{};
    if (canonicalBase.empty() || !spec.id) {
        out.status = filter::StashStatStatus::Unavailable;
        return out;
    }

    auto& c = cache();
    const std::string cacheKey = canonicalBase + "|" + spec.id;
    if (auto cit = c.stashBoundsByBaseStat.find(cacheKey); cit != c.stashBoundsByBaseStat.end()) {
        return cit->second;
    }

    const auto items = filter_svc::stashItemsSameBase(canonicalBase, hardcore, activeMod);
    if (items.empty()) {
        out.status = filter::StashStatStatus::Empty;
        out.count = 0;
        c.stashBoundsByBaseStat.emplace(cacheKey, out);
        return out;
    }

    if (!game::hasCapability(game::abi::CapObjectLifecycle)) {
        out.status = filter::StashStatStatus::Unavailable;
        return out;
    }

    bool allCached = true;
    filter::StashStatBounds bounds{};
    bounds.status = filter::StashStatStatus::Ready;
    for (const auto& rec : items) {
        if (!rec || rec->baseRecord.empty()) continue;
        const std::string itemKey = stashItemStatCacheKey(*rec, spec.id);
        auto it = c.stashItemStat.find(itemKey);
        if (it == c.stashItemStat.end()) {
            allCached = false;
            break;
        }
        const float val = it->second;
        if (bounds.count == 0) {
            bounds.minVal = val;
            bounds.maxVal = val;
        } else {
            if (val < bounds.minVal) bounds.minVal = val;
            if (val > bounds.maxVal) bounds.maxVal = val;
        }
        ++bounds.count;
    }
    if (allCached) {
        if (bounds.count == 0) bounds.status = filter::StashStatStatus::Unavailable;
        c.stashBoundsByBaseStat.emplace(cacheKey, bounds);
        return bounds;
    }

    if (c.queuedBases.insert(canonicalBase).second) {
        StashPrecomputeTask task;
        task.baseRecord = canonicalBase;
        task.mod = activeMod;
        task.hardcore = hardcore;
        task.libVer = libVer;
        task.filterVer = filterVer;
        task.items = items;
        if (compiled) {
            auto sit = compiled->stashBoundSpecsByBase.find(canonicalBase);
            if (sit != compiled->stashBoundSpecsByBase.end()) task.specs = sit->second;
        }
        if (std::find(task.specs.begin(), task.specs.end(), &spec) == task.specs.end()) {
            task.specs.push_back(&spec);
        }
        task.partial.resize(task.specs.size());
        task.failedCounts.assign(task.specs.size(), 0);
        c.pendingTasks.push_back(std::move(task));
    }

    out.status = filter::StashStatStatus::Pending;
    return out;
}

// 帧初分片物化仓库同底材装备极值，避免在掉落 Hook 中同步 CreateItem / 排空待删队列
void stepStashPrecompute(void* player, bool hc, const std::string& activeMod) {
    auto& c = cache();
    if (c.pendingTasks.empty()) return;
    if (!game::ports::canCreateManagedItem()) {
        c.pendingTasks.clear();
        c.queuedBases.clear();
        return;
    }

    constexpr int kMaxItemsPerFrame = 6;
    int budget = kMaxItemsPerFrame;
    bool anyCompleted = false;

    while (!c.pendingTasks.empty() && budget > 0) {
        auto& task = c.pendingTasks.front();
        if (task.hardcore != hc || task.mod != activeMod ||
            task.libVer != c.libVer || task.filterVer != c.filterVer) {
            c.queuedBases.erase(task.baseRecord);
            c.pendingTasks.pop_front();
            continue;
        }
        while (task.nextItemIdx < task.items.size() && budget > 0) {
            const auto& rec = task.items[task.nextItemIdx++];
            if (!rec || rec->baseRecord.empty()) continue;

            bool needCreate = false;
            for (const auto* spec : task.specs) {
                if (!spec || !spec->id) continue;
                if (c.stashItemStat.find(stashItemStatCacheKey(*rec, spec->id)) == c.stashItemStat.end()) {
                    needCreate = true;
                    break;
                }
            }

            if (needCreate) {
                --budget;
                game::ports::ManagedItem temp = game::ports::createTempItem(*rec, /*bareOnly=*/true);
                if (temp && game::isItemEquipment(temp.get())) {
                    game::ports::GameItemView storedView(temp.get(), player, hc, activeMod);
                    for (size_t si = 0; si < task.specs.size(); ++si) {
                        const auto* spec = task.specs[si];
                        if (!spec || !spec->id) continue;
                        const std::string itemKey = stashItemStatCacheKey(*rec, spec->id);
                        float val = 0.0f;
                        bool readable = true;
                        auto it = c.stashItemStat.find(itemKey);
                        if (it != c.stashItemStat.end()) {
                            val = it->second;
                        } else {
                            readable = storedView.tryReadStat(*spec, val);
                            if (readable) c.stashItemStat.emplace(itemKey, val);
                        }
                        if (!readable) {
                            ++task.failedCounts[si];
                            continue;
                        }
                        auto& b = task.partial[si];
                        if (b.count == 0) {
                            b.minVal = val;
                            b.maxVal = val;
                        } else {
                            if (val < b.minVal) b.minVal = val;
                            if (val > b.maxVal) b.maxVal = val;
                        }
                        ++b.count;
                    }
                } else {
                    // 单件物化失败：所有待测指标计失败，防止发布残缺极值误判破纪录（O-11）
                    for (size_t si = 0; si < task.failedCounts.size(); ++si) {
                        ++task.failedCounts[si];
                    }
                }
            } else {
                for (size_t si = 0; si < task.specs.size(); ++si) {
                    const auto* spec = task.specs[si];
                    if (!spec || !spec->id) continue;
                    const float val = c.stashItemStat[stashItemStatCacheKey(*rec, spec->id)];
                    auto& b = task.partial[si];
                    if (b.count == 0) {
                        b.minVal = val;
                        b.maxVal = val;
                    } else {
                        if (val < b.minVal) b.minVal = val;
                        if (val > b.maxVal) b.maxVal = val;
                    }
                    ++b.count;
                }
            }
        }

        if (task.nextItemIdx >= task.items.size()) {
            for (size_t si = 0; si < task.specs.size(); ++si) {
                const auto* spec = task.specs[si];
                if (!spec || !spec->id) continue;
                auto b = task.partial[si];
                // 严格完整样本门槛：任一件同底材库存读取失败时标为 Unavailable，绝不发布残缺极值
                b.status = (task.failedCounts[si] == 0 && b.count > 0)
                               ? filter::StashStatStatus::Ready
                               : filter::StashStatStatus::Unavailable;
                c.stashBoundsByBaseStat[task.baseRecord + "|" + spec->id] = b;
            }
            c.queuedBases.erase(task.baseRecord);
            c.pendingTasks.pop_front();
            anyCompleted = true;
        }
    }

    // 帧初仅在待删队列偏高时小批量排空
    if (game::ports::pendingDeletedCount() >= 64) {
        game::ports::drainDeletedObjects(64);
    }
    if (anyCompleted) {
        ++c.boundsGen;
        c.evalByObj.clear();
    }
}

std::string buildAffixLogSummary(filter::IItemView& view) {
    std::string out;
    auto appendOne = [&](std::string_view p) {
        if (p.empty()) return;
        std::string nm = filter_svc::localizedEntryName(p, "");
        if (nm.empty()) {
            const size_t sl = p.find_last_of('/');
            nm = (sl == std::string_view::npos) ? std::string(p) : std::string(p.substr(sl + 1));
        }
        if (!out.empty()) out += " + ";
        out += nm;
    };
    appendOne(view.prefixRecord());
    appendOne(view.suffixRecord());
    appendOne(view.ascendant1());
    appendOne(view.ascendant2());
    return out;
}

bool evaluateGroundItem(const void* item, filter::FilterDecision& out) {
    if (!item || !hooksActive() || t_inEvaluate) return false;
    const auto snap = filter_svc::runtimeSnapshot();
    if (!snap.enabled || !snap.compiled || !snap.compiled->enabled) return false;

    // 严格只过滤装备（GAME::ItemEquipment）
    if (!game::isItemEquipment(item)) return false;

    void* player = game::ports::mainPlayer(g_engine);
    const int mode = game::ports::currentMode(g_engine);
    const bool hc = (mode >= 0) ? (mode == 1) : (g_hardcore != 0);
    std::string activeMod;
    const bool knownMod = game::ports::queryActiveModName(activeMod);
    if (snap.sourceBound && (!knownMod || activeMod != snap.sourceMod)) return false;

    auto& c = cache();
    c.validateEpoch(snap.filterVersion, snap.syncedLibVersion, hc, activeMod);

    const uint32_t objId = game::ports::objectIdOf(item);
    const ObjKey key{objId, reinterpret_cast<uintptr_t>(item)};
    if (objId != 0) {
        auto it = c.evalByObj.find(key);
        if (it != c.evalByObj.end()) {
            out = it->second;
            return true;
        }
    }

    ScopedBool evalGuard(t_inEvaluate);
    auto boundsProvider = [&](const std::string& base, const filter::StatSpec& spec) {
        return lookupOrQueueStashBounds(base, spec, hc, activeMod, snap.compiled.get(),
                                        snap.filterVersion, snap.syncedLibVersion);
    };
    game::ports::GameItemView view(item, player, hc, activeMod, boundsProvider);
    out = filter::evaluate(*snap.compiled, view, snap.affixIndex.get());

    if (objId != 0 && !out.deferred && !out.unresolved) {
        c.evalByObj[key] = out;
    }

    if (!out.deferred) {
        const uint64_t sig = decisionLogSignature(out);
        bool shouldLog = true;
        if (objId != 0) {
            auto lit = c.loggedSigByObj.find(key);
            if (lit != c.loggedSigByObj.end() && lit->second == sig) {
                shouldLog = false;
            } else {
                c.loggedSigByObj[key] = sig;
            }
        }
        if (shouldLog) {
            filter_svc::DropEvalRecord rec;
            rec.objectId = objId;
            rec.hardcore = hc;
            rec.basePath = std::string(view.baseRecord());
            std::string fallbackName;
            const size_t sl = rec.basePath.find_last_of('/');
            fallbackName = (sl == std::string::npos) ? rec.basePath : rec.basePath.substr(sl + 1);
            rec.displayName = filter_svc::localizedEntryName(rec.basePath, fallbackName);
            rec.affixSummary = buildAffixLogSummary(view);
            rec.reqLevel = view.reqLevel();
            rec.matched = out.matched;
            rec.fromPrecision = out.fromPrecision;
            rec.ruleId = out.matchedRuleId;
            rec.action = out.action;
            filter_svc::recordDropEval(rec);
        }
    }
    return true;
}

}  // namespace

void setHooksActive(bool active) { g_hooksActive.store(active, std::memory_order_release); }
bool hooksActive() { return g_hooksActive.load(std::memory_order_acquire); }

void tick(void* engine) {
    filter_svc::syncStashCounts();

    void* player = game::ports::mainPlayer(engine);
    const int mode = game::ports::currentMode(engine);
    const bool hc = (mode >= 0) ? (mode == 1) : (g_hardcore != 0);
    const std::string activeMod = game::ports::activeModName();

    auto& c = cache();
    const long alive = g_worldAlive;
    if (alive != c.lastWorldAlive || (player != nullptr && c.lastPlayer != nullptr && player != c.lastPlayer)) {
        c.resetWorldSession();
    }
    c.lastWorldAlive = alive;
    c.lastPlayer = player;

    const auto snap = filter_svc::runtimeSnapshot();
    c.validateEpoch(snap.filterVersion, snap.syncedLibVersion, hc, activeMod);
    if (!snap.sourceBound || snap.sourceMod == activeMod) stepStashPrecompute(player, hc, activeMod);
}

bool onPassLootFilter(const void* item, int ignoreMode, PassLootFilterFn orig) {
    // 若由小地图/光柱 L1 临时改写品质后重入，先恢复真实品质再执行破损校验、过滤与原版透传
    game::ports::ScopedRestoreOriginalItemClass restoreClassGuard(item);

    if (ignoreMode != 0 || !item || !hooksActive() || !isGameUpdateThread() || !filter_svc::isEnabled()) {
        return orig(item, ignoreMode);
    }

    if (game::ports::isBrokenItem(item)) return false;

    filter::FilterDecision dec;
    if (evaluateGroundItem(item, dec)) {
        if (dec.action.visibility == filter::VisibilityAction::Show) return true;
        if (dec.action.visibility == filter::VisibilityAction::Hide) return false;
    }
    return orig(item, ignoreMode);
}

void onCreateBeamLoop(void* item, ItemVoidFn orig) {
    if (!item || t_inHookOverride || !hooksActive() || !isGameUpdateThread()) {
        orig(item);
        return;
    }
    const uint32_t oid = game::ports::objectIdOf(item);
    const ObjKey key{oid, reinterpret_cast<uintptr_t>(item)};
    auto& c = cache();

    filter::FilterDecision dec;
    if (!evaluateGroundItem(item, dec)) {
        if (oid != 0) {
            auto it = c.appliedBeam.find(key);
            if (it != c.appliedBeam.end() && game::ports::destroyBeamOnItem(item)) {
                c.appliedBeam.erase(it);
            }
        }
        orig(item);
        return;
    }

    // L0 零写入抑制：直接拦截创建，并清理可能存在的旧实例，绝不写入会进入存档/联机同步的 +0xB88
    if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.beam == filter::BeamStyle::None) {
        const bool cleared = game::ports::destroyBeamOnItem(item);
        if (cleared && oid && (c.appliedBeam.size() < 8192 || c.appliedBeam.count(key))) c.appliedBeam[key] = filter::BeamStyle::None;
        return;
    }

    // L1 版本守卫样式换色：若 CapFilterVisualOverride 不可用则自动降级为 Keep（透传原版）
    if (dec.action.beam != filter::BeamStyle::Keep && oid && game::ports::canReplaceBeam() &&
        (c.appliedBeam.size() < 8192 || c.appliedBeam.count(key))) {
        const int32_t targetCls = game::abi::enumBridge().beamStyleToGameClass(dec.action.beam);
        if (targetCls >= 0 && game::ports::destroyBeamOnItem(item)) {
            c.appliedBeam.erase(key);
            ScopedBool hookGuard(t_inHookOverride);
            {
                game::ports::ScopedItemClassOverride guard(item, targetCls);
                orig(item);
                if (guard.active() && game::ports::hasActiveBeamLoop(item))
                    c.appliedBeam[key] = dec.action.beam;
            }
            return;
        }
    }

    if (oid != 0) {
        auto it = c.appliedBeam.find(key);
        if (it != c.appliedBeam.end() && game::ports::destroyBeamOnItem(item)) {
            c.appliedBeam.erase(it);
        }
    }
    orig(item);
}

void onCreateBeamEnd(void* item, ItemVoidFn orig) {
    if (!item || t_inHookOverride || !hooksActive() || !isGameUpdateThread()) {
        orig(item);
        return;
    }
    filter::FilterDecision dec;
    if (!evaluateGroundItem(item, dec)) {
        orig(item);
        return;
    }
    if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.beam == filter::BeamStyle::None) {
        return;
    }
    if (dec.action.beam != filter::BeamStyle::Keep && game::ports::canReplaceBeam()) {
        const int32_t targetCls = game::abi::enumBridge().beamStyleToGameClass(dec.action.beam);
        if (targetCls >= 0) {
            ScopedBool hookGuard(t_inHookOverride);
            game::ports::ScopedItemClassOverride guard(item, targetCls);
            orig(item);
            return;
        }
    }
    orig(item);
}

void onToggleLootBeam(void* item, bool show, ToggleLootBeamFn orig) {
    if (!item || t_inHookOverride || !hooksActive() || !isGameUpdateThread()) {
        orig(item, show);
        return;
    }
    const uint32_t oid = game::ports::objectIdOf(item);
    const ObjKey key{oid, reinterpret_cast<uintptr_t>(item)};
    auto& c = cache();

    filter::FilterDecision dec;
    if (!evaluateGroundItem(item, dec)) {
        if (show && oid != 0) {
            auto it = c.appliedBeam.find(key);
            if (it != c.appliedBeam.end() && game::ports::canReplaceBeam() &&
                game::ports::destroyBeamOnItem(item)) {
                ScopedBool hookGuard(t_inHookOverride);
                if (game::ports::createVanillaBeamLoop(item)) c.appliedBeam.erase(it);
            }
        }
        orig(item, show);
        return;
    }

    // L0 零写入隐藏：优先调用原版 ToggleLootBeam(false) 隐藏已有光柱，不写 +0xB88 请求位
    if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.beam == filter::BeamStyle::None) {
        orig(item, false);
        const bool cleared = game::ports::destroyBeamOnItem(item);
        if (cleared && oid && (c.appliedBeam.size() < 8192 || c.appliedBeam.count(key))) c.appliedBeam[key] = filter::BeamStyle::None;
        return;
    }

    if (!show) {
        orig(item, false);
        return;
    }

    if (dec.action.beam != filter::BeamStyle::Keep && oid && game::ports::canReplaceBeam() &&
        (c.appliedBeam.size() < 8192 || c.appliedBeam.count(key))) {
        auto it = (oid != 0) ? c.appliedBeam.find(key) : c.appliedBeam.end();
        const bool sameApplied = (it != c.appliedBeam.end() && it->second == dec.action.beam &&
                                  game::ports::hasActiveBeamLoop(item));
        if (!sameApplied) {
            const int32_t targetCls = game::abi::enumBridge().beamStyleToGameClass(dec.action.beam);
            if (targetCls >= 0 && game::ports::destroyBeamOnItem(item)) {
                c.appliedBeam.erase(key);
                ScopedBool hookGuard(t_inHookOverride);
                game::ports::ScopedItemClassOverride guard(item, targetCls);
                if (guard.active() && game::ports::createVanillaBeamLoop(item))
                    c.appliedBeam[key] = dec.action.beam;
            }
        }
        orig(item, true);
        return;
    }

    if (oid != 0) {
        auto it = c.appliedBeam.find(key);
        if (it != c.appliedBeam.end() && game::ports::canReplaceBeam() &&
            game::ports::destroyBeamOnItem(item)) {
            ScopedBool hookGuard(t_inHookOverride);
            if (game::ports::createVanillaBeamLoop(item)) c.appliedBeam.erase(it);
        }
    }
    orig(item, true);
}

void onAppendDetailMapData(void* item, void* outMinimapVec, AppendDetailMapFn orig) {
    if (!item || t_inHookOverride || !hooksActive() || !isGameUpdateThread()) {
        orig(item, outMinimapVec);
        return;
    }
    filter::FilterDecision dec;
    if (!evaluateGroundItem(item, dec)) {
        orig(item, outMinimapVec);
        return;
    }
    if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.minimap == filter::MinimapStyle::None) {
        return;
    }
    if (dec.action.minimap == filter::MinimapStyle::Keep || !game::ports::visualOverrideAvailable()) {
        orig(item, outMinimapVec);
        return;
    }
    const int32_t targetCls = game::abi::enumBridge().minimapStyleToGameClass(dec.action.minimap);
    if (targetCls < 0) {
        orig(item, outMinimapVec);
        return;
    }
    ScopedBool hookGuard(t_inHookOverride);
    game::ports::ScopedItemClassOverride guard(item, targetCls);
    orig(item, outMinimapVec);
}

void onPlayDropSound(void* item, ItemVoidFn orig) {
    // G06：屏蔽内部仓库回填调用原版 AddItem 触发的共用掉落音效
    if (!item || t_inHookOverride || game::ports::isDropSoundFilterSuppressed() ||
        !hooksActive() || !isGameUpdateThread()) {
        orig(item);
        return;
    }
    filter::FilterDecision dec;
    if (evaluateGroundItem(item, dec)) {
        if (!dec.deferred && !dec.unresolved &&
            (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.sound == filter::SoundStyle::None)) {
            return;
        }
    }
    orig(item);
}

void onPickup(void* item, void* character, OnPickupFn orig) {
    uint32_t oid = 0;
    const bool track = (item && hooksActive() && isGameUpdateThread());
    if (track) oid = game::ports::objectIdOf(item);
    orig(item, character);
    if (track && oid != 0) {
        cache().eraseObject(oid, item);
    }
}

}  // namespace gdia::filter_rt
