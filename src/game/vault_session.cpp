// 存档业务会话实现：全仓业务层唯一持有 platform/store_control.h 与调用 lib::add/remove/markReturned/replaceAll 的文件。
// 遵循 2 GSV + 4 WAL 后端无关原则，严禁感知本地/Steam 具体实现，严禁直调 game::api()，严禁反向依赖其他业务模块。
#include "game/vault_session.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "app/notify.h"
#include "app/runtime_state.h"
#include "core/library.h"
#include "game/ports/stash_port.h"
#include "game/ports/world_port.h"
#include "game/world_resources.h"
#include "gdia.h"
#include "platform/log.h"
#include "platform/paths.h"
#include "platform/store_control.h"

namespace gdia {
namespace vault_detail {

struct PendingRemoval {
    uint32_t id = 0;
    uint64_t vaultId = 0;
    GameCloudState mode = GameCloudState::Unknown;
    uint64_t contentSig = 0;
    void clear() {
        id = 0;
        vaultId = 0;
        mode = GameCloudState::Unknown;
        contentSig = 0;
    }
    explicit operator bool() const { return id != 0; }
};

struct VaultSessionState {
    std::string storeDir;
    std::atomic<bool> storeInitialized{false};

    std::mutex statusMu;
    StoreRecoveryUiState recoveryUiState;
    bool recoveryActionRequested = false;
    StoreRecoveryAction requestedRecoveryAction = StoreRecoveryAction::None;
    bool dismissNoticeRequested = false;

    std::mutex noticeMu;
    std::string switchNotice;
    bool readonlyToastShown = false;

    PendingRemoval pendingRemoval;   // 仅当前进程内存：AddItem 成功后移除瞬时失败时的短时补删
    uint64_t removalRetryAtMs = 0;
    GameCloudState activeCloudMode = GameCloudState::Unknown;
    bool cloudModePaused = false;

    std::string dataStampSaved;
    std::string dataStampCurrent;
    std::atomic<bool> dataChanged{false};
    unsigned long long stampNextMs = 0;
    uint64_t checkpointNextRetryMs = 0;

    // 直接删除请求态（已收编进存档会话，彻底消除与外部模块的双向依赖）
    std::atomic<uint32_t> deleteRequest{0};
    uint64_t deleteGeneration = 0;
    uint64_t deleteSignature = 0;
    std::atomic<bool> deleteFailed{false};
    std::atomic<const char*> deleteFailMsg{nullptr};

    void reset() {
        storeDir.clear();
        storeInitialized.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(statusMu);
            recoveryUiState = {};
            recoveryActionRequested = false;
            requestedRecoveryAction = StoreRecoveryAction::None;
            dismissNoticeRequested = false;
        }
        {
            std::lock_guard<std::mutex> lk(noticeMu);
            switchNotice.clear();
        }
        readonlyToastShown = false;
        pendingRemoval.clear();
        removalRetryAtMs = 0;
        activeCloudMode = GameCloudState::Unknown;
        cloudModePaused = false;
        dataStampSaved.clear();
        dataStampCurrent.clear();
        dataChanged.store(false, std::memory_order_release);
        stampNextMs = 0;
        checkpointNextRetryMs = 0;
        deleteRequest.store(0, std::memory_order_release);
        deleteGeneration = 0;
        deleteSignature = 0;
        deleteFailed.store(false, std::memory_order_release);
        deleteFailMsg.store(nullptr, std::memory_order_release);
    }
};

VaultSessionState g_vs;

std::string computeStoreIssueText(const StoreStatus& st) {
    if (g_vs.cloudModePaused) {
        return "游戏云存档设置已变更，返回主菜单后将自动切换装备库 [W106]";
    }
    if (!st.writable) {
        return st.blockReason.empty()
                   ? "装备存档暂不可写，请检查磁盘或同步状态后点击「重试加载」[E219]"
                   : st.blockReason;
    }
    if (g_vs.pendingRemoval) {
        return "装备已放入共享仓库，正在等待盒子同步移除记录（如一直未恢复可重启游戏）[E505]";
    }
    return {};
}

void setExplicitIssueText(const std::string& text) {
    std::lock_guard<std::mutex> lk(g_vs.statusMu);
    g_vs.recoveryUiState.issueText = text;
}

void refreshStoreRecoverySnapshot() {
    const StoreStatus st = storeStatus();
    const std::string importMsg = storeImportMessage();
    std::string issue = computeStoreIssueText(st);
    std::lock_guard<std::mutex> lk(g_vs.statusMu);
    g_vs.recoveryUiState.status = st;
    g_vs.recoveryUiState.issueText = std::move(issue);
    g_vs.recoveryUiState.importMessage = importMsg;
}

void syncStoreRecoverySnapshot(bool failed = false, const std::string& failReason = {}) {
    const StoreStatus st = storeStatus();
    const std::string importMsg = storeImportMessage();
    std::string issue = computeStoreIssueText(st);
    std::lock_guard<std::mutex> lk(g_vs.statusMu);
    g_vs.recoveryUiState.status = st;
    g_vs.recoveryUiState.issueText = std::move(issue);
    g_vs.recoveryUiState.importMessage = importMsg;
    g_vs.recoveryUiState.pending = false;
    g_vs.recoveryUiState.failed = failed;
    g_vs.recoveryUiState.failReason = failReason;
}

void clearPendingRemovalInternal(const char* reason) {
    if (g_vs.pendingRemoval) {
        logf("STORE 停止内存取回补交 id=%u（%s）", g_vs.pendingRemoval.id, reason);
        g_vs.pendingRemoval.clear();
        g_vs.removalRetryAtMs = 0;
        refreshStoreRecoverySnapshot();
        return;
    }
    g_vs.removalRetryAtMs = 0;
}

bool storeModeUnchangedInternal(void* engine) {
    if (!g_vs.storeInitialized.load(std::memory_order_acquire)) return false;
    if (g_vs.activeCloudMode == GameCloudState::Unknown) return false;
    const GameCloudState cur = game::ports::queryCloudStorage(engine);
    if (cur == GameCloudState::Unknown) {
        g_vs.cloudModePaused = true;
        setExplicitIssueText("无法读取游戏云存档设置，已暂停装备操作 [E203]");
        return false;
    }
    if (cur == g_vs.activeCloudMode) {
        if (g_vs.cloudModePaused) {
            g_vs.cloudModePaused = false;
            logf("STORE 游戏内云存档开关已恢复原值，解除暂停");
            refreshStoreRecoverySnapshot();
        }
        return true;
    }
    if (!g_vs.cloudModePaused) {
        g_vs.cloudModePaused = true;
        logf("STORE 游戏内云存档开关已变更（%s → %s），%s",
             g_vs.activeCloudMode == GameCloudState::Enabled ? "开" : "关",
             cur == GameCloudState::Enabled ? "开" : "关",
             runtime::worldAlive() ? "退回主菜单后将自动切换装备库" : "准备在主菜单自动切换装备库");
        refreshStoreRecoverySnapshot();
    }
    return false;
}

// 唯一整库发布通道：开库、热切库、恢复结果全部经此更新库存、数据指纹与界面状态
void publishVaultSnapshot(std::vector<ItemRecord> items, const std::string& activeMod,
                          bool logStampStatus, bool uiFailed = false, const std::string& uiFailReason = {},
                          std::string* descStampOut = nullptr) {
    clearPendingRemovalInternal("装备库快照已更新");
    g_vs.checkpointNextRetryMs = 0;
    std::string descStamp;
    lib::replaceAll(std::move(items), descStamp);
    if (descStampOut) *descStampOut = descStamp;

    if (platform::gameRoot().empty()) {
        if (logStampStatus) logf("WARN 取不到游戏根目录，跳过数据指纹");
        g_vs.dataStampSaved = descStamp;
        g_vs.dataChanged.store(false, std::memory_order_release);
    } else {
        const std::string cur =
            g_vs.dataStampCurrent.empty() ? world_resources::computeCurrentDataStamp() : g_vs.dataStampCurrent;
        if (!cur.empty()) g_vs.dataStampCurrent = cur;
        g_vs.dataStampSaved = descStamp;
        const bool hasCurMod = lib::count() > 0 && lib::hasItemsInMod(activeMod);
        if (!hasCurMod) {
            g_vs.dataChanged.store(false, std::memory_order_release);
        } else if (descStamp.empty()) {
            g_vs.dataChanged.store(true, std::memory_order_release);
            if (logStampStatus) logf("数据指纹：描述缓存缺失，面板会提示「刷新缓存」");
        } else {
            const bool changed = (!g_vs.dataStampCurrent.empty() && descStamp != g_vs.dataStampCurrent);
            g_vs.dataChanged.store(changed, std::memory_order_release);
            if (logStampStatus) {
                if (changed) {
                    logf("数据指纹与描述缓存不一致：游戏数据更新过，面板会提示「刷新缓存」");
                    platform::logStampDiff(descStamp, g_vs.dataStampCurrent);
                } else {
                    logf("数据指纹：与描述缓存一致（%zu 项）",
                         static_cast<size_t>(std::count(g_vs.dataStampCurrent.begin(), g_vs.dataStampCurrent.end(), '\n')));
                }
            }
        }
    }

    syncStoreRecoverySnapshot(uiFailed, uiFailReason);
}

}  // namespace vault_detail

namespace vault {

uint64_t itemContentSignature(const ItemRecord& r) {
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

void markOpenEnvFailed(const std::string& reason) {
    vault_detail::g_vs.activeCloudMode = GameCloudState::Unknown;
    vault_detail::g_vs.cloudModePaused = false;
    vault_detail::g_vs.readonlyToastShown = false;
    vault_detail::setExplicitIssueText(reason);
}

void openVault(const std::string& root, GameCloudState cloudState, const std::string& activeMod) {
    using namespace vault_detail;
    g_vs.storeDir = root;
    g_vs.activeCloudMode = cloudState;
    g_vs.cloudModePaused = false;
    g_vs.readonlyToastShown = false;
    g_vs.checkpointNextRetryMs = 0;

    const auto tOpen = PerfClock::now();
    std::vector<ItemRecord> loadedItems;
    storeOpenAndLoad(root, cloudState, loadedItems);
    logPerfMem("initStore.storeOpenAndLoad", perfMs(PerfClock::now() - tOpen));

    const auto tPublish = PerfClock::now();
    const size_t loadedCount = loadedItems.size();
    std::string descStamp;
    if (!platform::gameRoot().empty()) {
        g_vs.dataStampCurrent = world_resources::computeCurrentDataStamp();
    }
    publishVaultSnapshot(std::move(loadedItems), activeMod, /*logStampStatus=*/true, false, {}, &descStamp);
    {
        char extra[128] = {};
        std::snprintf(extra, sizeof(extra), "loaded=%zu writable=%d", loadedCount, storeWritable() ? 1 : 0);
        logPerfMem("initStore.publishSnapshot", perfMs(PerfClock::now() - tPublish), extra);
    }

    size_t nNormal = 0, nHard = 0;
    lib::countByMode(nNormal, nHard);
    logf("库存模式：普通 %zu 件 / 专家 %zu 件", nNormal, nHard);
    logf("store: %s，已载入 %zu 件（本体 %s / 描述 %s）", g_vs.storeDir.c_str(),
         loadedCount, storePath().c_str(), descStamp.empty() ? "缺失" : "就绪");
    g_vs.storeInitialized.store(true, std::memory_order_release);
}

bool hasBlockingIssue() {
    return !storeRecoveryUiState().issueText.empty();
}

bool canDeposit(void* engine, bool isRefreshBusy) {
    return !isRefreshBusy && !game::ports::abiReadOnlyLock() && !vault_detail::g_vs.pendingRemoval &&
           vault_detail::storeModeUnchangedInternal(engine) && storeWritable();
}

bool depositItem(void* engine, bool isRefreshBusy, ItemRecord& r,
                 const char* source, const std::string& activeMod) {
    using namespace vault_detail;
    (void)activeMod;
    if (!canDeposit(engine, isRefreshBusy) || lib::isFull()) return false;

    const auto started = PerfClock::now();
    if (g_vs.dataStampCurrent.empty() && !platform::gameRoot().empty())
        g_vs.dataStampCurrent = world_resources::computeCurrentDataStamp();
    const std::string& stamp = g_vs.dataStampCurrent;
    const auto stamped = PerfClock::now();
    const bool wasEmpty = (lib::count() == 0);
    logf("PERF CAPTURE 开始写入 来源=%s itemId=%u 指纹=%.3fms", source, r.itemId, perfMs(stamped - started));

    const auto writing = PerfClock::now();
    const bool ok = lib::add(r, stamp);
    if (ok && wasEmpty && !stamp.empty() && lib::descIndexFailedCount() == 0) {
        g_vs.dataStampSaved = stamp;
        g_vs.dataChanged.store(false, std::memory_order_release);
    }
    logf("PERF CAPTURE 写入结束 来源=%s itemId=%u id=%u 成功=%d 库存写入=%.3fms",
         source, r.itemId, r.id, ok ? 1 : 0, perfMs(PerfClock::now() - writing));
    return ok;
}

WithdrawCheck checkWithdraw(void* engine, uint32_t id, uint64_t* vaultIdOut) {
    using namespace vault_detail;
    if (!storeModeUnchangedInternal(engine) || !storeWritable() || game::ports::abiReadOnlyLock() ||
        g_vs.pendingRemoval) {
        return WithdrawCheck::Pause;
    }
    if (vaultIdOut) *vaultIdOut = storeVaultId();
    if (!storeCanRemove(id)) {
        return storeWritable() ? WithdrawCheck::StaleItem : WithdrawCheck::Pause;
    }
    return WithdrawCheck::Ready;
}

bool commitWithdraw(uint32_t id, uint64_t vaultId, uint64_t contentSig) {
    using namespace vault_detail;
    lib::markReturned(id);
    if (lib::remove(id)) return true;

    g_vs.pendingRemoval.id = id;
    g_vs.pendingRemoval.vaultId = vaultId;
    g_vs.pendingRemoval.mode = g_vs.activeCloudMode;
    g_vs.pendingRemoval.contentSig = contentSig;
    g_vs.removalRetryAtMs = GetTickCount64() + 5000;
    refreshStoreRecoverySnapshot();
    logf("STORE 装备已放入共享仓库，正在内存等待补交移除 id=%u [E505]", id);
    return false;
}

bool retryPendingRemoval(void* engine, bool isRefreshBusy) {
    using namespace vault_detail;
    if (!g_vs.pendingRemoval) return false;
    if (!engine || !storeModeUnchangedInternal(engine)) return true;

    if (g_vs.pendingRemoval.mode != g_vs.activeCloudMode || g_vs.pendingRemoval.vaultId != storeVaultId()) {
        clearPendingRemovalInternal("当前库身份或模式已变更，禁止跨库误删");
        return false;
    }
    ItemRecord curItem;
    if (!lib::read(g_vs.pendingRemoval.id, curItem) ||
        itemContentSignature(curItem) != g_vs.pendingRemoval.contentSig) {
        clearPendingRemovalInternal("目标装备已不存在或内容已变化");
        return false;
    }
    if (!storeWritable() || game::ports::abiReadOnlyLock() || isRefreshBusy) return true;

    const uint64_t now = GetTickCount64();
    if (now < g_vs.removalRetryAtMs) return true;
    g_vs.removalRetryAtMs = now + 5000;
    const uint32_t pendingId = g_vs.pendingRemoval.id;
    if (lib::remove(pendingId)) {
        logf("STORE 已补交取回 id=%u", pendingId);
        g_vs.pendingRemoval.clear();
        g_vs.removalRetryAtMs = 0;
        refreshStoreRecoverySnapshot();
        return false;
    }
    return true;
}

bool hasPendingRemoval() { return static_cast<bool>(vault_detail::g_vs.pendingRemoval); }

bool canProcessInserts(void* engine, bool isRefreshBusy) {
    return engine != nullptr && !isRefreshBusy && !game::ports::abiReadOnlyLock() &&
           !vault_detail::g_vs.pendingRemoval && vault_detail::storeModeUnchangedInternal(engine) &&
           storeWritable();
}

DeleteResult deleteItem(void* engine, uint32_t id, uint64_t expectedGen, uint64_t expectedSig, int playerMode) {
    using namespace vault_detail;
    ItemRecord item;
    const bool preOk = expectedGen == lib::generation() && playerMode >= 0 &&
                       storeModeUnchangedInternal(engine) && storeWritable() && !g_vs.pendingRemoval &&
                       !game::ports::abiReadOnlyLock() && lib::read(id, item) &&
                       itemContentSignature(item) == expectedSig &&
                       item.hardcore == (playerMode == 1) &&
                       item.returnState == ReturnState::Available;
    if (!preOk) {
        logf("删除装备跳过 id=%u：前置条件未满足（genOk=%d mode=%d writable=%d）[E512]",
             id, expectedGen == lib::generation() ? 1 : 0, playerMode, storeWritable() ? 1 : 0);
        return DeleteResult::PreconditionFailed;
    }
    if (!lib::remove(id)) {
        logf("删除装备失败 id=%u：lib::remove 写入失败 [E507]", id);
        return DeleteResult::WriteFailed;
    }
    logf("已永久删除装备 id=%u name=%s", id, item.name.c_str());
    return DeleteResult::Ok;
}

bool isDeletePendingFor(uint32_t id) {
    return id != 0 && vault_detail::g_vs.deleteRequest.load(std::memory_order_acquire) == id;
}

void processDelete(bool isRefreshBusy) {
    using namespace vault_detail;
    const uint32_t id = g_vs.deleteRequest.load(std::memory_order_acquire);
    if (!id || isRefreshBusy) return;

    void* const engine = runtime::gameEngine();
    const int mode = game::ports::currentMode(engine);
    const auto res = deleteItem(engine, id, g_vs.deleteGeneration, g_vs.deleteSignature, mode);
    const bool deleted = (res == DeleteResult::Ok);
    if (res == DeleteResult::PreconditionFailed) {
        g_vs.deleteFailMsg.store("装备状态或当前模式已变更，本次删除已取消 [E512]", std::memory_order_release);
    } else if (res == DeleteResult::WriteFailed) {
        g_vs.deleteFailMsg.store("删除装备写入存档失败，请检查文件占用或 Steam 同步状态后重试 [E507]",
                                 std::memory_order_release);
    } else {
        g_vs.deleteFailMsg.store(nullptr, std::memory_order_release);
    }
    g_vs.deleteFailed.store(!deleted, std::memory_order_release);
    g_vs.deleteRequest.store(0, std::memory_order_release);
}

void pollDataStamp(bool isRefreshBusy) {
    using namespace vault_detail;
    if (!storeInitialized() || platform::gameRoot().empty() || isRefreshBusy) return;
    const unsigned long long now = GetTickCount64();
    if (now < g_vs.stampNextMs) return;
    g_vs.stampNextMs = now + 2000;
    std::string mod;
    if (!world_resources::refreshActiveMod(&mod)) return;
    const std::string cur = "mod|" + mod + "\n" + platform::buildDataStamp();
    g_vs.dataStampCurrent = cur;
    if (lib::count() == 0 || !lib::hasItemsInMod(mod)) {
        g_vs.dataChanged.store(false, std::memory_order_release);
        return;
    }
    const bool changed = (cur != g_vs.dataStampSaved);
    if (changed != g_vs.dataChanged.load(std::memory_order_acquire)) {
        g_vs.dataChanged.store(changed, std::memory_order_release);
        logf("数据指纹%s", changed ? "变化 → 面板提示刷新缓存" : "恢复（与库一致）");
        if (changed) platform::logStampDiff(g_vs.dataStampSaved, cur);
    }
}

void processCloudModeSync(bool isRefreshBusy, bool repairRunning) {
    using namespace vault_detail;
    void* const engine = runtime::gameEngine();
    if (!storeInitialized() || !engine) return;
    if (g_vs.activeCloudMode == GameCloudState::Unknown) return;

    if (runtime::worldAlive() && !g_vs.readonlyToastShown) {
        if (!storeRecoveryUiState().issueText.empty() && !game::ports::abiReadOnlyLock()) {
            g_vs.readonlyToastShown = true;
            overlay::showWarnToast("装备盒子当前处于只读保护 [W107]",
                                   "暂不能存入或取出装备，请按 F8 打开盒子查看原因与处理方式", 6000);
        }
    }

    const GameCloudState cur = game::ports::queryCloudStorage(engine);
    if (cur == GameCloudState::Unknown) return;
    if (cur == g_vs.activeCloudMode) {
        if (g_vs.cloudModePaused) {
            g_vs.cloudModePaused = false;
            logf("STORE 游戏内云存档开关已恢复原值，装备库恢复可写");
            refreshStoreRecoverySnapshot();
        }
        return;
    }

    if (runtime::worldAlive()) {
        if (!g_vs.cloudModePaused) {
            g_vs.cloudModePaused = true;
            logf("STORE 世界内检测到云存档开关变更，暂停新写入；返回主菜单后自动切换装备库");
            refreshStoreRecoverySnapshot();
        }
        return;
    }

    bool busyAction = false;
    {
        std::lock_guard<std::mutex> lk(g_vs.statusMu);
        busyAction = g_vs.recoveryUiState.pending || g_vs.recoveryActionRequested;
    }
    if (isRefreshBusy || repairRunning || g_vs.deleteRequest.load(std::memory_order_acquire) != 0 || busyAction) {
        return;
    }

    logf("STORE 主菜单检测到游戏云存档开关切换（%s → %s），开始自动热切换装备库",
         g_vs.activeCloudMode == GameCloudState::Enabled ? "开" : "关",
         cur == GameCloudState::Enabled ? "开" : "关");
    lib::cancelAllQueued();
    clearPendingRemovalInternal("切换装备库");
    if (storeWritable() && storeNeedsCheckpoint()) {
        storeCheckpointIfNeeded();
    }
    const std::string rootDir = g_vs.storeDir;
    storeShutdown();
    g_vs.storeInitialized.store(false, std::memory_order_release);
    openVault(rootDir, cur, world_resources::activeMod());

    const std::string modeText = storeModeLabel();
    char notice[160] = {};
    std::snprintf(notice, sizeof(notice), "已随游戏设置自动切换至 %s（共 %zu 件）",
                  modeText.c_str(), lib::count());
    {
        std::lock_guard<std::mutex> lk(g_vs.noticeMu);
        g_vs.switchNotice = notice;
    }
    overlay::showInfoToast("装备库已随游戏切换", notice, 4500);
}

void processStoreRecovery(bool isRefreshBusy, bool repairRunning) {
    using namespace vault_detail;
    if (!storeInitialized() || isRefreshBusy) return;

    bool dismissNotice = false;
    bool runAction = false;
    StoreRecoveryAction action = StoreRecoveryAction::None;
    {
        std::lock_guard<std::mutex> lk(g_vs.statusMu);
        dismissNotice = g_vs.dismissNoticeRequested;
        g_vs.dismissNoticeRequested = false;
        if (!repairRunning && g_vs.recoveryActionRequested) {
            runAction = true;
            g_vs.recoveryActionRequested = false;
            action = g_vs.requestedRecoveryAction;
        }
    }

    if (dismissNotice) {
        storeDismissNotice();
        refreshStoreRecoverySnapshot();
    }

    if (!runAction) return;

    if (game::ports::abiReadOnlyLock()) {
        syncStoreRecoverySnapshot(true, "当前游戏版本不兼容，已锁定只读以保护装备，请先更新盒子 [E132]");
        return;
    }
    if (!storeModeUnchangedInternal(runtime::gameEngine())) {
        syncStoreRecoverySnapshot(true, "游戏云存档设置已变更，请先返回主菜单完成切换后再操作 [W106]");
        return;
    }

    std::vector<ItemRecord> newItems;
    std::string err;
    const StoreRecoveryResult res = storeRunRecovery(action, newItems, &err);
    if (res == StoreRecoveryResult::Failed) {
        syncStoreRecoverySnapshot(true, err.empty() ? "存档恢复操作失败，请检查文件占用或同步状态后重试 [E219]" : err);
        return;
    }

    if (res == StoreRecoveryResult::LoadedReadOnly) {
        publishVaultSnapshot(std::move(newItems), world_resources::activeMod(), /*logStampStatus=*/false, !err.empty(), err);
        return;
    }

    publishVaultSnapshot(std::move(newItems), world_resources::activeMod(), /*logStampStatus=*/false, false, {});
    {
        std::lock_guard<std::mutex> lk(g_vs.noticeMu);
        if (res == StoreRecoveryResult::CancelledReloadedWritable) {
            g_vs.switchNotice = dataChanged()
                                    ? "检测到存档文件已更新，已取消覆盖并重新加载。如需查看完整属性可点击「刷新缓存」。"
                                    : "检测到存档文件已更新，已取消覆盖并重新加载装备库。";
        } else {
            g_vs.switchNotice = dataChanged()
                                    ? "装备库已恢复正常。如需查看完整属性可点击「刷新缓存」。"
                                    : "装备库已恢复正常使用。";
        }
    }
}

void processStoreCheckpoint(bool isRefreshBusy) {
    using namespace vault_detail;
    if (!storeInitialized() || runtime::stashOpen() || isRefreshBusy) return;
    if (!storeModeUnchangedInternal(runtime::gameEngine()) || !storeNeedsCheckpoint()) return;
    const uint64_t now = GetTickCount64();
    if (now < g_vs.checkpointNextRetryMs) return;
    const bool wasBlocked = !storeWritable() || !storeRecoveryUiState().issueText.empty();
    if (!storeCheckpointIfNeeded()) {
        g_vs.checkpointNextRetryMs = now + 5000;
    } else if (wasBlocked) {
        refreshStoreRecoverySnapshot();
    }
}

void setDataStampsAfterDescRebuild(const std::string& currentStamp, const std::string& savedStamp,
                                   bool hasCurrentModItems, bool markChangedWhenSavedEmpty) {
    using namespace vault_detail;
    if (!currentStamp.empty()) g_vs.dataStampCurrent = currentStamp;
    g_vs.dataStampSaved = savedStamp;
    if (savedStamp.empty()) {
        g_vs.dataChanged.store(markChangedWhenSavedEmpty, std::memory_order_release);
    } else {
        const bool changed =
            hasCurrentModItems && !g_vs.dataStampCurrent.empty() && g_vs.dataStampSaved != g_vs.dataStampCurrent;
        g_vs.dataChanged.store(changed, std::memory_order_release);
    }
}

std::string activeStorePath() { return storePath(); }

bool dataChanged() { return vault_detail::g_vs.dataChanged.load(std::memory_order_acquire); }

StoreRecoveryUiState storeRecoveryUiState() {
    StoreRecoveryUiState out;
    {
        std::lock_guard<std::mutex> lk(vault_detail::g_vs.statusMu);
        out = vault_detail::g_vs.recoveryUiState;
    }
    if (game::ports::abiReadOnlyLock()) {
        const char* code = game::ports::abiLockCode();
        char buf[256] = {};
        std::snprintf(buf, sizeof(buf),
                      "游戏版本不兼容，盒子已切换为只读保护（仍可查看和搜索，请更新盒子）[%s]",
                      code ? code : "E132");
        out.issueText = buf;
    }
    return out;
}

void requestStoreRecovery(StoreRecoveryAction action) {
    if (action == StoreRecoveryAction::None) return;
    std::lock_guard<std::mutex> lk(vault_detail::g_vs.statusMu);
    if (vault_detail::g_vs.recoveryUiState.pending) return;
    vault_detail::g_vs.recoveryUiState.pending = true;
    vault_detail::g_vs.recoveryUiState.failed = false;
    vault_detail::g_vs.recoveryUiState.failReason.clear();
    vault_detail::g_vs.recoveryActionRequested = true;
    vault_detail::g_vs.requestedRecoveryAction = action;
}

void dismissStoreNotice() {
    std::lock_guard<std::mutex> lk(vault_detail::g_vs.statusMu);
    vault_detail::g_vs.dismissNoticeRequested = true;
    vault_detail::g_vs.recoveryUiState.status.notice.clear();
}

std::string storeModeLabel() {
    if (!storeInitialized()) return "初始化中";
    const StoreRecoveryUiState ui = storeRecoveryUiState();
    const std::string base = ui.status.modeLabel.empty() ? "未知模式" : ui.status.modeLabel;
    return ui.status.writable ? base : (base + "（只读）");
}

std::string storeSwitchNotice() {
    std::lock_guard<std::mutex> lk(vault_detail::g_vs.noticeMu);
    return vault_detail::g_vs.switchNotice;
}

void dismissStoreSwitchNotice() {
    std::lock_guard<std::mutex> lk(vault_detail::g_vs.noticeMu);
    vault_detail::g_vs.switchNotice.clear();
}

DeleteStatus deleteStatus() {
    if (vault_detail::g_vs.deleteRequest.load(std::memory_order_acquire)) return DeleteStatus::Pending;
    return vault_detail::g_vs.deleteFailed.load(std::memory_order_acquire) ? DeleteStatus::Failed : DeleteStatus::Ready;
}

const char* deleteFailMessage() {
    if (deleteStatus() != DeleteStatus::Failed) return nullptr;
    const char* msg = vault_detail::g_vs.deleteFailMsg.load(std::memory_order_acquire);
    return msg ? msg : "删除装备失败，请重试或重启游戏 [E507]";
}

void requestDelete(uint32_t id) {
    if (!id || hasBlockingIssue()) return;
    ItemRecord item;
    if (vault_detail::g_vs.deleteRequest.load(std::memory_order_acquire) || !lib::read(id, item)) return;
    vault_detail::g_vs.deleteGeneration = lib::generation();
    vault_detail::g_vs.deleteSignature = itemContentSignature(item);
    vault_detail::g_vs.deleteRequest.store(id, std::memory_order_release);
}

void clearDeleteFailed() {
    vault_detail::g_vs.deleteFailed.store(false, std::memory_order_release);
    vault_detail::g_vs.deleteFailMsg.store(nullptr, std::memory_order_release);
}

void resetForTest() {
    vault_detail::g_vs.reset();
}

}  // namespace vault

std::string storeDir() { return vault_detail::g_vs.storeDir; }

bool storeInitialized() { return vault_detail::g_vs.storeInitialized.load(std::memory_order_acquire); }

}  // namespace gdia
