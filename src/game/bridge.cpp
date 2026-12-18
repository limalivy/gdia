// 游戏侧用例：捕获 / 取回 / 刷新缓存 / 图标 / 数据指纹 / 面板查询接口。
// 只有这里会调用 game::api() 完成“把物品写回游戏”的操作。
#include "game/bridge.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <d3d11.h>
#include <objbase.h>

#include "core/library.h"
#include "core/query.h"
#include "core/store_port.h"
#include "core/text.h"
#include "game/api.h"
#include "game/hooks.h"
#include "game/replica.h"
#include "game/symbols.h"
#include "gdia.h"
#include "platform/arc.h"
#include "platform/arz.h"
#include "platform/codex_store.h"
#include "platform/filter_service.h"
#include "platform/icons.h"
#include "platform/panel_prefs.h"
#include "platform/paths.h"
#include "platform/store_control.h"

namespace gdia {
namespace {

static std::string_view bridgeItemTypeLabel(const ItemRecord& item) {
    return query::typeLabelOf(item, arz::classOf(item.baseRecord));
}

static bool g_inserting = false;   // 取回时抑制捕获（见 processInserts）
static std::atomic<bool> g_storeInitialized{false};
static std::atomic<const char*> g_storeIssue{nullptr};
static char g_unsupportedMsg[192] = "";
static std::atomic<bool> g_conflictActive{false};
static std::atomic<size_t> g_conflictAddCount{0};
static std::atomic<size_t> g_conflictRemoveCount{0};
static std::atomic<int> g_conflictResolution{0};   // 1=抢救 WAL 新增，-1=放弃冲突 WAL
static std::atomic<bool> g_conflictFailed{false};
static std::atomic<bool> g_rescueActive{false};
static std::atomic<size_t> g_rescueCount{0};
static std::atomic<int> g_rescueDamaged{0};
static std::atomic<bool> g_rescueAnchorUnverified{false};
static std::atomic<bool> g_rescuePending{false};
static std::atomic<bool> g_rescueFailed{false};
static std::mutex g_legacyGuardMu;
static StoreLegacyGuardView g_legacyGuardView;
static std::atomic<bool> g_legacyRelockPending{false};
static std::mutex g_unifiedMu;
static UnifiedConflictUiState g_unifiedUiState;
static std::vector<StoreHistoryEntry> g_historyCache;
static bool g_unifiedActionRequested = false;
static StoreConflictAction g_unifiedRequestedAction = StoreConflictAction::AdoptA;
static std::string g_unifiedRequestedHistoryId;
static bool g_historyRefreshRequested = false;
static bool g_historyCompareRequested = false;
static std::string g_historyCompareId;
static std::mutex g_noticeMu;
static std::string g_switchNotice;
static bool g_conflictToastShown = false;
static std::atomic<uint32_t> g_deleteRequest{0};
static std::atomic<bool> g_deleteFailed{false};
static GameCloudState g_activeCloudMode = GameCloudState::Unknown;
static bool g_cloudModePaused = false;
static std::atomic<bool> g_groundPickupEnabled{false};
static std::atomic<PickupState> g_pickupState{PickupState::Ready};
static std::atomic<uint32_t> g_pickupStoredId{0};
static std::atomic<int> g_pickupResolution{0};
static ItemRecord g_pickupRecord;
static uint64_t g_pickupRetryMs = 0;
static uint64_t g_pickupVaultId = 0;
static GameCloudState g_pickupCloudMode = GameCloudState::Unknown;

static uint64_t itemContentSignature(const ItemRecord& r) {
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
    const uint8_t hc = r.hardcore ? 1u : 0u;
    mix(&hc, sizeof(hc));
    mix(&r.seed, sizeof(r.seed));
    mix(&r.relicSeed, sizeof(r.relicSeed));
    mix(&r.enchantmentSeed, sizeof(r.enchantmentSeed));
    mix(&r.enchantmentLevel, sizeof(r.enchantmentLevel));
    mix(&r.var1, sizeof(r.var1));
    mix(&r.seedRerolls, sizeof(r.seedRerolls));
    mix(&r.affixRerolls, sizeof(r.affixRerolls));
    mixStr(r.baseRecord);
    mixStr(r.prefixRecord);
    mixStr(r.suffixRecord);
    mixStr(r.modifierRecord);
    mixStr(r.materiaRecord);
    mixStr(r.relicBonus);
    mixStr(r.enchantmentRecord);
    mixStr(r.transmuteRecord);
    mixStr(r.ascendant1);
    mixStr(r.ascendant2);
    mixStr(r.mod);
    return h ? h : 1ULL;
}

static void resetPickupRecoveryMemory() {
    g_pickupState.store(PickupState::Ready);
    g_pickupStoredId.store(0);
    g_pickupResolution.store(0);
    g_pickupRecord = {};
    g_pickupRetryMs = 0;
    g_pickupVaultId = 0;
    g_pickupCloudMode = GameCloudState::Unknown;
}

// 测试开关（%LOCALAPPDATA%\GDIB 下的标记文件），initStore 时读取
static bool g_forceTest = false;            // autotest.txt：忽略"仓库打开"门槛
static bool g_iconProbe = false;            // icon_probe.txt：用合成物品验证图标路径
static bool g_refreshTest = false;          // refresh_test.txt：进世界后自动触发一次重建
static bool g_refreshTestFired = false;
static bool g_autoRequested = false;
static uint64_t g_startMs = 0;

}  // namespace

static void discardPendingItem(const char* reason);
static void clearPendingCloudRemoval(const char* reason);

// 符号 / 预检（实现都在 game/symbols.cpp；gdia.h 保留这两个名字给 app 层）
bool resolveSymbols() { return game::resolveSymbols(); }
bool preflight() { return game::preflight(); }

// ---------------------------------------------------------------- 仓库页
static void** transferVector() {
    if (!g_engine || !game::api().getPlayerTransfer) return nullptr;
    return (void**)game::api().getPlayerTransfer(g_engine);
}

static size_t transferSackCount() {
    void** v = transferVector();
    if (!v || !v[0] || !v[1]) return 0;
    return (size_t)((uint8_t*)v[1] - (uint8_t*)v[0]) / sizeof(void*);
}

static void* intakeSack() {
    void** v = transferVector();
    size_t n = transferSackCount();
    if (!v || n == 0) return nullptr;
    return ((void**)v[0])[n - 1];
}

// 返回严格用于回填的目标页（多页为倒数第二页，单页为第 1 页）
static void* returnTargetSack(size_t* pageOut, size_t* pagesOut) {
    void** v = transferVector();
    const size_t n = transferSackCount();
    if (pageOut) *pageOut = 0;
    if (pagesOut) *pagesOut = n;
    if (!v || n == 0) return nullptr;
    const size_t idx = (n == 1) ? 0 : (n - 2);
    if (pageOut) *pageOut = idx + 1;
    return ((void**)v[0])[idx];
}

// 计算目标仓库页当前物品集合与摆放坐标的只读摘要，用于精准识别玩家是否拿走/拖放/整理了装备。
static uint64_t sackLayoutSignature(void* sack) {
    if (!sack) return 0;
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](const void* data, size_t len) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
    };
    const uintptr_t ptrVal = reinterpret_cast<uintptr_t>(sack);
    mix(&ptrVal, sizeof(ptrVal));
    if (!game::api().getSackInventory) return h;

    struct MsvcSackMapNode {
        MsvcSackMapNode* left;
        MsvcSackMapNode* parent;
        MsvcSackMapNode* right;
        uint8_t color;
        uint8_t isNil;
        uint8_t pad[2];
        uint32_t itemId;
        float rect[4];
    };
    struct MsvcSackMap {
        MsvcSackMapNode* head;
        size_t size;
    };
    static_assert(offsetof(MsvcSackMapNode, isNil) == 0x19, "MsvcSackMapNode::isNil offset mismatch");
    static_assert(offsetof(MsvcSackMapNode, itemId) == 0x1C, "MsvcSackMapNode::itemId offset mismatch");
    static_assert(offsetof(MsvcSackMapNode, rect) == 0x20, "MsvcSackMapNode::rect offset mismatch");

    const auto* m = static_cast<const MsvcSackMap*>(game::api().getSackInventory(sack));
    if (!m || !m->head) return h;
    mix(&m->size, sizeof(m->size));
    const MsvcSackMapNode* head = m->head;
    const MsvcSackMapNode* node = head->left;
    size_t steps = 0;
    while (node && node != head && !node->isNil && steps < 1024) {
        mix(&node->itemId, sizeof(node->itemId));
        mix(node->rect, sizeof(node->rect));
        // 标准红黑树中序后继
        if (node->right && !node->right->isNil) {
            node = node->right;
            while (node->left && !node->left->isNil && steps < 1024) {
                node = node->left;
                ++steps;
            }
        } else {
            const MsvcSackMapNode* p = node->parent;
            while (p && !p->isNil && node == p->right && steps < 1024) {
                node = p;
                p = p->parent;
                ++steps;
            }
            node = p;
        }
        ++steps;
    }
    return h;
}

// 回填页：最后一页是收货页，放回去会在下次打开该页时被游戏重新 AddItem 钩到，
// 表现为「取回后装备又回到列表」。因此严格只放倒数第二页（不向前顺延污染玩家前几页，
// 也绝不回填到收货末页）。只有一页（没买额外页）时没有倒数第二页：直接放唯一这一页。
static void* returnSack(void* item, float pos[4], size_t* pageOut, size_t* pagesOut) {
    size_t targetPage = 0;
    void* sack = returnTargetSack(&targetPage, pagesOut);
    if (pageOut) *pageOut = 0;
    if (!sack) return nullptr;
    // 第 4 个参数 checkReserved 必须传 false（与原版 InventorySack::AddItem 一致）：
    // 传 true 会把 sack+0x30 上次找到的“预约矩形”算作冲突，而 RemoveItem 不会清该矩形，
    // 导致把最后一件刚放入的装备拿走后，原位空了也再放不进新装备。
    if (game::api().findNextPosition && game::api().findNextPosition(sack, item, pos, false)) {
        if (pageOut) *pageOut = targetPage;   // 1-based，仅用于日志
        return sack;
    }
    return nullptr;
}

// 当前角色的模式：1=专家（HC），0=普通，-1=拿不到（没角色/没符号）。
// 共享仓库按模式分文件（transfer.gst 普通 / transfer.gsh 专家），所以入库、取回都以它为准。
static int currentMode() {
    if (!g_engine || !game::api().getMainPlayer || !game::api().isHardcore) return -1;
    void* player = game::api().getMainPlayer(g_engine);
    if (!player) return -1;
    return game::api().isHardcore(player) ? 1 : 0;
}

static const char* modeName(int m) { return m == 1 ? "专家" : (m == 0 ? "普通" : "未知"); }

// ---------------------------------------------------------------- 存储
static std::string g_storeDir;

// 库存与只读快照都在 core::lib（core/library.cpp）；这里只做日志与游戏侧编排。
static void bumpDataVersion() { lib::bumpVersion(); }

// ---------------------------------------------------------------- 数据指纹
// 指纹的构造在 platform/paths.cpp；这里只保存“库对应的指纹”和“是否变化”。
static std::string g_dataStampSaved;     // 库里的文本对应的指纹（data_stamp 内容）
static std::string g_dataStampCurrent;   // 当前游戏数据的最近指纹（启动与每 2 秒更新，入库复用）
static volatile int g_dataChanged = 0;   // 磁盘数据 ≠ 库文本 → 面板提示「刷新缓存」
// 每 2 秒对一次（游戏线程调用，纯文件属性查询，不碰游戏 API）
static unsigned long long g_stampNextMs = 0;
void pollDataStamp() {
    if (platform::gameRoot().empty() || refreshBusy()) return;
    const unsigned long long now = GetTickCount64();
    if (now < g_stampNextMs) return;
    g_stampNextMs = now + 2000;
    const std::string cur = platform::buildDataStamp();
    g_dataStampCurrent = cur;
    const int changed = (cur != g_dataStampSaved) ? 1 : 0;
    if (changed != g_dataChanged) {
        g_dataChanged = changed;
        logf("数据指纹%s", changed ? "变化 → 面板提示刷新缓存" : "恢复（与库一致）");
        if (changed) platform::logStampDiff(g_dataStampSaved, cur);
    }
}

static void ensureDir(const std::string& dir) { CreateDirectoryA(dir.c_str(), nullptr); }

static void loadPickupRecovery() {
    resetPickupRecoveryMemory();
    const PickupFile file = storeReadPickup(g_pickupRecord);
    if (file == PickupFile::Missing) return;
    g_pickupVaultId = storeVaultId();
    g_pickupCloudMode = g_activeCloudMode;
    if (file == PickupFile::Unreadable) {
        g_pickupState.store(PickupState::Unreadable);
        logf("地面拾取待核对文件无法读取，已保留 pickup.pending");
        return;
    }
    const auto items = lib::snapshot(nullptr);
    for (const auto& ptr : *items) {
        if (!ptr || ptr->cloudId != g_pickupRecord.cloudId) continue;
        g_pickupStoredId.store(ptr->id);
        break;
    }
    g_pickupState.store(PickupState::Review);
    logf("地面拾取待核对：%s %s 库内 id=%u", g_pickupRecord.hardcore ? "专家" : "普通",
         g_pickupRecord.baseRecord.c_str(), g_pickupStoredId.load());
}

static void syncLegacyGuardView(bool failed = false) {
    const LegacyGuardInfo info = storeLegacyGuardInfo();
    std::lock_guard<std::mutex> lk(g_legacyGuardMu);
    g_legacyGuardView.active = info.active;
    g_legacyGuardView.pending = g_legacyRelockPending.load(std::memory_order_acquire);
    g_legacyGuardView.failed = failed;
    g_legacyGuardView.kind = info.kind;
    g_legacyGuardView.addedCount = info.addedCount;
    g_legacyGuardView.missingCount = info.missingCount;
    g_legacyGuardView.backupPath = info.backupPath;
}

static std::string resolvePreviewDisplayName(const StoreItemPreview& item) {
    if (item.baseRecord.empty()) return item.displayName;
    std::string base = filter_svc::localizedEntryName(item.baseRecord, "");
    std::string pre = item.prefixRecord.empty() ? std::string() : filter_svc::localizedEntryName(item.prefixRecord, "");
    std::string suf = item.suffixRecord.empty() ? std::string() : filter_svc::localizedEntryName(item.suffixRecord, "");
    if (!base.empty()) {
        std::string out;
        if (!pre.empty()) out += pre + " ";
        out += base;
        if (!suf.empty()) out += " " + suf;
        return out;
    }
    return item.displayName;
}

static void enrichPreviewList(std::vector<StoreItemPreview>& list) {
    for (auto& p : list) {
        const std::string loc = resolvePreviewDisplayName(p);
        if (!loc.empty()) p.displayName = loc;
    }
}

static void enrichConflictReportNames(StoreConflictReport& report) {
    enrichPreviewList(report.sideA.lastItems);
    enrichPreviewList(report.sideB.lastItems);
    enrichPreviewList(report.diff.onlyInAPreview);
    enrichPreviewList(report.diff.onlyInBPreview);
    enrichPreviewList(report.diff.sameIdDiffPreview);
    if (report.pendingReturn.active && !report.pendingReturn.baseRecord.empty()) {
        StoreItemPreview tmp{};
        tmp.baseRecord = report.pendingReturn.baseRecord;
        tmp.displayName = report.pendingReturn.displayName;
        const std::string loc = resolvePreviewDisplayName(tmp);
        if (!loc.empty()) report.pendingReturn.displayName = loc;
    }
}

static void refreshStoreIssueFromState() {
    if (g_cloudModePaused) {
        g_storeIssue.store("云存档设置已变更，返回主菜单后将自动切换装备库", std::memory_order_release);
        return;
    }
    if (const uint32_t unsupported = storeUnsupportedVersion()) {
        snprintf(g_unsupportedMsg, sizeof(g_unsupportedMsg),
                 "检测到更新版本的装备存档（v%u），当前盒子仅支持到 v2，请升级盒子后再使用（已保护现有存档）",
                 unsupported);
        g_storeIssue.store(g_unsupportedMsg, std::memory_order_release);
        return;
    }
    const StoreConflictReport report = storeConflictReport();
    if (report.active && report.blocking) {
        switch (report.kind) {
        case StoreConflictKind::WalNewerThanMain:
            g_storeIssue.store("检测到更新代数日志但主存档未同步到位，已只读保护。请点击「处理存档冲突」",
                               std::memory_order_release);
            return;
        case StoreConflictKind::CloudWalMissing:
            g_storeIssue.store("云端缺少未合并的改动日志，已保留本机备份并只读保护。请点击「处理存档冲突」",
                               std::memory_order_release);
            return;
        case StoreConflictKind::CloudMainMissing:
            g_storeIssue.store("Steam 云端主存档缺失，已保留本机备份。请点击「处理存档冲突」",
                               std::memory_order_release);
            return;
        case StoreConflictKind::PendingReturnUnresolved:
            g_storeIssue.store("存在未核对完成的取回记录，当前只读。请点击「处理存档冲突」核对结案",
                               std::memory_order_release);
            return;
        case StoreConflictKind::DamagedRescue:
            g_storeIssue.store("装备存档存在损坏或序号断档，已只读抢救并保护原文件。请点击「处理存档冲突」",
                               std::memory_order_release);
            return;
        case StoreConflictKind::WalMismatch:
        default:
            g_storeIssue.store("装备库与最近的改动不一致，当前只能查看。请点击「处理存档冲突」",
                               std::memory_order_release);
            return;
        }
    }
    if (!storeWritable()) {
        const char* reason = storeBlockReason();
        g_storeIssue.store(reason ? reason : (storeUsesSteam() ? "Steam 装备库暂不可写，请检查日志" : "本地装备库暂不可写"),
                           std::memory_order_release);
        return;
    }
    g_storeIssue.store(nullptr, std::memory_order_release);
}

static void syncUnifiedConflictState(bool failed = false, const std::string& failReason = {}) {
    StoreConflictReport rep = storeConflictReport();
    if (rep.active) enrichConflictReportNames(rep);
    {
        std::lock_guard<std::mutex> lk(g_unifiedMu);
        g_unifiedUiState.report = std::move(rep);
        g_unifiedUiState.pending = false;
        g_unifiedUiState.failed = failed;
        g_unifiedUiState.failReason = failReason;
        g_unifiedUiState.activeHistoryId.clear();
    }
    const WalConflictInfo conflict = storeWalConflict();
    g_conflictActive.store(conflict.active, std::memory_order_release);
    g_conflictAddCount.store(conflict.addCount, std::memory_order_relaxed);
    g_conflictRemoveCount.store(conflict.removeCount, std::memory_order_relaxed);
    g_conflictResolution.store(0, std::memory_order_relaxed);
    g_conflictFailed.store(false, std::memory_order_relaxed);

    const StoreRescueInfo rescue = storeRescueInfo();
    g_rescueActive.store(rescue.active, std::memory_order_release);
    g_rescueCount.store(rescue.rescuedCount, std::memory_order_relaxed);
    g_rescueDamaged.store(rescue.damagedFrames, std::memory_order_relaxed);
    g_rescueAnchorUnverified.store(rescue.anchorUnverified, std::memory_order_relaxed);
    g_rescuePending.store(false, std::memory_order_relaxed);
    g_rescueFailed.store(false, std::memory_order_relaxed);
    refreshStoreIssueFromState();
}

static uint64_t wallClockTimeMs() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
    return ticks > kEpochDiff100ns ? (ticks - kEpochDiff100ns) / 10000ULL : 0ULL;
}

void initStore(GameCloudState gameCloudState) {
    const auto totalStarted = PerfClock::now();
    logPerfMem("initStore.begin", 0.0);
    g_activeCloudMode = gameCloudState;
    g_cloudModePaused = false;
    g_conflictToastShown = false;
    const char* local = getenv("LOCALAPPDATA");
    if (!local) {
        logf("FATAL 取不到 LOCALAPPDATA");
        g_storeIssue.store("打开装备库失败");
        return;
    }
    g_storeDir = std::string(local) + "\\GDIB";
    const std::string legacyGdiaDir = std::string(local) + "\\GDIA";
    ensureDir(g_storeDir);
    const auto tPrepare = PerfClock::now();
    const std::string cacheDir = prepareStore(g_storeDir, gameCloudState, legacyGdiaDir);
    logPerfMem("initStore.prepareStore", perfMs(PerfClock::now() - tPrepare));
    ensureDir(cacheDir + "\\icons");
    icons::init(cacheDir);

    // 提前打开 ARZ 并注入类型解析器，使 schema=2 描述索引与面板类型下拉 100% 一致
    if (!arz::isOpen()) {
        const std::string& root = platform::gameRoot();
        if (!root.empty()) {
            const auto tArz = PerfClock::now();
            if (arz::openAll(root))
                logf("ARZ 已打开（%zu 条记录，含资料片库）", arz::recordCount());
            logPerfMem("initStore.arzOpenAll", perfMs(PerfClock::now() - tArz));
        }
    }
    descSetTypeResolver(bridgeItemTypeLabel);

    // 装备本体（GSV2 + WAL v2）+ 描述缓存（SQLite schema=2，可重建）：都由 core::lib 打开
    const auto tLibInit = PerfClock::now();
    const lib::InitResult loaded = lib::init(cacheDir);
    filter_svc::init(g_storeDir);
    codex::setOnCatalogReady([](const std::string& dbPath, uint64_t epoch) {
        filter_svc::refreshCodexIndexIfNeeded(dbPath, epoch);
    });
    filter_svc::loadCodexIndexFromPath(g_storeDir + "\\codex.db");
    filter_svc::syncStashCounts();
    {
        char extra[128] = {};
        snprintf(extra, sizeof(extra), "loaded=%zu storeOk=%d", loaded.loaded, loaded.storeOk ? 1 : 0);
        logPerfMem("initStore.libInit", perfMs(PerfClock::now() - tLibInit), extra);
    }
    const std::string& descStamp = loaded.descStamp;
    if (const uint32_t id = storeInterruptedReturn()) lib::markReturned(id);
    resetPickupRecoveryMemory();
    if (loaded.storeOk) loadPickupRecovery();
    g_legacyRelockPending.store(false, std::memory_order_relaxed);
    syncLegacyGuardView(false);
    syncUnifiedConflictState(false);

    // store_test.txt：自检 items.gsv 的追加 / 读回 / 删除（一次性，跑完自动删标记）
    if (!storeUsesSteam() &&
        GetFileAttributesA((g_storeDir + "\\store_test.txt").c_str()) != INVALID_FILE_ATTRIBUTES) {
        ItemRecord probe;
        probe.timeMs = wallClockTimeMs();
        probe.level = 84;
        probe.baseRecord = "records/items/selftest/base.dbr";
        probe.prefixRecord = "records/items/lootaffixes/prefix/selftest_a.dbr";
        probe.seed = 0x12345678u;
        probe.relicSeed = 7;
        probe.stackSize = 3;
        probe.mod = "selftest-mod";
        const uint32_t id = storeAppend(probe);
        std::vector<ItemRecord> back;
        storeLoadAll(back);
        bool same = false;
        for (const auto& x : back) {
            if (x.id == id && x.seed == probe.seed && x.relicSeed == probe.relicSeed &&
                x.stackSize == probe.stackSize && x.baseRecord == probe.baseRecord &&
                x.prefixRecord == probe.prefixRecord && x.mod == probe.mod) {
                same = true;
                break;
            }
        }
        const bool removed = storeRemove(id);
        logf("[自检] items.gsv 追加/读回/删除：id=%u 一致=%d 删除=%d", id, same ? 1 : 0,
             removed ? 1 : 0);
        DeleteFileA((g_storeDir + "\\store_test.txt").c_str());
    }

    g_startMs = GetTickCount64();
    g_forceTest =
        (GetFileAttributesA((g_storeDir + "\\autotest.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    g_iconProbe =
        (GetFileAttributesA((g_storeDir + "\\icon_probe.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    // refresh_test.txt：进世界 6 秒后自动触发一次「刷新缓存」，用于无人值守验证
    g_refreshTest =
        (GetFileAttributesA((g_storeDir + "\\refresh_test.txt").c_str()) != INVALID_FILE_ATTRIBUTES);

    // 数据指纹：以描述缓存里记的为准，缺库/不一致都提示刷新
    // 游戏根目录由 platform::gameRoot() 惰性解析
    const auto tStamp = PerfClock::now();
    if (platform::gameRoot().empty()) {
        logf("WARN 取不到游戏根目录，跳过数据指纹");
    } else {
        const std::string cur = platform::buildDataStamp();
        g_dataStampCurrent = cur;
        g_dataStampSaved = descStamp;
        if (lib::count() == 0 || descStamp.empty()) {
            g_dataChanged = lib::count() == 0 ? 0 : 1;
            if (g_dataChanged) logf("数据指纹：描述缓存缺失，面板会提示「刷新缓存」");
        } else {
            g_dataChanged = (descStamp != cur) ? 1 : 0;
            if (g_dataChanged) {
                logf("数据指纹与描述缓存不一致：游戏数据更新过，面板会提示「刷新缓存」");
                platform::logStampDiff(descStamp, cur);
            } else {
                logf("数据指纹：与描述缓存一致（%zu 项）", std::count(cur.begin(), cur.end(), '\n'));
            }
        }
    }
    logPerfMem("initStore.dataStamp", perfMs(PerfClock::now() - tStamp));

    // 普通/专家库存互不相通：启动时把件数写进日志，手动验证时一眼能看出有没有混
    size_t nNormal = 0, nHard = 0;
    lib::countByMode(nNormal, nHard);
    logf("库存模式：普通 %zu 件 / 专家 %zu 件", nNormal, nHard);

    logf("store: %s，已载入 %zu 件（本体 %s / 描述 %s），自动测试=%s", g_storeDir.c_str(),
         loaded.loaded, storePath().c_str(), descStamp.empty() ? "缺失" : "就绪",
         g_forceTest ? "开（忽略仓库打开门槛）" : "关");
    // 首次拾取可能早于打开面板，初始化时就恢复本机开关。
    g_groundPickupEnabled.store(platform::loadGroundPickupPref(g_storeDir));
    logf("地面拾取自动入库设置：%s", groundPickupEnabled() ? "开" : "关");
    logPerfMem("initStore.total", perfMs(PerfClock::now() - totalStarted));
    g_storeInitialized.store(true, std::memory_order_release);
}

bool storeInitialized() { return g_storeInitialized.load(std::memory_order_acquire); }
const char* storeIssue() { return g_storeIssue.load(std::memory_order_acquire); }

StoreConflictView storeConflictView() {
    StoreConflictView view;
    view.active = g_conflictActive.load(std::memory_order_acquire);
    view.pending = g_conflictResolution.load(std::memory_order_acquire) != 0;
    view.failed = g_conflictFailed.load(std::memory_order_acquire);
    view.addCount = g_conflictAddCount.load(std::memory_order_relaxed);
    view.removeCount = g_conflictRemoveCount.load(std::memory_order_relaxed);
    return view;
}

void requestStoreConflictResolution(bool rescueAdds) {
    if (!g_conflictActive.load(std::memory_order_acquire)) return;
    int idle = 0;
    if (g_conflictResolution.compare_exchange_strong(idle, rescueAdds ? 1 : -1))
        g_conflictFailed.store(false, std::memory_order_release);
}

StoreRescueView storeRescueView() {
    StoreRescueView view;
    view.active = g_rescueActive.load(std::memory_order_acquire);
    view.pending = g_rescuePending.load(std::memory_order_acquire);
    view.failed = g_rescueFailed.load(std::memory_order_acquire);
    view.rescuedCount = g_rescueCount.load(std::memory_order_relaxed);
    view.damagedFrames = g_rescueDamaged.load(std::memory_order_relaxed);
    view.anchorUnverified = g_rescueAnchorUnverified.load(std::memory_order_relaxed);
    return view;
}

void requestStoreRescueConfirm() {
    if (!g_rescueActive.load(std::memory_order_acquire)) return;
    bool idle = false;
    if (g_rescuePending.compare_exchange_strong(idle, true))
        g_rescueFailed.store(false, std::memory_order_release);
}

StoreLegacyGuardView storeLegacyGuardView() {
    std::lock_guard<std::mutex> lk(g_legacyGuardMu);
    StoreLegacyGuardView view = g_legacyGuardView;
    view.pending = g_legacyRelockPending.load(std::memory_order_acquire);
    return view;
}

void requestStoreLegacyRelock() {
    {
        std::lock_guard<std::mutex> lk(g_legacyGuardMu);
        if (!g_legacyGuardView.active) return;
        g_legacyGuardView.failed = false;
    }
    bool idle = false;
    g_legacyRelockPending.compare_exchange_strong(idle, true);
}

UnifiedConflictUiState unifiedConflictUiState() {
    std::lock_guard<std::mutex> lk(g_unifiedMu);
    return g_unifiedUiState;
}

void requestUnifiedConflictAction(StoreConflictAction action) {
    std::lock_guard<std::mutex> lk(g_unifiedMu);
    if (!g_unifiedUiState.report.active || g_unifiedUiState.pending) return;
    g_unifiedUiState.pending = true;
    g_unifiedUiState.failed = false;
    g_unifiedUiState.failReason.clear();
    g_unifiedActionRequested = true;
    g_unifiedRequestedAction = action;
    g_unifiedRequestedHistoryId = g_unifiedUiState.activeHistoryId;
}

void dismissVersionSwitchNotice() {
    storeDismissVersionNotice();
    std::lock_guard<std::mutex> lk(g_unifiedMu);
    if (g_unifiedUiState.activeHistoryId.empty() && !g_unifiedUiState.report.blocking) {
        g_unifiedUiState = {};
    }
}

void requestHistoryRefresh() {
    std::lock_guard<std::mutex> lk(g_unifiedMu);
    g_historyRefreshRequested = true;
}

std::vector<StoreHistoryEntry> cachedHistoryEntries() {
    std::lock_guard<std::mutex> lk(g_unifiedMu);
    return g_historyCache;
}

void requestHistoryCompare(const std::string& historyId) {
    std::lock_guard<std::mutex> lk(g_unifiedMu);
    if (g_unifiedUiState.pending) return;
    g_historyCompareRequested = true;
    g_historyCompareId = historyId;
}

void clearHistoryCompare() {
    std::lock_guard<std::mutex> lk(g_unifiedMu);
    if (!g_unifiedUiState.activeHistoryId.empty()) {
        StoreConflictReport rep = storeConflictReport();
        if (rep.active) enrichConflictReportNames(rep);
        g_unifiedUiState.report = std::move(rep);
        g_unifiedUiState.activeHistoryId.clear();
        g_unifiedUiState.failed = false;
        g_unifiedUiState.failReason.clear();
    }
}

void requestHistoryApply(const std::string& historyId, StoreConflictAction action) {
    std::lock_guard<std::mutex> lk(g_unifiedMu);
    if (g_unifiedUiState.pending) return;
    g_unifiedUiState.pending = true;
    g_unifiedUiState.failed = false;
    g_unifiedUiState.failReason.clear();
    g_unifiedActionRequested = true;
    g_unifiedRequestedAction = action;
    g_unifiedRequestedHistoryId = historyId;
}

std::string storeModeLabel() {
    if (!storeInitialized()) return "初始化中";
    if (g_activeCloudMode == GameCloudState::Unknown) return "未知模式（只读）";
    if (storeUsesSteam()) return storeWritable() ? "Steam 云库" : "Steam 云库（只读）";
    if (g_activeCloudMode == GameCloudState::Enabled) return "本地库（Steam 云未开启）";
    return "本地库";
}

std::string storeSwitchNotice() {
    std::lock_guard<std::mutex> lk(g_noticeMu);
    return g_switchNotice;
}

void dismissStoreSwitchNotice() {
    std::lock_guard<std::mutex> lk(g_noticeMu);
    g_switchNotice.clear();
}

static bool storeModeUnchanged() {
    if (!storeInitialized()) return false;
    if (g_activeCloudMode == GameCloudState::Unknown) return false;
    const auto getCloudStorage = game::api().getCloudStorage;
    if (!getCloudStorage || !g_engine) {
        g_cloudModePaused = true;
        g_storeIssue.store("无法读取云存档开关，已暂停装备操作", std::memory_order_release);
        return false;
    }
    const GameCloudState cur = getCloudStorage(g_engine) ? GameCloudState::Enabled : GameCloudState::Disabled;
    if (cur == g_activeCloudMode) {
        if (g_cloudModePaused) {
            g_cloudModePaused = false;
            logf("STEAM 游戏内云存档开关已恢复原值，解除暂停");
            refreshStoreIssueFromState();
        }
        return true;
    }
    if (!g_cloudModePaused) {
        g_cloudModePaused = true;
        logf("STEAM 游戏内云存档开关已变更（%s → %s），%s",
             g_activeCloudMode == GameCloudState::Enabled ? "开" : "关",
             cur == GameCloudState::Enabled ? "开" : "关",
             g_worldAlive ? "退回主菜单后将自动切换装备库" : "准备在主菜单自动切换装备库");
        refreshStoreIssueFromState();
    }
    return false;
}

void processCloudModeSync() {
    if (!storeInitialized() || !g_engine || !game::api().getCloudStorage) return;
    if (g_activeCloudMode == GameCloudState::Unknown) return;

    // 首次进入角色世界时，若有阻塞型存档冲突，弹醒目提示提醒玩家按 F8 处理
    if (g_worldAlive != 0 && !g_conflictToastShown) {
        bool blocking = false;
        std::string title;
        {
            std::lock_guard<std::mutex> lk(g_unifiedMu);
            blocking = g_unifiedUiState.report.active && g_unifiedUiState.report.blocking;
            title = g_unifiedUiState.report.title;
        }
        if (blocking) {
            g_conflictToastShown = true;
            overlay::showAlertToast(title.empty() ? "检测到装备存档冲突" : title.c_str(),
                                    "请按 F8 打开盒子面板核对存档信息并选择处理方式", 6000);
        }
    }

    const GameCloudState cur =
        game::api().getCloudStorage(g_engine) ? GameCloudState::Enabled : GameCloudState::Disabled;
    if (cur == g_activeCloudMode) {
        if (g_cloudModePaused) {
            g_cloudModePaused = false;
            logf("STEAM 游戏内云存档开关已恢复原值，装备库恢复可写");
            refreshStoreIssueFromState();
        }
        return;
    }

    if (g_worldAlive != 0) {
        if (!g_cloudModePaused) {
            g_cloudModePaused = true;
            logf("STEAM 世界内检测到云存档开关变更，暂停新写入；返回主菜单后自动切换装备库");
            refreshStoreIssueFromState();
        }
        return;
    }

    // 主菜单（g_worldAlive == 0）：等待所有在途操作清空后，与游戏同步自动热切换装备库
    bool busyAction = false;
    {
        std::lock_guard<std::mutex> lk(g_unifiedMu);
        busyAction = g_unifiedUiState.pending || g_unifiedActionRequested;
    }
    const PickupState pState = g_pickupState.load();
    const bool pickupInFlight = (pState == PickupState::Saving || pState == PickupState::Cleaning);
    if (refreshBusy() || pendingInsertCount() > 0 || g_deleteRequest.load() != 0 || busyAction || pickupInFlight)
        return;

    logf("STEAM 主菜单检测到游戏云存档开关切换（%s → %s），开始自动热切换装备库",
         g_activeCloudMode == GameCloudState::Enabled ? "开" : "关",
         cur == GameCloudState::Enabled ? "开" : "关");
    // P0-01 / P1-03 / P1-08：切库前释放未交付临时对象并清空原库内存重试与拾取状态；
    // 原库磁盘上的 return.pending / pickup.pending 完整保留在原目录，切回或重启后按原库结案。
    discardPendingItem("切换装备库");
    clearPendingCloudRemoval("切换装备库（原库 return.pending 已保留）");
    resetPickupRecoveryMemory();
    if (storeWritable() && storeNeedsCheckpoint()) {
        storeCheckpointIfNeeded();
    }
    storeShutdown();
    g_storeInitialized.store(false, std::memory_order_release);
    initStore(cur);

    const std::string modeText = storeModeLabel();
    char notice[160] = {};
    snprintf(notice, sizeof(notice), "已随游戏设置自动切换至 %s（共 %zu 件）",
             modeText.c_str(), lib::count());
    {
        std::lock_guard<std::mutex> lk(g_noticeMu);
        g_switchNotice = notice;
    }
    overlay::showAlertToast("装备库已随游戏切换", notice, 4500);
}

bool groundPickupEnabled() { return g_groundPickupEnabled.load(); }
bool setGroundPickupEnabled(bool enabled) {
    g_groundPickupEnabled.store(enabled);
    if (platform::saveGroundPickupPref(g_storeDir, enabled)) return true;
    logf("地面拾取自动入库设置保存失败，本次游戏仍为%s", enabled ? "开" : "关");
    return false;
}
PickupState groundPickupState() { return g_pickupState.load(); }
bool groundPickupRecordLocked(uint32_t id) { return id && id == g_pickupStoredId.load(); }
void requestGroundPickupResolution(bool restore) { g_pickupResolution.store(restore ? 1 : -1); }

// ---------------------------------------------------------------- 托管临时对象与游戏堆回收

// 谁托管、谁回收：CreateItem 创建的临时物品由 Engine.dll 的 ObjectManager 托管，
// 仅允许对 GDIA 创建且从未交付给游戏世界/仓库的临时对象调用 DestroyObjectEx 交还引擎回收。
static bool destroyTempItem(void* item) {
    if (!item) return false;
    const auto& a = game::api();
    if (!a.getObjectManager || !a.destroyObjectEx) return false;
    void* om = a.getObjectManager();
    if (!om) return false;
    a.destroyObjectEx(om, item, nullptr, 0);
    return true;
}

static uint32_t pendingDeletedObjects() {
    const auto& a = game::api();
    if (!a.getObjectManager || !a.getNumDeletedObjects) return 0;
    void* om = a.getObjectManager();
    return om ? a.getNumDeletedObjects(om) : 0;
}

static void drainDeletedObjects(uint32_t maxCount) {
    const auto& a = game::api();
    if (!a.getObjectManager || !a.destroyPendingObjects) return;
    void* om = a.getObjectManager();
    if (om) a.destroyPendingObjects(om, maxCount);
}

// RAII 临时物品句柄：把「创建 → 读属性 → 离域交还 ObjectManager 回收」收口在同一作用域。
class TempItem {
public:
    TempItem() = default;
    explicit TempItem(void* item) : item_(item) {}
    ~TempItem() { reset(); }
    TempItem(const TempItem&) = delete;
    TempItem& operator=(const TempItem&) = delete;

    void* get() const { return item_; }
    explicit operator bool() const { return item_ != nullptr; }
    void* release() {
        void* p = item_;
        item_ = nullptr;
        return p;
    }
    bool reset(void* next = nullptr) {
        bool destroyed = false;
        if (item_ && item_ != next) destroyed = destroyTempItem(item_);
        item_ = next;
        return destroyed;
    }

private:
    void* item_ = nullptr;
};

struct ScopedReplica {
    Replica rep;
    ScopedReplica() { initReplica(rep); }
    ~ScopedReplica() { freeReplica(rep); }
    ScopedReplica(const ScopedReplica&) = delete;
    ScopedReplica& operator=(const ScopedReplica&) = delete;
};

// ---------------------------------------------------------------- 捕获

// 调游戏自己的 GetUIDisplayText —— 名称/属性/词缀都是游戏按当前语言生成的，
// 我们只负责存字符串，不做任何语言表或资源映射。
// quiet：批量重建时上千件不能每件都写日志（logf 逐行 flush，会拖慢游戏线程）。
// scratchVec：批量刷新时复用外层 vector 缓冲，每次调用后释放各行 wstring 并重置长度。
static void fillDisplayText(void* item, ItemRecord& r, bool quiet = false,
                            MsvcGameTextVector* scratchVec = nullptr) {
    if (!game::api().getMainPlayer || !g_engine) {
        if (!quiet) logf("display-text: 没有角色/引擎，跳过");
        return;
    }
    const int slot = game::displayTextSlot(item);
    if (slot < 0) {
        if (!quiet) logf("display-text: vtable 里没找到 GetUIDisplayText 槽位");
        return;
    }
    void* character = game::api().getMainPlayer(g_engine);
    MsvcGameTextVector localVec = {};
    MsvcGameTextVector* vec = scratchVec ? scratchVec : &localVec;
    clearGameTextVector(*vec);
    typedef void (*Fn)(void*, void*, void*, bool);
    void** vt = *(void***)item;
    ((Fn)vt[slot])(item, character, vec, true);

    const GameTextLineW* b = vec->begin;
    const GameTextLineW* e = vec->end;
    if (!b || !e || e <= b) {
        if (scratchVec) clearGameTextVector(*vec);
        else freeGameTextVector(*vec);
        if (!quiet) logf("display-text: 游戏返回 0 行");
        return;
    }
    size_t n = static_cast<size_t>(e - b);
    if (n > 400) n = 400;
    for (size_t i = 0; i < n; ++i) {
        const GameTextLineW* line = b + i;
        std::string text = toUtf8(line->text);
        if (!text.empty()) r.lines.push_back({line->textClass, text});
    }
    if (scratchVec) clearGameTextVector(*vec);
    else freeGameTextVector(*vec);
    if (!quiet) logf("display-text: 生成 %zu 行", r.lines.size());
}

// ---------------------------------------------------------------- 图标
// RenderTexture 没有导出访问器，但它包的 D3D11 视图一定是"vtable 落在 d3d11.dll 内"的 COM 对象。
// 于是按这个特征扫它前 0x100 字节，再用 QueryInterface 精确确认是 ShaderResourceView。
static bool inD3D11(const void* p) {
    if (!p) return false;
    HMODULE h = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)p, &h))
        return false;
    static HMODULE d3d11 = GetModuleHandleA("d3d11.dll");
    return d3d11 && h == d3d11;
}

static bool isReadableMemory(const void* addr, size_t len) {
    if (!addr || len == 0) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(addr);
    if (base < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect;
    if ((prot & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
    const DWORD low = prot & 0xFFu;
    const bool readable = (low == PAGE_READONLY || low == PAGE_READWRITE || low == PAGE_WRITECOPY ||
                           low == PAGE_EXECUTE_READ || low == PAGE_EXECUTE_READWRITE ||
                           low == PAGE_EXECUTE_WRITECOPY);
    if (!readable) return false;
    const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return base <= regionEnd && (regionEnd - base) >= len;
}

static bool isExecutableMemory(const void* addr) {
    if (!addr || reinterpret_cast<uintptr_t>(addr) < 0x10000) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(addr, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD prot = mbi.Protect;
    if ((prot & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
    const DWORD low = prot & 0xFFu;
    return low == PAGE_EXECUTE || low == PAGE_EXECUTE_READ || low == PAGE_EXECUTE_READWRITE ||
           low == PAGE_EXECUTE_WRITECOPY;
}

static void* findSRV(const void* renderTexture) {
    if (!isReadableMemory(renderTexture, 0x100)) return nullptr;
    for (int off = 0; off < 0x100; off += 8) {
        void* p = *(void* const*)((const uint8_t*)renderTexture + off);
        const uintptr_t pv = reinterpret_cast<uintptr_t>(p);
        if (pv < 0x10000 || (pv & (alignof(void*) - 1)) != 0) continue;
        if (!isReadableMemory(p, sizeof(void*))) continue;
        void* vt = *(void**)p;
        if (!inD3D11(vt) || !isReadableMemory(vt, sizeof(void*))) continue;
        void* qi = *(void**)vt;
        if (!inD3D11(qi) || !isExecutableMemory(qi)) continue;
        ID3D11ShaderResourceView* srv = nullptr;
        if (SUCCEEDED(((IUnknown*)p)->QueryInterface(IID_ID3D11ShaderResourceView, (void**)&srv)) && srv) {
            logf("icon: 找到 SRV @ RenderTexture+0x%X", off);
            return (void*)srv;
        }
    }
    return nullptr;
}

// GetBitmapName 是按类覆盖的虚函数，直接调 Item 基类那份对装备只会返回空串。
// 这里和 GetBitmap/GetUIDisplayText 一样，按对象自己的 vtable 槽位调用。
static std::string bitmapNameOf(void* item) {
    if (!item) return {};
    const int slot = game::bitmapNameSlot(item);
    if (slot >= 0) {
        MsvcString nm;
        initMsvcString(nm);
        typedef void (*NameFn)(void*, MsvcString*);
        void** vt = *(void***)item;
        ((NameFn)vt[slot])(item, &nm);
        std::string out = readMsvcString(nm);
        freeMsvcString(nm);
        return out;
    }
    if (game::api().getBitmapName) {   // 兜底：基类实现（多数子类返回空）
        MsvcString nm;
        initMsvcString(nm);
        game::api().getBitmapName(item, &nm);
        std::string out = readMsvcString(nm);
        freeMsvcString(nm);
        return out;
    }
    return {};
}

// 拿图标：优先取游戏贴图对象里的 SRV；无论成功与否，都记下 GetBitmapName，
// 之后即使物品不在游戏里，也能按名字从 Items.arc 取图（iagd 的做法）。
static void grabIcon(void* item, uint32_t itemId, const char* materiaRecord) {
    char texName[256] = {};
    const std::string s = bitmapNameOf(item);
    if (!s.empty()) snprintf(texName, sizeof(texName), "%s", s.c_str());
    logf("icon: GetBitmapName=\"%s\"", texName[0] ? texName : "(空)");

    void* srv = nullptr;
    // P1-02：ARC 已能直接定位高清贴图时完全跳过裸 RenderTexture 内存扫描（原版/DLC 物品零探测）
    const bool resolvedInArc = texName[0] != '\0' && arc::isOpen() && !arc::resolve(texName).empty();
    if (!resolvedInArc && game::api().gtGetTexture) {
        const int slot = game::bitmapSlot(item);
        if (slot >= 0) {
            typedef void* (*BitmapFn)(void*);
            void** vt = *(void***)item;
            void* gt = ((BitmapFn)vt[slot])(item);
            if (gt) {
                bool ready = game::api().gtReady ? game::api().gtReady(gt) : true;
                const void* rt = game::api().gtGetTexture(gt);
                srv = ready ? findSRV(rt) : nullptr;
                logf("icon: gt=%p ready=%d rt=%p srv=%p", gt, ready ? 1 : 0, rt, srv);
            } else {
                logf("icon: GetBitmap 返回空");
            }
        }
    }

    if (!srv && !texName[0] && !(materiaRecord && materiaRecord[0])) return;
    logf("icon: 登记 id=%u（srv=%p 贴图名=\"%s\"）", itemId, srv, texName);
    // 复制/上传/落盘由 icons 模块在渲染线程做；镶嵌物小图由 materiaRecord 离线解析
    icons::onCaptured(itemId, srv, texName, materiaRecord);
}
static bool canArchiveItem(void* item) {
    const auto& a = game::api();
    return game::isEquipment(item) && a.isSoulbound && a.isSoulboundInDbr &&
           !a.isSoulbound(item) && !a.isSoulboundInDbr(item);
}

static void notifyLibraryFull(const char* source) {
    static uint64_t lastLogMs = 0;
    const uint64_t now = GetTickCount64();
    const size_t cur = lib::count();
    const size_t limit = lib::maxItems();
    if (now - lastLogMs >= 3000) {
        lastLogMs = now;
        logf("CAPTURE 跳过（%s）：装备数量已达到上限（%zu/%zu），物品留在游戏中", source, cur, limit);
    }
    char detail[192] = {};
    snprintf(detail, sizeof(detail),
             "当前库存已达 %zu 件上限，本次装备已留在游戏中，请先取回或删除部分装备", limit);
    overlay::showAlertToast("装备数量已达到上限", detail, 4500);
}

static bool readCaptureRecord(void* item, ItemRecord& r) {
    const auto started = PerfClock::now();
    ScopedReplica scopedRep;
    Replica& rep = scopedRep.rep;
    game::api().getReplica(item, &rep);

    r.itemId = rep.id;   // 只用于日志，不再持久化
    r.timeMs = wallClockTimeMs();
    r.level = game::api().getItemLevel ? game::api().getItemLevel(item) : 0;
    r.baseRecord = readMsvcString(rep.baseRecord);
    r.prefixRecord = readMsvcString(rep.prefixRecord);
    r.suffixRecord = readMsvcString(rep.suffixRecord);
    r.modifierRecord = readMsvcString(rep.modifierRecord);
    r.materiaRecord = readMsvcString(rep.materiaRecord);
    r.relicBonus = readMsvcString(rep.relicBonus);
    r.enchantmentRecord = readMsvcString(rep.enchantmentRecord);
    r.transmuteRecord = readMsvcString(rep.transmuteRecord);
    r.ascendant1 = readMsvcString(rep.ascendant1);
    r.ascendant2 = readMsvcString(rep.ascendant2);
    r.seed = rep.seed;
    r.relicSeed = rep.relicSeed;
    r.enchantmentLevel = rep.enchantmentLevel;
    r.enchantmentSeed = rep.enchantmentSeed;
    r.var1 = rep.var1;
    memcpy(r.velocity, rep.velocity, sizeof(r.velocity));
    r.owner = rep.owner;
    r.unknownDropData = rep.unknownDropData;
    r.stackSize = rep.stackSize;
    // 堆叠物品（材料/碎片）不能按 1 件回填：CreateItem 的 stackSize=1 是取回路径验证过的，
    // 直接改大没验证过；入库又只能取回 1 件，等于吞掉其余数量。这里直接不拦，
    // 让游戏自己完成 AddItem，物品留在仓库里。
    if (r.stackSize > 1) {
        logf("CAPTURE 跳过：堆叠物品 stackSize=%u（留在游戏里，不入库）", r.stackSize);
        return false;
    }
    r.seedRerolls = rep.seedRerolls;
    r.affixRerolls = rep.affixRerolls;
    r.unknownFoa1 = rep.unknownFoa1;
    r.unknownFoa2 = rep.unknownFoa2;

    if (r.baseRecord.empty()) {
        logf("CAPTURE 跳过：baseRecord 为空（replica 不完整）");
        return false;
    }
    const int mode = currentMode();
    if (mode < 0) {
        logf("CAPTURE 跳过：拿不到当前模式（角色未加载），物品留在游戏里");
        return false;
    }
    r.hardcore = (mode == 1);
    const auto replicaRead = PerfClock::now();
    r.bitmapName = bitmapNameOf(item);
    const auto bitmapRead = PerfClock::now();
    fillDisplayText(item, r);
    r.name = text::displayName(r);
    logf("PERF CAPTURE 读取 itemId=%u 行=%zu 副本=%.3fms 贴图名=%.3fms 文本=%.3fms", r.itemId, r.lines.size(),
         perfMs(replicaRead - started), perfMs(bitmapRead - replicaRead), perfMs(PerfClock::now() - bitmapRead));
    return true;
}

static bool saveCapturedRecord(ItemRecord& r, const char* source) {
    // 指纹复用最近一次扫描的游戏数据指纹，避免每次入库重扫游戏目录。
    const auto started = PerfClock::now();
    if (g_dataStampCurrent.empty() && !platform::gameRoot().empty())
        g_dataStampCurrent = platform::buildDataStamp();
    const std::string& stamp = g_dataStampCurrent;
    const auto stamped = PerfClock::now();
    logf("PERF CAPTURE 开始写入 来源=%s itemId=%u 指纹=%.3fms", source, r.itemId, perfMs(stamped - started));
    const auto writing = PerfClock::now();
    const bool ok = lib::add(r, stamp);
    logf("PERF CAPTURE 写入结束 来源=%s itemId=%u id=%u 成功=%d 库存写入=%.3fms",
         source, r.itemId, r.id, ok, perfMs(PerfClock::now() - writing));
    return ok;
}

static bool captureItem(void* item) {
    const auto started = PerfClock::now();
    ItemRecord r;
    if (!readCaptureRecord(item, r)) return false;

    // 本体 + 描述一起落盘（id 由存储层单调分配）；写失败就把物品让回游戏。
    if (!saveCapturedRecord(r, "共享仓库")) {
        logf("CAPTURE 跳过：存储写入失败，物品留在仓库");
        return false;
    }
    const auto iconStarted = PerfClock::now();
    grabIcon(item, r.id, r.materiaRecord.c_str());
    const auto iconQueued = PerfClock::now();
    logf("PERF CAPTURE 共享仓库 id=%u 登记图标=%.3fms 总计=%.3fms", r.id,
         perfMs(iconQueued - iconStarted), perfMs(iconQueued - started));
    InterlockedIncrement(&g_captured);
    logf("CAPTURE id=%u itemId=%u lv=%u mode=%s base=%s", r.id, r.itemId, r.level,
         r.hardcore ? "专家" : "普通", r.baseRecord.c_str());
    logf("       prefix=%s suffix=%s modifier=%s", r.prefixRecord.c_str(), r.suffixRecord.c_str(),
         r.modifierRecord.c_str());
    logf("       存储=%s", storePath().c_str());
    return true;
}

// ---------------------------------------------------------------- 地面拾取转存
static void buildReplica(const ItemRecord& r, Replica& rep);

bool canObserveGroundPickup() {
    return groundPickupAvailable() && groundPickupEnabled() &&
           static_cast<DWORD>(InterlockedCompareExchange(&g_updateTid, 0, 0)) == GetCurrentThreadId() &&
           g_engine && g_worldAlive && groundPickupState() == PickupState::Ready && !refreshBusy() &&
           game::isSinglePlayer() && storeModeUnchanged() && storeWritable();
}

static void finishPickupCommit() {
    if (groundPickupState() == PickupState::Saving) {
        if (!saveCapturedRecord(g_pickupRecord, "地面拾取")) {
            if (lib::isFull()) notifyLibraryFull("地面拾取恢复");
            logf("地面拾取：正式入库失败，保留恢复副本并等待补交");
            return;
        }
        const auto& r = g_pickupRecord;
        g_pickupStoredId.store(r.id);
        icons::onCaptured(r.id, nullptr, r.bitmapName.c_str(), r.materiaRecord.c_str());
        InterlockedIncrement(&g_captured);
        logf("CAPTURE 地面拾取 id=%u itemId=%u mode=%s base=%s", r.id, r.itemId,
             r.hardcore ? "专家" : "普通", r.baseRecord.c_str());
        g_pickupState.store(PickupState::Cleaning);
    }
    if (!storeClearPickup()) {
        logf("地面拾取：暂未清理恢复副本，将重试");
        return;
    }
    g_pickupStoredId.store(0);
    g_pickupRecord = {};
    g_pickupState.store(PickupState::Ready);
}

void tryCaptureGroundPickup(void* player, void* item, uint32_t itemId) {
    if (!canObserveGroundPickup()) return;
    const auto& a = game::api();
    if (!player || !item || !itemId || player != a.getMainPlayer(g_engine) || !a.characterHasItem(player, itemId) ||
        a.isInWorld(item) || a.getObjectId(item) != itemId || !canArchiveItem(item)) return;
    if (lib::isFull()) {
        notifyLibraryFull("地面拾取");
        return;
    }

    ItemRecord record;
    if (!readCaptureRecord(item, record)) return;
    GUID guid = {};
    wchar_t tag[39] = {};
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, tag, 39)) return;
    record.cloudId = "pickup:" + std::string(tag, tag + 38);
    const uint32_t playerId = a.getObjectId(player);
    if (!playerId) return;
    if (!storeStagePickup(record)) {
        logf("地面拾取：恢复副本写入失败，装备留在角色身上 itemId=%u", itemId);
        return;
    }
    g_pickupRecord = std::move(record);
    g_pickupVaultId = storeVaultId();
    g_pickupCloudMode = g_activeCloudMode;
    logf("地面拾取恢复副本已保存 itemId=%u mode=%s name=%s base=%s seed=%u", itemId,
         g_pickupRecord.hardcore ? "专家" : "普通", g_pickupRecord.name.c_str(),
         g_pickupRecord.baseRecord.c_str(), g_pickupRecord.seed);
    g_pickupRetryMs = GetTickCount64();

    // 同一游戏线程，仍在这次拾取调用内。只有确认当前角色拥有原件才执行原版命令。
    if (player != a.getMainPlayer(g_engine) || !a.characterHasItem(player, itemId)) {
        g_pickupState.store(PickupState::Review);
        logf("地面拾取：原件归属有变化，留待核对 itemId=%u", itemId);
        return;
    }
    game::removeCharacterItem(playerId, itemId);
    if (player != a.getMainPlayer(g_engine) || a.characterHasItem(player, itemId)) {
        g_pickupState.store(PickupState::Review);
        logf("地面拾取：原版移除未确认，留待核对 itemId=%u", itemId);
        return;
    }
    g_pickupState.store(PickupState::Saving);
    finishPickupCommit();
}

void processGroundPickupRecovery() {
    const PickupState state = groundPickupState();
    if (state == PickupState::Ready || state == PickupState::Unreadable) return;
    if (!storeModeUnchanged() || !storeWritable() || refreshBusy()) return;
    // P1-08：防止切库后旧内存状态误操作新库
    if (g_pickupCloudMode != g_activeCloudMode || g_pickupVaultId != storeVaultId()) {
        logf("地面拾取恢复检测到当前库身份已变更，已丢弃内存旧状态并保留原库 pickup.pending");
        resetPickupRecoveryMemory();
        return;
    }
    if (state == PickupState::Review) {
        if (currentMode() < 0) return;
        const int resolution = g_pickupResolution.exchange(0);
        if (!resolution) return;
        const uint32_t storedId = g_pickupStoredId.load();
        if (resolution < 0 && storedId) {
            if (!lib::remove(storedId)) {
                logf("地面拾取：撤销入库失败，仍待核对 id=%u", storedId);
                return;
            }
            icons::onRemoved(storedId);
            g_pickupStoredId.store(0);
        }
        if (resolution > 0 && !storedId) {
            // 重启后副本只有装备本体，复用原版物品生成接口恢复派生显示信息；临时对象离域交还 ObjectManager 回收。
            auto& record = g_pickupRecord;
            if (record.name.empty() && game::api().createItem) {
                Replica rep = {};
                buildReplica(record, rep);
                TempItem item(game::api().createItem(&rep));
                freeReplica(rep);
                if (item) {
                    if (game::api().getItemLevel) record.level = game::api().getItemLevel(item.get());
                    record.bitmapName = bitmapNameOf(item.get());
                    fillDisplayText(item.get(), record, true);
                }
                record.name = text::displayName(record);
            }
            g_pickupState.store(PickupState::Saving);
        } else {
            g_pickupState.store(PickupState::Cleaning);
        }
    } else if (GetTickCount64() - g_pickupRetryMs < 5000) {
        return;
    }
    g_pickupRetryMs = GetTickCount64();
    finishPickupCommit();
}

void processDelete() {
    const uint32_t id = g_deleteRequest.load();
    if (!id || refreshBusy()) return;

    ItemRecord item;
    const int mode = currentMode();
    const bool deleted = mode >= 0 && storeModeUnchanged() && storeWritable() &&
                         !groundPickupRecordLocked(id) && lib::read(id, item) &&
                         item.hardcore == (mode == 1) && item.returnState == ReturnState::Available &&
                         lib::remove(id);
    if (deleted) {
        icons::onRemoved(id);
        logf("已删除装备 id=%u", id);
    } else {
        logf("删除装备失败 id=%u", id);
    }
    g_deleteFailed.store(!deleted);
    g_deleteRequest.store(0);
}

void processStoreConflictResolution() {
    if (!storeInitialized() || refreshBusy()) return;

    // P0-02：非阻塞 VersionSwitched 提示期间若活跃库已变动（存取或启动导入），自动刷新 UI 报告快照
    {
        static uint64_t lastSyncedVer = 0;
        const uint64_t curVer = lib::version();
        bool needLiveSync = false;
        if (curVer != lastSyncedVer) {
            std::lock_guard<std::mutex> lk(g_unifiedMu);
            needLiveSync = g_unifiedUiState.report.active && !g_unifiedUiState.report.blocking &&
                           g_unifiedUiState.report.kind == StoreConflictKind::VersionSwitched &&
                           g_unifiedUiState.activeHistoryId.empty() && !g_unifiedUiState.pending;
        }
        if (needLiveSync) {
            lastSyncedVer = curVer;
            syncUnifiedConflictState(false);
        }
    }

    // 1) 历史备份列表刷新与只读对比请求（均在游戏线程安全读取磁盘与本地化名称）
    {
        bool needList = false;
        bool needCompare = false;
        std::string compareId;
        {
            std::lock_guard<std::mutex> lk(g_unifiedMu);
            needList = g_historyRefreshRequested;
            g_historyRefreshRequested = false;
            needCompare = g_historyCompareRequested;
            g_historyCompareRequested = false;
            compareId = g_historyCompareId;
        }
        if (needList) {
            auto entries = storeListHistory();
            for (auto& e : entries) enrichPreviewList(e.summary.lastItems);
            std::lock_guard<std::mutex> lk(g_unifiedMu);
            g_historyCache = std::move(entries);
        }
        if (needCompare && !compareId.empty()) {
            StoreConflictReport rep;
            if (storeBuildHistoryCompare(compareId, rep)) {
                enrichConflictReportNames(rep);
                std::lock_guard<std::mutex> lk(g_unifiedMu);
                g_unifiedUiState.report = std::move(rep);
                g_unifiedUiState.activeHistoryId = compareId;
                g_unifiedUiState.failed = false;
                g_unifiedUiState.failReason.clear();
            }
        }
    }

    // 2) 统一冲突裁决 / 历史备份恢复执行
    {
        bool runAction = false;
        StoreConflictAction action = StoreConflictAction::AdoptA;
        std::string histId;
        {
            std::lock_guard<std::mutex> lk(g_unifiedMu);
            if (g_unifiedActionRequested) {
                runAction = true;
                g_unifiedActionRequested = false;
                action = g_unifiedRequestedAction;
                histId = g_unifiedRequestedHistoryId;
            }
        }
        if (runAction) {
            if (!storeModeUnchanged()) {
                syncUnifiedConflictState(true, "云存档设置已变更，请先返回主菜单完成切换后再操作。");
                return;
            }
            std::vector<ItemRecord> newItems;
            const bool ok = histId.empty()
                                ? storeResolveConflict(action, newItems)
                                : storeApplyHistoryAction(histId, action, newItems);
            if (!ok) {
                // P1-05：若主档已提交但 WAL 重置失败，同步刷新新的阻塞报告并替换内存视图（如已切主档）
                syncUnifiedConflictState(true, "操作失败，请检查日志、Steam 云状态或先结案待核对取回。");
                return;
            }
            // P1-03：整库替换前必须回收未交付的满仓缓存临时对象，防止同号新记录误复用旧 Item*
            discardPendingItem("装备库已替换");
            clearPendingCloudRemoval("装备库已替换");
            std::string descStamp;
            lib::replaceAll(std::move(newItems), descStamp);
            if (g_dataStampCurrent.empty() && !platform::gameRoot().empty())
                g_dataStampCurrent = platform::buildDataStamp();
            g_dataChanged = (lib::count() > 0 && (descStamp.empty() || descStamp != g_dataStampCurrent)) ? 1 : 0;
            filter_svc::syncStashCounts();
            auto entries = storeListHistory();
            for (auto& e : entries) enrichPreviewList(e.summary.lastItems);
            {
                std::lock_guard<std::mutex> lk(g_unifiedMu);
                g_historyCache = std::move(entries);
            }
            syncUnifiedConflictState(false);
            overlay::showAlertToast("存档处理已完成",
                                    g_dataChanged ? "已切换/更新装备库，如需完整属性可点击「刷新缓存」"
                                                  : "装备库已恢复正常可写状态",
                                    4000);
            return;
        }
    }

    if (g_legacyRelockPending.load(std::memory_order_acquire)) {
        const bool ok = storeModeUnchanged() && storeRelockLegacyTombstone();
        g_legacyRelockPending.store(false, std::memory_order_release);
        syncLegacyGuardView(!ok);
        return;
    }
    if (g_rescuePending.load(std::memory_order_acquire)) {
        if (!storeModeUnchanged() || !storeConfirmRescue()) {
            g_rescueFailed.store(true, std::memory_order_release);
            g_rescuePending.store(false, std::memory_order_release);
            return;
        }
        g_rescueActive.store(false, std::memory_order_release);
        g_rescueCount.store(0, std::memory_order_relaxed);
        g_rescueDamaged.store(0, std::memory_order_relaxed);
        g_rescueAnchorUnverified.store(false, std::memory_order_relaxed);
        g_rescueFailed.store(false, std::memory_order_release);
        g_rescuePending.store(false, std::memory_order_release);
        g_storeIssue.store(storeWritable() ? nullptr
                                           : (storeUsesSteam() ? "Steam 装备库暂不可写，请检查日志" : "本地装备库暂不可写"),
                           std::memory_order_release);
        return;
    }
    const int action = g_conflictResolution.load(std::memory_order_acquire);
    if (!action) return;
    if (!storeModeUnchanged()) {
        g_conflictResolution.store(0, std::memory_order_release);
        g_conflictFailed.store(true, std::memory_order_release);
        return;
    }

    std::vector<ItemRecord> rescued;
    const bool ok = storeResolveWalConflict(action > 0, rescued);
    if (!ok) {
        g_conflictFailed.store(true, std::memory_order_release);
        g_conflictResolution.store(0, std::memory_order_release);
        return;
    }

    if (!rescued.empty()) {
        // 小批量抢救直接生成显示文本与图标；大批量先按 DBR 名称入库并提示刷新缓存，避免卡主线程。
        const bool canGenText = rescued.size() <= 32 && g_engine && game::api().createItem &&
                                game::api().getMainPlayer && game::api().getMainPlayer(g_engine);
        for (auto& record : rescued) {
            if (canGenText) {
                Replica rep = {};
                buildReplica(record, rep);
                TempItem item(game::api().createItem(&rep));
                freeReplica(rep);
                if (item) {
                    if (game::api().getItemLevel) record.level = game::api().getItemLevel(item.get());
                    record.bitmapName = bitmapNameOf(item.get());
                    fillDisplayText(item.get(), record, true);
                }
            }
            record.name = text::displayName(record);
        }
        if (g_dataStampCurrent.empty() && !platform::gameRoot().empty())
            g_dataStampCurrent = platform::buildDataStamp();
        lib::addRescued(rescued, g_dataStampCurrent);
        for (const auto& record : rescued) {
            icons::onCaptured(record.id, nullptr, record.bitmapName.c_str(), record.materiaRecord.c_str());
        }
        if (!canGenText) {
            g_dataChanged = 1;
            logf("WAL 冲突抢救 %zu 件装备，请点「刷新缓存」补齐属性文本", rescued.size());
        }
    }

    g_conflictActive.store(false, std::memory_order_release);
    g_conflictAddCount.store(0, std::memory_order_relaxed);
    g_conflictRemoveCount.store(0, std::memory_order_relaxed);
    g_conflictFailed.store(false, std::memory_order_release);
    g_conflictResolution.store(0, std::memory_order_release);
    g_storeIssue.store(storeWritable() ? nullptr
                                       : (storeUsesSteam() ? "Steam 装备库暂不可写，请检查日志" : "本地装备库暂不可写"),
                       std::memory_order_release);
}

void processStoreCheckpoint() {
    if (!storeInitialized() || g_stashOpen || refreshBusy()) return;
    if (groundPickupState() == PickupState::Saving) return;
    if (!storeModeUnchanged() || !storeNeedsCheckpoint()) return;
    static uint64_t nextRetryMs = 0;
    const uint64_t now = GetTickCount64();
    if (now < nextRetryMs) return;
    if (!storeCheckpointIfNeeded()) nextRetryMs = now + 5000;
}

static uint64_t g_insertRetryAtMs = 0;        // 仅满仓或失败时退避（正常连续回填不等待 1 秒）
static uint64_t g_cloudRemovalRetryAtMs = 0;  // Steam 补交清块退避（5 秒）
static uint64_t g_lastInsertSoundMs = 0;      // 连续回填音效去重：同批只响一声，避免爆音
static bool g_fullToastShown = false;         // 满页提示是否已弹出（玩家无操作时不再重复弹）
static uint64_t g_fullToastSackSig = 0;       // 上次满页提示时目标页的布局指纹
static size_t g_fullToastPendingCount = 0;    // 上次满页提示时的剩余队列件数
static uint32_t g_fullToastFrontId = 0;       // 上次满页提示时的队首装备 ID
struct PendingCloudRemoval {
    uint32_t id = 0;
    uint64_t vaultId = 0;
    GameCloudState mode = GameCloudState::Unknown;
    uint64_t contentSig = 0;
    void clear() { id = 0; vaultId = 0; mode = GameCloudState::Unknown; contentSig = 0; }
    explicit operator bool() const { return id != 0; }
};
static PendingCloudRemoval g_pendingCloudRemoval;  // 已交付游戏，重试时只提交原库 Steam 清块
// 取回失败时保留已经 CreateItem 出来的临时对象，下次重试直接复用；
// 若队列变更、装备内容/库身份变更或丢弃该请求，通过 ObjectManager::DestroyObjectEx 交还引擎回收（谁托管、谁回收）。
static void* g_pendingItem = nullptr;
static uint32_t g_pendingItemId = 0;
static uint64_t g_pendingItemVaultId = 0;
static uint64_t g_pendingItemContentSig = 0;
static uint64_t g_lastInsertFailLogMs = 0;

static void clearPendingCloudRemoval(const char* reason) {
    if (g_pendingCloudRemoval) {
        logf("STEAM 暂停内存取回补交 id=%u（%s）", g_pendingCloudRemoval.id, reason);
    }
    g_pendingCloudRemoval.clear();
    g_cloudRemovalRetryAtMs = 0;
}

static void discardPendingItem(const char* reason) {
    if (g_pendingItem) {
        const bool recycled = destroyTempItem(g_pendingItem);
        logf("INSERT 清理未插入的旧对象 id=%u（%s，%s）", g_pendingItemId, reason,
             recycled ? "已交还 ObjectManager 回收" : "回收接口缺失，降级保留");
    }
    g_pendingItem = nullptr;
    g_pendingItemId = 0;
    g_pendingItemVaultId = 0;
    g_pendingItemContentSig = 0;
}

static void buildReplica(const ItemRecord& r, Replica& rep) { buildItemReplica(r, rep); }

void processInserts() {
    if (!g_engine || !storeModeUnchanged()) return;
    if (g_pendingCloudRemoval) {
        // P0-01：补交前严格核对原库模式、vaultId 与装备内容校验值，绝不误删异库同号装备
        if (g_pendingCloudRemoval.mode != g_activeCloudMode ||
            g_pendingCloudRemoval.vaultId != storeVaultId()) {
            clearPendingCloudRemoval("当前库身份或模式已变更，禁止跨库误删");
            return;
        }
        ItemRecord curItem;
        if (!lib::read(g_pendingCloudRemoval.id, curItem) ||
            itemContentSignature(curItem) != g_pendingCloudRemoval.contentSig) {
            clearPendingCloudRemoval("目标装备已不存在或内容已变化");
            return;
        }
        const uint64_t now = GetTickCount64();
        if (now < g_cloudRemovalRetryAtMs) return;
        g_cloudRemovalRetryAtMs = now + 5000;
        const uint32_t pendingId = g_pendingCloudRemoval.id;
        if (lib::remove(pendingId)) {
            icons::onRemoved(pendingId);
            logf("STEAM 已补交取回 id=%u", pendingId);
            g_pendingCloudRemoval.clear();
            g_cloudRemovalRetryAtMs = 0;
            storeFinishReturn();
            g_storeIssue.store(storeWritable() ? nullptr : "Steam 取回记录暂未清理，请重启游戏");
        }
        return;
    }
    if (!storeWritable()) return;
    if (refreshBusy()) return;   // 重建期间不取回：库和面板列表都在改写中
    if (!g_stashOpen && !g_forceTest) {
        // 仓库关闭后清掉满仓退避与一次性提示标记：玩家下次再打开仓库时立刻响应并按需提醒
        g_insertRetryAtMs = 0;
        g_fullToastShown = false;
        // 面板里点过「取回」后，要等玩家在游戏里打开共享仓库；10 秒一条，别刷屏
        uint32_t id = 0;
        if (lib::pendingFront(id)) {
            const uint64_t now = GetTickCount64();
            if (now - g_lastInsertFailLogMs > 10000) {
                g_lastInsertFailLogMs = now;
                logf("INSERT 等待：共享仓库还没打开（id=%u，打开共享仓库后自动回填）", id);
            }
        }
        return;
    }
    if (game::api().getMainPlayer && !game::api().getMainPlayer(g_engine)) return;
    // 若处于满页等待态，实时监测玩家是否动了目标页装备（拿走/拖放/整理）：
    // 一旦有操作立刻取消 1 秒退避，0 延迟尝试补填或更新一次性提示；无操作则保持静默不刷屏。
    if (g_fullToastShown) {
        void* target = returnTargetSack(nullptr, nullptr);
        if (target && sackLayoutSignature(target) != g_fullToastSackSig) {
            g_insertRetryAtMs = 0;
        }
    }
    if (GetTickCount64() < g_insertRetryAtMs) return;

    // 正常回填按每帧时间预算连续铺入（10ms/帧，最多 8 件/帧），告别 1 秒 1 件逐个蹦出；
    // 一旦遇到满仓、存储不可写或任何游戏拒绝，立刻停止本帧循环并进入 1000ms 重试退避。
    constexpr auto kInsertFrameBudget = std::chrono::milliseconds(10);
    constexpr int kMaxItemsPerFrame = 8;
    const auto frameStarted = PerfClock::now();
    int insertedThisFrame = 0;

    while (insertedThisFrame < kMaxItemsPerFrame) {
        if (!storeWritable() || g_pendingCloudRemoval || (!g_stashOpen && !g_forceTest)) break;
        const uint64_t now = GetTickCount64();

        uint32_t id = 0;
        if (!lib::pendingFront(id)) {
            discardPendingItem("队列已空");
            g_fullToastShown = false;
            break;
        }
        if (groundPickupRecordLocked(id)) {
            g_insertRetryAtMs = now + 1000;
            break;
        }
        if (g_pendingItemId != id) {
            discardPendingItem("队首变更");
            g_pendingItemId = id;
        }

        ItemRecord r;
        if (!lib::read(id, r) || r.returnState == ReturnState::Returned) {
            lib::pendingDrop(id);
            discardPendingItem("记录已取回或不存在");
            continue;
        }
        const uint64_t itemSig = itemContentSignature(r);
        const uint64_t curVaultId = storeVaultId();
        if (g_pendingItem &&
            (g_pendingItemId != id || g_pendingItemVaultId != curVaultId || g_pendingItemContentSig != itemSig)) {
            discardPendingItem("同号装备内容或库身份已变更");
        }
        g_pendingItemId = id;

        // 跨模式回填 = 把专家装备塞进普通仓库（反之亦然），绝对不允许。
        // 队列可能是在另一个角色下排的（排队后换人），这里以当前角色为准再核一次。
        const int mode = currentMode();
        if (mode < 0) {
            if (now - g_lastInsertFailLogMs > 10000) {
                g_lastInsertFailLogMs = now;
                logf("INSERT 暂停：拿不到当前模式（角色未加载）");
            }
            g_insertRetryAtMs = now + 1000;
            break;
        }
        if (r.hardcore != (mode == 1)) {
            discardPendingItem("模式不匹配");
            lib::pendingDrop(id);
            logf("INSERT 丢弃 id=%u：这件属于%s模式，当前是%s模式", id, r.hardcore ? "专家" : "普通",
                 modeName(mode));
            continue;
        }

        void* item = g_pendingItem;
        if (!item) {
            Replica rep = {};
            buildReplica(r, rep);

            logf("INSERT[1/4] 开始：id=%u base=%s stackSize=1", id, r.baseRecord.c_str());
            item = game::api().createItem(&rep);
            freeReplica(rep);
            logf("INSERT[2/4] CreateItem -> %p", item);
            if (!item) {
                logf("INSERT 失败：CreateItem 返回空");
                lib::pendingDrop(id);
                g_pendingItem = nullptr;
                g_pendingItemId = 0;
                g_insertRetryAtMs = now + 1000;
                break;
            }
            g_pendingItem = item;
            g_pendingItemId = id;
            g_pendingItemVaultId = curVaultId;
            g_pendingItemContentSig = itemSig;
        }

        float pos[4] = {0, 0, 0, 0};
        size_t page = 0, pages = 0;
        void* sack = returnSack(item, pos, &page, &pages);
        logf("INSERT[3/4] FindNextPosition -> %d  page=%zu/%zu pos=(%.2f,%.2f)", sack ? 1 : 0, page, pages,
             pos[0], pos[1]);
        if (sack && pages == 1)
            logf("INSERT 回填：共享仓库只有 1 页（没买额外页），直接放这一页");
        if (!sack) {
            if (now - g_lastInsertFailLogMs > 10000) {
                g_lastInsertFailLogMs = now;
                if (pages <= 1)
                    logf("INSERT 暂停：共享仓库唯一一页已满，物品留在库里等下次（复用同一 Item*）");
                else
                    logf("INSERT 暂停：共享仓库倒数第二页（第 %zu/%zu 页）已满，物品留在库里等腾出空间（复用同一 Item*）",
                         pages - 1, pages);
            }
            // 仅在首次满页、或玩家操作了目标页（布局指纹变化）、或待取回队列变化时弹出 1 次；
            // 玩家无操作时不重复弹 Toast。
            void* target = returnTargetSack(nullptr, nullptr);
            const uint64_t curSig = sackLayoutSignature(target);
            const size_t remain = lib::pendingCount();
            const bool shouldToast = !g_fullToastShown || curSig != g_fullToastSackSig ||
                                     remain != g_fullToastPendingCount || id != g_fullToastFrontId;
            if (shouldToast) {
                g_fullToastShown = true;
                g_fullToastSackSig = curSig;
                g_fullToastPendingCount = remain;
                g_fullToastFrontId = id;
                char detail[192] = {};
                if (pages <= 1) {
                    snprintf(detail, sizeof(detail),
                             "共享仓库空间不足，剩余 %zu 件待取回装备仍在盒子中，请清理空间后自动继续", remain);
                } else {
                    snprintf(detail, sizeof(detail),
                             "倒数第二页（第 %zu 页）空间不足，剩余 %zu 件待取回装备仍在盒子中，请清理该页后自动继续",
                             pages - 1, remain);
                }
                overlay::showAlertToast("共享仓库取货页已满", detail, 4000);
            }
            g_insertRetryAtMs = now + 1000;
            break;
        }

        if (!storeBeginReturn(id)) {
            g_insertRetryAtMs = now + 1000;
            break;
        }
        // 连续回填音效去重：300ms 内只播一声，避免同批多件入仓音效叠加
        const bool skipSound = (now - g_lastInsertSoundMs) < 300;
        g_inserting = true;
        bool added = callOriginalAddItem(sack, pos, item, skipSound);
        g_inserting = false;
        logf("INSERT[4/4] AddItem -> %d (skipSound=%d)", added ? 1 : 0, skipSound ? 1 : 0);
        if (!added) {
            storeFinishReturn();
            if (!storeWritable()) g_storeIssue.store("Steam 取回记录暂未清理，请重启游戏");
            if (now - g_lastInsertFailLogMs > 10000) {
                g_lastInsertFailLogMs = now;
                logf("INSERT 失败：AddItem 拒绝，物品留在库里（复用同一 Item*）");
            }
            g_insertRetryAtMs = now + 1000;
            break;
        }
        if (!skipSound) g_lastInsertSoundMs = now;

        // 已经交给游戏，清掉缓存（对象归游戏所有）
        g_pendingItem = nullptr;
        g_pendingItemId = 0;
        g_pendingItemVaultId = 0;
        g_pendingItemContentSig = 0;

        lib::markReturned(id);
        InterlockedIncrement(&g_returned);
        if (!lib::remove(id)) {   // 本地清块失败仍保留已取回状态，避免再次排队造出第二件
            logf("INSERT 警告 id=%u：items.gsv 清块失败，记录与图标保留", id);
            if (storeUsesSteam()) {
                g_pendingCloudRemoval.id = id;
                g_pendingCloudRemoval.vaultId = curVaultId;
                g_pendingCloudRemoval.mode = g_activeCloudMode;
                g_pendingCloudRemoval.contentSig = itemSig;
                g_cloudRemovalRetryAtMs = now + 5000;
                g_storeIssue.store("装备已交给共享仓库，等待 Steam 确认取回");
                logf("STEAM 取回待提交 id=%u，已交给游戏，只重试清块", id);
            } else {
                g_insertRetryAtMs = now + 1000;
                logf("      这件已经进了仓库，但库里还占着一块；重启后它会再出现一次，需要手动处理");
            }
            break;
        }
        storeFinishReturn();
        if (!storeWritable()) {
            g_storeIssue.store("Steam 取回记录暂未清理，请重启游戏");
            g_insertRetryAtMs = now + 1000;
            break;
        }
        icons::onRemoved(id);   // 删 .icon + 排队释放 GPU 纹理（唯一出口）
        g_fullToastShown = false;   // 成功回填了一件：如果后面还有件放不下，允许再提醒一次
        logf("INSERT ok id=%u base=%s item=%p sack=%p", id, r.baseRecord.c_str(), item, sack);
        ++insertedThisFrame;

        if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
    }

    if (insertedThisFrame > 1) {
        logf("PERF INSERT 本帧批量回填 %d 件，剩余队列 %zu 件，用时=%.3fms",
             insertedThisFrame, lib::pendingCount(), perfMs(PerfClock::now() - frameStarted));
    }
}

// ---------------------------------------------------------------- 缓存重建
// 面板「刷新缓存」：按当前游戏数据重新生成每件装备的文本（名称 + 属性行）。
// 文本只能由游戏自己生成，所以必须把物品再造一次（CreateItem + GetUIDisplayText）。
// 遵循「谁托管、谁回收」：临时 Item* 读完文本和等级后立刻经 TempItem 交还 Engine.dll 的
// ObjectManager::DestroyObjectEx，并在每帧预算内按需排空待销毁队列；同时复用并释放
// GetUIDisplayText 的 mem::vector<GameTextLine> 缓冲。详见 DESIGN.md「游戏对象生命周期」。
// 全流程在游戏线程分帧跑：刷新期间面板全屏锁定且游戏已暂停，每帧给约 42ms 预算（贴近
// 3 个 60Hz VSync 周期），既保持进度条与窗口流畅响应，又大幅减少空等垂直同步的时间浪费。
static volatile long g_refreshReq = 0;
static volatile long g_refreshBusy = 0;
static volatile long g_refreshWriting = 0;
static volatile long g_refreshDone = 0;
static volatile long g_refreshTotal = 0;
static volatile long g_refreshFailed = 0;   // 本次失败件数
static long g_refreshFailedLast = 0;        // 上一次（给面板显示）
static unsigned long long g_refreshStartMs = 0;
static std::vector<uint32_t> g_refreshIds;
static size_t g_refreshIdx = 0;
static std::string g_refreshPendingStamp;
static size_t g_refreshPendingCount = 0;
static MsvcGameTextVector g_refreshTextVec = {};

struct RefreshPerf {
    PerfClock::duration read{}, replica{}, create{}, text{}, recycle{}, drain{}, update{}, longestFrame{};
    unsigned long long nextSampleMs = 0;
    size_t frames = 0;
    size_t created = 0;
    size_t recycled = 0;
    size_t lines = 0;
    size_t skipped = 0;
};
static RefreshPerf g_refreshPerf;

static void logRefreshMemory(const char* phase) {
    PROCESS_MEMORY_COUNTERS_EX mem{};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem),
                                 sizeof(mem))) {
        logf("PERF REFRESH 内存 %s 采样失败 err=%lu", phase, GetLastError());
        return;
    }
    constexpr double mib = 1024.0 * 1024.0;
    logf("PERF REFRESH 内存 %s 进度=%ld/%ld 用时=%llums 私有=%.1fMiB 工作集=%.1fMiB 待销毁=%u",
         phase, g_refreshDone, g_refreshTotal, GetTickCount64() - g_refreshStartMs,
         mem.PrivateUsage / mib, mem.WorkingSetSize / mib, pendingDeletedObjects());
}

static void logRefreshProgress(const char* phase) {
    const auto& p = g_refreshPerf;
    logf("PERF REFRESH %s 进度=%ld/%ld 已创建=%zu 已交还=%zu 文本行=%zu 失败=%ld 跳过=%zu "
         "帧数=%zu 最慢批次=%.3fms 累计读取=%.3fms 副本=%.3fms 造物=%.3fms 文本=%.3fms 交还=%.3fms 排空=%.3fms 更新记录=%.3fms",
         phase, g_refreshDone, g_refreshTotal, p.created, p.recycled, p.lines, g_refreshFailed, p.skipped,
         p.frames, perfMs(p.longestFrame), perfMs(p.read), perfMs(p.replica), perfMs(p.create),
         perfMs(p.text), perfMs(p.recycle), perfMs(p.drain), perfMs(p.update));
    logRefreshMemory(phase);
}

// 重建一件：保留原 id / timeMs（选中/固定/排序都不会乱），只换文本。
// 临时 Item* 由 TempItem 在离域前交还 ObjectManager 回收，见 DESIGN.md。
static bool refreshOne(uint32_t id) {
    const auto started = PerfClock::now();
    ItemRecord record;
    const bool found = lib::read(id, record, false);
    const auto read = PerfClock::now();
    g_refreshPerf.read += read - started;
    if (!found) {
        ++g_refreshPerf.skipped;
        return true;
    }

    Replica rep = {};
    buildReplica(record, rep);
    const auto replica = PerfClock::now();
    TempItem item(game::api().createItem(&rep));
    freeReplica(rep);
    const auto created = PerfClock::now();
    g_refreshPerf.replica += replica - read;
    g_refreshPerf.create += created - replica;
    if (!item) {
        if (g_refreshFailed < 5)
            logf("REFRESH 失败 id=%u base=%s：CreateItem 返回空", id, record.baseRecord.c_str());
        return false;
    }
    ++g_refreshPerf.created;
    const auto textStarted = PerfClock::now();
    fillDisplayText(item.get(), record, true, &g_refreshTextVec);
    const auto textDone = PerfClock::now();
    g_refreshPerf.update += textStarted - created;
    g_refreshPerf.text += textDone - textStarted;
    if (game::api().getItemLevel) record.level = game::api().getItemLevel(item.get());   // level 属于描述，跟着一起刷新

    const auto recycleStarted = PerfClock::now();
    if (item.reset()) ++g_refreshPerf.recycled;
    const auto recycleDone = PerfClock::now();
    g_refreshPerf.recycle += recycleDone - recycleStarted;

    if (record.lines.empty()) {
        if (g_refreshFailed < 5)
            logf("REFRESH 失败 id=%u base=%s：游戏没给文本", id, record.baseRecord.c_str());
        return false;
    }
    g_refreshPerf.lines += record.lines.size();
    record.name = text::displayName(record);
    // 文本只进内存；整库重建在 stepRefresh 收尾时统一写 items.desc.db
    lib::updateDisplay(id, record.level, std::move(record.name), std::move(record.lines));
    g_refreshPerf.update += PerfClock::now() - recycleDone;
    return true;
}

void startRefresh() {
    if (!g_refreshReq || g_refreshBusy) return;
    g_refreshReq = 0;
    if (!game::api().createItem || !game::api().getMainPlayer || !g_engine || !game::api().getMainPlayer(g_engine)) {
        logf("REFRESH 跳过：还没进世界");
        return;
    }
    if (lib::count() == 0) {
        logf("REFRESH 跳过：库里没有装备");
        return;
    }
    const auto started = PerfClock::now();
    g_refreshIds = lib::ids();
    const auto idsReady = PerfClock::now();
    g_refreshIdx = 0;
    g_refreshDone = 0;
    g_refreshFailed = 0;
    g_refreshTotal = (long)g_refreshIds.size();
    g_refreshStartMs = GetTickCount64();
    g_refreshPerf = {};
    g_refreshPerf.nextSampleMs = g_refreshStartMs + 1000;
    g_refreshBusy = 1;
    logf("REFRESH 开始：%ld 件，收集 ID=%.3fms", g_refreshTotal, perfMs(idsReady - started));
    logRefreshMemory("开始");
}

void stepRefresh() {
    if (!g_refreshBusy) return;

    // 阶段 2：文本已全部生成完毕，后台线程正在异步写入 items.desc.db.tmp 并原子替换
    if (g_refreshWriting) {
        bool running = false;
        bool ok = false;
        double writeMs = 0.0;
        if (!descRebuildPoll(running, ok, &writeMs) || !running) {
            bool stampUpdated = false;
            if (ok) {
                g_dataStampSaved = g_refreshPendingStamp;
                g_dataChanged = 0;
                stampUpdated = true;
                logf("REFRESH 后台描述库重建完成（%zu 件，%.3f ms）", g_refreshPendingCount, writeMs);
            } else {
                logf("REFRESH 后台描述库重建失败，保持旧缓存");
            }
            // 落盘完成后释放常驻内存里的全部属性行，详情走 SQLite 按需点查
            lib::clearAllLines();
            g_refreshPendingStamp.clear();
            g_refreshPendingCount = 0;
            g_refreshWriting = 0;
            g_refreshBusy = 0;
            bumpDataVersion();
            logf("REFRESH 结束：%ld 件，失败 %ld，用时 %llu ms（%s）", g_refreshTotal, g_refreshFailed,
                 GetTickCount64() - g_refreshStartMs,
                 stampUpdated ? "指纹已更新" : "指纹未更新");
            g_refreshIds.clear();
            g_refreshIdx = 0;
            logRefreshMemory("结束");
        }
        return;
    }

    const auto started = PerfClock::now();
    // 面板锁定且世界已暂停时拉高单帧预算，避免单件 ~2ms 在 2ms 预算下每帧只做 1~2 件并空等 VSync。
    constexpr auto kFrameBudget = std::chrono::milliseconds(42);
    PerfClock::duration duration{};
    while (g_refreshIdx < g_refreshIds.size()) {
        if (!refreshOne(g_refreshIds[g_refreshIdx])) g_refreshFailed++;
        g_refreshIdx++;
        g_refreshDone++;
        // 单件装备析构会再级联产生 3~7 个子对象；待销毁队列偏高时在帧预算内随手排空，控住峰值内存。
        if (pendingDeletedObjects() >= 128 && (PerfClock::now() - started) < kFrameBudget) {
            const auto drainStarted = PerfClock::now();
            drainDeletedObjects(128);
            g_refreshPerf.drain += PerfClock::now() - drainStarted;
        }
        duration = PerfClock::now() - started;
        if (duration >= kFrameBudget) break;   // 每帧预算约 42ms（约 20 FPS 刷新进度条）
    }
    if (pendingDeletedObjects() >= 256) {
        const auto drainStarted = PerfClock::now();
        drainDeletedObjects(128);
        g_refreshPerf.drain += PerfClock::now() - drainStarted;
    }
    ++g_refreshPerf.frames;
    g_refreshPerf.longestFrame = (std::max)(g_refreshPerf.longestFrame, duration);
    if (g_refreshIdx < g_refreshIds.size()) {
        const auto now = GetTickCount64();
        if (now >= g_refreshPerf.nextSampleMs) {
            g_refreshPerf.nextSampleMs = now + 1000;
            logRefreshProgress("分帧");
        }
        return;
    }

    // 释放复用文本缓冲，并在受控时间窗内把尾部待销毁对象及其级联子对象尽量排空。
    freeGameTextVector(g_refreshTextVec);
    const auto finalDrainStarted = PerfClock::now();
    for (int round = 0; round < 16 && pendingDeletedObjects() > 0; ++round) {
        drainDeletedObjects(512);
        if (PerfClock::now() - finalDrainStarted >= std::chrono::milliseconds(80)) break;
    }
    g_refreshPerf.drain += PerfClock::now() - finalDrainStarted;
    logRefreshProgress("文本生成结束");

    g_refreshFailedLast = g_refreshFailed;
    if (g_refreshFailed == 0) {
        // 整库重建描述缓存交由后台线程异步执行（临时文件 + 原子替换），主线程不卡顿；
        // 直接复用不可变只读快照。
        const auto stampStarted = PerfClock::now();
        const std::string cur = platform::buildDataStamp();
        g_dataStampCurrent = cur;
        const auto copying = PerfClock::now();
        const auto all = lib::snapshot(nullptr);
        logf("PERF REFRESH 描述重建准备 件数=%zu 指纹=%.3fms 复制库存=%.3fms",
             all->size(), perfMs(copying - stampStarted), perfMs(PerfClock::now() - copying));
        logRefreshMemory("复制库存后");
        g_refreshPendingStamp = cur;
        g_refreshPendingCount = all->size();
        if (descRebuildStartAsync(all, cur)) {
            g_refreshWriting = 1;
            return;
        }
        // 极端兜底：异步启动失败时退回同步写盘
        const auto rebuilding = PerfClock::now();
        const bool stampUpdated = descRebuild(*all, cur);
        if (stampUpdated) {
            g_dataStampSaved = cur;
            g_dataChanged = 0;
            logf("REFRESH 描述库同步重建完成（%zu 件，%.3f ms）", all->size(), perfMs(PerfClock::now() - rebuilding));
        } else {
            logf("REFRESH 描述库重建失败，保持旧缓存");
        }
        lib::clearAllLines();
        g_refreshBusy = 0;
        bumpDataVersion();
        logf("REFRESH 结束：%ld 件，失败 %ld，用时 %llu ms（%s）", g_refreshTotal, g_refreshFailed,
             GetTickCount64() - g_refreshStartMs,
             stampUpdated ? "指纹已更新" : "指纹未更新");
        g_refreshIds.clear();
        g_refreshIdx = 0;
        logRefreshMemory("结束");
        return;
    }

    lib::clearAllLines();
    g_refreshBusy = 0;
    bumpDataVersion();
    logf("REFRESH 结束：%ld 件，失败 %ld，用时 %llu ms（指纹未更新）", g_refreshTotal, g_refreshFailed,
         GetTickCount64() - g_refreshStartMs);
    g_refreshIds.clear();
    g_refreshIdx = 0;
    logRefreshMemory("结束");
}

// 图标自测：用 CreateItem 造一件临时物品，走真实的 GetBitmap→RenderTexture→SRV 路径。
// 全程在游戏线程，探测完成后经 TempItem 交还 ObjectManager 回收。
static bool g_probeTriedMenu = false;
static bool g_probeTriedWorld = false;

void runIconProbe() {
    if (!g_iconProbe || !g_engine || !game::api().createItem) return;
    bool alive = game::api().getMainPlayer && game::api().getMainPlayer(g_engine) != nullptr;
    if (alive ? g_probeTriedWorld : g_probeTriedMenu) return;
    if (alive)
        g_probeTriedWorld = true;
    else
        g_probeTriedMenu = true;
    logf("ICON 探测：引擎=%p 世界=%s（图标不需要角色，文字才需要）", g_engine, alive ? "已加载" : "未加载");

    ItemRecord r;
    {
        const std::vector<uint32_t> all = lib::ids();
        if (all.empty()) {
            logf("ICON 探测：库里没有物品，跳过");
            return;
        }
        if (!lib::read(all.front(), r)) return;
    }
    Replica rep = {};
    buildReplica(r, rep);
    TempItem item(game::api().createItem(&rep));
    freeReplica(rep);
    logf("ICON 探测：CreateItem -> %p (base=%s)", item.get(), r.baseRecord.c_str());
    if (!item) return;
    grabIcon(item.get(), r.id, r.materiaRecord.c_str());   // 真实路径：GetBitmap → RenderTexture → SRV
    if (alive) {
        ItemRecord tmp = r;
        tmp.lines.clear();
        fillDisplayText(item.get(), tmp);
        logf("ICON 探测：合成物品的文本 = %zu 行", tmp.lines.size());
    }
    const bool recycled = item.reset();
    logf("ICON 探测：完成（%s）", recycled ? "临时物品已交还 ObjectManager 回收" : "回收接口缺失，降级保留");
}
// ---------------------------------------------------------------- 面板接口
std::string storeDir() { return g_storeDir; }

std::vector<ItemRecord> snapshot() { return lib::all(); }

uint64_t dataVersion() { return lib::version(); }

std::shared_ptr<const ItemList> snapshotShared(uint64_t* version) {
    return lib::snapshot(version);
}

size_t libraryMaxItems() { return lib::maxItems(); }

void requestInsert(uint32_t id) {
    if (storeIssue() || groundPickupRecordLocked(id) || g_deleteRequest.load() == id) return;
    if (!lib::enqueueInsert(id)) return;
    logf("请求取回 id=%u（队列 %zu）", id, lib::pendingCount());
}

size_t pendingInsertCount() { return lib::pendingCount(); }

DeleteStatus deleteStatus() {
    if (g_deleteRequest.load()) return DeleteStatus::Pending;
    return g_deleteFailed.load() ? DeleteStatus::Failed : DeleteStatus::Ready;
}

void requestDelete(uint32_t id) {
    if (!id || storeIssue() || groundPickupRecordLocked(id)) return;
    uint32_t idle = 0;
    g_deleteRequest.compare_exchange_strong(idle, id);
}

bool dataChanged() { return g_dataChanged != 0; }
bool refreshBusy() { return g_refreshBusy != 0; }
bool refreshWriting() { return g_refreshWriting != 0; }
long refreshDone() { return g_refreshDone; }
long refreshTotal() { return g_refreshTotal; }
long refreshFailed() { return g_refreshFailedLast; }

void requestRefresh() {
    if (!g_refreshBusy) g_refreshReq = 1;
}


// ---------------------------------------------------------------- 钩子侧入口
// 只在收货页捕获；g_inserting 期间（我们自己往仓库里放）不拦。
bool tryCapture(void* sack, void* item) {
    if (g_inserting || !item || !sack) return false;
    if (!storeModeUnchanged() || !storeWritable()) return false;
    if (sack != intakeSack()) return false;
    if (groundPickupState() == PickupState::Saving || !canArchiveItem(item)) return false;
    if (lib::isFull()) {
        notifyLibraryFull("共享仓库");
        return false;
    }
    return captureItem(item);
}

size_t sackCount() { return transferSackCount(); }

// 仅在游戏主线程调用：快照 Engine.dll::LocalizationManager 当前生效的语言名与路径，
// 交给后台图鉴工作线程以纯文件 I/O 方式读取，确保跨线程安全且不阻塞渲染帧。
void syncRuntimeLanguage() {
    const auto instFn = game::api().locManagerInstance;
    const auto getLangFn = game::api().locGetLanguage;
    if (!instFn || !getLangFn) return;
    void* loc = instFn();
    if (!loc) return;
    std::string rawName;
    if (const void* s = getLangFn(loc)) {
        rawName = readMsvcString(*static_cast<const MsvcString*>(s));
    }
    std::string locPath;
    if (const auto getPathFn = game::api().locGetLocalizationPath) {
        MsvcString out{};
        initMsvcString(out);
        getPathFn(loc, &out);
        locPath = readMsvcString(out);
        freeMsvcString(out);
    }
    if (rawName.empty() && locPath.empty()) return;
    codex::setRuntimeLanguage(std::move(rawName), std::move(locPath));
}

// 测试开关：autotest.txt 存在时，进世界 6 秒后自动取回第一件（无人值守验证）
void runAutoRequest() {
    if (!g_forceTest || g_autoRequested || (GetTickCount64() - g_startMs) <= 6000) return;
    g_autoRequested = true;
    const int mode = currentMode();
    const std::vector<uint32_t> all = lib::ids();
    uint32_t firstId = 0;
    for (uint32_t id : all) {
        ItemRecord r;
        if (groundPickupRecordLocked(id) || !lib::read(id, r)) continue;
        if (mode >= 0 && r.hardcore != (mode == 1)) continue;   // 只取当前模式的
        firstId = id;
        break;
    }
    if (firstId) {
        logf("[自动测试] 直接请求取回 id=%u（不经过面板点击，模式=%s）", firstId, modeName(mode));
        lib::enqueueInsert(firstId);
    } else {
        logf("[自动测试] 当前模式库里没有物品，跳过");
    }
}

// refresh_test.txt 存在时，进世界 6 秒后自动触发一次「刷新缓存」
void runRefreshTest(bool worldAlive) {
    if (!g_refreshTest || g_refreshTestFired || !worldAlive) return;
    if ((GetTickCount64() - g_startMs) <= 6000) return;
    g_refreshTestFired = true;
    DeleteFileA((g_storeDir + "\\refresh_test.txt").c_str());
    logf("[自动测试] 触发「刷新缓存」");
    requestRefresh();
}
}  // namespace gdia
