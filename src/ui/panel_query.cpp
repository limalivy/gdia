#include "ui/panel_query.h"

#include <algorithm>
#include <chrono>
#include <string_view>

#include "core/pinyin.h"
#include "core/query.h"
#include "core/text.h"

namespace gdia {
namespace overlay {
namespace {

using SteadyClock = std::chrono::steady_clock;

double elapsedMs(SteadyClock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}

// SQLite 检索缓存异常时（E401-E403/E416/E418），直接从只读内存快照提供应急浏览、基础筛选与排序，
// 保证玩家始终能找到并取回装备（P1/P2 不被 P3 缓存文件故障阻塞）。
void queryFromSnapshotFallback(const ItemList& items, const DescQueryParams& params, DescQueryIdsResult& out) {
    out = {};
    std::vector<std::string_view> tokens;
    const std::string_view sv(params.search);
    size_t pos = 0;
    while (pos < sv.size()) {
        while (pos < sv.size() && (sv[pos] == ' ' || sv[pos] == '\t' || sv[pos] == '\r' || sv[pos] == '\n')) ++pos;
        const size_t start = pos;
        while (pos < sv.size() && sv[pos] != ' ' && sv[pos] != '\t' && sv[pos] != '\r' && sv[pos] != '\n') ++pos;
        if (pos > start) tokens.push_back(sv.substr(start, pos - start));
    }

    struct Entry {
        uint32_t id = 0;
        uint32_t level = 0;
        std::string name;
    };
    std::vector<Entry> matched;
    matched.reserve(items.size());
    for (const auto& ptr : items) {
        if (!ptr) continue;
        const ItemRecord& it = *ptr;
        if (it.hardcore != params.hardcore) continue;
        ++out.modeCount;
        const int lv = static_cast<int>(it.level);
        if (lv < params.levelMin || lv > params.levelMax) continue;
        const int rarIdx = query::rarityIndex(it);
        if (rarIdx >= 0 && rarIdx < 5 && !params.rar[rarIdx]) continue;
        if (params.socketedOnly && it.materiaRecord.empty()) continue;
        if (params.ascendedOnly && it.ascendant1.empty() && it.ascendant2.empty()) continue;
        if (!params.typeLabel.empty() && query::typeLabelOf(it) != params.typeLabel) continue;

        std::string dispName = text::displayName(it);
        bool allMatch = true;
        for (std::string_view tok : tokens) {
            if (!text::containsCI(dispName, tok) &&
                !text::containsCI(it.baseRecord, tok) &&
                !text::containsCI(it.prefixRecord, tok) &&
                !text::containsCI(it.suffixRecord, tok) &&
                !text::containsCI(it.modifierRecord, tok) &&
                !text::containsCI(it.materiaRecord, tok) &&
                !text::containsCI(it.enchantmentRecord, tok) &&
                !py::matches(dispName, tok)) {
                allMatch = false;
                break;
            }
        }
        if (!allMatch) continue;
        matched.push_back({it.id, it.level, std::move(dispName)});
    }

    std::sort(matched.begin(), matched.end(), [&](const Entry& a, const Entry& b) {
        switch (params.sort) {
        case 1:
            return a.level != b.level ? a.level < b.level : a.id < b.id;
        case 2:
            return a.name != b.name ? a.name < b.name : a.id < b.id;
        case 3:
            return a.id > b.id;
        default:
            return a.level != b.level ? a.level > b.level : a.id > b.id;
        }
    });

    out.ids.reserve(matched.size());
    for (const auto& e : matched) out.ids.push_back(e.id);
    out.ok = true;
}

}  // namespace

bool collectMatches(const IPanelHost& host, DescQueryIdsResult& res, const DescQueryParams& params,
                    uint64_t ver, panel::GroupedRows& groups, size_t& matchedCount) {
    const bool needSnapshot = params.restrictToSnapshot || params.grouped || params.sort == 4;
    std::shared_ptr<const ItemList> items;
    if (needSnapshot) {
        uint64_t snapshotVer = 0;
        items = host.reader().readSnapshot(&snapshotVer);
        if (!items || snapshotVer != ver) return false;
        if (params.restrictToSnapshot) {
            std::vector<uint32_t> filtered;
            filtered.reserve(res.ids.size());
            for (uint32_t id : res.ids) {
                const auto* item = findPanelItem(items, id);
                if (item && item->hardcore == params.hardcore) {
                    filtered.push_back(id);
                }
            }
            res.ids = std::move(filtered);
        }
    }
    if (params.grouped) {
        groups = panel::groupMatches(*items, res.ids, params.pinnedId, params.sort == 4);
        size_t kept = groups.ids.size();
        for (const auto& [repId, members] : groups.members) {
            (void)repId;
            if (members.size() > 1) kept += members.size() - 1;
        }
        matchedCount = kept;
    } else if (params.sort == 4) {
        groups = panel::ungroupedMatches(*items, res.ids, true);
        matchedCount = groups.ids.size();
    } else {
        matchedCount = res.ids.size();
        groups.ids = std::move(res.ids);
    }
    return true;
}

PanelQueryStore::PanelQueryStore(QueryExecMode mode)
    : mode_(mode), worker_(std::make_shared<WorkerState>()) {}

PanelQueryStore::~PanelQueryStore() {
    stopJoinableWorker();
}

void PanelQueryStore::stopJoinableWorker() {
    if (joinableThread_.joinable()) {
        {
            std::lock_guard<std::mutex> lk(worker_->mu);
            worker_->stopRequested = true;
            if (worker_->host) worker_->host->reader().interruptQuery();
        }
        worker_->cv.notify_all();
        joinableThread_.join();
        std::lock_guard<std::mutex> lk(worker_->mu);
        worker_->started = false;
        worker_->stopRequested = false;
    }
}

void PanelQueryStore::setExecModeForTest(QueryExecMode mode) {
    stopJoinableWorker();
    mode_ = mode;
}

void PanelQueryStore::resetForIdentityChange() {
    groups_ = {};
    matchedCount_ = 0;
    modeCount_ = 0;
    appliedGrouped_ = false;
    types_.clear();
    typesMode_ = -1;
    typesVer_ = 0;
    typesLoaded_ = false;
    queryFailed_ = false;
    usingMemoryFallback_ = false;
    queryError_ = DescQueryError::None;
    hasLastFilter_ = false;
    debouncePending_ = false;
    pageCache_.invalidate();
    invalidateDetailSlots();
}

void PanelQueryStore::resetAll() {
    stopJoinableWorker();
    if (mode_ != QueryExecMode::AsyncWorkerDetached) {
        worker_ = std::make_shared<WorkerState>();
    } else {
        std::lock_guard<std::mutex> lk(worker_->mu);
        worker_->hasDone = false;
    }
    types_.clear();
    typesMode_ = -1;
    typesVer_ = 0;
    typesLoaded_ = false;
    modeCount_ = 0;
    lastDataVersion_ = 0;
    nonAvailLoaded_ = false;
    queuedIds_.clear();
    returnedIds_.clear();
    lastFilter_ = {};
    hasLastFilter_ = false;
    queryFailed_ = false;
    usingMemoryFallback_ = false;
    queryError_ = DescQueryError::None;
    debouncePending_ = false;
    debounceDueMs_ = 0;
    submittedSeq_ = 0;
    submittedVer_ = 0;
    appliedSeq_ = 0;
    appliedVer_ = 0;
    appliedGrouped_ = false;
    groups_ = {};
    matchedCount_ = 0;
    pageCache_.invalidate();
    invalidateDetailSlots();
}

bool PanelQueryStore::syncDataVersion(const IPanelHost& host, uint64_t curVer, size_t hostModeCount) {
    // 始终以宿主 O(1) 模式计数为准（避免切普通/专家或 E301 只读预览时分母滞后或失真）
    modeCount_ = hostModeCount;
    const bool versionChanged = !nonAvailLoaded_ || curVer != lastDataVersion_;
    if (!versionChanged) return false;
    lastDataVersion_ = curVer;
    nonAvailLoaded_ = true;
    queuedIds_.clear();
    returnedIds_.clear();
    for (uint32_t id : host.reader().readQueuedIds()) queuedIds_.insert(id);
    for (uint32_t id : host.reader().readNonAvailableIds()) {
        if (queuedIds_.find(id) == queuedIds_.end()) returnedIds_.insert(id);
    }
    pageCache_.invalidate();
    invalidateDetailSlots();
    return true;
}

void PanelQueryStore::pollCompleted(const IPanelHost& host, int modeKey, uint64_t curVer, bool versionChanged,
                                    uint32_t& selectedId, bool& selectedInMatches) {
    std::lock_guard<std::mutex> lk(worker_->mu);
    if (worker_->hasDone && (worker_->doneMode != modeKey || worker_->doneVer != curVer))
        worker_->hasDone = false;
    if (!worker_->hasDone || worker_->doneSeq == appliedSeq_) return;

    appliedSeq_ = worker_->doneSeq;
    appliedVer_ = worker_->doneVer;
    const bool wasFallback = usingMemoryFallback_;
    if (!worker_->doneOk) {
        queryFailed_ = true;
        queryError_ = worker_->doneError;
        if (!worker_->doneHasFallback) {
            // 无快照应急结果时保留上一次同模式有效列表，明确标示查询异常供重试
            worker_->hasDone = false;
            return;
        }
        usingMemoryFallback_ = true;
    } else {
        queryFailed_ = false;
        usingMemoryFallback_ = false;
        queryError_ = DescQueryError::None;
        if (wasFallback) invalidateDetailSlots();
    }

    appliedGrouped_ = worker_->doneGrouped;
    if (worker_->doneHasTypes) {
        types_ = std::move(worker_->doneTypes);
        typesMode_ = worker_->doneMode;
        typesVer_ = worker_->doneVer;
        typesLoaded_ = true;
    }
    matchedCount_ = worker_->doneMatchedCount;
    groups_ = std::move(worker_->doneGroups);
    worker_->hasDone = false;
    pageCache_.invalidate();

    selectedInMatches = false;
    if (selectedId > 0) {
        const uint32_t target = selectedId;
        for (uint32_t id : groups_.ids) {
            if (id == target) {
                selectedInMatches = true;
                break;
            }
        }
        if (!selectedInMatches && appliedGrouped_) {
            for (const auto& [repId, members] : groups_.members) {
                if (std::find(members.begin(), members.end(), target) != members.end()) {
                    selectedId = repId;
                    selectedInMatches = true;
                    break;
                }
            }
        }
    }
    if (!selectedInMatches && !groups_.ids.empty()) {
        selectedId = groups_.ids.front();
        selectedInMatches = true;
    }
    if (worker_->doneMs >= 2.0 || versionChanged || usingMemoryFallback_ || !worker_->doneOk) {
        host.logQueryPerf(appliedVer_, appliedSeq_, groups_.ids.size(), modeCount_, worker_->doneMs);
    }
}

void PanelQueryStore::resetForEmptyVault(int modeKey, uint64_t curVer, uint32_t& selectedId,
                                         bool& selectedInMatches) {
    // 空库（含全新用户首次安装启动）直接显示干净空列表，绝不向用户弹出「缓存损坏」告警。
    queryFailed_ = false;
    usingMemoryFallback_ = false;
    queryError_ = DescQueryError::None;
    groups_ = {};
    matchedCount_ = 0;
    modeCount_ = 0;
    selectedId = 0;
    selectedInMatches = false;
    types_.clear();
    typesMode_ = modeKey;
    typesVer_ = curVer;
    typesLoaded_ = true;
    debouncePending_ = false;
    appliedSeq_ = submittedSeq_;
    appliedVer_ = curVer;
    pageCache_.invalidate();
    invalidateDetailSlots();
}

void PanelQueryStore::ensureWorkerStarted(const IPanelHost& host) {
    std::lock_guard<std::mutex> lk(worker_->mu);
    worker_->host = &host;
    if (worker_->started) return;
    worker_->started = true;
    std::shared_ptr<WorkerState> st = worker_;
    auto loop = [st]() {
        uint64_t lastRunSeq = 0;
        for (;;) {
            uint64_t seq = 0;
            uint64_t ver = 0;
            bool needTypes = false;
            bool resetConn = false;
            const IPanelHost* runHost = nullptr;
            DescQueryParams params;
            {
                std::unique_lock<std::mutex> ul(st->mu);
                st->cv.wait(ul, [&]() {
                    return st->stopRequested || st->reqSeq != lastRunSeq || st->reqResetConn;
                });
                if (st->stopRequested) break;
                seq = st->reqSeq;
                ver = st->reqVer;
                needTypes = st->reqNeedTypes;
                params = st->reqParams;
                resetConn = st->reqResetConn;
                runHost = st->host;
                st->reqResetConn = false;
            }
            if (!runHost) continue;
            // 释放锁后再关闭旧查询连接，避免渲染线程拉取结果时卡在队列锁上
            if (resetConn) {
                runHost->reader().closeQueryConn();
                std::lock_guard<std::mutex> lk(st->mu);
                ++st->doneResetCount;
            }
            if (seq == 0 || (seq == lastRunSeq && !resetConn)) continue;
            lastRunSeq = seq;
            if (!executeQuery(*st, *runHost, seq, ver, needTypes, params)) {
                // 切库或写入打断了查询：短暂退避避免写入期间空转打满 CPU，同时有新请求或停止信号时立刻唤醒。
                std::unique_lock<std::mutex> ul(st->mu);
                if (seq == st->reqSeq) {
                    lastRunSeq = 0;
                    st->cv.wait_for(ul, std::chrono::milliseconds(20), [&]() {
                        return st->stopRequested || st->reqSeq != seq || st->reqResetConn;
                    });
                }
            }
        }
    };
    if (mode_ == QueryExecMode::AsyncWorkerJoinable) {
        joinableThread_ = std::thread(std::move(loop));
    } else {
        std::thread(std::move(loop)).detach();
    }
}

bool PanelQueryStore::executeQuery(WorkerState& state, const IPanelHost& host, uint64_t seq, uint64_t ver,
                                   bool needTypes, const DescQueryParams& params) {
    const auto started = SteadyClock::now();
    std::vector<std::string> types;
    bool gotTypes = false;
    if (needTypes) gotTypes = host.reader().listTypes(params.hardcore, types, nullptr);

    DescQueryIdsResult res;
    const bool ok = host.reader().queryIds(params, res);
    if (!ok && res.interrupted) return false;

    size_t matchedCount = 0;
    panel::GroupedRows groups;
    bool hasFallback = false;
    if (ok) {
        if (!collectMatches(host, res, params, ver, groups, matchedCount)) return true;
    } else {
        uint64_t snapVer = 0;
        const auto snap = host.reader().readSnapshot(&snapVer);
        if (snap && snapVer == ver) {
            DescQueryIdsResult fbRes;
            queryFromSnapshotFallback(*snap, params, fbRes);
            if (collectMatches(host, fbRes, params, ver, groups, matchedCount)) {
                hasFallback = true;
            }
        }
    }

    const double ms = elapsedMs(SteadyClock::now() - started);
    std::lock_guard<std::mutex> lk(state.mu);
    if (seq != state.reqSeq) return true;
    state.doneSeq = seq;
    state.doneVer = ver;
    state.hasDone = true;
    state.doneOk = ok;
    state.doneHasFallback = hasFallback;
    state.doneError = ok ? DescQueryError::None : res.error;
    state.doneHasTypes = gotTypes;
    state.doneGrouped = params.grouped;
    state.doneMode = params.hardcore ? 1 : 0;
    state.doneMs = ms;
    if (gotTypes) state.doneTypes = std::move(types);
    if (ok || hasFallback) {
        state.doneMatchedCount = matchedCount;
        state.doneGroups = std::move(groups);
    }
    return true;
}

void PanelQueryStore::submitQuery(const IPanelHost& host, const DescQueryParams& params, uint64_t ver,
                                 bool needTypes) {
    const bool async = mode_ != QueryExecMode::SyncInline;
    if (async) ensureWorkerStarted(host);
    {
        std::lock_guard<std::mutex> lk(worker_->mu);
        submittedSeq_ = ++worker_->reqSeq;
        worker_->reqVer = ver;
        worker_->reqNeedTypes = needTypes;
        worker_->reqParams = params;
        if (async) host.reader().interruptQuery();
    }
    submittedVer_ = ver;
    if (async) worker_->cv.notify_one();
    else executeQuery(*worker_, host, submittedSeq_, ver, needTypes, params);
}

void PanelQueryStore::updateAndDispatch(const IPanelHost& host, const DescQueryParams& cur, uint64_t curVer,
                                        uint64_t nowMs, size_t totalCount, bool busy, bool repairingIndex,
                                        bool versionChanged, uint32_t& selectedId, bool& selectedInMatches) {
    if (totalCount == 0 || busy || repairingIndex) return;
    const bool needTypes = !typesLoaded_ || typesMode_ != cur.hardcore || typesVer_ != curVer;
    const bool filterChanged = !hasLastFilter_ || !(cur == lastFilter_);
    bool dispatched = false;
    if (submittedVer_ != curVer || filterChanged) {
        const bool textOnly = submittedVer_ == curVer && hasLastFilter_ && cur.textOnlyChanged(lastFilter_);
        lastFilter_ = cur;
        hasLastFilter_ = true;
        if (textOnly) {
            debouncePending_ = true;
            debounceDueMs_ = nowMs + 120;  // 防抖结束、提交新请求时再中断旧查询
        } else {
            debouncePending_ = false;
            submitQuery(host, cur, curVer, needTypes);
            dispatched = true;
        }
    } else if (debouncePending_ && nowMs >= debounceDueMs_) {
        debouncePending_ = false;
        submitQuery(host, cur, curVer, needTypes);
        dispatched = true;
    }

    if (dispatched && mode_ == QueryExecMode::SyncInline) {
        pollCompleted(host, cur.hardcore, curVer, versionChanged, selectedId, selectedInMatches);
    }
}

void PanelQueryStore::requestReconnect(const IPanelHost& host) {
    if (mode_ == QueryExecMode::SyncInline) {
        host.reader().closeQueryConn();
        std::lock_guard<std::mutex> lk(worker_->mu);
        ++worker_->doneResetCount;
        return;
    }
    ensureWorkerStarted(host);
    {
        std::lock_guard<std::mutex> lk(worker_->mu);
        worker_->reqResetConn = true;
        host.reader().interruptQuery();
    }
    worker_->cv.notify_one();
}

void PanelQueryStore::clearQueryFailureAndFilterCache() {
    queryFailed_ = false;
    queryError_ = DescQueryError::None;
    hasLastFilter_ = false;
}

const DescQueryRow* PanelQueryStore::listRow(const IPanelHost& host, size_t index, bool allowDbFetch,
                                             uint64_t nowMs) {
    constexpr uint64_t kPointRetryBackoffMs = 250;
    const auto& ids = groups_.ids;
    if (index >= ids.size()) return nullptr;

    int hitIdx = -1;
    for (int i = 0; i < static_cast<int>(ListPageCache::kSlotCount); ++i) {
        const auto& s = pageCache_.slots[i];
        if (s.seq == appliedSeq_ && s.ver == appliedVer_ &&
            index >= s.startIdx && index < s.startIdx + s.rows.size()) {
            hitIdx = i;
            break;
        }
    }

    const bool inRange = (hitIdx >= 0);
    int slotIdx = hitIdx;
    if (!inRange) {
        slotIdx = 0;
        for (int i = 1; i < static_cast<int>(ListPageCache::kSlotCount); ++i) {
            if (pageCache_.slots[i].lastUsed < pageCache_.slots[slotIdx].lastUsed) slotIdx = i;
        }
    }
    auto& slot = pageCache_.slots[slotIdx];
    const bool needUpgradeFromFallback =
        inRange && slot.fromFallback && !usingMemoryFallback_ && allowDbFetch &&
        (nowMs == 0 || slot.retryAfterMs == 0 || nowMs >= slot.retryAfterMs);
    if (!inRange || needUpgradeFromFallback) {
        if (!inRange && !allowDbFetch) return nullptr;
        if (!inRange && nowMs > 0 && slot.retryAfterMs > 0 && nowMs < slot.retryAfterMs) return nullptr;
        constexpr size_t kWindowSize = 256;
        const size_t start = inRange ? slot.startIdx : ((index > 64) ? (index - 64) : 0);
        const size_t end = std::min(ids.size(), start + kWindowSize);
        std::vector<uint32_t> slice(ids.begin() + start, ids.begin() + end);
        std::vector<DescQueryRow> fetched;
        const bool fetchedFromDb = !usingMemoryFallback_ && host.reader().fetchRows(slice, fetched);
        if (fetchedFromDb) {
            slot.rows.assign(slice.size(), {});
            auto entry = fetched.begin();
            for (size_t i = 0; i < slice.size() && entry != fetched.end(); ++i) {
                if (entry->id == slice[i]) slot.rows[i] = std::move(*entry++);
            }
            slot.seq = appliedSeq_;
            slot.ver = appliedVer_;
            slot.startIdx = start;
            slot.fromFallback = false;
            slot.retryAfterMs = 0;
        } else if (inRange) {
            // 已有内存应急行：仅推进重试退避，继续返回应急行不让列表闪空
            slot.retryAfterMs = nowMs > 0 ? (nowMs + kPointRetryBackoffMs) : 0;
        } else {
            const auto snap = host.reader().readSnapshot();
            if (!snap) {
                slot.retryAfterMs = nowMs > 0 ? (nowMs + kPointRetryBackoffMs) : 0;
                return nullptr;
            }
            slot.rows.assign(slice.size(), {});
            for (size_t i = 0; i < slice.size(); ++i) {
                if (const auto* item = findPanelItem(snap, slice[i])) {
                    DescQueryRow row;
                    row.id = item->id;
                    row.level = item->level;
                    row.rarityClass = text::rarityOf(*item);
                    row.name = text::displayName(*item);
                    slot.rows[i] = std::move(row);
                }
            }
            slot.seq = appliedSeq_;
            slot.ver = appliedVer_;
            slot.startIdx = start;
            slot.fromFallback = true;
            slot.retryAfterMs = nowMs > 0 ? (nowMs + kPointRetryBackoffMs) : 0;
        }
    }
    slot.lastUsed = ++pageCache_.useSeq;
    const size_t offset = index - slot.startIdx;
    return (offset < slot.rows.size() && slot.rows[offset].id == ids[index])
               ? &slot.rows[offset]
               : nullptr;
}

void PanelQueryStore::invalidateDetailSlots() {
    for (auto& s : detailSlots_) {
        s.valid = false;
        s.linesLoaded = false;
        s.retryAfterMs = 0;
    }
}

const ItemRecord* PanelQueryStore::loadDetailSlot(const IPanelHost& host, int slotIdx, uint32_t id,
                                                  uint64_t ver, bool hardcore, bool busy, uint64_t nowMs) {
    constexpr uint64_t kPointRetryBackoffMs = 250;
    if (slotIdx < 0 || slotIdx > 1 || id == 0) return nullptr;
    DetailSlot& slot = detailSlots_[slotIdx];
    if (busy) {
        return (slot.valid && slot.id == id && slot.record.hardcore == hardcore) ? &slot.record : nullptr;
    }
    if (slot.valid && slot.id == id && slot.ver == ver) {
        if (slot.record.hardcore != hardcore) return nullptr;
        if (!usingMemoryFallback_ && !slot.linesLoaded &&
            (nowMs == 0 || slot.retryAfterMs == 0 || nowMs >= slot.retryAfterMs)) {
            if (host.reader().loadLines(id, slot.record.lines)) {
                slot.linesLoaded = true;
                slot.retryAfterMs = 0;
            } else {
                slot.retryAfterMs = nowMs > 0 ? (nowMs + kPointRetryBackoffMs) : 0;
            }
        }
        return &slot.record;
    }
    ItemRecord rec;
    if (!host.reader().readItem(id, rec, true) || rec.hardcore != hardcore) {
        slot.valid = false;
        slot.linesLoaded = false;
        slot.retryAfterMs = 0;
        return nullptr;
    }
    const bool linesOk = !rec.lines.empty() || (!usingMemoryFallback_ && host.reader().loadLines(id, rec.lines));
    if (!linesOk && slot.valid && slot.id == id && slot.linesLoaded && slot.record.hardcore == hardcore) {
        // 已有同件有效详情时保留旧展示，退避后重拉新版本，避免瞬态锁库导致详情闪空
        slot.retryAfterMs = nowMs > 0 ? (nowMs + kPointRetryBackoffMs) : 0;
        return &slot.record;
    }
    slot.id = id;
    slot.ver = ver;
    slot.record = std::move(rec);
    slot.valid = true;
    slot.linesLoaded = linesOk;
    slot.retryAfterMs = linesOk ? 0 : (nowMs > 0 ? (nowMs + kPointRetryBackoffMs) : 0);
    return &slot.record;
}

uint64_t PanelQueryStore::submitForTest(const IPanelHost& host, const DescQueryParams& params,
                                        uint64_t ver, bool needTypes) {
    submitQuery(host, params, ver, needTypes);
    return submittedSeq_;
}

uint64_t PanelQueryStore::workerResetCount() const {
    std::lock_guard<std::mutex> lk(worker_->mu);
    return worker_->doneResetCount;
}

bool PanelQueryStore::waitForSeqForTest(uint64_t seq, int timeoutMs, bool* okOut, size_t* matchedOut) {
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(std::max(0, timeoutMs));
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(worker_->mu);
            if (worker_->hasDone && worker_->doneSeq == seq) {
                if (okOut) *okOut = worker_->doneOk;
                if (matchedOut) *matchedOut = worker_->doneMatchedCount;
                return true;
            }
        }
        if (SteadyClock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

}  // namespace overlay
}  // namespace gdia
