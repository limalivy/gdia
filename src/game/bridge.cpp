// 游戏侧用例编排：捕获 / 取回 / 刷新缓存 / 数据指纹 / 存储冲突协调 / 面板查询接口。
// 所有游戏底层 ABI、内存布局与句柄生命周期均已收口至 src/game/ports/，本文件零裸偏移、零 game::api() 直调。
#include "game/bridge.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/library.h"
#include "core/query.h"
#include "core/store_port.h"
#include "core/text.h"
#include "game/hooks.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/stash_port.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"
#include "gdia.h"
#include "platform/arc.h"
#include "platform/arz.h"
#include "platform/icons.h"
#include "platform/panel_prefs.h"
#include "platform/paths.h"
#include "platform/store_control.h"
#include "platform/win_utf8.h"

namespace gdia {
namespace {

static std::string_view bridgeItemTypeLabel(const ItemRecord& item) {
    return query::typeLabelOf(item, arz::classOf(item.baseRecord));
}

static std::string offlineBitmapName(const ItemRecord& item) {
    if (!arz::isOpen()) return {};
    if (!item.transmuteRecord.empty()) {
        std::string bmp = arz::bitmapOf(item.transmuteRecord);
        if (!bmp.empty()) return bmp;
    }
    return arz::bitmapOf(item.baseRecord);
}

static bool g_inserting = false;   // 取回时抑制捕获（见 processInserts）
static std::atomic<bool> g_storeInitialized{false};
static std::atomic<const char*> g_storeIssue{nullptr};
static char g_unsupportedMsg[192] = "";
static char g_abiIssueMsg[256] = "";
static char g_conflictIssueMsg[320] = "";
static std::mutex g_worldModMu;
static bool g_worldModKnown = false;
static std::string g_worldModName;
static std::atomic<bool> g_refreshWriteFailed{false};
static std::atomic<const char*> g_refreshFailMsg{nullptr};
static std::atomic<const char*> g_deleteFailMsg{nullptr};
static std::atomic<const char*> g_descRepairFailMsg{nullptr};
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
static uint64_t g_historyRequestSeq = 0;
static bool g_dismissVersionRequested = false;
static bool g_restoreReportRequested = false;
static std::mutex g_noticeMu;
static std::string g_switchNotice;
static bool g_conflictToastShown = false;
static std::atomic<uint32_t> g_deleteRequest{0};
static uint64_t g_deleteGeneration = 0, g_deleteSignature = 0;
static std::atomic<bool> g_deleteFailed{false};
struct PendingRemoval {
    uint32_t id = 0;
    uint64_t vaultId = 0;
    GameCloudState mode = GameCloudState::Unknown;
    uint64_t contentSig = 0;
    void clear() { id = 0; vaultId = 0; mode = GameCloudState::Unknown; contentSig = 0; }
    explicit operator bool() const { return id != 0; }
};
static PendingRemoval g_pendingRemoval;  // 仅本次进程内存：AddItem 成功但 lib::remove 瞬时失败时的短时重试
static GameCloudState g_activeCloudMode = GameCloudState::Unknown;
static bool g_cloudModePaused = false;
static std::atomic<bool> g_groundPickupEnabled{false};
static std::atomic<bool> g_lootFilterActive{false};
static std::atomic<uint64_t> g_lootFilterConfigVersion{1};
static std::mutex g_lootFilterMu;
static loot_filter::Config g_lootFilterCfg;
static loot_filter::VaultCountIndex g_lootFilterCounts;
static loot_filter::GroundFilterCache g_lootFilterCache;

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

}  // namespace

static void discardPendingItem(const char* reason);
static void clearPendingRemoval(const char* reason);

// 符号 / 预检（实现都在 game/symbols.cpp；gdia.h 保留这两个名字给 app 层）
bool resolveSymbols() { return game::resolveSymbols(); }
bool preflight() { return game::preflight(); }

// ---------------------------------------------------------------- 仓库页与角色模式（委托 game::ports）
static size_t transferSackCount() { return game::ports::transferSackCount(g_engine); }
static void* intakeSack() { return game::ports::intakeSack(g_engine); }
static void* returnSack(void* item, float pos[4], size_t* pageOut, size_t* pagesOut) {
    return game::ports::findReturnPosition(g_engine, item, pos, pageOut, pagesOut);
}
static int currentMode() { return game::ports::currentMode(g_engine); }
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
static bool updateCachedWorldMod(std::string* outMod = nullptr) {
    std::string mod;
    const bool ok = game::ports::queryActiveModName(mod);
    {
        std::lock_guard<std::mutex> lk(g_worldModMu);
        g_worldModKnown = ok;
        if (ok) g_worldModName = mod;
    }
    if (outMod && ok) *outMod = std::move(mod);
    return ok;
}

static std::string currentDataStamp() {
    std::string mod;
    if (!updateCachedWorldMod(&mod)) return {};
    return "mod|" + mod + "\n" + platform::buildDataStamp();
}
static unsigned long long g_stampNextMs = 0;
void pollDataStamp() {
    if (!storeInitialized() || platform::gameRoot().empty() || refreshBusy()) return;
    const unsigned long long now = GetTickCount64();
    if (now < g_stampNextMs) return;
    g_stampNextMs = now + 2000;
    std::string mod;
    if (!updateCachedWorldMod(&mod)) return;
    const std::string cur = "mod|" + mod + "\n" + platform::buildDataStamp();
    g_dataStampCurrent = cur;
    if (lib::count() == 0 || !lib::hasItemsInMod(mod)) {
        g_dataChanged = 0;
        return;
    }
    const int changed = (cur != g_dataStampSaved) ? 1 : 0;
    if (changed != g_dataChanged) {
        g_dataChanged = changed;
        logf("数据指纹%s", changed ? "变化 → 面板提示刷新缓存" : "恢复（与库一致）");
        if (changed) platform::logStampDiff(g_dataStampSaved, cur);
    }
}

static void ensureDir(const std::string& dir) { platform::win_utf8::ensureDirUtf8(dir); }
static std::string readLocalAppDataUtf8() { return platform::win_utf8::readEnvUtf8(L"LOCALAPPDATA"); }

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

static void refreshStoreIssueFromState() {
    if (g_cloudModePaused) {
        g_storeIssue.store("游戏云存档设置已变更，返回主菜单后将自动切换装备库 [W106]", std::memory_order_release);
        return;
    }
    if (const uint32_t unsupported = storeUnsupportedVersion()) {
        snprintf(g_unsupportedMsg, sizeof(g_unsupportedMsg),
                 "当前盒子版本过旧，无法读取新版存档（v%u），请升级盒子后再使用（原存档已保护）[E204]",
                 unsupported);
        g_storeIssue.store(g_unsupportedMsg, std::memory_order_release);
        return;
    }
    const StoreConflictReport report = storeConflictReport();
    if (report.active && report.blocking) {
        const char* title = report.title.empty() ? "装备存档存在冲突 [E322]" : report.title.c_str();
        snprintf(g_conflictIssueMsg, sizeof(g_conflictIssueMsg),
                 "%s（已锁定只读，请点击下方「处理存档冲突」）", title);
        g_storeIssue.store(g_conflictIssueMsg, std::memory_order_release);
        return;
    }
    if (!storeWritable()) {
        const char* reason = storeBlockReason();
        g_storeIssue.store(reason ? reason
                                  : (storeUsesSteam() ? "Steam 云存档暂不可写，请检查 Steam 同步状态后重启游戏 [E218]"
                                                      : "本地装备存档暂不可写，请检查文件权限后重启游戏 [E219]"),
                           std::memory_order_release);
        return;
    }
    if (g_pendingRemoval) {
        g_storeIssue.store("装备已放入共享仓库，正在等待盒子同步移除记录（如一直未恢复可重启游戏）[E505]",
                           std::memory_order_release);
        return;
    }
    g_storeIssue.store(nullptr, std::memory_order_release);
}

static void syncUnifiedConflictState(bool failed = false, const std::string& failReason = {}) {
    StoreConflictReport rep = storeConflictReport();
    {
        std::lock_guard<std::mutex> lk(g_unifiedMu);
        g_unifiedUiState.report = std::move(rep);
        g_unifiedUiState.pending = false;
        g_unifiedUiState.failed = failed;
        g_unifiedUiState.failReason = failReason;
        g_unifiedUiState.activeHistoryId.clear();
    }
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
    const std::string local = readLocalAppDataUtf8();
    if (local.empty()) {
        logf("FATAL 取不到 LOCALAPPDATA [E201]");
        g_storeIssue.store("打开装备库失败（无法读取系统用户目录）[E201]");
        return;
    }
    g_storeDir = local + "\\GDIB";
    const std::string legacyGdiaDir = local + "\\GDIA";
    ensureDir(g_storeDir);
    const auto tPrepare = PerfClock::now();
    const std::string cacheDir = prepareStore(g_storeDir, gameCloudState, legacyGdiaDir);
    logPerfMem("initStore.prepareStore", perfMs(PerfClock::now() - tPrepare));

    // 提前打开 ARZ（叠加当前活跃 Mod）并注入类型解析器，使描述索引、过滤器与面板 100% 一致
    std::string activeMod;
    if (!updateCachedWorldMod(&activeMod)) activeMod = game::ports::activeModName();
    if (!arz::isOpen() || arz::activeMod() != activeMod) {
        const std::string& root = platform::gameRoot();
        if (!root.empty()) {
            const auto tArz = PerfClock::now();
            if (arz::openAll(root, activeMod))
                logf("ARZ 已打开（%zu 条记录，含资料片库 mod=\"%s\"）",
                     arz::recordCount(), activeMod.empty() ? "(原版)" : activeMod.c_str());
            logPerfMem("initStore.arzOpenAll", perfMs(PerfClock::now() - tArz));
        }
    }
    if (!activeMod.empty()) icons::requestModReload(activeMod);
    descSetTypeResolver(bridgeItemTypeLabel);

    // 装备本体（GSV2 + WAL v2）+ 描述缓存（SQLite schema=2，可重建）：都由 core::lib 打开
    const auto tLibInit = PerfClock::now();
    const lib::InitResult loaded = lib::init(cacheDir);
    {
        char extra[128] = {};
        snprintf(extra, sizeof(extra), "loaded=%zu storeOk=%d", loaded.loaded, loaded.storeOk ? 1 : 0);
        logPerfMem("initStore.libInit", perfMs(PerfClock::now() - tLibInit), extra);
    }
    const std::string& descStamp = loaded.descStamp;
    g_legacyRelockPending.store(false, std::memory_order_relaxed);
    syncLegacyGuardView(false);
    syncUnifiedConflictState(false);

    // 数据指纹：以描述缓存里记的为准，缺库/不一致都提示刷新
    // 游戏根目录由 platform::gameRoot() 惰性解析
    const auto tStamp = PerfClock::now();
    if (platform::gameRoot().empty()) {
        logf("WARN 取不到游戏根目录，跳过数据指纹");
    } else {
        const std::string cur = currentDataStamp();
        g_dataStampCurrent = cur;
        g_dataStampSaved = descStamp;
        const bool hasCurrentModItems = lib::count() > 0 && lib::hasItemsInMod(activeMod);
        if (!hasCurrentModItems) {
            g_dataChanged = 0;
        } else if (descStamp.empty()) {
            g_dataChanged = 1;
            logf("数据指纹：描述缓存缺失，面板会提示「刷新缓存」");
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

    logf("store: %s，已载入 %zu 件（本体 %s / 描述 %s）", g_storeDir.c_str(),
         loaded.loaded, storePath().c_str(), descStamp.empty() ? "缺失" : "就绪");
    // 首次拾取可能早于打开面板，初始化时就恢复本机开关。
    g_groundPickupEnabled.store(platform::loadGroundPickupPref(g_storeDir));
    logf("地面拾取自动入库设置：%s", groundPickupEnabled() ? "开" : "关");
    {
        const loot_filter::Config loadedCfg = platform::loadLootFilterPref(g_storeDir);
        std::lock_guard<std::mutex> lk(g_lootFilterMu);
        g_lootFilterCfg = loadedCfg;
        g_lootFilterCounts.clear();
        g_lootFilterCache.clearAll();
        g_lootFilterConfigVersion.fetch_add(1, std::memory_order_release);
        g_lootFilterActive.store(loot_filter::hasAnyActiveRule(loadedCfg), std::memory_order_release);
        logf("地面装备过滤设置：%s（阈值<%d 特绿=%d/%s 史诗=%d 传奇=%d 专属=%d 飞升=%d）",
             loadedCfg.enabled ? "开" : "关", loadedCfg.maxOwnedToShow,
             loadedCfg.showMonsterInfrequent ? 1 : 0,
             loadedCfg.miAffixMode == loot_filter::AffixMatchMode::BaseOnly ? "仅底材" : "底材+词缀",
             loadedCfg.showEpic ? 1 : 0, loadedCfg.showLegendary ? 1 : 0,
             loadedCfg.forceShowUniqueAffix ? 1 : 0, loadedCfg.forceShowAscendant ? 1 : 0);
    }
    logPerfMem("initStore.total", perfMs(PerfClock::now() - totalStarted));
    g_storeInitialized.store(true, std::memory_order_release);
}

bool storeInitialized() { return g_storeInitialized.load(std::memory_order_acquire); }
const char* storeIssue() {
    if (game::ports::abiReadOnlyLock()) {
        const char* code = game::ports::abiLockCode();
        snprintf(g_abiIssueMsg, sizeof(g_abiIssueMsg),
                 "游戏版本不兼容，盒子已切换为只读保护（仍可查看和搜索，请更新盒子）[%s]",
                 code ? code : "E132");
        return g_abiIssueMsg;
    }
    return g_storeIssue.load(std::memory_order_acquire);
}

bool activeWorldModKnown() {
    std::lock_guard<std::mutex> lk(g_worldModMu);
    return g_worldModKnown;
}

std::string activeWorldMod() {
    std::lock_guard<std::mutex> lk(g_worldModMu);
    return g_worldModName;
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
    std::lock_guard<std::mutex> lk(g_unifiedMu);
    if (g_unifiedUiState.activeHistoryId.empty() && !g_unifiedUiState.report.blocking && !g_unifiedUiState.pending) {
        g_dismissVersionRequested = true;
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
    if (g_unifiedActionRequested || historyId.empty()) return;
    ++g_historyRequestSeq;
    g_unifiedUiState = {};
    g_unifiedUiState.pending = true;
    g_historyCompareRequested = true;
    g_historyCompareId = historyId;
}

void clearHistoryCompare() {
    std::lock_guard<std::mutex> lk(g_unifiedMu);
    if (g_unifiedActionRequested) return;
    ++g_historyRequestSeq;
    g_historyCompareRequested = false;
    g_restoreReportRequested = true;
    g_unifiedUiState = {};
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
    const GameCloudState cur = game::ports::queryCloudStorage(g_engine);
    if (cur == GameCloudState::Unknown) {
        g_cloudModePaused = true;
        g_storeIssue.store("无法读取游戏云存档设置，已暂停装备操作 [E203]", std::memory_order_release);
        return false;
    }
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
    if (!storeInitialized() || !g_engine) return;
    if (g_activeCloudMode == GameCloudState::Unknown) return;

    // 首次进入角色世界时，若有阻塞型存档冲突或只读保护，弹醒目提示提醒玩家按 F8 查看处理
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
            overlay::showAlertToast(title.empty() ? "检测到装备存档冲突 [E323]" : title.c_str(),
                                    "请按 F8 打开盒子核对存档信息并选择处理方式", 6000);
        } else if (storeIssue() != nullptr && !game::ports::abiReadOnlyLock()) {
            g_conflictToastShown = true;
            overlay::showWarnToast("装备盒子当前处于只读保护 [W107]",
                                   "暂不能存入或取出装备，请按 F8 打开盒子查看原因", 6000);
        }
    }

    const GameCloudState cur = game::ports::queryCloudStorage(g_engine);
    if (cur == GameCloudState::Unknown) return;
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
    if (refreshBusy() || g_deleteRequest.load() != 0 || busyAction)
        return;

    logf("STEAM 主菜单检测到游戏云存档开关切换（%s → %s），开始自动热切换装备库",
         g_activeCloudMode == GameCloudState::Enabled ? "开" : "关",
         cur == GameCloudState::Enabled ? "开" : "关");
    // P0-01 / P1-03：切库前释放未交付临时对象并清空原库内存取回队列与内存重试
    discardPendingItem("切换装备库");
    lib::cancelAllQueued();
    clearPendingRemoval("切换装备库");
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
    overlay::showInfoToast("装备库已随游戏切换", notice, 4500);
}

bool groundPickupEnabled() { return g_groundPickupEnabled.load(); }
bool setGroundPickupEnabled(bool enabled) {
    g_groundPickupEnabled.store(enabled);
    if (platform::saveGroundPickupPref(g_storeDir, enabled)) return true;
    logf("地面拾取自动入库设置保存失败，本次游戏仍为%s", enabled ? "开" : "关");
    return false;
}

loot_filter::Config lootFilterConfig() {
    std::lock_guard<std::mutex> lk(g_lootFilterMu);
    return g_lootFilterCfg;
}

bool setLootFilterConfig(const loot_filter::Config& rawCfg) {
    const loot_filter::Config cfg = loot_filter::sanitizeConfig(rawCfg);
    {
        std::lock_guard<std::mutex> lk(g_lootFilterMu);
        g_lootFilterCfg = cfg;
        g_lootFilterCache.clearDecisions();
        g_lootFilterConfigVersion.fetch_add(1, std::memory_order_release);
        g_lootFilterActive.store(loot_filter::hasAnyActiveRule(cfg), std::memory_order_release);
    }
    if (platform::saveLootFilterPref(g_storeDir, cfg)) return true;
    logf("地面装备过滤设置保存失败，本次游戏仍按新配置生效");
    return false;
}

void onWorldAliveChanged(bool /*alive*/) {
    std::lock_guard<std::mutex> lk(g_lootFilterMu);
    g_lootFilterCache.clearAll();
}

bool shouldForceShowGroundItem(const void* item) {
    if (!item || !g_lootFilterActive.load(std::memory_order_acquire)) return false;
    if (!g_storeInitialized.load(std::memory_order_acquire) || !g_worldAlive) return false;
    if (game::ports::abiReadOnlyLock() || !arz::isOpen()) return false;

    const uint32_t oid = game::ports::objectIdOf(item);
    std::lock_guard<std::mutex> lk(g_lootFilterMu);
    const loot_filter::Config cfg = g_lootFilterCfg;
    if (!loot_filter::hasAnyActiveRule(cfg)) return false;

    loot_filter::FilterEpoch epoch;
    epoch.libVersion = lib::version();
    epoch.configVersion = g_lootFilterConfigVersion.load(std::memory_order_acquire);
    epoch.hardcore = (g_hardcore != 0);
    epoch.mod = arz::activeMod();

    bool cachedShow = false;
    if (g_lootFilterCache.tryGetDecision(oid, epoch, cachedShow)) return cachedShow;

    loot_filter::GroundItemMeta localMeta;
    const loot_filter::GroundItemMeta* meta = g_lootFilterCache.findMeta(oid);
    if (!meta) {
        const bool soulbound = game::ports::isItemSoulbound(item);
        if (soulbound) {
            localMeta = {};
        } else {
            ItemRecord probe;
            if (!game::ports::readItemReplica(item, probe)) {
                // ABI 结构自保护刚触发时不写缓存，立即放行交回原版
                if (game::ports::abiReadOnlyLock()) return false;
                localMeta = {};
            } else {
                const bool isEq = arz::isEquipmentClass(arz::classOf(probe.baseRecord));
                const bool dbrSb = isEq && arz::isSoulboundInDbr(probe.baseRecord);
                const std::string_view baseCls = isEq ? arz::classificationOf(probe.baseRecord) : std::string_view{};
                localMeta = loot_filter::buildGroundItemMeta(probe, isEq, soulbound || dbrSb, baseCls);
            }
        }
        if (oid != 0) {
            meta = &g_lootFilterCache.putMeta(oid, std::move(localMeta));
        } else {
            meta = &localMeta;
        }
    }

    if (!meta->eligible) {
        g_lootFilterCache.putDecision(oid, epoch, false);
        return false;
    }

    if (loot_filter::needsVaultCounts(cfg) &&
        !g_lootFilterCounts.matches(epoch.libVersion, epoch.hardcore, epoch.mod)) {
        uint64_t snapVer = 0;
        const auto snap = lib::snapshot(&snapVer);
        if (snap) {
            g_lootFilterCounts.rebuild(*snap, snapVer, epoch.hardcore, epoch.mod,
                                       [](const std::string& path) { return arz::classificationOf(path); });
            epoch.libVersion = snapVer;
        }
    }

    const bool show = loot_filter::shouldForceShow(*meta, cfg, g_lootFilterCounts);
    g_lootFilterCache.putDecision(oid, epoch, show);
    return show;
}

// ---------------------------------------------------------------- 托管临时对象（委托 game::ports）
static bool destroyTempItem(void* item) { return game::ports::recycleObject(item); }

static bool canArchiveItem(void* item) { return game::ports::canCreateManagedItem() && game::ports::canArchiveItem(item); }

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
    overlay::showWarnToast("装备数量已达到上限 [W101]", detail, 4500);
}

static bool readCaptureRecord(void* item, ItemRecord& r) {
    const auto started = PerfClock::now();
    // 严格读取 Replica（任一身份字符串损坏即拒绝捕获，避免 G07 静默丢词缀）
    if (!game::ports::readItemReplica(item, r)) {
        logf("CAPTURE 跳过：Replica 副本读取失败或 baseRecord 为空");
        return false;
    }
    r.timeMs = wallClockTimeMs();
    if (r.stackSize > 1) {
        logf("CAPTURE 跳过：堆叠物品 stackSize=%u（留在游戏里，不入库）", r.stackSize);
        return false;
    }
    const int mode = currentMode();
    if (mode < 0) {
        logf("CAPTURE 跳过：拿不到当前模式（角色未加载），物品留在游戏里");
        return false;
    }
    r.hardcore = (mode == 1);
    if (!game::ports::queryActiveModName(r.mod)) {
        logf("CAPTURE 跳过：无法确认当前 Mod 身份，装备留在游戏中");
        return false;
    }

    const auto replicaRead = PerfClock::now();
    r.bitmapName = offlineBitmapName(r);
    const auto bitmapRead = PerfClock::now();
    const auto dtStatus = game::ports::fillDisplayText(g_engine, item, r);
    if (dtStatus == game::ports::DisplayTextStatus::LayoutMismatch || game::ports::abiReadOnlyLock()) {
        logf("CAPTURE 中止：操作中途触发 ABI 只读保护，装备留在游戏不提交也不回收");
        return false;
    }
    r.name = text::displayName(r);
    logf("PERF CAPTURE 读取 itemId=%u mod=\"%s\" 行=%zu 副本=%.3fms 贴图名=%.3fms 文本=%.3fms",
         r.itemId, r.mod.empty() ? "(原版)" : r.mod.c_str(), r.lines.size(),
         perfMs(replicaRead - started), perfMs(bitmapRead - replicaRead), perfMs(PerfClock::now() - bitmapRead));
    return true;
}

static bool saveCapturedRecord(ItemRecord& r, const char* source) {
    // 指纹复用最近一次扫描的游戏数据指纹，避免每次入库重扫游戏目录。
    const auto started = PerfClock::now();
    if (g_dataStampCurrent.empty() && !platform::gameRoot().empty())
        g_dataStampCurrent = currentDataStamp();
    const std::string& stamp = g_dataStampCurrent;
    const auto stamped = PerfClock::now();
    const bool wasEmpty = (lib::count() == 0);
    logf("PERF CAPTURE 开始写入 来源=%s itemId=%u 指纹=%.3fms", source, r.itemId, perfMs(stamped - started));
    const auto writing = PerfClock::now();
    const bool ok = lib::add(r, stamp);
    if (ok && wasEmpty && !stamp.empty() && lib::descIndexFailedCount() == 0) {
        g_dataStampSaved = stamp;
        g_dataChanged = 0;
    }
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
        logf("CAPTURE 跳过：存储写入失败，物品留在仓库 [E501]");
        overlay::showAlertToast("装备存入盒子失败 [E501]",
                                "本次装备已留在共享仓库中，请按 F8 查看盒子状态", 4500);
        return false;
    }
    // 图标已由 r.bitmapName / r.baseRecord 按需从 ARC（含活跃 Mod 资源包）懒加载，无需二次调虚函数或扫描 SRV。
    // 入库钩子返回 true 拦截了 AddItem，原物品交还 Engine ObjectManager 延迟销毁队列避免泄漏。
    const bool recycled = destroyTempItem(item);
    logf("PERF CAPTURE 共享仓库 id=%u 贴图名=\"%s\" 回收对象=%d 总计=%.3fms", r.id,
         r.bitmapName.empty() ? "(空)" : r.bitmapName.c_str(), recycled ? 1 : 0,
         perfMs(PerfClock::now() - started));
    InterlockedIncrement(&g_captured);
    logf("CAPTURE id=%u itemId=%u lv=%u mode=%s base=%s", r.id, r.itemId, r.level,
         r.hardcore ? "专家" : "普通", r.baseRecord.c_str());
    logf("       prefix=%s suffix=%s modifier=%s", r.prefixRecord.c_str(), r.suffixRecord.c_str(),
         r.modifierRecord.c_str());
    logf("       存储=%s", storePath().c_str());
    return true;
}

// ---------------------------------------------------------------- 地面拾取直存（进包前拦截，无 pickup.pending）
bool canObserveGroundPickup() {
    return overlay::captureReady() && groundPickupAvailable() && groundPickupEnabled() &&
           !game::ports::abiReadOnlyLock() && !g_pendingRemoval &&
           static_cast<DWORD>(InterlockedCompareExchange(&g_updateTid, 0, 0)) == GetCurrentThreadId() &&
           g_engine && g_worldAlive && !refreshBusy() &&
           game::ports::isSinglePlayer() && storeModeUnchanged() && storeWritable();
}

bool tryCaptureGroundPickup(void* player, void* item) {
    if (!canObserveGroundPickup()) return false;
    if (!player || !item || player != game::ports::mainPlayer(g_engine) || !canArchiveItem(item)) return false;
    if (lib::isFull()) {
        notifyLibraryFull("地面拾取");
        return false;
    }

    ItemRecord record;
    if (!readCaptureRecord(item, record)) return false;
    if (!saveCapturedRecord(record, "地面拾取")) {
        logf("CAPTURE 地面拾取：存储写入失败，装备退回角色背包 [E502]");
        overlay::showAlertToast("地面自动入库失败 [E502]",
                                "本次装备已改回角色背包，请按 F8 查看盒子状态", 4500);
        return false;
    }
    InterlockedIncrement(&g_captured);
    logf("CAPTURE 地面拾取 id=%u itemId=%u mode=%s mod=\"%s\" base=%s", record.id, record.itemId,
         record.hardcore ? "专家" : "普通", record.mod.empty() ? "(原版)" : record.mod.c_str(),
         record.baseRecord.c_str());
    return true;
}

void processDelete() {
    const uint32_t id = g_deleteRequest.load();
    if (!id || refreshBusy()) return;

    ItemRecord item;
    const int mode = currentMode();
    const bool preOk = g_deleteGeneration == lib::generation() && mode >= 0 && storeModeUnchanged() &&
                       storeWritable() && !g_pendingRemoval && !game::ports::abiReadOnlyLock() &&
                       lib::read(id, item) && itemContentSignature(item) == g_deleteSignature &&
                       item.hardcore == (mode == 1) && item.returnState == ReturnState::Available;
    bool deleted = false;
    if (!preOk) {
        g_deleteFailMsg.store("装备状态或当前模式已变更，本次删除已取消 [E512]", std::memory_order_release);
        logf("删除装备取消 id=%u：前置状态不满足（genMatch=%d mode=%d writable=%d pendingRm=%d abiLock=%d）[E512]",
             id, g_deleteGeneration == lib::generation() ? 1 : 0, mode, storeWritable() ? 1 : 0,
             g_pendingRemoval ? 1 : 0, game::ports::abiReadOnlyLock() ? 1 : 0);
    } else if (!lib::remove(id)) {
        g_deleteFailMsg.store("删除装备写入存档失败，请检查文件占用或 Steam 同步状态后重试 [E507]",
                              std::memory_order_release);
        logf("删除装备失败 id=%u：lib::remove 写入失败 [E507]", id);
    } else {
        deleted = true;
        g_deleteFailMsg.store(nullptr, std::memory_order_release);
        logf("已删除装备 id=%u", id);
    }
    g_deleteFailed.store(!deleted);
    g_deleteRequest.store(0);
}

void processStoreConflictResolution() {
    if (!storeInitialized() || refreshBusy()) return;
    bool dismiss = false, restore = false;
    {
        std::lock_guard<std::mutex> lk(g_unifiedMu);
        dismiss = g_dismissVersionRequested;
        restore = g_restoreReportRequested && !g_historyCompareRequested;
        g_dismissVersionRequested = g_restoreReportRequested = false;
    }
    if (dismiss) storeDismissVersionNotice();
    if (restore) syncUnifiedConflictState();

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
        uint64_t compareSeq = 0;
        {
            std::lock_guard<std::mutex> lk(g_unifiedMu);
            needList = g_historyRefreshRequested;
            g_historyRefreshRequested = false;
            needCompare = g_historyCompareRequested;
            g_historyCompareRequested = false;
            compareId = g_historyCompareId;
            compareSeq = g_historyRequestSeq;
        }
        if (needList) {
            auto entries = storeListHistory();
            std::lock_guard<std::mutex> lk(g_unifiedMu);
            g_historyCache = std::move(entries);
        }
        if (needCompare && !compareId.empty()) {
            StoreConflictReport rep;
            const bool ok = storeBuildHistoryCompare(compareId, rep);
            std::lock_guard<std::mutex> lk(g_unifiedMu);
            if (compareSeq == g_historyRequestSeq && compareId == g_historyCompareId) {
                g_unifiedUiState = {};
                if (ok) {
                    g_unifiedUiState.report = std::move(rep);
                    g_unifiedUiState.activeHistoryId = compareId;
                } else {
                    g_unifiedUiState.failed = true;
                    g_unifiedUiState.failReason = "无法读取所选历史备份（可能已被清理或文件受损），请刷新历史列表 [E314]";
                }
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
            if (game::ports::abiReadOnlyLock()) {
                syncUnifiedConflictState(true, "当前游戏版本不兼容，已锁定只读以保护装备，请先更新盒子 [E316]");
                return;
            }
            if (!storeModeUnchanged()) {
                syncUnifiedConflictState(true, "游戏云存档设置已变更，请先返回主菜单完成切换后再操作 [E317]");
                return;
            }
            std::vector<ItemRecord> newItems;
            StoreResolveMeta meta{};
            const bool ok = histId.empty()
                                ? storeResolveConflict(action, newItems, &meta)
                                : storeApplyHistoryAction(histId, action, newItems, &meta);
            if (!ok) {
                if (meta.mainCommitted) {
                    // 主存档已成功切换到新版本，但最后一步清理旧改动记录失败（E312）：
                    // 仍须立刻同步内存库存，避免面板显示旧存档而磁盘已是新存档
                    discardPendingItem("装备库已替换");
                    clearPendingRemoval("装备库已替换");
                    std::string descStamp;
                    lib::replaceAll(std::move(newItems), descStamp);
                    if (g_dataStampCurrent.empty() && !platform::gameRoot().empty())
                        g_dataStampCurrent = currentDataStamp();
                    const bool hasCurMod = lib::count() > 0 && lib::hasItemsInMod(activeWorldMod());
                    g_dataChanged = (hasCurMod && (descStamp.empty() || descStamp != g_dataStampCurrent)) ? 1 : 0;
                    syncUnifiedConflictState(false);
                    return;
                }
                syncUnifiedConflictState(
                    true,
                    meta.errorMessage.empty()
                        ? "存档处理失败，请关闭可能占用文件的程序后重试，或检查 Steam 同步状态 [E318]"
                        : meta.errorMessage);
                return;
            }
            // P1-03：整库替换前必须回收未交付的满仓缓存临时对象，防止同号新记录误复用旧 Item*
            discardPendingItem("装备库已替换");
            clearPendingRemoval("装备库已替换");
            std::string descStamp;
            lib::replaceAll(std::move(newItems), descStamp);
            if (g_dataStampCurrent.empty() && !platform::gameRoot().empty())
                g_dataStampCurrent = currentDataStamp();
            const bool hasCurMod = lib::count() > 0 && lib::hasItemsInMod(activeWorldMod());
            g_dataChanged = (hasCurMod && (descStamp.empty() || descStamp != g_dataStampCurrent)) ? 1 : 0;
            auto entries = storeListHistory();
            {
                std::lock_guard<std::mutex> lk(g_unifiedMu);
                g_historyCache = std::move(entries);
            }
            syncUnifiedConflictState(false);
            {
                std::lock_guard<std::mutex> lk(g_noticeMu);
                g_switchNotice = g_dataChanged
                                     ? "存档处理已完成，装备库已恢复正常。如需查看完整属性可点击「刷新缓存」。"
                                     : "存档处理已完成，装备库已恢复正常使用。";
            }
            return;
        }
    }

    if (g_legacyRelockPending.load(std::memory_order_acquire)) {
        const bool ok = storeModeUnchanged() && storeRelockLegacyTombstone();
        g_legacyRelockPending.store(false, std::memory_order_release);
        syncLegacyGuardView(!ok);
    }
}

void processStoreCheckpoint() {
    if (!storeInitialized() || g_stashOpen || refreshBusy()) return;
    if (!storeModeUnchanged() || !storeNeedsCheckpoint()) return;
    static uint64_t nextRetryMs = 0;
    const uint64_t now = GetTickCount64();
    if (now < nextRetryMs) return;
    const bool wasBlocked = !storeWritable() || storeIssue() != nullptr;
    if (!storeCheckpointIfNeeded()) {
        nextRetryMs = now + 5000;
    } else if (wasBlocked) {
        refreshStoreIssueFromState();
    }
}

static uint64_t g_insertRetryAtMs = 0;        // 满仓时 200ms 有界重试（取消红黑树遍历），其他失败 1000ms 退避
static uint64_t g_removalRetryAtMs = 0;  // 补交清块退避（5 秒）
static uint64_t g_lastInsertSoundMs = 0;      // 连续回填音效去重：同批只响一声，避免爆音
static bool g_fullToastShown = false;         // 满页提示是否已弹出（按开仓会话/队首/剩余件数去重）
static bool g_cloudDisabledToastShown = false; // Steam 云同步中途关闭提示（按开仓会话去重）
static uint32_t g_addRejectToastId = 0;        // AddItem 拒绝提示去重（按开仓会话与队首 ID）
static size_t g_fullToastPendingCount = 0;    // 上次满页提示时的剩余队列件数
static uint32_t g_fullToastFrontId = 0;       // 上次满页提示时的队首装备 ID
// 满页重试期间仅在同一共享仓库开启且同一角色会话内短暂复用临时对象；
// 关仓、离世、切角色或队列变更时立即交还 ObjectManager 回收，杜绝 G03 跨世界悬空指针。
static void* g_pendingItem = nullptr;
static void* g_pendingItemPlayer = nullptr;
static uint32_t g_pendingItemId = 0;
static uint64_t g_pendingItemVaultId = 0;
static uint64_t g_pendingItemContentSig = 0;
static uint64_t g_lastInsertFailLogMs = 0;

static void clearPendingRemoval(const char* reason) {
    if (g_pendingRemoval) {
        logf("STORE 停止内存取回补交 id=%u（%s）", g_pendingRemoval.id, reason);
        g_pendingRemoval.clear();
        g_removalRetryAtMs = 0;
        refreshStoreIssueFromState();
        return;
    }
    g_removalRetryAtMs = 0;
}

static void discardPendingItem(const char* reason) {
    if (g_pendingItem) {
        const bool recycled = destroyTempItem(g_pendingItem);
        logf("INSERT 清理未插入的旧对象 id=%u（%s，%s）", g_pendingItemId, reason,
             recycled ? "已交还 ObjectManager 回收" : "回收接口缺失，降级保留");
    }
    g_pendingItem = nullptr;
    g_pendingItemPlayer = nullptr;
    g_pendingItemId = 0;
    g_pendingItemVaultId = 0;
    g_pendingItemContentSig = 0;
}

static std::string shortenUtf8ModLabel(std::string_view mod, size_t maxChars = 32) {
    if (mod.empty()) return "(原版)";
    size_t i = 0;
    size_t chars = 0;
    while (i < mod.size() && chars < maxChars) {
        const unsigned char c = static_cast<unsigned char>(mod[i]);
        size_t step = 1;
        if ((c & 0x80u) == 0) step = 1;
        else if ((c & 0xE0u) == 0xC0u) step = 2;
        else if ((c & 0xF0u) == 0xE0u) step = 3;
        else if ((c & 0xF8u) == 0xF0u) step = 4;
        if (i + step > mod.size()) break;
        i += step;
        ++chars;
    }
    if (i >= mod.size()) return std::string(mod);
    return std::string(mod.substr(0, i)) + "...";
}

void processInserts() {
    // R02：先执行会话退出/切换保护清理，绝不因暂停条件早于清理导致未交付临时 Item* 滞留到下一个世界
    void* curPlayer = g_engine ? game::ports::mainPlayer(g_engine) : nullptr;
    if (g_pendingItem &&
        (!g_engine || !g_stashOpen || !curPlayer || g_worldAlive == 0 ||
         g_pendingItemPlayer != curPlayer || !storeModeUnchanged() ||
         !storeWritable() || game::ports::abiReadOnlyLock() || refreshBusy())) {
        discardPendingItem("会话退出、仓库关闭或当前状态暂停回填");
    }
    if (!g_engine || !storeModeUnchanged()) return;
    if (g_pendingRemoval) {
        // P0-01：补交前严格核对原库模式、vaultId 与装备内容校验值，绝不误删异库同号装备
        if (g_pendingRemoval.mode != g_activeCloudMode ||
            g_pendingRemoval.vaultId != storeVaultId()) {
            clearPendingRemoval("当前库身份或模式已变更，禁止跨库误删");
            return;
        }
        ItemRecord curItem;
        if (!lib::read(g_pendingRemoval.id, curItem) ||
            itemContentSignature(curItem) != g_pendingRemoval.contentSig) {
            clearPendingRemoval("目标装备已不存在或内容已变化");
            return;
        }
        const uint64_t now = GetTickCount64();
        if (now < g_removalRetryAtMs) return;
        g_removalRetryAtMs = now + 5000;
        const uint32_t pendingId = g_pendingRemoval.id;
        if (lib::remove(pendingId)) {
            logf("STORE 已补交取回 id=%u", pendingId);
            g_pendingRemoval.clear();
            g_removalRetryAtMs = 0;
            refreshStoreIssueFromState();
        }
        return;
    }
    if (!storeWritable() || game::ports::abiReadOnlyLock()) return;
    if (refreshBusy()) return;   // 重建期间不取回：库和面板列表都在改写中
    if (!g_stashOpen) {
        // 仓库关闭后立即归还临时对象并重置满仓退避与提示标记（G03：绝不跨仓库/世界会话保留 Item*）
        discardPendingItem("共享仓库已关闭");
        g_insertRetryAtMs = 0;
        g_fullToastShown = false;
        g_cloudDisabledToastShown = false;
        g_addRejectToastId = 0;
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
    if (!curPlayer || g_worldAlive == 0) {
        discardPendingItem("角色未就绪或已离开世界");
        return;
    }
    if (g_pendingItem && g_pendingItemPlayer != curPlayer) {
        discardPendingItem("当前角色已切换");
    }
    if (GetTickCount64() < g_insertRetryAtMs) return;

    // 正常回填按每帧时间预算连续铺入（10ms/帧，最多 8 件/帧），拒绝项同样计入帧预算，避免大批误点阻塞单帧；
    // 一旦遇到满仓、存储不可写或任何游戏拒绝，立刻停止本帧循环并进入 1000ms 重试退避。
    constexpr auto kInsertFrameBudget = std::chrono::milliseconds(10);
    constexpr int kMaxItemsPerFrame = 8;
    const auto frameStarted = PerfClock::now();
    int insertedThisFrame = 0;
    int processedThisFrame = 0;
    int rejectedModeCount = 0;
    bool firstRejectedItemHc = false;
    int rejectedModCount = 0;
    std::string firstRejectedItemMod;
    std::string firstRejectedCurMod;

    while (processedThisFrame < kMaxItemsPerFrame) {
        if (!storeWritable() || game::ports::abiReadOnlyLock() || g_pendingRemoval || !g_stashOpen) break;
        const uint64_t now = GetTickCount64();

        uint32_t id = 0;
        if (!lib::pendingFront(id)) {
            discardPendingItem("队列已空");
            g_fullToastShown = false;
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
            ++processedThisFrame;
            if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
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
            if (rejectedModeCount == 0) firstRejectedItemHc = r.hardcore;
            ++rejectedModeCount;
            ++processedThisFrame;
            if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
            continue;
        }
        // G08：跨 Mod 取回隔离（主线原版与生存模式/试炼场经 normalizeModName 统一视为原版，
        // 仅拦截真正的跨第三方 Mod 回填；同时兼容历史已落盘的 "survivalmode" 旧记录）
        std::string curMod;
        if (!game::ports::queryActiveModName(curMod)) {
            // 未知不等于原版。保留队首，稍后重新校验，不跨世界复用临时对象。
            discardPendingItem("无法确认当前 Mod 身份");
            g_insertRetryAtMs = now + 1000;
            break;
        }
        if (!sameModName(r.mod, curMod)) {
            discardPendingItem("Mod 身份不匹配");
            lib::pendingDrop(id);
            const std::string itemMod = normalizeModName(r.mod);
            logf("INSERT 丢弃 id=%u：装备来源 Mod=\"%s\" 与当前世界 Mod=\"%s\" 不一致", id,
                 itemMod.empty() ? "(原版)" : itemMod.c_str(),
                 curMod.empty() ? "(原版)" : curMod.c_str());
            if (rejectedModCount == 0) {
                firstRejectedItemMod = itemMod;
                firstRejectedCurMod = curMod;
            }
            ++rejectedModCount;
            ++processedThisFrame;
            if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
            continue;
        }

        logf("INSERT[1/4] 开始：id=%u base=%s stackSize=1", id, r.baseRecord.c_str());
        game::ports::ManagedItem created = game::ports::createTempItem(r);
        logf("INSERT[2/4] CreateItem -> %p", created.get());
        if (!created) {
            logf("INSERT 失败：CreateItem 返回空或 Replica 构造失败 [E503]");
            lib::pendingDrop(id);
            overlay::showAlertToast("装备取出失败 [E503]",
                                    "当前世界无法重建该装备（可能缺少对应 Mod 或资料片），装备仍安全留在盒子中", 5000);
            g_insertRetryAtMs = now + 1000;
            break;
        }
        // G07：交付游戏前回读副本核对核心身份字段，严防残缺词缀装备写入仓库后删除原记录
        if (!game::ports::verifyReconstructedItem(created.get(), r)) {
            logf("INSERT 失败：重建物品回读校验不一致 id=%u，已回收并保留库存记录 [E504]", id);
            lib::pendingDrop(id);
            overlay::showAlertToast("装备校验未通过，已取消取出 [E504]",
                                    "为防止装备属性残缺已拦截本次取出，装备仍安全留在盒子中", 5000);
            g_insertRetryAtMs = now + 1000;
            break;
        }
        void* item = created.get();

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
                    logf("INSERT 暂停：共享仓库唯一一页已满，物品留在库里等待腾空（200ms 有界重试）");
                else
                    logf("INSERT 暂停：共享仓库倒数第二页（第 %zu/%zu 页）已满，物品留在库里等待腾空（200ms 有界重试）",
                         pages - 1, pages);
            }
            // 按开仓会话、队首与队列剩余件数去重提示（已移除红黑树遍历，不因无效整理刷屏）
            const size_t remain = lib::pendingCount();
            const bool shouldToast = !g_fullToastShown || remain != g_fullToastPendingCount || id != g_fullToastFrontId;
            if (shouldToast) {
                g_fullToastShown = true;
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
                overlay::showWarnToast("共享仓库取货页已满 [W102]", detail, 4000);
            }
            g_insertRetryAtMs = now + 200;
            break;  // created 析构自动交还 ObjectManager，绝不跨帧/跨世界滞留 Item*（R02）
        }

        // 纯只读前置校验（零文件/云写入）：交付游戏前确认存储可写、Steam 云未关闭且装备仍在库中
        bool steamCloudDisabled = false;
        if (!storeCanRemove(id, &steamCloudDisabled)) {
            if (steamCloudDisabled) {
                if (!g_cloudDisabledToastShown) {
                    g_cloudDisabledToastShown = true;
                    overlay::showWarnToast("Steam 云同步已关闭，暂无法取出装备 [W110]",
                                           "请在 Steam 中开启云同步后再打开共享仓库取回，装备仍安全留在盒子中", 5000);
                }
                g_insertRetryAtMs = now + 1000;
                break;
            }
            if (!storeWritable()) {
                g_insertRetryAtMs = now + 1000;
                break;
            }
            lib::pendingDrop(id);
            ++processedThisFrame;
            if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
            continue;
        }
        g_cloudDisabledToastShown = false;

        // 连续回填音效去重：300ms 内只播一声，避免同批多件入仓音效叠加
        const bool skipSound = (now - g_lastInsertSoundMs) < 300;
        g_inserting = true;
        bool added = callOriginalAddItem(sack, pos, item, skipSound);
        g_inserting = false;
        logf("INSERT[4/4] AddItem -> %d (skipSound=%d)", added ? 1 : 0, skipSound ? 1 : 0);
        if (!added) {
            if (now - g_lastInsertFailLogMs > 10000) {
                g_lastInsertFailLogMs = now;
                logf("INSERT 失败：AddItem 拒绝，物品留在库里（临时对象当帧已回收，未修改存档）[E511]");
            }
            if (g_addRejectToastId != id) {
                g_addRejectToastId = id;
                overlay::showAlertToast("共享仓库暂未接收该装备 [E511]",
                                        "装备仍安全留在盒子中，请确认取货页空间正常或重开共享仓库后再试", 4500);
            }
            g_insertRetryAtMs = now + 1000;
            break;
        }
        g_addRejectToastId = 0;
        if (!skipSound) g_lastInsertSoundMs = now;

        // 装备已真实进入游戏共享仓库：转移所有权，随后修改盒子存档移除记录
        created.release();

        lib::markReturned(id);
        InterlockedIncrement(&g_returned);
        if (!lib::remove(id)) {
            // 仅在本次进程内存短时重试移除，不写盘不跨进程
            g_pendingRemoval.id = id;
            g_pendingRemoval.vaultId = curVaultId;
            g_pendingRemoval.mode = g_activeCloudMode;
            g_pendingRemoval.contentSig = itemSig;
            g_removalRetryAtMs = now + 5000;
            refreshStoreIssueFromState();
            logf("STORE 装备已放入共享仓库，正在内存等待补交移除 id=%u [E505]", id);
            break;
        }
        g_fullToastShown = false;   // 成功回填了一件：如果后面还有件放不下，允许再提醒一次
        logf("INSERT ok id=%u base=%s item=%p sack=%p", id, r.baseRecord.c_str(), item, sack);
        ++insertedThisFrame;
        ++processedThisFrame;

        if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
    }

    if (rejectedModeCount > 0 || rejectedModCount > 0) {
        const int totalRejected = rejectedModeCount + rejectedModCount;
        if (rejectedModeCount > 0 && rejectedModCount > 0) {
            const std::string detail = "本批跳过 " + std::to_string(totalRejected) +
                                       " 件不匹配装备（跨模式 " + std::to_string(rejectedModeCount) +
                                       " 件，跨 Mod " + std::to_string(rejectedModCount) + " 件），装备仍留在盒子中";
            overlay::showWarnToast("部分装备与当前世界不匹配，已跳过 [W105]", detail.c_str(), 5000);
        } else if (rejectedModeCount > 0) {
            std::string detail;
            if (rejectedModeCount == 1) {
                detail = firstRejectedItemHc ? "该装备属于专家模式，当前为普通模式角色（装备仍留在盒子中）"
                                             : "该装备属于普通模式，当前为专家模式角色（装备仍留在盒子中）";
            } else {
                detail = "本批共跳过 " + std::to_string(rejectedModeCount) +
                         " 件与当前普通/专家模式不匹配的装备，装备仍保留在盒子中";
            }
            overlay::showWarnToast("装备模式不匹配，无法取回 [W103]", detail.c_str(), 5000);
        } else {
            const std::string srcLabel = shortenUtf8ModLabel(firstRejectedItemMod);
            const std::string curLabel = shortenUtf8ModLabel(firstRejectedCurMod);
            std::string detail;
            if (rejectedModCount == 1) {
                detail = "装备来源 Mod=\"" + srcLabel + "\" 与当前世界 Mod=\"" + curLabel + "\" 不一致，装备仍留在盒子中";
            } else {
                detail = "本批共跳过 " + std::to_string(rejectedModCount) +
                         " 件跨 Mod 装备（首件来源 Mod=\"" + srcLabel + "\"，当前世界 Mod=\"" + curLabel +
                         "\"），装备仍留在盒子中";
            }
            overlay::showWarnToast("跨 Mod 装备无法在此世界取回 [W104]", detail.c_str(), 5000);
        }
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
// 全流程在游戏线程分帧跑：刷新期间面板全屏锁定，每帧给约 42ms 预算（贴近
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
static std::string g_refreshMod, g_refreshSourceStamp;
static size_t g_refreshPendingCount = 0;
static MsvcGameTextVector g_refreshTextVec = {};

struct RefreshPerf {
    PerfClock::duration read{}, create{}, text{}, recycle{}, update{}, longestFrame{};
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
    logf("PERF REFRESH 内存 %s 进度=%ld/%ld 用时=%llums 私有=%.1fMiB 工作集=%.1fMiB",
         phase, g_refreshDone, g_refreshTotal, GetTickCount64() - g_refreshStartMs,
         mem.PrivateUsage / mib, mem.WorkingSetSize / mib);
}

static void logRefreshProgress(const char* phase) {
    const auto& p = g_refreshPerf;
    logf("PERF REFRESH %s 进度=%ld/%ld 已创建=%zu 已交还=%zu 文本行=%zu 失败=%ld 跳过=%zu "
         "帧数=%zu 最慢批次=%.3fms 累计读取=%.3fms 造物=%.3fms 文本=%.3fms 交还=%.3fms 更新记录=%.3fms",
         phase, g_refreshDone, g_refreshTotal, p.created, p.recycled, p.lines, g_refreshFailed, p.skipped,
         p.frames, perfMs(p.longestFrame), perfMs(p.read), perfMs(p.create),
         perfMs(p.text), perfMs(p.recycle), perfMs(p.update));
    logRefreshMemory(phase);
}

static void finishRefreshState(bool stampUpdated) {
    lib::clearAllLines();
    if (stampUpdated) lib::clearDescIndexFailed();
    g_refreshPendingStamp.clear();
    g_refreshPendingCount = 0;
    g_refreshWriting = 0;
    g_refreshBusy = 0;
    bumpDataVersion();
    logf("REFRESH 结束：%ld 件，失败 %ld，用时 %llu ms（%s）", g_refreshTotal, g_refreshFailed,
         GetTickCount64() - g_refreshStartMs, stampUpdated ? "指纹已更新" : "指纹未更新");
    g_refreshIds.clear();
    g_refreshIdx = 0;
    logRefreshMemory("结束");
}

// 重建一件：保留原 id / timeMs（选中/固定/排序都不会乱），只换文本。
// 临时 Item* 由 TempItem 在离域前交还 ObjectManager 回收，见 DESIGN.md。
static bool refreshOne(uint32_t id) {
    const auto started = PerfClock::now();
    ItemRecord record;
    const bool found = lib::read(id, record, false);
    const auto read = PerfClock::now();
    g_refreshPerf.read += read - started;
    if (!found || !sameModName(record.mod, g_refreshMod)) {
        ++g_refreshPerf.skipped;
        return true;
    }

    game::ports::ManagedItem item = game::ports::createTempItem(record);
    const auto created = PerfClock::now();
    g_refreshPerf.create += created - read;
    if (!item) {
        if (g_refreshFailed < 5)
            logf("REFRESH 失败 id=%u base=%s：CreateItem 返回空", id, record.baseRecord.c_str());
        return false;
    }
    ++g_refreshPerf.created;
    const auto textStarted = PerfClock::now();
    const auto dtStatus = game::ports::fillDisplayText(g_engine, item.get(), record, true, &g_refreshTextVec);
    const auto textDone = PerfClock::now();
    g_refreshPerf.text += textDone - textStarted;
    if (dtStatus == game::ports::DisplayTextStatus::LayoutMismatch || game::ports::abiReadOnlyLock()) {
        const auto recycleStarted = PerfClock::now();
        if (item.reset()) ++g_refreshPerf.recycled;
        g_refreshPerf.recycle += PerfClock::now() - recycleStarted;
        return false;
    }
    record.level = game::ports::readItemLevel(item.get());   // level 属于描述，跟着一起刷新
    record.bitmapName = offlineBitmapName(record);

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
    lib::updateDisplay(id, record.level, std::move(record.name), std::move(record.lines), std::move(record.bitmapName));
    g_refreshPerf.update += PerfClock::now() - recycleDone;
    return true;
}

static const char* refreshWriteFailMsgFor(DescRebuildFailReason reason) {
    switch (reason) {
    case DescRebuildFailReason::OpenTempFailed:
        return "装备属性已读取，但无法创建本地临时缓存文件（请检查目录权限或磁盘空间）[E413]";
    case DescRebuildFailReason::WriteFailed:
        return "装备属性已读取，但写入本地临时缓存失败（请检查磁盘空间后重试）[E414]";
    case DescRebuildFailReason::StaleRejected:
        return "刷新缓存期间装备库发生变动，本次已保留旧缓存，请稍后重试 [E415]";
    case DescRebuildFailReason::ReplaceFailed:
    case DescRebuildFailReason::None:
    default:
        return "装备属性已读取，但替换本地缓存失败（可能正被其他程序占用），请稍后重试 [E407]";
    }
}

static const char* descRepairFailMsgFor(DescRebuildFailReason reason) {
    switch (reason) {
    case DescRebuildFailReason::OpenTempFailed:
        return "检索索引修复失败：无法创建临时缓存文件，请检查目录权限或磁盘空间后重试 [E409]";
    case DescRebuildFailReason::WriteFailed:
        return "检索索引修复失败：写入临时缓存库失败，请检查磁盘空间后重试 [E410]";
    case DescRebuildFailReason::StaleRejected:
        return "检索索引修复失败：期间装备库持续变动，请等待存取完成后重试 [E411]";
    case DescRebuildFailReason::ReplaceFailed:
    case DescRebuildFailReason::None:
    default:
        return "检索索引修复失败：目标缓存文件可能正被其他程序占用或无写入权限，请稍后重试 [E404]";
    }
}

static long g_refreshTotalLast = 0;

void startRefresh() {
    if (!g_refreshReq || g_refreshBusy || descRepairStatus() == DescRepairStatus::Running) return;
    g_refreshReq = 0;
    if (!game::hasCapability(game::abi::CapCoreVault) || !game::hasCapability(game::abi::CapDisplayText) ||
        game::ports::abiReadOnlyLock() || !game::ports::mainPlayer(g_engine)) {
        logf("REFRESH 跳过：还没进世界或处于 ABI 只读保护模式");
        return;
    }
    if (!game::ports::gameTextLineStrideProbed()) {
        logf("REFRESH 跳过：尚未完成进世界接口自检，等待自检通过后再试");
        return;
    }
    if (!game::ports::canCreateManagedItem()) {
        logf("REFRESH 跳过：托管对象回收接口缺失，禁止批量造物防止内存泄漏");
        return;
    }
    if (lib::count() == 0) {
        logf("REFRESH 跳过：库里没有装备");
        return;
    }

    const auto started = PerfClock::now();
    if (!game::ports::queryActiveModName(g_refreshMod)) return;
    g_refreshSourceStamp = currentDataStamp();
    if (g_refreshSourceStamp.empty()) return;
    g_refreshIds.clear();
    const auto all = lib::snapshot(nullptr);
    for (const auto& item : *all)
        if (item && sameModName(item->mod, g_refreshMod)) g_refreshIds.push_back(item->id);
    if (g_refreshIds.empty()) return;
    const auto idsReady = PerfClock::now();
    g_refreshIdx = 0;
    g_refreshDone = 0;
    g_refreshFailed = 0;
    g_refreshFailedLast = 0;
    g_refreshTotalLast = 0;
    g_refreshWriteFailed.store(false, std::memory_order_release);
    g_refreshFailMsg.store(nullptr, std::memory_order_release);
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
        DescRebuildInfo info;
        if (!descRebuildPoll(running, ok, &writeMs, &info) || !running) {
            bool stampUpdated = false;
            if (ok) {
                g_dataStampSaved = g_refreshPendingStamp;
                g_dataChanged = g_refreshPendingStamp.empty() ? 1 : 0;
                g_refreshWriteFailed.store(false, std::memory_order_release);
                g_refreshFailMsg.store(nullptr, std::memory_order_release);
                stampUpdated = true;
                logf("REFRESH 后台描述库重建完成（%zu 件，%.3f ms）", g_refreshPendingCount, writeMs);
            } else {
                const char* msg = refreshWriteFailMsgFor(info.failReason);
                g_refreshWriteFailed.store(true, std::memory_order_release);
                g_refreshFailMsg.store(msg, std::memory_order_release);
                logf("REFRESH 后台描述库重建失败（reason=%d），保持旧缓存：%s",
                     static_cast<int>(info.failReason), msg);
            }
            // 落盘完成后释放常驻内存里的全部属性行，详情走 SQLite 按需点查
            finishRefreshState(stampUpdated);
        }
        return;
    }

    // G05：世界或角色退出时立即中止本轮刷新，防止带空角色调用 GetUIDisplayText
    std::string mod;
    if (!game::ports::mainPlayer(g_engine) || !game::ports::queryActiveModName(mod) || mod != g_refreshMod) {
        freeGameTextVector(g_refreshTextVec, game::ports::gameTextLineStride());
        lib::clearAllLines();
        g_refreshBusy = 0;
        g_refreshIds.clear();
        g_refreshIdx = 0;
        logf("REFRESH 中止：角色已离开世界，保持旧描述缓存");
        return;
    }

    const auto started = PerfClock::now();
    // 面板锁定期间拉高单帧预算，避免单件 ~2ms 在 2ms 预算下每帧只做 1~2 件并空等 VSync。
    constexpr auto kFrameBudget = std::chrono::milliseconds(42);
    PerfClock::duration duration{};
    while (g_refreshIdx < g_refreshIds.size()) {
        if (!refreshOne(g_refreshIds[g_refreshIdx])) {
            if (!game::ports::canCreateManagedItem() || game::ports::abiReadOnlyLock()) {
                g_refreshFailed += g_refreshIds.size() - g_refreshIdx;
                g_refreshIdx = g_refreshIds.size();
                break;
            }
            ++g_refreshFailed;
        }
        g_refreshIdx++;
        g_refreshDone++;
        duration = PerfClock::now() - started;
        if (duration >= kFrameBudget) break;   // 每帧预算约 42ms（引擎每帧自动排空 ObjectManager 待销毁队列）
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

    // 释放复用文本缓冲（ObjectManager 延迟销毁队列交由引擎自身后续帧回收）
    freeGameTextVector(g_refreshTextVec, game::ports::gameTextLineStride());
    logRefreshProgress("文本生成结束");

    g_refreshFailedLast = g_refreshFailed;
    g_refreshTotalLast = g_refreshTotal;
    if (game::ports::abiReadOnlyLock()) {
        logf("REFRESH 中止：刷新过程中触发 ABI 只读保护，不发布新缓存或指纹");
        finishRefreshState(false);
        return;
    }
    const auto sourceNow = currentDataStamp();
    if (g_refreshSourceStamp != sourceNow) {
        g_refreshFailMsg.store("刷新缓存期间游戏数据或 Mod 发生变化，本轮刷新已放弃，请重试 [E417]",
                               std::memory_order_release);
        logf("REFRESH 中止：刷新期间数据指纹变化，保留旧缓存 [E417]");
        finishRefreshState(false);
        return;
    }
    if (g_refreshFailed < g_refreshTotal) {
        // 整库重建描述缓存交由后台线程异步执行（临时文件 + 原子替换），主线程不卡顿；
        // 直接复用不可变只读快照。
        const auto stampStarted = PerfClock::now();
        // 失败行沿用旧数据，不把部分刷新的缓存标记为全部最新。
        const std::string cur = g_refreshFailed ? std::string{} : sourceNow;
        g_dataStampCurrent = sourceNow;
        const auto copying = PerfClock::now();
        const auto all = lib::snapshot(nullptr);
        const bool keepUnrefreshed = g_refreshFailed || g_refreshIds.size() != all->size();
        logf("PERF REFRESH 描述重建准备 件数=%zu 指纹=%.3fms 复制库存=%.3fms",
             all->size(), perfMs(copying - stampStarted), perfMs(PerfClock::now() - copying));
        logRefreshMemory("复制库存后");
        g_refreshPendingStamp = cur;
        g_refreshPendingCount = all->size();
        if (descRebuildStartAsync(all, cur, keepUnrefreshed)) {
            g_refreshWriting = 1;
            return;
        }
        // 极端兜底：异步启动失败时退回同步写盘
        const auto rebuilding = PerfClock::now();
        DescRebuildInfo syncInfo;
        const bool stampUpdated = descRebuild(*all, cur, keepUnrefreshed, &syncInfo);
        if (stampUpdated) {
            g_dataStampSaved = cur;
            g_dataChanged = cur.empty() ? 1 : 0;
            g_refreshWriteFailed.store(false, std::memory_order_release);
            g_refreshFailMsg.store(nullptr, std::memory_order_release);
            logf("REFRESH 描述库同步重建完成（%zu 件，%.3f ms）", all->size(), perfMs(PerfClock::now() - rebuilding));
        } else {
            const char* msg = refreshWriteFailMsgFor(syncInfo.failReason);
            g_refreshWriteFailed.store(true, std::memory_order_release);
            g_refreshFailMsg.store(msg, std::memory_order_release);
            logf("REFRESH 描述库同步重建失败（reason=%d），保持旧缓存：%s",
                 static_cast<int>(syncInfo.failReason), msg);
        }
        finishRefreshState(stampUpdated);
        return;
    }

    finishRefreshState(false);
}

// ---------------------------------------------------------------- 面板接口
std::string storeDir() { return g_storeDir; }

uint64_t dataVersion() { return lib::version(); }

size_t libraryMaxItems() { return lib::maxItems(); }

void requestInsert(uint32_t id) {
    if (storeIssue() || g_deleteRequest.load() == id) return;
    if (!lib::enqueueInsert(id)) return;
    logf("请求取回 id=%u（队列 %zu）", id, lib::pendingCount());
}

void cancelPendingInserts() {
    if (g_inserting || refreshBusy()) return;
    lib::cancelAllQueued();
    logf("已清空待入仓取回队列");
}

size_t pendingInsertCount() { return lib::pendingCount(); }

DeleteStatus deleteStatus() {
    if (g_deleteRequest.load()) return DeleteStatus::Pending;
    return g_deleteFailed.load() ? DeleteStatus::Failed : DeleteStatus::Ready;
}

const char* deleteFailMessage() {
    if (deleteStatus() != DeleteStatus::Failed) return nullptr;
    const char* msg = g_deleteFailMsg.load(std::memory_order_acquire);
    return msg ? msg : "删除装备失败，请重试或重启游戏 [E507]";
}

void requestDelete(uint32_t id) {
    if (!id || storeIssue()) return;
    ItemRecord item;
    if (g_deleteRequest.load() || !lib::read(id, item)) return;
    g_deleteGeneration = lib::generation();
    g_deleteSignature = itemContentSignature(item);
    g_deleteRequest.store(id);
}

void clearDeleteFailed() {
    g_deleteFailed.store(false, std::memory_order_release);
    g_deleteFailMsg.store(nullptr, std::memory_order_release);
}

bool gameDataLoaded() { return arz::isOpen(); }

bool dataChanged() { return g_dataChanged != 0; }

bool canRefreshCache() {
    if (!storeInitialized() || g_worldAlive == 0) return false;
    if (!game::hasCapability(game::abi::CapCoreVault) || !game::hasCapability(game::abi::CapDisplayText))
        return false;
    if (game::ports::abiReadOnlyLock() || !game::ports::gameTextLineStrideProbed() ||
        !game::ports::canCreateManagedItem())
        return false;
    if (lib::count() == 0 || !activeWorldModKnown()) return false;
    return lib::hasItemsInMod(activeWorldMod());
}

bool refreshBusy() { return g_refreshBusy != 0; }
bool refreshWriting() { return g_refreshWriting != 0; }
long refreshDone() { return g_refreshDone; }
long refreshTotal() { return g_refreshTotal; }
long refreshFailed() { return g_refreshFailedLast; }
bool refreshWriteFailed() { return g_refreshWriteFailed.load(std::memory_order_acquire); }
const char* refreshFailMessage() {
    if (const char* msg = g_refreshFailMsg.load(std::memory_order_acquire)) return msg;
    if (g_refreshFailedLast > 0) {
        static char buf[160] = {};
        if (g_refreshTotalLast > 0 && g_refreshFailedLast >= g_refreshTotalLast) {
            snprintf(buf, sizeof(buf),
                     "上次刷新缓存全部 %ld 件装备均未能生成属性，请确认当前角色世界与 Mod 后重试 [E408]",
                     g_refreshFailedLast);
        } else {
            snprintf(buf, sizeof(buf),
                     "上次刷新缓存有 %ld 件装备未能生成属性，其余装备已更新 [E406]",
                     g_refreshFailedLast);
        }
        return buf;
    }
    return nullptr;
}
void clearRefreshFailed() {
    g_refreshFailedLast = 0;
    g_refreshTotalLast = 0;
    g_refreshWriteFailed.store(false, std::memory_order_release);
    g_refreshFailMsg.store(nullptr, std::memory_order_release);
}

static std::atomic<int> g_descRepairReq{0};
static std::atomic<int> g_descRepairState{static_cast<int>(DescRepairStatus::Idle)};
static bool g_descRepairRunning = false;
static int g_descRepairRetries = 0;

DescRepairStatus descRepairStatus() {
    return static_cast<DescRepairStatus>(g_descRepairState.load(std::memory_order_acquire));
}

const char* descRepairFailMessage() {
    if (descRepairStatus() != DescRepairStatus::Failed) return nullptr;
    const char* msg = g_descRepairFailMsg.load(std::memory_order_acquire);
    return msg ? msg : descRepairFailMsgFor(DescRebuildFailReason::ReplaceFailed);
}

void requestRepairDescIndex() {
    if (g_refreshBusy || g_descRepairRunning) return;
    g_descRepairRetries = 0;
    g_descRepairFailMsg.store(nullptr, std::memory_order_release);
    g_descRepairState.store(static_cast<int>(DescRepairStatus::Running), std::memory_order_release);
    g_descRepairReq.store(1, std::memory_order_release);
}

static void applyDescRepairSuccess(const DescRebuildInfo& info) {
    lib::clearDescIndexFailed();
    if (info.allDetailsPresent && !info.effectiveStamp.empty()) {
        g_dataStampSaved = info.effectiveStamp;
        const bool hasCurMod = lib::count() > 0 && lib::hasItemsInMod(activeWorldMod());
        g_dataChanged = (hasCurMod && !g_dataStampCurrent.empty() && g_dataStampSaved != g_dataStampCurrent) ? 1 : 0;
    } else {
        g_dataStampSaved.clear();
        const bool hasCurMod = lib::count() > 0 && lib::hasItemsInMod(activeWorldMod());
        g_dataChanged = hasCurMod ? 1 : 0;
    }
    bumpDataVersion();
    g_descRepairRetries = 0;
    g_descRepairFailMsg.store(nullptr, std::memory_order_release);
    g_descRepairState.store(static_cast<int>(DescRepairStatus::Succeeded), std::memory_order_release);
}

void processDescRepair() {
    if (g_descRepairRunning) {
        bool running = false;
        bool ok = false;
        double writeMs = 0.0;
        DescRebuildInfo info;
        if (!descRebuildPoll(running, ok, &writeMs, &info) || !running) {
            g_descRepairRunning = false;
            if (ok) {
                applyDescRepairSuccess(info);
                logf("DESC 检索索引修复完成（%zu 件，全量保留详情=%d，%.3f ms）",
                     lib::count(), info.allDetailsPresent ? 1 : 0, writeMs);
            } else if (info.staleRejected && g_descRepairRetries < 2) {
                ++g_descRepairRetries;
                logf("DESC 检索索引重建期间发生并发变动，自动重跑（第 %d 次）", g_descRepairRetries);
                g_descRepairReq.store(1, std::memory_order_release);
            } else {
                const char* msg = descRepairFailMsgFor(info.failReason);
                g_descRepairRetries = 0;
                g_descRepairFailMsg.store(msg, std::memory_order_release);
                g_descRepairState.store(static_cast<int>(DescRepairStatus::Failed), std::memory_order_release);
                logf("DESC 检索索引修复失败（reason=%d）：%s", static_cast<int>(info.failReason), msg);
            }
        }
        return;
    }

    if (!g_descRepairReq.load(std::memory_order_acquire) || g_refreshBusy) return;
    g_descRepairReq.store(0, std::memory_order_release);
    if (!storeInitialized()) {
        const char* msg = "检索索引修复失败：装备库尚未完成初始化，请稍后重试 [E412]";
        g_descRepairFailMsg.store(msg, std::memory_order_release);
        g_descRepairState.store(static_cast<int>(DescRepairStatus::Failed), std::memory_order_release);
        logf("DESC %s", msg);
        return;
    }
    const auto all = lib::snapshot(nullptr);
    if (!all) {
        const char* msg = "检索索引修复失败：装备库快照暂不可用，请稍后重试 [E419]";
        g_descRepairFailMsg.store(msg, std::memory_order_release);
        g_descRepairState.store(static_cast<int>(DescRepairStatus::Failed), std::memory_order_release);
        logf("DESC %s", msg);
        return;
    }
    logf("DESC 开始修复本地检索索引（%zu 件，优先保留健康属性，不改动装备主档）", all->size());
    if (descRebuildStartAsync(all, "", true)) {
        g_descRepairRunning = true;
        return;
    }
    const auto started = PerfClock::now();
    DescRebuildInfo info;
    const bool ok = descRebuild(*all, "", true, &info);
    if (ok) {
        applyDescRepairSuccess(info);
        logf("DESC 检索索引同步修复完成（%zu 件，全量保留详情=%d，%.3f ms）",
             all->size(), info.allDetailsPresent ? 1 : 0, perfMs(PerfClock::now() - started));
    } else {
        const char* msg = descRepairFailMsgFor(info.failReason);
        g_descRepairFailMsg.store(msg, std::memory_order_release);
        g_descRepairState.store(static_cast<int>(DescRepairStatus::Failed), std::memory_order_release);
        logf("DESC 检索索引同步修复失败（reason=%d）：%s", static_cast<int>(info.failReason), msg);
    }
}

void requestRefresh() {
    if (!g_refreshBusy && !g_descRepairRunning && canRefreshCache()) g_refreshReq = 1;
}


// ---------------------------------------------------------------- 钩子侧入口
// 只在游戏主线程、角色已进入世界、共享仓库真实打开且目标为收货末页时捕获（G02：阻止读档期间误收）；
// g_inserting 期间（我们自己往仓库里放）不拦。
bool tryCapture(void* sack, void* item) {
    if (g_inserting || !overlay::captureReady() || !item || !sack) return false;
    const LONG mainTid = InterlockedCompareExchange(&g_updateTid, 0, 0);
    if (mainTid != 0 && static_cast<DWORD>(mainTid) != GetCurrentThreadId()) return false;
    if (!g_worldAlive || !game::ports::isTransferOpen(g_engine)) return false;
    if (refreshBusy() || !storeModeUnchanged() || !storeWritable() || g_pendingRemoval || game::ports::abiReadOnlyLock()) return false;
    if (sack != intakeSack()) return false;
    if (!canArchiveItem(item)) return false;
    if (lib::isFull()) {
        notifyLibraryFull("共享仓库");
        return false;
    }
    return captureItem(item);
}

size_t sackCount() { return transferSackCount(); }

// 仅在游戏主线程定期调用：检测活跃 Mod 变化，按统一覆盖顺序同步重载 ARZ 与通知渲染线程重载 Mod ARC。
void syncActiveModResources() {
    const std::string& root = platform::gameRoot();
    if (root.empty()) return;
    std::string mod;
    if (!updateCachedWorldMod(&mod)) return;
    if (!arz::isOpen() || arz::activeMod() != mod) {
        if (arz::openAll(root, mod)) {
            logf("ARZ 已随活跃 Mod 切换重载（mod=\"%s\" 记录=%zu）",
                 mod.empty() ? "(原版)" : mod.c_str(), arz::recordCount());
        } else if (arz::isOpen()) {
            // 切换失败时旧包仍完整，但不能拿上个世界的同路径记录解释当前装备。
            arz::close();
            logf("ARZ 新来源加载失败，已停用旧来源并等待重试");
        }
        std::lock_guard<std::mutex> lk(g_lootFilterMu);
        g_lootFilterCache.clearAll();
        g_lootFilterCounts.clear();
    }
    if (arc::activeMod() != mod) {
        icons::requestModReload(mod);
    }
}

void runStartupSelfTestIfNeeded() {
    static bool s_passedOnce = false;
    static std::string s_passedMod;
    if (!g_engine || !g_worldAlive || !storeInitialized()) return;
    if (game::ports::abiReadOnlyLock()) return;
    if (!arz::isOpen()) return;
    const std::string& curMod = arz::activeMod();
    if (s_passedOnce && s_passedMod == curMod) return;

    const auto res = game::ports::runStartupSelfTest(g_engine);
    if (res.ok) {
        s_passedOnce = true;
        s_passedMod = curMod;
    }
}
}  // namespace gdia
