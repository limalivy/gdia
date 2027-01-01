#include "ui/panel_query.h"

#include <algorithm>
#include <chrono>

namespace gdia {
namespace overlay {
namespace {

using SteadyClock = std::chrono::steady_clock;

double elapsedMs(SteadyClock::duration d) {
    return std::chrono::duration<double, std::milli>(d).count();
}

DescQueryParams paramsFromFilterKey(const FilterKey& cur) {
    DescQueryParams params;
    params.search = cur.search;
    params.statName = cur.stat;
    params.statMin = cur.smin;
    params.statMax = cur.smax;
    params.typeLabel = cur.type;
    for (int i = 0; i < 5; ++i) params.rar[i] = cur.rar[i];
    params.socketedOnly = cur.socketedOnly;
    params.ascendedOnly = cur.ascendedOnly;
    params.pinnedId = cur.pinnedId;
    params.levelMin = cur.lmin;
    params.levelMax = cur.lmax;
    params.hardcore = (cur.hc != 0);
    params.sort = cur.sort;
    return params;
}

}  // namespace

bool collectMatches(const IPanelHost& host, DescQueryIdsResult& res, const DescQueryParams& params,
                    bool grouped, uint64_t ver, panel::GroupedRows& groups, size_t& matchedCount,
                    bool restrictToSnapshot) {
    const bool needSnapshot = restrictToSnapshot || grouped || params.sort == 4;
    std::shared_ptr<const ItemList> items;
    if (needSnapshot) {
        uint64_t snapshotVer = 0;
        items = host.readSnapshot(&snapshotVer);
        if (!items || snapshotVer != ver) return false;
        if (restrictToSnapshot) {
            std::vector<uint32_t> filtered;
            filtered.reserve(res.ids.size());
            for (uint32_t id : res.ids) {
                const auto found = std::lower_bound(items->begin(), items->end(), id,
                                                    [](const ItemPtr& r, uint32_t key) { return r->id < key; });
                if (found != items->end() && (*found)->id == id && (*found)->hardcore == params.hardcore) {
                    filtered.push_back(id);
                }
            }
            res.ids = std::move(filtered);
        }
    }
    if (grouped) {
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
            if (worker_->host) worker_->host->interruptQuery();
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
    queryError_ = DescQueryError::None;
    querySqliteRc_ = 0;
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
    queryError_ = DescQueryError::None;
    querySqliteRc_ = 0;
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
    for (uint32_t id : host.readQueuedIds()) queuedIds_.insert(id);
    for (uint32_t id : host.readNonAvailableIds()) {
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
    if (!worker_->doneOk) {
        // C05：查询失败时不以空分组覆盖上一次同模式有效列表，明确标示查询异常供重试
        queryFailed_ = true;
        queryError_ = worker_->doneError;
        querySqliteRc_ = worker_->doneSqliteRc;
        worker_->hasDone = false;
        return;
    }

    queryFailed_ = false;
    queryError_ = DescQueryError::None;
    querySqliteRc_ = 0;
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
    if (worker_->doneMs >= 8.0 || versionChanged) {
        host.logQueryPerf(appliedVer_, appliedSeq_, groups_.ids.size(), modeCount_, worker_->doneMs);
    }
}

void PanelQueryStore::resetForEmptyVault(int modeKey, uint64_t curVer, uint32_t& selectedId,
                                         bool& selectedInMatches) {
    // 空库（含全新用户首次安装启动）直接显示干净空列表，绝不向用户弹出「缓存损坏」告警。
    queryFailed_ = false;
    queryError_ = DescQueryError::None;
    querySqliteRc_ = 0;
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
            bool grouped = false;
            bool restrictToSnapshot = false;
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
                grouped = st->reqGrouped;
                restrictToSnapshot = st->reqRestrictToSnapshot;
                params = st->reqParams;
                resetConn = st->reqResetConn;
                runHost = st->host;
                st->reqResetConn = false;
            }
            if (!runHost) continue;
            // 释放锁后再关闭旧查询连接，避免渲染线程拉取结果时卡在队列锁上
            if (resetConn) {
                runHost->closeQueryConn();
                std::lock_guard<std::mutex> lk(st->mu);
                ++st->doneResetCount;
            }
            if (seq == 0 || (seq == lastRunSeq && !resetConn)) continue;
            lastRunSeq = seq;
            const auto started = SteadyClock::now();
            std::vector<std::string> types;
            size_t typesModeCount = 0;
            bool gotTypes = false;
            if (needTypes) gotTypes = runHost->listTypes(params.hardcore, types, &typesModeCount);

            DescQueryIdsResult res;
            const bool ok = runHost->queryIds(params, res);
            if (!ok && res.interrupted) {
                // 热切库、增量写或重建缓存也可打断查询。若尚无更新请求，重试本次序号。
                std::lock_guard<std::mutex> lk(st->mu);
                if (st->stopRequested) break;
                if (seq == st->reqSeq) lastRunSeq = 0;
                continue;
            }
            size_t matchedCount = 0;
            panel::GroupedRows groups;
            if (ok && !collectMatches(*runHost, res, params, grouped, ver, groups, matchedCount, restrictToSnapshot))
                continue;

            const double ms = elapsedMs(SteadyClock::now() - started);
            std::lock_guard<std::mutex> lk(st->mu);
            if (seq != st->reqSeq) continue;  // 已有更新请求排队，丢弃过时结果
            st->doneSeq = seq;
            st->doneVer = ver;
            st->hasDone = true;
            st->doneOk = ok;
            st->doneError = ok ? DescQueryError::None : res.error;
            st->doneSqliteRc = ok ? 0 : res.sqliteRc;
            st->doneHasTypes = gotTypes;
            st->doneGrouped = grouped;
            st->doneMode = params.hardcore ? 1 : 0;
            st->doneModeCount = ok ? res.modeCount : typesModeCount;
            st->doneMs = ms;
            if (gotTypes) st->doneTypes = std::move(types);
            if (ok) {
                st->doneMatchedCount = matchedCount;
                st->doneGroups = std::move(groups);
            }
        }
    };
    if (mode_ == QueryExecMode::AsyncWorkerJoinable) {
        joinableThread_ = std::thread(std::move(loop));
    } else {
        std::thread(std::move(loop)).detach();
    }
}

void PanelQueryStore::runQueryInline(const IPanelHost& host, uint64_t seq, uint64_t ver, bool needTypes,
                                     bool grouped, bool restrictToSnapshot, const DescQueryParams& params) {
    const auto started = SteadyClock::now();
    std::vector<std::string> types;
    size_t typesModeCount = 0;
    bool gotTypes = false;
    if (needTypes) gotTypes = host.listTypes(params.hardcore, types, &typesModeCount);

    DescQueryIdsResult res;
    const bool ok = host.queryIds(params, res);
    if (!ok && res.interrupted) return;

    size_t matchedCount = 0;
    panel::GroupedRows groups;
    if (ok && !collectMatches(host, res, params, grouped, ver, groups, matchedCount, restrictToSnapshot)) return;

    const double ms = elapsedMs(SteadyClock::now() - started);
    std::lock_guard<std::mutex> lk(worker_->mu);
    worker_->doneSeq = seq;
    worker_->doneVer = ver;
    worker_->hasDone = true;
    worker_->doneOk = ok;
    worker_->doneError = ok ? DescQueryError::None : res.error;
    worker_->doneSqliteRc = ok ? 0 : res.sqliteRc;
    worker_->doneHasTypes = gotTypes;
    worker_->doneGrouped = grouped;
    worker_->doneMode = params.hardcore ? 1 : 0;
    worker_->doneModeCount = ok ? res.modeCount : typesModeCount;
    worker_->doneMs = ms;
    if (gotTypes) worker_->doneTypes = std::move(types);
    if (ok) {
        worker_->doneMatchedCount = matchedCount;
        worker_->doneGroups = std::move(groups);
    }
}

void PanelQueryStore::submitQuery(const IPanelHost& host, const DescQueryParams& params, uint64_t ver,
                                  bool needTypes, bool grouped, bool restrictToSnapshot) {
    if (mode_ == QueryExecMode::SyncInline) {
        uint64_t seq = 0;
        {
            std::lock_guard<std::mutex> lk(worker_->mu);
            seq = ++worker_->reqSeq;
            worker_->reqVer = ver;
            worker_->reqNeedTypes = needTypes;
            worker_->reqGrouped = grouped;
            worker_->reqRestrictToSnapshot = restrictToSnapshot;
            worker_->reqParams = params;
        }
        submittedSeq_ = seq;
        submittedVer_ = ver;
        runQueryInline(host, seq, ver, needTypes, grouped, restrictToSnapshot, params);
        return;
    }

    ensureWorkerStarted(host);
    {
        std::lock_guard<std::mutex> lk(worker_->mu);
        submittedSeq_ = ++worker_->reqSeq;
        worker_->reqVer = ver;
        worker_->reqNeedTypes = needTypes;
        worker_->reqGrouped = grouped;
        worker_->reqRestrictToSnapshot = restrictToSnapshot;
        worker_->reqParams = params;
        host.interruptQuery();  // 发布请求和中断旧查询互斥，新查询不会吃到旧中断
    }
    submittedVer_ = ver;
    worker_->cv.notify_one();
}

void PanelQueryStore::updateAndDispatch(const IPanelHost& host, const FilterKey& cur, uint64_t curVer,
                                        uint64_t nowMs, size_t totalCount, bool busy, bool repairingIndex,
                                        bool versionChanged, uint32_t& selectedId, bool& selectedInMatches) {
    if (totalCount == 0 || busy || repairingIndex) return;
    const bool needTypes = !typesLoaded_ || typesMode_ != cur.hc || typesVer_ != curVer;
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
            submitQuery(host, paramsFromFilterKey(cur), curVer, needTypes, cur.grouped, cur.restrictToSnapshot);
            dispatched = true;
        }
    } else if (debouncePending_ && nowMs >= debounceDueMs_) {
        debouncePending_ = false;
        submitQuery(host, paramsFromFilterKey(cur), curVer, needTypes, cur.grouped, cur.restrictToSnapshot);
        dispatched = true;
    }

    if (dispatched && mode_ == QueryExecMode::SyncInline) {
        pollCompleted(host, cur.hc, curVer, versionChanged, selectedId, selectedInMatches);
    }
}

void PanelQueryStore::requestReconnect(const IPanelHost& host) {
    if (mode_ == QueryExecMode::SyncInline) {
        host.closeQueryConn();
        std::lock_guard<std::mutex> lk(worker_->mu);
        ++worker_->doneResetCount;
        return;
    }
    ensureWorkerStarted(host);
    {
        std::lock_guard<std::mutex> lk(worker_->mu);
        worker_->reqResetConn = true;
        host.interruptQuery();
    }
    worker_->cv.notify_one();
}

void PanelQueryStore::clearQueryFailureAndFilterCache() {
    queryFailed_ = false;
    queryError_ = DescQueryError::None;
    querySqliteRc_ = 0;
    hasLastFilter_ = false;
}

const DescQueryRow* PanelQueryStore::listRow(const IPanelHost& host, size_t index, bool allowDbFetch,
                                             uint64_t nowMs) {
    constexpr uint64_t kPointRetryBackoffMs = 250;
    const auto& ids = groups_.ids;
    if (index >= ids.size()) return nullptr;
    if (pageCache_.seq != appliedSeq_ || pageCache_.ver != appliedVer_ ||
        index < pageCache_.startIdx || index >= pageCache_.startIdx + pageCache_.rows.size()) {
        if (!allowDbFetch) return nullptr;
        if (nowMs > 0 && pageCache_.retryAfterMs > 0 && nowMs < pageCache_.retryAfterMs) return nullptr;
        constexpr size_t kWindowSize = 256;
        const size_t start = (index > 64) ? (index - 64) : 0;
        const size_t end = std::min(ids.size(), start + kWindowSize);
        std::vector<uint32_t> slice(ids.begin() + start, ids.begin() + end);
        std::vector<DescQueryRow> fetched;
        if (!host.fetchRows(slice, fetched)) {
            pageCache_.retryAfterMs = nowMs > 0 ? (nowMs + kPointRetryBackoffMs) : 0;
            return nullptr;
        }
        pageCache_.rows.assign(slice.size(), {});
        auto entry = fetched.begin();
        for (size_t i = 0; i < slice.size() && entry != fetched.end(); ++i) {
            if (entry->id == slice[i]) pageCache_.rows[i] = std::move(*entry++);
        }
        pageCache_.seq = appliedSeq_;
        pageCache_.ver = appliedVer_;
        pageCache_.startIdx = start;
        pageCache_.retryAfterMs = 0;
    }
    const size_t offset = index - pageCache_.startIdx;
    return (offset < pageCache_.rows.size() && pageCache_.rows[offset].id == ids[index])
               ? &pageCache_.rows[offset]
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
        if (!slot.linesLoaded && (nowMs == 0 || slot.retryAfterMs == 0 || nowMs >= slot.retryAfterMs)) {
            if (host.loadLines(id, slot.record.lines)) {
                slot.linesLoaded = true;
                slot.retryAfterMs = 0;
            } else {
                slot.retryAfterMs = nowMs > 0 ? (nowMs + kPointRetryBackoffMs) : 0;
            }
        }
        return &slot.record;
    }
    ItemRecord rec;
    if (!host.readItem(id, rec, true) || rec.hardcore != hardcore) {
        slot.valid = false;
        slot.linesLoaded = false;
        slot.retryAfterMs = 0;
        return nullptr;
    }
    const bool linesOk = !rec.lines.empty() || host.loadLines(id, rec.lines);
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

uint64_t PanelQueryStore::submitForTest(const IPanelHost& host, const DescQueryParams& params, uint64_t ver,
                                        bool needTypes, bool grouped, bool restrictToSnapshot) {
    submitQuery(host, params, ver, needTypes, grouped, restrictToSnapshot);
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
