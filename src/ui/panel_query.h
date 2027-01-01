#pragma once
// 面板查询调度与分页/详情缓存（零 ImGui、零 Win32、零 platform/game 头）：
// 支持生产后台异步查询线程（不阻塞渲染）与离线 UI 模拟同步内联模式（零 Sleep 确定性执行）。

#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "core/item.h"
#include "core/panel_model.h"
#include "core/store_port.h"
#include "ui/panel_host.h"

namespace gdia {
namespace overlay {

enum class QueryExecMode : uint8_t {
    AsyncWorkerDetached,  // 生产 DLL 模式：后台只读线程分离运行，避免 DllMain 卸载死锁
    AsyncWorkerJoinable,  // 离线异步并发测试：析构时优雅停机 join，零泄漏
    SyncInline,           // 离线 UI 模拟测试：帧内同步直跑，零线程竞态、零 Sleep
};

struct FilterKey {
    char search[160] = {};
    char stat[80] = {};
    int lmin = 0;
    int lmax = 100;
    int smin = panel::kStatMinDefault;
    int smax = panel::kStatMaxDefault;
    int sort = 0;
    std::string type;
    bool rar[5] = {true, true, true, true, true};
    bool socketedOnly = false;
    bool ascendedOnly = false;
    bool grouped = false;
    bool restrictToSnapshot = false;
    uint32_t pinnedId = 0;
    int hc = 0;  // 0=普通 1=专家

    bool operator==(const FilterKey& o) const {
        return lmin == o.lmin && lmax == o.lmax && smin == o.smin && smax == o.smax &&
               type == o.type && sort == o.sort && hc == o.hc &&
               socketedOnly == o.socketedOnly && ascendedOnly == o.ascendedOnly && grouped == o.grouped &&
               restrictToSnapshot == o.restrictToSnapshot && pinnedId == o.pinnedId &&
               std::memcmp(search, o.search, sizeof(search)) == 0 &&
               std::memcmp(stat, o.stat, sizeof(stat)) == 0 && std::memcmp(rar, o.rar, sizeof(rar)) == 0;
    }

    bool textOnlyChanged(const FilterKey& o) const {
        return lmin == o.lmin && lmax == o.lmax && type == o.type && sort == o.sort && hc == o.hc &&
               socketedOnly == o.socketedOnly && ascendedOnly == o.ascendedOnly && grouped == o.grouped &&
               restrictToSnapshot == o.restrictToSnapshot && pinnedId == o.pinnedId &&
               std::memcmp(rar, o.rar, sizeof(rar)) == 0 &&
               (smin != o.smin || smax != o.smax || std::memcmp(search, o.search, sizeof(search)) != 0 ||
                std::memcmp(stat, o.stat, sizeof(stat)) != 0);
    }
};

struct ListPageCache {
    uint64_t seq = 0;
    uint64_t ver = 0;
    size_t startIdx = 0;
    uint64_t retryAfterMs = 0;
    std::vector<DescQueryRow> rows;

    void invalidate() {
        seq = 0;
        ver = 0;
        startIdx = 0;
        retryAfterMs = 0;
        rows.clear();
    }
};

struct DetailSlot {
    uint32_t id = 0;
    uint64_t ver = 0;
    bool valid = false;
    bool linesLoaded = false;
    uint64_t retryAfterMs = 0;
    ItemRecord record;
};

// 从主档快照聚合分组或按数量排序（纯数据运算，无 UI 依赖；restrictToSnapshot 用于只读预览时按快照限定可见 ID）
bool collectMatches(const IPanelHost& host, DescQueryIdsResult& res, const DescQueryParams& params,
                    bool grouped, uint64_t ver, panel::GroupedRows& groups, size_t& matchedCount,
                    bool restrictToSnapshot = false);

class PanelQueryStore {
public:
    explicit PanelQueryStore(QueryExecMode mode = QueryExecMode::AsyncWorkerDetached);
    ~PanelQueryStore();

    PanelQueryStore(const PanelQueryStore&) = delete;
    PanelQueryStore& operator=(const PanelQueryStore&) = delete;

    QueryExecMode execMode() const { return mode_; }
    void setExecModeForTest(QueryExecMode mode);

    // 切换模式或换库时清理结果与缓存（不重启工作线程）
    void resetForIdentityChange();
    // 测试完全复位
    void resetAll();

    // 帧首：同步数据版本（更新排队/已取回集合、失效页与详情缓存、更新模式件数）
    bool syncDataVersion(const IPanelHost& host, uint64_t curVer, size_t hostModeCount);
    // 帧首：拉取已完成查询结果并维护选中项回退
    void pollCompleted(const IPanelHost& host, int modeKey, uint64_t curVer, bool versionChanged,
                       uint32_t& selectedId, bool& selectedInMatches);
    // 空库（totalCount == 0）直接收敛为干净空列表，绝不误报索引损坏
    void resetForEmptyVault(int modeKey, uint64_t curVer, uint32_t& selectedId, bool& selectedInMatches);

    // 筛选或数据版本变化时派发查询（文本字段支持 120ms 防抖；SyncInline 模式当帧同步生效）
    void updateAndDispatch(const IPanelHost& host, const FilterKey& cur, uint64_t curVer, uint64_t nowMs,
                           size_t totalCount, bool busy, bool repairingIndex, bool versionChanged,
                           uint32_t& selectedId, bool& selectedInMatches);

    // 用户点击「重试连接」或「修复检索索引」后重置查询连接/筛选缓存
    void requestReconnect(const IPanelHost& host);
    void clearQueryFailureAndFilterCache();
    void invalidateFilterCache() { hasLastFilter_ = false; }

    // 可视区滑动窗口 256 行页缓存（点查失败时不缓存空白，按 nowMs 退避重试）
    const DescQueryRow* listRow(const IPanelHost& host, size_t index, bool allowDbFetch, uint64_t nowMs = 0);
    // 详情栏 2 槽点查缓存（0=选中，1=固定；加载属性失败时不永久缓存空白，按 nowMs 退避重试）
    const ItemRecord* loadDetailSlot(const IPanelHost& host, int slotIdx, uint32_t id, uint64_t ver,
                                     bool hardcore, bool busy, uint64_t nowMs = 0);
    void invalidateDetailSlots();

    // ---- 只读视图访问
    const std::vector<std::string>& types() const { return types_; }
    std::vector<std::string>& mutableTypesForTest() { return types_; }
    int typesMode() const { return typesMode_; }
    size_t modeCount() const { return modeCount_; }
    const panel::GroupedRows& groups() const { return groups_; }
    panel::GroupedRows& mutableGroupsForTest() { return groups_; }
    const std::vector<uint32_t>& matchedIds() const { return groups_.ids; }
    size_t matchedCount() const { return matchedCount_; }
    bool appliedGrouped() const { return appliedGrouped_; }
    void setAppliedGroupedForTest(bool v) { appliedGrouped_ = v; }
    uint64_t appliedSeq() const { return appliedSeq_; }
    uint64_t appliedVer() const { return appliedVer_; }

    bool queryFailed() const { return queryFailed_; }
    DescQueryError queryError() const { return queryError_; }
    int querySqliteRc() const { return querySqliteRc_; }
    bool isQuerying(size_t totalCount, bool busy, bool repairingIndex) const {
        return totalCount > 0 && !busy && !repairingIndex &&
               (debouncePending_ || submittedSeq_ != appliedSeq_);
    }
    bool debouncePending() const { return debouncePending_; }

    bool isQueued(uint32_t id) const { return queuedIds_.find(id) != queuedIds_.end(); }
    bool isReturned(uint32_t id) const { return !isQueued(id) && returnedIds_.find(id) != returnedIds_.end(); }

    // ---- 异步查询线程专项回归测试入口
    uint64_t submitForTest(const IPanelHost& host, const DescQueryParams& params, uint64_t ver,
                           bool needTypes, bool grouped, bool restrictToSnapshot = false);
    uint64_t workerResetCount() const;
    bool waitForSeqForTest(uint64_t seq, int timeoutMs, bool* okOut = nullptr, size_t* matchedOut = nullptr);

private:
    struct WorkerState {
        std::mutex mu;
        std::condition_variable cv;
        bool started = false;
        bool stopRequested = false;
        const IPanelHost* host = nullptr;
        uint64_t reqSeq = 0;
        uint64_t reqVer = 0;
        bool reqNeedTypes = false;
        bool reqGrouped = false;
        bool reqRestrictToSnapshot = false;
        bool reqResetConn = false;
        DescQueryParams reqParams;

        uint64_t doneSeq = 0;
        uint64_t doneVer = 0;
        uint64_t doneResetCount = 0;
        bool hasDone = false;
        bool doneOk = true;
        DescQueryError doneError = DescQueryError::None;
        int doneSqliteRc = 0;
        bool doneHasTypes = false;
        bool doneGrouped = false;
        int doneMode = -1;
        size_t doneModeCount = 0;
        double doneMs = 0.0;
        std::vector<std::string> doneTypes;
        size_t doneMatchedCount = 0;
        panel::GroupedRows doneGroups;
    };

    void ensureWorkerStarted(const IPanelHost& host);
    void stopJoinableWorker();
    void submitQuery(const IPanelHost& host, const DescQueryParams& params, uint64_t ver,
                     bool needTypes, bool grouped, bool restrictToSnapshot);
    void runQueryInline(const IPanelHost& host, uint64_t seq, uint64_t ver, bool needTypes, bool grouped,
                        bool restrictToSnapshot, const DescQueryParams& params);

    QueryExecMode mode_ = QueryExecMode::AsyncWorkerDetached;
    std::shared_ptr<WorkerState> worker_;
    std::thread joinableThread_;

    std::vector<std::string> types_;
    int typesMode_ = -1;
    uint64_t typesVer_ = 0;
    bool typesLoaded_ = false;
    size_t modeCount_ = 0;
    uint64_t lastDataVersion_ = 0;
    bool nonAvailLoaded_ = false;
    std::unordered_set<uint32_t> queuedIds_;
    std::unordered_set<uint32_t> returnedIds_;

    FilterKey lastFilter_{};
    bool hasLastFilter_ = false;
    bool queryFailed_ = false;
    DescQueryError queryError_ = DescQueryError::None;
    int querySqliteRc_ = 0;
    bool debouncePending_ = false;
    uint64_t debounceDueMs_ = 0;
    uint64_t submittedSeq_ = 0;
    uint64_t submittedVer_ = 0;
    uint64_t appliedSeq_ = 0;
    uint64_t appliedVer_ = 0;
    bool appliedGrouped_ = false;
    panel::GroupedRows groups_;
    size_t matchedCount_ = 0;

    ListPageCache pageCache_;
    DetailSlot detailSlots_[2];
};

}  // namespace overlay
}  // namespace gdia
