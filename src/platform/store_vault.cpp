// 通用双槽存储引擎（2 GSV + 4 WAL）：100% 后端无关，本地磁盘与 Steam 云走完全一致的状态机与恢复路径。
// 规范见 docs/store-v3-design.md。
#include "platform/store_internal.h"
#include "core/query_port.h"
#include "platform/store_control.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <unordered_set>

#include "platform/log.h"

namespace gdia {

namespace store_detail {
namespace {

constexpr const char* kDualWalCorruptNotice =
    "检测到最近改动记录异常，已自动恢复到最近完整状态，可能丢失少量近期变动，可直接继续使用 [W114]";
constexpr const char* kForceContinueConfirmText =
    "将放弃其他设备尚未同步过来的近期改动（若另一台电脑刚执行过 IAGD 批量导入，这批导入也会丢失），"
    "并以本机当前完好存档继续使用。建议先退出等待同步完成；确认继续？";
constexpr const char* kResetEmptyConfirmText =
    "将立即清空并新建一个干净的空装备库以恢复使用（原损坏的主存档将被覆盖，操作不可撤销）。确认继续？";
constexpr const char* kSkipLegacyConfirmText =
    "将原样保留损坏的旧版 items.gsv 文件不做修改，并新建一个全新的空装备库继续使用。确认继续？";

std::string combineNotices(const char* primary, const char* secondary) {
    const bool a = primary && primary[0];
    const bool b = secondary && secondary[0];
    if (a && b) return std::string(primary) + "；" + secondary;
    if (a) return primary;
    if (b) return secondary;
    return {};
}

bool walMatchesAnchor(const WalPrefixResult& w, const Gsv2Anchor& a) {
    return w.kind == WalKind::Valid &&
           w.header.baseVaultId == a.vaultId &&
           w.header.baseGeneration == a.generation &&
           w.header.baseSnapshotId == a.snapshotId &&
           w.header.baseContentHash == a.contentHash &&
           w.header.baseItemCount == a.itemCount;
}

bool decodeAllFromTable(const CompactPayloadTable& table, std::vector<ItemRecord>& out) {
    out.clear();
    out.reserve(table.size());
    for (const auto& s : table.slots) {
        ItemRecord item;
        if (!decodeCompactPayload(table.dataOf(s), s.length, s.id, item)) return false;
        out.push_back(std::move(item));
    }
    return true;
}

void applyWalRecordsToMemory(const std::vector<ParsedWalRecord>& records,
                             const CompactPayloadTable& baseTable,
                             std::unordered_map<uint32_t, std::vector<uint8_t>>& walItems,
                             std::unordered_set<uint32_t>& walRemoved,
                             uint32_t& nextIdInOut) {
    walItems.clear();
    walRemoved.clear();
    for (const auto& rec : records) {
        if (rec.op == kWalOpAdd) {
            walItems[rec.itemId] = rec.payload;
            walRemoved.erase(rec.itemId);
            if (rec.itemId < (std::numeric_limits<uint32_t>::max)() && rec.itemId + 1 > nextIdInOut)
                nextIdInOut = rec.itemId + 1;
        } else if (rec.op == kWalOpRemove) {
            walItems.erase(rec.itemId);
            if (baseTable.contains(rec.itemId)) walRemoved.insert(rec.itemId);
            if (rec.itemId < (std::numeric_limits<uint32_t>::max)() && rec.itemId + 1 > nextIdInOut)
                nextIdInOut = rec.itemId + 1;
        }
    }
}

void buildLiveItemsFromBaseAndWal(std::vector<ItemRecord> baseItems,
                                  const std::vector<ParsedWalRecord>& records,
                                  const std::unordered_map<uint32_t, std::vector<uint8_t>>& walItems,
                                  const std::unordered_set<uint32_t>& walRemoved,
                                  std::vector<ItemRecord>& out) {
    out.clear();
    if (walItems.empty() && walRemoved.empty()) {
        out = std::move(baseItems);
        std::sort(out.begin(), out.end(), [](const ItemRecord& a, const ItemRecord& b) { return a.id < b.id; });
        return;
    }

    out.reserve(baseItems.size() + walItems.size());
    for (auto& item : baseItems) {
        if (walRemoved.count(item.id) || walItems.count(item.id)) continue;
        out.push_back(std::move(item));
    }

    // 复用已解析的 WAL ItemRecord（同 ID 多次 ADD 保留最后一条）
    std::unordered_map<uint32_t, const ItemRecord*> latestAdded;
    latestAdded.reserve(walItems.size() * 2 + 1);
    for (const auto& rec : records) {
        if (rec.op == kWalOpAdd && walItems.count(rec.itemId)) {
            latestAdded[rec.itemId] = &rec.item;
        }
    }
    for (const auto& kv : walItems) {
        auto it = latestAdded.find(kv.first);
        if (it != latestAdded.end()) {
            out.push_back(*it->second);
        } else {
            ItemRecord decoded;
            if (decodeCompactPayload(kv.second.data(), kv.second.size(), kv.first, decoded)) {
                out.push_back(std::move(decoded));
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const ItemRecord& a, const ItemRecord& b) { return a.id < b.id; });
}

}  // namespace

// ---------------------------------------------------------------- VaultEngine 状态辅助

void VaultEngine::clearVaultMemory() {
    writable_ = false;
    loadedCleanly_ = false;
    hasDisplaySnapshot_ = false;
    vaultCommitted_ = false;
    blockReason_.clear();
    notice_.clear();
    noticeDismissed_ = false;
    primaryAction_ = StoreRecoveryAction::None;
    secondaryAction_ = StoreRecoveryAction::None;
    primaryLabel_ = nullptr;
    secondaryLabel_ = nullptr;
    secondaryConfirmText_ = nullptr;
    importMessage_.clear();

    activeSet_ = 0;
    activeWalSlot_ = 1;
    vaultId_ = 0;
    generation_ = 0;
    snapshotId_ = 0;
    contentHash_ = 0;
    mainItemCount_ = 0;
    nextId_ = 1;
    mainBaseNextId_ = 1;
    mainPayloads_.clear();

    walBytes_.clear();
    walSeq_ = 0;
    walRecordCount_ = 0;
    walNeedsCheckpoint_ = false;
    walItems_.clear();
    walRemoved_.clear();

    hasE301ContinueState_ = false;
    e301TargetSet_ = 0;
    e301TargetGen_ = 0;
    e301VaultId_ = 0;
    e301NextId_ = 1;
    e301BasePayloads_.clear();
    destructiveGuard_ = {};
}

void VaultEngine::reset() {
    clearVaultMemory();
    backend_.reset();
    lastRoot_.clear();
    lastCloudState_ = GameCloudState::Unknown;
    customTestBackend_ = false;
    modeLabel_ = "未知模式";
    activePath_.clear();
}

void VaultEngine::attachFailedOpen(const std::string& root, GameCloudState cloudState,
                                   std::string modeLabel, std::string blockReason,
                                   StoreRecoveryAction primaryAction, const char* primaryLabel) {
    clearVaultMemory();
    backend_.reset();
    lastRoot_ = root;
    lastCloudState_ = cloudState;
    customTestBackend_ = false;
    modeLabel_ = std::move(modeLabel);
    activePath_.clear();
    setBlocked(std::move(blockReason), primaryAction, primaryLabel);
}

void VaultEngine::attachBackend(std::unique_ptr<IVaultBackend> backend, const std::string& root,
                                GameCloudState cloudState, bool customTestBackend) {
    clearVaultMemory();
    backend_ = std::move(backend);
    lastRoot_ = root;
    lastCloudState_ = cloudState;
    customTestBackend_ = customTestBackend;
    modeLabel_ = backend_ ? backend_->meta().displayName : "未知模式";
    updateActiveDisplayPath();
}

void VaultEngine::updateActiveDisplayPath() {
    if (backend_) activePath_ = backend_->describeKey(kGsvKeys[activeSet_]);
    else activePath_.clear();
}

void VaultEngine::setBlocked(std::string reason, StoreRecoveryAction primary, const char* primaryLabel,
                             StoreRecoveryAction secondary, const char* secondaryLabel,
                             const char* secondaryConfirmText) {
    writable_ = false;
    loadedCleanly_ = false;
    blockReason_ = std::move(reason);
    primaryAction_ = primary;
    primaryLabel_ = primaryLabel;
    secondaryAction_ = secondary;
    secondaryLabel_ = secondaryLabel;
    secondaryConfirmText_ = secondaryConfirmText;
}

void VaultEngine::setReadErrorBlocked() {
    const char* msg = backend_ && backend_->meta().readErrMsg && backend_->meta().readErrMsg[0]
                          ? backend_->meta().readErrMsg
                          : "读取装备存档失败，请检查文件占用后点击「重试加载」[E208]";
    setBlocked(msg, StoreRecoveryAction::RetryReload, "重试加载");
}

void VaultEngine::setUnsupportedVersionBlocked(uint32_t ver) {
    char buf[224] = {};
    snprintf(buf, sizeof(buf),
             "当前盒子版本过旧，无法读取新版存档（v%u），请退出游戏并更新 GDIB 至最新版本后再使用（原存档已保护）[E204]",
             ver);
    setBlocked(buf);
}

void VaultEngine::setStubSyncBlocked() {
    const char* msg = backend_ && backend_->meta().stubSyncHint && backend_->meta().stubSyncHint[0]
                          ? backend_->meta().stubSyncHint
                          : "检测到旧版存档已升级到新版格式，但新版主存档尚未同步到位，请等待同步完成后点击「重试加载」[E301]";
    setBlocked(msg, StoreRecoveryAction::RetryReload, "重试加载");
}

void VaultEngine::setLegacyMainMissingBlocked() {
    setBlocked("检测到旧版装备改动日志，但旧版主存档 items.gsv 尚未完整就位 [E301]："
               "请等待同步完成或检查文件后点击「重试加载」。",
               StoreRecoveryAction::RetryReload, "重试加载");
}

VaultEngine::ObservedKeyDigest VaultEngine::makeObservedDigest(ReadStatus status,
                                                               const std::vector<uint8_t>& bytes) {
    ObservedKeyDigest d;
    d.status = status;
    if (status == ReadStatus::Ok) {
        d.size = bytes.size();
        d.hash = computeStrongHash128(bytes);
    }
    return d;
}

void VaultEngine::captureDestructiveGuard(const ReadStatus gsvStatus[2], const std::vector<uint8_t> gsvRaw[2],
                                          const ReadStatus walStatus[2][2], const std::vector<uint8_t> walRaw[2][2],
                                          bool includeLegacyMain, ReadStatus legacyStatus,
                                          const std::vector<uint8_t>* legacyBytes) {
    destructiveGuard_ = {};
    destructiveGuard_.valid = true;
    destructiveGuard_.includeLegacyMain = includeLegacyMain;
    for (int s = 0; s < 2; ++s) {
        destructiveGuard_.gsv[s] = makeObservedDigest(gsvStatus[s], gsvRaw[s]);
        for (int k = 0; k < 2; ++k) {
            destructiveGuard_.wal[s][k] = makeObservedDigest(walStatus[s][k], walRaw[s][k]);
        }
    }
    if (includeLegacyMain) {
        static const std::vector<uint8_t> kEmpty;
        destructiveGuard_.legacyMain =
            makeObservedDigest(legacyStatus, legacyBytes ? *legacyBytes : kEmpty);
    }
}

bool VaultEngine::destructiveGuardMatchesBackend(bool& ioErrorOut) const {
    ioErrorOut = false;
    if (!backend_ || !destructiveGuard_.valid) return false;
    auto checkKey = [&](const char* key, const ObservedKeyDigest& expected) -> bool {
        std::vector<uint8_t> cur;
        const ReadStatus st = backend_->readKey(key, cur);
        if (st == ReadStatus::IoError) {
            ioErrorOut = true;
            return false;
        }
        return makeObservedDigest(st, cur) == expected;
    };
    for (int s = 0; s < 2; ++s) {
        if (!checkKey(kGsvKeys[s], destructiveGuard_.gsv[s])) return false;
        for (int k = 0; k < 2; ++k) {
            if (!checkKey(kWalKeys[s][k], destructiveGuard_.wal[s][k])) return false;
        }
    }
    if (destructiveGuard_.includeLegacyMain) {
        if (!checkKey(kLegacyGsvKey, destructiveGuard_.legacyMain)) return false;
    }
    return true;
}

StoreRecoveryResult VaultEngine::reloadAfterDestructiveStateChange(std::vector<ItemRecord>& out,
                                                                   std::string* errOut) {
    logf("STORE 破坏性恢复前复核发现底层存档文件已变化，已取消覆盖并重新加载");
    if (!customTestBackend_) descOnVaultOpened(false);
    loadAll(out, !customTestBackend_);
    if (writable_) return StoreRecoveryResult::CancelledReloadedWritable;
    if (hasDisplaySnapshot_) {
        if (errOut) {
            *errOut = "检测到存档文件已变化，已取消原覆盖操作并刷新当前状态，请确认后再操作 [W115]";
        }
        return StoreRecoveryResult::LoadedReadOnly;
    }
    if (errOut) {
        *errOut = "检测到存档文件已变化，已取消原覆盖操作并刷新状态 [W115]";
    }
    return StoreRecoveryResult::Failed;
}

void VaultEngine::setDualGsvBlocked() {
    setBlocked("装备库双主存档同时损坏，暂无法自动恢复 [E308]：请先排查同步或磁盘占用后点击「重试加载」；"
               "若确认无法找回，可点击「重置为空仓库并继续」重新开始使用。",
               StoreRecoveryAction::RetryReload, "重试加载",
               StoreRecoveryAction::ResetEmptyVault, "重置为空仓库并继续", kResetEmptyConfirmText);
}

void VaultEngine::setLegacyUpgradeFailedBlocked() {
    setBlocked("首次自动升级旧版存档失败：原旧版 items.gsv 损坏或格式过旧（原文件已保留未改写）[E701]；"
               "若不打算保留旧档，可点击下方按钮直接新建空仓库继续使用。",
               StoreRecoveryAction::None, nullptr,
               StoreRecoveryAction::ResetEmptyVault, "跳过旧档，新建空仓库继续使用", kSkipLegacyConfirmText);
}

StoreStatus VaultEngine::status() const {
    StoreStatus st;
    st.writable = writable_;
    st.modeLabel = modeLabel_;
    st.blockReason = blockReason_;
    st.notice = noticeDismissed_ ? std::string{} : notice_;
    st.primaryAction = primaryAction_;
    st.secondaryAction = secondaryAction_;
    st.primaryLabel = primaryLabel_;
    st.secondaryLabel = secondaryLabel_;
    st.secondaryConfirmText = secondaryConfirmText_;
    return st;
}

void VaultEngine::dismissNotice() {
    noticeDismissed_ = true;
}

bool VaultEngine::liveContains(uint32_t id) const {
    if (walItems_.count(id)) return true;
    if (walRemoved_.count(id)) return false;
    return mainPayloads_.contains(id);
}

size_t VaultEngine::liveCount() const {
    size_t n = mainPayloads_.size();
    if (n >= walRemoved_.size()) n -= walRemoved_.size();
    else n = 0;
    for (const auto& kv : walItems_) {
        if (!mainPayloads_.contains(kv.first) || walRemoved_.count(kv.first)) ++n;
    }
    return n;
}

bool VaultEngine::fitsNextSnapshot(size_t payloadSize) const {
    size_t bytes = 2 * kGsv2AnchorSize + mainPayloads_.arena.size() +
                   (mainPayloads_.size() + 1) * kFrameOverhead + payloadSize;
    if (bytes + walItems_.size() * (kMaxPayloadLen + kFrameOverhead) <= kMaxVaultFileBytes)
        return true;
    for (uint32_t id : walRemoved_) {
        if (const auto* old = mainPayloads_.find(id)) bytes -= kFrameOverhead + old->length;
    }
    for (const auto& [id, payload] : walItems_) {
        if (const auto* old = mainPayloads_.find(id)) bytes -= kFrameOverhead + old->length;
        bytes += kFrameOverhead + payload.size();
    }
    if (bytes <= kMaxVaultFileBytes) return true;
    logf("STORE 合并后主档将超过 100 MiB（%zu 字节），拒绝新增并保留原件", bytes);
    return false;
}

// ---------------------------------------------------------------- Step 5 统一 WAL 选取

VaultEngine::PickedWal VaultEngine::pickBestBoundWal(int setIdx, const Gsv2Anchor& anchor,
                                                     const ReadStatus walStatus[2][2],
                                                     const std::vector<uint8_t> walRaw[2][2],
                                                     const WalPrefixResult walParsed[2][2]) const {
    PickedWal picked;
    bool bound[2] = {false, false};
    bool abnormal[2] = {false, false};

    for (int slot = 0; slot < 2; ++slot) {
        if (walStatus[setIdx][slot] != ReadStatus::Ok) continue;
        const auto& w = walParsed[setIdx][slot];
        if (walMatchesAnchor(w, anchor)) {
            bound[slot] = true;
            if (!w.complete) abnormal[slot] = true;
        } else if (w.kind == WalKind::InvalidHeader) {
            abnormal[slot] = true;
        }
    }

    // 1) 首选完整且 maxSeq 更大的绑定槽
    int bestComplete = -1;
    for (int slot = 0; slot < 2; ++slot) {
        if (!bound[slot] || !walParsed[setIdx][slot].complete) continue;
        if (bestComplete == -1 || walParsed[setIdx][slot].maxSeq > walParsed[setIdx][bestComplete].maxSeq) {
            bestComplete = slot;
        }
    }
    if (bestComplete != -1) {
        picked.slot = bestComplete;
        picked.complete = true;
        picked.parsed = &walParsed[setIdx][bestComplete];
        picked.raw = &walRaw[setIdx][bestComplete];
        return picked;
    }

    // 2) 无完整绑定槽时，次选合法连续前缀更长（maxSeq > 0）的绑定槽
    int bestPrefix = -1;
    for (int slot = 0; slot < 2; ++slot) {
        if (!bound[slot] || walParsed[setIdx][slot].maxSeq == 0) continue;
        if (bestPrefix == -1 || walParsed[setIdx][slot].maxSeq > walParsed[setIdx][bestPrefix].maxSeq) {
            bestPrefix = slot;
        }
    }
    if (bestPrefix != -1) {
        picked.slot = bestPrefix;
        picked.complete = false;
        picked.dualCorrupt = true;
        picked.parsed = &walParsed[setIdx][bestPrefix];
        picked.raw = &walRaw[setIdx][bestPrefix];
        return picked;
    }

    // 3) 无可用记录：只有两槽同时异常（均为损坏头或绑定当前主档却正文损毁）才记为双 WAL 损坏 [W114]
    picked.dualCorrupt = (abnormal[0] && abnormal[1]);
    return picked;
}

// ---------------------------------------------------------------- 全新空库初始化与一次性旧档升级

void VaultEngine::initFreshEmptyVault() {
    vaultCommitted_ = false;
    activeSet_ = 0;
    activeWalSlot_ = 1;
    vaultId_ = generateRandom64();
    generation_ = 1;
    snapshotId_ = generateRandom64();
    contentHash_ = emptyContentHash();
    mainItemCount_ = 0;
    nextId_ = 1;
    mainBaseNextId_ = 1;
    mainPayloads_.clear();
    walItems_.clear();
    walRemoved_.clear();
    walSeq_ = 0;
    walRecordCount_ = 0;
    walNeedsCheckpoint_ = false;
    walBytes_ = makeEmptyWalV2Bytes(vaultId_, generation_, snapshotId_, contentHash_, 0, 1);
    writable_ = true;
    loadedCleanly_ = true;
    hasDisplaySnapshot_ = true;
    notice_ = combineNotices(nullptr, backend_ ? backend_->meta().syncNotice : nullptr);
    descMarkNeedsPrune();
    updateActiveDisplayPath();
    logf("STORE 初始化全新空装备库（%s，延迟首提交，vaultId=%llu）",
         modeLabel_.c_str(), static_cast<unsigned long long>(vaultId_));
}

VaultEngine::LegacyUpgradeOutcome VaultEngine::tryUpgradeLegacySingleGsv(std::vector<ItemRecord>& out) {
    std::vector<uint8_t> oldMain;
    const ReadStatus stMain = backend_->readKey(kLegacyGsvKey, oldMain);
    if (stMain == ReadStatus::Missing) {
        std::vector<uint8_t> oldWal;
        const ReadStatus stWal = backend_->readKey(kLegacyWalKey, oldWal);
        if (stWal == ReadStatus::Missing) return LegacyUpgradeOutcome::NoLegacy;
        if (stWal == ReadStatus::IoError) {
            logf("UPGRADE 旧主档缺失且读取旧版 items.wal 发生底层 I/O 错误");
            setReadErrorBlocked();
            return LegacyUpgradeOutcome::Blocked;
        }
        if (!oldWal.empty()) {
            if (const uint32_t unsupWal = detectUnsupportedWalVersion(oldWal)) {
                logf("UPGRADE 仅见高版本旧版 items.wal（v%u）[E204]", unsupWal);
                setUnsupportedVersionBlocked(unsupWal);
                return LegacyUpgradeOutcome::Blocked;
            }
            const WalPrefixResult pw = parseWalV2Prefix(oldWal, /*allowLegacyCheckpoint=*/true);
            if (pw.kind == WalKind::Valid && pw.header.baseGeneration >= 1 && pw.header.baseVaultId != 0) {
                logf("UPGRADE 检测到有效旧版 items.wal（baseGen=%llu），但旧主档 items.gsv 尚未到达，暂停新建等待重试 [E301]",
                     static_cast<unsigned long long>(pw.header.baseGeneration));
                setLegacyMainMissingBlocked();
                return LegacyUpgradeOutcome::Blocked;
            }
        }
        return LegacyUpgradeOutcome::NoLegacy;
    }
    if (stMain == ReadStatus::IoError) {
        logf("UPGRADE 读取旧版 items.gsv 发生底层 I/O 错误");
        setReadErrorBlocked();
        return LegacyUpgradeOutcome::Blocked;
    }

    // 先识别约定的 128 B v3 升级占位头 → 另一台电脑已完成升级，本机只等同步
    if (isUpgradeStubGsv2(oldMain)) {
        logf("UPGRADE 检测到旧键升级标记（v3/0x5550），新版 6 槽尚未同步到位 [E301]");
        setStubSyncBlocked();
        return LegacyUpgradeOutcome::Blocked;
    }
    // 其余任意高于 v2 的版本（含未来真实 v3+ 主档）→ [E204]
    if (const uint32_t unsup = detectUnsupportedMainVersion(oldMain)) {
        logf("UPGRADE 旧键检测到高版本存档（v%u）[E204]", unsup);
        setUnsupportedVersionBlocked(unsup);
        return LegacyUpgradeOutcome::Blocked;
    }

    Gsv2StrictResult parsedMain = parseGsv2Strict(oldMain);
    if (parsedMain.kind != Gsv2Kind::Valid) {
        logf("UPGRADE 旧版 items.gsv 损坏或为远古 v1 格式，已保留原文件不动并拦停 [E701]");
        setLegacyUpgradeFailedBlocked();
        const ReadStatus missingGsv[2] = {ReadStatus::Missing, ReadStatus::Missing};
        const ReadStatus missingWal[2][2] = {{ReadStatus::Missing, ReadStatus::Missing},
                                             {ReadStatus::Missing, ReadStatus::Missing}};
        const std::vector<uint8_t> emptyGsv[2];
        const std::vector<uint8_t> emptyWal[2][2];
        captureDestructiveGuard(missingGsv, emptyGsv, missingWal, emptyWal, true, ReadStatus::Ok, &oldMain);
        return LegacyUpgradeOutcome::Blocked;
    }

    // 尝试读取同模式旧日志 items.wal（快乐路径 0 丢件；遇 I/O 错则重试，损坏/不匹配则降级仅迁主档）
    std::vector<uint8_t> oldWal;
    const ReadStatus stWal = backend_->readKey(kLegacyWalKey, oldWal);
    if (stWal == ReadStatus::IoError) {
        logf("UPGRADE 读取旧版 items.wal 发生底层 I/O 错误，等待重试避免误丢旧日志");
        setReadErrorBlocked();
        return LegacyUpgradeOutcome::Blocked;
    }

    CompactPayloadTable mergedPayloads = std::move(parsedMain.payloads);
    uint32_t mergedNextId = (std::max)(parsedMain.anchor.nextId, parsedMain.maxItemId + 1);
    size_t replayedLegacyWal = 0;

    if (stWal == ReadStatus::Ok && !oldWal.empty()) {
        if (const uint32_t unsupWal = detectUnsupportedWalVersion(oldWal)) {
            logf("UPGRADE 旧版 items.wal 为高版本（v%u）[E204]", unsupWal);
            setUnsupportedVersionBlocked(unsupWal);
            return LegacyUpgradeOutcome::Blocked;
        }
        const WalPrefixResult pw = parseWalV2Prefix(oldWal, /*allowLegacyCheckpoint=*/true);
        if (pw.complete && walMatchesAnchor(pw, parsedMain.anchor)) {
            std::unordered_map<uint32_t, std::vector<uint8_t>> walAdded;
            std::unordered_set<uint32_t> walRemoved;
            applyWalRecordsToMemory(pw.records, mergedPayloads, walAdded, walRemoved, mergedNextId);
            mergedPayloads = mergeTableWithWal(mergedPayloads, walRemoved, walAdded);
            replayedLegacyWal = pw.businessRecords;
        } else {
            logf("WARN UPGRADE 旧版 items.wal 损坏、截断或与主档不匹配，已忽略旧日志仅升级主档");
        }
    }

    const uint64_t vaultId = parsedMain.anchor.vaultId;
    const uint64_t snap2 = generateRandom64();
    const uint64_t snap1 = generateRandom64();
    uint64_t mergedHash = 0;
    const std::vector<uint8_t> gsv1Bytes =
        buildGsv2SnapshotFromTable(mergedPayloads, mergedNextId, vaultId, 2, snap2, &mergedHash);
    if (gsv1Bytes.size() > kMaxVaultFileBytes) {
        logf("UPGRADE 升级后主档超 100 MiB（%zu 字节）", gsv1Bytes.size());
        setReadErrorBlocked();
        return LegacyUpgradeOutcome::Blocked;
    }

    {
        BackendBatchGuard batch(*backend_);
        // 第一步（唯一提交点）：先写 vault_1.gsv (gen=2)
        if (!backend_->writeKey(kGsvKeys[0], gsv1Bytes)) {
            logf("UPGRADE 写入主提交槽 vault_1.gsv 失败，已保持旧档原样");
            setReadErrorBlocked();
            return LegacyUpgradeOutcome::Blocked;
        }

        // 第二步（尽力补齐双主档冗余与 4 个空占位）
        const std::vector<uint8_t> gsv2Bytes =
            buildGsv2SnapshotFromTable(mergedPayloads, mergedNextId, vaultId, 1, snap1);
        const std::vector<uint8_t> phWal = makePlaceholderWalV2Bytes();
        bool all6Ok = true;
        if (!backend_->writeKey(kGsvKeys[1], gsv2Bytes)) {
            all6Ok = false;
            logf("WARN UPGRADE 写入冗余槽 vault_2.gsv 失败（vault_1.gsv 已提交，不影响正常使用）");
        }
        for (int s = 0; s < 2; ++s) {
            for (int k = 0; k < 2; ++k) {
                if (!backend_->writeKey(kWalKeys[s][k], phWal)) {
                    all6Ok = false;
                    logf("WARN UPGRADE 写入占位槽 %s 失败（不影响正常使用）", kWalKeys[s][k]);
                }
            }
        }

        // 第三步（仅当 6 槽全部写完后，尽力向旧 items.gsv 写 v3 升级占位头拦停旧版 GDIB）
        if (all6Ok) {
            const std::vector<uint8_t> stub = makeUpgradeStubGsv2Bytes();
            if (!backend_->writeKey(kLegacyGsvKey, stub)) {
                logf("WARN UPGRADE 写入旧键升级标记失败（新库已完好可用）");
            }
        }
    }

    // 切换内存态至新 6 槽（gen=2, activeSet=0）
    vaultCommitted_ = true;
    activeSet_ = 0;
    activeWalSlot_ = 1;
    vaultId_ = vaultId;
    generation_ = 2;
    snapshotId_ = snap2;
    contentHash_ = mergedHash;
    mainItemCount_ = static_cast<uint32_t>(mergedPayloads.size());
    nextId_ = mergedNextId;
    mainBaseNextId_ = mergedNextId;
    mainPayloads_ = std::move(mergedPayloads);
    walItems_.clear();
    walRemoved_.clear();
    walSeq_ = 0;
    walRecordCount_ = 0;
    walNeedsCheckpoint_ = false;
    walBytes_ = makeEmptyWalV2Bytes(vaultId_, generation_, snapshotId_, contentHash_, mainItemCount_, mainBaseNextId_);
    writable_ = true;
    loadedCleanly_ = true;
    hasDisplaySnapshot_ = true;
    notice_ = combineNotices(nullptr, backend_->meta().syncNotice);
    updateActiveDisplayPath();

    decodeAllFromTable(mainPayloads_, out);
    descMarkNeedsPrune();
    logf("UPGRADE 已无感完成旧版单槽存档升级（%s，共 %zu 件，含旧日志 %zu 条，vaultId=%llu）",
         modeLabel_.c_str(), out.size(), replayedLegacyWal, static_cast<unsigned long long>(vaultId_));
    return LegacyUpgradeOutcome::Upgraded;
}

// ---------------------------------------------------------------- 核心启动加载流程（Step 0 ~ Step 5）

int VaultEngine::loadAll(std::vector<ItemRecord>& out, bool checkImport) {
    out.clear();
    if (!backend_) {
        if (checkImport) checkIagdImport(out);
        return 0;
    }

    clearVaultMemory();
    modeLabel_ = backend_->meta().displayName;
    updateActiveDisplayPath();

    // ---- Step 0：读取全部 6 个键，任一 IoError 立即返回重试
    ReadStatus gsvStatus[2] = {ReadStatus::Missing, ReadStatus::Missing};
    ReadStatus walStatus[2][2] = {{ReadStatus::Missing, ReadStatus::Missing},
                                  {ReadStatus::Missing, ReadStatus::Missing}};
    std::vector<uint8_t> gsvRaw[2];
    std::vector<uint8_t> walRaw[2][2];

    for (int s = 0; s < 2; ++s) {
        gsvStatus[s] = backend_->readKey(kGsvKeys[s], gsvRaw[s]);
        if (gsvStatus[s] == ReadStatus::IoError) {
            logf("STORE Step0 读取主档 %s 失败（IoError）", kGsvKeys[s]);
            setReadErrorBlocked();
            if (checkImport) checkIagdImport(out);
            return 0;
        }
        for (int k = 0; k < 2; ++k) {
            walStatus[s][k] = backend_->readKey(kWalKeys[s][k], walRaw[s][k]);
            if (walStatus[s][k] == ReadStatus::IoError) {
                logf("STORE Step0 读取日志 %s 失败（IoError）", kWalKeys[s][k]);
                setReadErrorBlocked();
                if (checkImport) checkIagdImport(out);
                return 0;
            }
        }
    }

    // ---- Step 1：全量扫描高版本（任一槽位 > v2 立即 [E204]）
    uint32_t maxUnsupported = 0;
    for (int s = 0; s < 2; ++s) {
        if (gsvStatus[s] == ReadStatus::Ok) {
            maxUnsupported = (std::max)(maxUnsupported, detectUnsupportedMainVersion(gsvRaw[s]));
        }
        for (int k = 0; k < 2; ++k) {
            if (walStatus[s][k] == ReadStatus::Ok) {
                maxUnsupported = (std::max)(maxUnsupported, detectUnsupportedWalVersion(walRaw[s][k]));
            }
        }
    }
    if (maxUnsupported > 0) {
        logf("STORE Step1 检测到高版本存档（v%u）[E204]", maxUnsupported);
        setUnsupportedVersionBlocked(maxUnsupported);
        if (checkImport) checkIagdImport(out);
        return 0;
    }

    // ---- Step 2：6 键全部 Missing → 探测一次性旧档升级，无旧档则延迟建全新空库
    bool allMissing = true;
    for (int s = 0; s < 2; ++s) {
        if (gsvStatus[s] != ReadStatus::Missing) allMissing = false;
        for (int k = 0; k < 2; ++k) {
            if (walStatus[s][k] != ReadStatus::Missing) allMissing = false;
        }
    }
    if (allMissing) {
        const auto upg = tryUpgradeLegacySingleGsv(out);
        if (upg == LegacyUpgradeOutcome::NoLegacy) {
            initFreshEmptyVault();
        }
        if (checkImport) checkIagdImport(out);
        return static_cast<int>(out.size());
    }

    // ---- Step 3：严格解析 2 GSV + 连续前缀解析 4 WAL
    Gsv2StrictResult gsvParsed[2];
    WalPrefixResult walParsed[2][2];
    for (int s = 0; s < 2; ++s) {
        if (gsvStatus[s] == ReadStatus::Ok) gsvParsed[s] = parseGsv2Strict(gsvRaw[s]);
        for (int k = 0; k < 2; ++k) {
            if (walStatus[s][k] == ReadStatus::Ok) walParsed[s][k] = parseWalV2Prefix(walRaw[s][k], false);
        }
    }

    // ---- Step 3.5：无有效 GSV 时的兜底自愈与旧键协同检查
    int activeSet = -1;
    if (gsvParsed[0].kind == Gsv2Kind::Valid && gsvParsed[1].kind == Gsv2Kind::Valid) {
        activeSet = (gsvParsed[1].anchor.generation > gsvParsed[0].anchor.generation) ? 1 : 0;
    } else if (gsvParsed[0].kind == Gsv2Kind::Valid) {
        activeSet = 0;
    } else if (gsvParsed[1].kind == Gsv2Kind::Valid) {
        activeSet = 1;
    }

    if (activeSet == -1) {
        // 3.5a) 优先查找非占位空基线 WAL（baseGen >= 1 且 baseItemCount == 0 && baseContentHash == empty）
        int emptySet = -1;
        int emptySlot = -1;
        for (int s = 0; s < 2; ++s) {
            for (int k = 0; k < 2; ++k) {
                const auto& w = walParsed[s][k];
                if (w.kind != WalKind::Valid || w.header.baseGeneration == 0) continue;
                if (w.header.baseItemCount != 0 || w.header.baseContentHash != emptyContentHash()) continue;
                if (emptySet == -1) {
                    emptySet = s;
                    emptySlot = k;
                } else {
                    const auto& best = walParsed[emptySet][emptySlot];
                    if (w.header.baseGeneration > best.header.baseGeneration ||
                        (w.header.baseGeneration == best.header.baseGeneration &&
                         ((w.complete && !best.complete) ||
                          (w.complete == best.complete && w.maxSeq > best.maxSeq)))) {
                        emptySet = s;
                        emptySlot = k;
                    }
                }
            }
        }

        if (emptySet != -1) {
            const WalHeaderV2& wh = walParsed[emptySet][emptySlot].header;
            const uint32_t baseNext = (std::max)(1u, wh.baseNextId);
            CompactPayloadTable emptyTbl;
            const std::vector<uint8_t> rebuilt =
                buildGsv2SnapshotFromTable(emptyTbl, baseNext, wh.baseVaultId, wh.baseGeneration, wh.baseSnapshotId);
            if (!backend_->writeKey(kGsvKeys[emptySet], rebuilt)) {
                logf("STORE Step3.5 空基线主档 %s 写回失败", kGsvKeys[emptySet]);
                setReadErrorBlocked();
                if (checkImport) checkIagdImport(out);
                return 0;
            }
            gsvRaw[emptySet] = rebuilt;
            gsvStatus[emptySet] = ReadStatus::Ok;
            gsvParsed[emptySet] = parseGsv2Strict(gsvRaw[emptySet]);
            if (gsvParsed[emptySet].kind != Gsv2Kind::Valid) {
                setDualGsvBlocked();
                captureDestructiveGuard(gsvStatus, gsvRaw, walStatus, walRaw);
                if (checkImport) checkIagdImport(out);
                return 0;
            }
            activeSet = emptySet;
            logf("STORE Step3.5 凭空基线 WAL 无损重建 128B 空主档 %s（gen=%llu）",
                 kGsvKeys[emptySet], static_cast<unsigned long long>(wh.baseGeneration));
        } else {
            // 3.5b) 检查是否存在任意正式正代 WAL（baseGeneration >= 1）：若有则绝不回退重跑旧档升级
            bool anyPositiveWal = false;
            bool onlyMissingOrPlaceholder = true;
            for (int s = 0; s < 2; ++s) {
                if (gsvStatus[s] == ReadStatus::Ok && gsvParsed[s].kind != Gsv2Kind::Placeholder)
                    onlyMissingOrPlaceholder = false;
                for (int k = 0; k < 2; ++k) {
                    if (walParsed[s][k].kind == WalKind::Valid) anyPositiveWal = true;
                    if (walStatus[s][k] == ReadStatus::Ok && walParsed[s][k].kind != WalKind::Placeholder)
                        onlyMissingOrPlaceholder = false;
                }
            }

            if (anyPositiveWal) {
                logf("STORE Step3.5 双主档无效且存在正式正代 WAL，禁止重跑旧升级，锁入 [E308]");
                setDualGsvBlocked();
                captureDestructiveGuard(gsvStatus, gsvRaw, walStatus, walRaw);
                if (checkImport) checkIagdImport(out);
                return 0;
            }

            // 仅剩缺失/空占位（典型半同步：先到了 v3 标记与占位槽，主档尚未同步）
            if (onlyMissingOrPlaceholder) {
                std::vector<uint8_t> oldMain;
                const ReadStatus stOld = backend_->readKey(kLegacyGsvKey, oldMain);
                if (stOld == ReadStatus::IoError) {
                    setReadErrorBlocked();
                    if (checkImport) checkIagdImport(out);
                    return 0;
                }
                if (stOld == ReadStatus::Ok) {
                    if (isUpgradeStubGsv2(oldMain)) {
                        logf("STORE Step3.5 仅见占位槽且旧键已为升级标记，判为半同步 [E301]");
                        setStubSyncBlocked();
                        if (checkImport) checkIagdImport(out);
                        return 0;
                    }
                    if (const uint32_t unsup = detectUnsupportedMainVersion(oldMain)) {
                        setUnsupportedVersionBlocked(unsup);
                        if (checkImport) checkIagdImport(out);
                        return 0;
                    }
                }
                setDualGsvBlocked();
                captureDestructiveGuard(gsvStatus, gsvRaw, walStatus, walRaw);
                if (checkImport) checkIagdImport(out);
                return 0;
            }

            // 严格匹配“首次升级写 vault_1.gsv 中断”：仅 vault_1.gsv 存在且损坏，其余 5 键全部 Missing
            const bool onlyTornVault1 =
                (gsvStatus[0] == ReadStatus::Ok && gsvParsed[0].kind == Gsv2Kind::Invalid) &&
                gsvStatus[1] == ReadStatus::Missing &&
                walStatus[0][0] == ReadStatus::Missing && walStatus[0][1] == ReadStatus::Missing &&
                walStatus[1][0] == ReadStatus::Missing && walStatus[1][1] == ReadStatus::Missing;
            if (onlyTornVault1) {
                std::vector<uint8_t> oldMain;
                const ReadStatus stOld = backend_->readKey(kLegacyGsvKey, oldMain);
                if (stOld == ReadStatus::IoError) {
                    setReadErrorBlocked();
                    if (checkImport) checkIagdImport(out);
                    return 0;
                }
                if (stOld == ReadStatus::Ok) {
                    if (isUpgradeStubGsv2(oldMain)) {
                        setStubSyncBlocked();
                        if (checkImport) checkIagdImport(out);
                        return 0;
                    }
                    if (const uint32_t unsup = detectUnsupportedMainVersion(oldMain)) {
                        setUnsupportedVersionBlocked(unsup);
                        if (checkImport) checkIagdImport(out);
                        return 0;
                    }
                    if (parseGsv2Strict(oldMain).kind == Gsv2Kind::Valid) {
                        logf("STORE Step3.5 检测到首次升级写 vault_1.gsv 中断且旧档完好，自动续跑升级");
                        tryUpgradeLegacySingleGsv(out);
                        if (checkImport) checkIagdImport(out);
                        return static_cast<int>(out.size());
                    }
                }
            }

            logf("STORE Step3.5 双主档同时无效且无法自愈，锁入 [E308]");
            setDualGsvBlocked();
            captureDestructiveGuard(gsvStatus, gsvRaw, walStatus, walRaw);
            if (checkImport) checkIagdImport(out);
            return 0;
        }
    }

    // ---- Step 4：检查是否存在更新代 WAL（仅对槽相邻 gen+1 可安全单步重建，永不原地覆写唯一有效主档）
    {
        const Gsv2Anchor& actAnchor = gsvParsed[activeSet].anchor;
        const int targetSet = 1 - activeSet;
        uint64_t maxNewerGen = 0;
        bool anyNewerOnActiveSet = false;
        int bestTargetSlot = -1;

        for (int s = 0; s < 2; ++s) {
            for (int k = 0; k < 2; ++k) {
                const auto& w = walParsed[s][k];
                if (w.kind != WalKind::Valid) continue;
                if (w.header.baseVaultId != actAnchor.vaultId) continue;
                if (w.header.baseGeneration <= actAnchor.generation) continue;
                if (w.header.baseGeneration > maxNewerGen) maxNewerGen = w.header.baseGeneration;
                if (s == activeSet) {
                    anyNewerOnActiveSet = true;
                } else if (w.header.baseGeneration == actAnchor.generation + 1) {
                    if (bestTargetSlot == -1) {
                        bestTargetSlot = k;
                    } else {
                        const auto& curBest = walParsed[targetSet][bestTargetSlot];
                        if ((w.complete && !curBest.complete) ||
                            (w.complete == curBest.complete && w.maxSeq > curBest.maxSeq)) {
                            bestTargetSlot = k;
                        }
                    }
                }
            }
        }

        if (maxNewerGen > actAnchor.generation) {
            bool healed = false;
            const bool canTrySingleStep =
                !anyNewerOnActiveSet && maxNewerGen == actAnchor.generation + 1 && bestTargetSlot != -1;

            // 先用当前 activeSet 的主档 + 统一选取的最佳 WAL 算出当前基线表（自愈与 E301 情形 B 均复用）
            const PickedWal prevWal = pickBestBoundWal(activeSet, actAnchor, walStatus, walRaw, walParsed);
            CompactPayloadTable mergedPrev = gsvParsed[activeSet].payloads;
            uint32_t mergedPrevNextId = (std::max)(actAnchor.nextId, gsvParsed[activeSet].maxItemId + 1);
            if (prevWal.slot != -1 && prevWal.parsed) {
                std::unordered_map<uint32_t, std::vector<uint8_t>> prevAdd;
                std::unordered_set<uint32_t> prevRem;
                applyWalRecordsToMemory(prevWal.parsed->records, mergedPrev, prevAdd, prevRem, mergedPrevNextId);
                mergedPrev = mergeTableWithWal(mergedPrev, prevRem, prevAdd);
            }

            if (canTrySingleStep) {
                const WalHeaderV2& targetHdr = walParsed[targetSet][bestTargetSlot].header;
                const uint64_t mergedHash = computeContentHashTable(mergedPrev);
                uint32_t maxMergedId = mergedPrev.empty() ? 0u : mergedPrev.slots.back().id;
                const uint32_t targetNextId = targetHdr.baseNextId;
                if (mergedHash == targetHdr.baseContentHash &&
                    mergedPrev.size() == targetHdr.baseItemCount &&
                    targetNextId > maxMergedId) {
                    const std::vector<uint8_t> healedBytes =
                        buildGsv2SnapshotFromTable(mergedPrev, targetNextId, actAnchor.vaultId,
                                                   maxNewerGen, targetHdr.baseSnapshotId);
                    if (healedBytes.size() <= kMaxVaultFileBytes) {
                        if (!backend_->writeKey(kGsvKeys[targetSet], healedBytes)) {
                            // 写回 I/O 失败：展示旧基线只读 + 重试加载
                            logf("STORE Step4 写回重建主档 %s 失败（IoError）", kGsvKeys[targetSet]);
                            vaultId_ = actAnchor.vaultId;
                            generation_ = actAnchor.generation;
                            decodeAllFromTable(mergedPrev, out);
                            hasDisplaySnapshot_ = true;
                            setReadErrorBlocked();
                            if (checkImport) checkIagdImport(out);
                            return static_cast<int>(out.size());
                        }
                        gsvRaw[targetSet] = healedBytes;
                        gsvStatus[targetSet] = ReadStatus::Ok;
                        gsvParsed[targetSet] = parseGsv2Strict(gsvRaw[targetSet]);
                        if (gsvParsed[targetSet].kind == Gsv2Kind::Valid) {
                            activeSet = targetSet;
                            healed = true;
                            logf("STORE Step4 已用前代无损重建对槽主档 %s（gen=%llu，%zu 件）",
                                 kGsvKeys[targetSet], static_cast<unsigned long long>(maxNewerGen),
                                 gsvParsed[targetSet].items.size());
                        }
                    }
                }
            }

            if (!healed) {
                // 不可单步自愈的半同步 → [E301] 情形 B：展示当前旧存档只读，提供「重试加载」+「放弃未同步改动继续」
                logf("STORE Step4 检测到不可自愈更新代 WAL（activeGen=%llu maxWalGen=%llu sameSlot=%d），锁入 [E301]",
                     static_cast<unsigned long long>(actAnchor.generation),
                     static_cast<unsigned long long>(maxNewerGen), anyNewerOnActiveSet ? 1 : 0);
                activeSet_ = activeSet;
                vaultId_ = actAnchor.vaultId;
                generation_ = actAnchor.generation;
                snapshotId_ = actAnchor.snapshotId;
                contentHash_ = actAnchor.contentHash;
                mainItemCount_ = actAnchor.itemCount;
                nextId_ = mergedPrevNextId;
                mainBaseNextId_ = actAnchor.nextId;
                updateActiveDisplayPath();

                hasE301ContinueState_ = true;
                e301TargetSet_ = targetSet;
                e301TargetGen_ = maxNewerGen + 1;
                e301VaultId_ = actAnchor.vaultId;
                e301NextId_ = mergedPrevNextId;
                e301BasePayloads_ = std::move(mergedPrev);
                decodeAllFromTable(e301BasePayloads_, out);
                hasDisplaySnapshot_ = true;

                const char* hint = backend_->meta().halfSyncHint && backend_->meta().halfSyncHint[0]
                                       ? backend_->meta().halfSyncHint
                                       : "检测到存档未同步完整 [E301]：建议等待同步完成后点击「重试加载」。";
                setBlocked(hint, StoreRecoveryAction::RetryReload, "重试加载",
                           StoreRecoveryAction::ForceContinueOldBase, "放弃未同步改动，以当前旧存档继续",
                           kForceContinueConfirmText);
                captureDestructiveGuard(gsvStatus, gsvRaw, walStatus, walRaw);
                if (checkImport) checkIagdImport(out);
                return static_cast<int>(out.size());
            }
        }
    }

    // 释放已淘汰主档的完整展开数据与原始字节缓冲，降低大库加载峰值内存
    gsvParsed[1 - activeSet] = {};
    std::vector<uint8_t>().swap(gsvRaw[0]);
    std::vector<uint8_t>().swap(gsvRaw[1]);

    // ---- Step 5：按统一规则选出 activeSet 最佳 WAL 并重放（永不因 WAL 损坏锁只读）
    auto& actGsv = gsvParsed[activeSet];
    const Gsv2Anchor& actAnchor = actGsv.anchor;
    const PickedWal picked = pickBestBoundWal(activeSet, actAnchor, walStatus, walRaw, walParsed);

    vaultCommitted_ = true;
    activeSet_ = activeSet;
    vaultId_ = actAnchor.vaultId;
    generation_ = actAnchor.generation;
    snapshotId_ = actAnchor.snapshotId;
    contentHash_ = actAnchor.contentHash;
    mainItemCount_ = actAnchor.itemCount;
    mainBaseNextId_ = actAnchor.nextId;
    nextId_ = (std::max)(actAnchor.nextId, actGsv.maxItemId + 1);
    mainPayloads_ = std::move(actGsv.payloads);
    walItems_.clear();
    walRemoved_.clear();
    walNeedsCheckpoint_ = false;
    updateActiveDisplayPath();

    const char* walWarnNotice = nullptr;
    if (picked.slot != -1 && picked.parsed && picked.raw) {
        activeWalSlot_ = picked.slot;
        walSeq_ = picked.parsed->maxSeq;
        walRecordCount_ = picked.parsed->businessRecords;
        if (picked.complete) {
            walBytes_ = *picked.raw;
        } else {
            walBytes_.assign(picked.raw->begin(), picked.raw->begin() + picked.parsed->validPrefixBytes);
            walWarnNotice = kDualWalCorruptNotice;
            logf("WARN STORE Step5 双 WAL 均异常，已按槽 %s 连续合法前缀恢复（seq=%u，保持可写）[W114]",
                 kWalKeys[activeSet_][activeWalSlot_], walSeq_);
        }
        applyWalRecordsToMemory(picked.parsed->records, mainPayloads_, walItems_, walRemoved_, nextId_);
        buildLiveItemsFromBaseAndWal(std::move(actGsv.items), picked.parsed->records, walItems_, walRemoved_, out);
    } else {
        activeWalSlot_ = 1;
        walSeq_ = 0;
        walRecordCount_ = 0;
        walBytes_ = makeEmptyWalV2Bytes(vaultId_, generation_, snapshotId_, contentHash_, mainItemCount_, mainBaseNextId_);
        if (picked.dualCorrupt) {
            walWarnNotice = kDualWalCorruptNotice;
            logf("WARN STORE Step5 活跃代双 WAL 均不可读，已按主档恢复（0 条增量，保持可写）[W114]");
        }
        out = std::move(actGsv.items);
        std::sort(out.begin(), out.end(), [](const ItemRecord& a, const ItemRecord& b) { return a.id < b.id; });
    }

    writable_ = true;
    loadedCleanly_ = true;
    hasDisplaySnapshot_ = true;
    notice_ = combineNotices(walWarnNotice, backend_->meta().syncNotice);
    descMarkNeedsPrune();

    // 重放后检查软/硬阈值（切代失败绝不影响已可写的启动状态）
    if (walRecordCount_ >= kWalSoftThreshold) walNeedsCheckpoint_ = true;
    if (walRecordCount_ >= kWalHardThreshold) checkpoint(true);

    logf("STORE 加载完成（%s，set=%d gen=%llu 主档=%u WAL=%zu 实存=%zu nextId=%u）",
         modeLabel_.c_str(), activeSet_, static_cast<unsigned long long>(generation_),
         mainItemCount_, walRecordCount_, out.size(), nextId_);

    if (checkImport) checkIagdImport(out);
    return static_cast<int>(out.size());
}

// ---------------------------------------------------------------- 正常写入（延迟首提交 + 稳态 Ping-Pong）

uint32_t VaultEngine::append(ItemRecord& r) {
    if (!writable_ || !backend_) return 0;
    if (nextId_ == (std::numeric_limits<uint32_t>::max)()) return 0;
    if (liveCount() >= kMaxItems) return 0;

    if (vaultCommitted_ && walSeq_ == (std::numeric_limits<uint32_t>::max)()) {
        if (!checkpoint(true) || walSeq_ == (std::numeric_limits<uint32_t>::max)()) {
            logf("STORE WAL 序号已满且切代失败，拒绝回绕写入");
            return 0;
        }
    }

    const uint32_t assigned = nextId_;
    r.id = assigned;
    const auto started = PerfClock::now();
    std::vector<uint8_t> payload;
    if (!encodeCompactPayload(r, payload) || !fitsNextSnapshot(payload.size())) return 0;
    const auto encoded = PerfClock::now();

    // 路径 A：全新空库首次延迟提交——严格「先建空壳，最后写业务 WAL」，避免首件写入后占位失败导致复制装备
    if (!vaultCommitted_) {
        const std::vector<uint8_t> frame = encodeWalRecordV2(1, kWalOpAdd, assigned, payload);
        if (frame.empty()) return 0;
        std::vector<uint8_t> firstWal =
            makeEmptyWalV2Bytes(vaultId_, generation_, snapshotId_, contentHash_, 0, 1);
        if (firstWal.size() + frame.size() > kMaxVaultFileBytes) return 0;
        firstWal.insert(firstWal.end(), frame.begin(), frame.end());

        CompactPayloadTable emptyTbl;
        const std::vector<uint8_t> emptyGsv =
            buildGsv2SnapshotFromTable(emptyTbl, 1, vaultId_, generation_, snapshotId_);
        const std::vector<uint8_t> phGsv = makePlaceholderGsv2Bytes();
        const std::vector<uint8_t> phWal = makePlaceholderWalV2Bytes();

        {
            BackendBatchGuard batch(*backend_);
            if (!backend_->writeKey(kGsvKeys[0], emptyGsv) ||
                !backend_->writeKey(kWalKeys[0][1], phWal) ||
                !backend_->writeKey(kGsvKeys[1], phGsv) ||
                !backend_->writeKey(kWalKeys[1][0], phWal) ||
                !backend_->writeKey(kWalKeys[1][1], phWal)) {
                logf("STORE 首次建库写入空壳失败，本次未记录首件装备（不锁只读）");
                return 0;
            }
            if (!backend_->writeKey(kWalKeys[0][0], firstWal)) {
                logf("STORE 首次建库写入首件日志 vault_1a.wal 失败（不锁只读）");
                return 0;
            }
        }

        vaultCommitted_ = true;
        activeSet_ = 0;
        activeWalSlot_ = 0;
        walBytes_ = std::move(firstWal);
        walSeq_ = 1;
        walRecordCount_ = 1;
        nextId_ = assigned + 1;
        walItems_[assigned] = std::move(payload);
        walRemoved_.erase(assigned);
        updateActiveDisplayPath();
        logf("PERF STORE 首件建库入库 id=%u 模式=%s 编码=%.3fms 提交=%.3fms",
             r.id, modeLabel_.c_str(), perfMs(encoded - started), perfMs(PerfClock::now() - encoded));
        return r.id;
    }

    // 路径 B：稳态 Ping-Pong 写入（失败绝不翻槽、绝不改内存、绝不锁只读）
    const int nextSlot = 1 - activeWalSlot_;
    const std::vector<uint8_t> frame = encodeWalRecordV2(walSeq_ + 1, kWalOpAdd, assigned, payload);
    if (frame.empty()) return 0;
    if (walBytes_.size() + frame.size() > kMaxVaultFileBytes) {
        logf("STORE WAL 追加后将超 100 MiB，拒绝写入 id=%u", assigned);
        return 0;
    }

    std::vector<uint8_t> candidate;
    candidate.reserve(walBytes_.size() + frame.size());
    candidate.insert(candidate.end(), walBytes_.begin(), walBytes_.end());
    candidate.insert(candidate.end(), frame.begin(), frame.end());

    if (!backend_->writeKey(kWalKeys[activeSet_][nextSlot], candidate)) {
        logf("STORE Ping-Pong 入库写槽 %s 失败 id=%u（保持原槽不翻、不锁只读）",
             kWalKeys[activeSet_][nextSlot], assigned);
        return 0;
    }
    const auto committed = PerfClock::now();

    // 写入已确认落盘：翻槽并更新内存状态
    activeWalSlot_ = nextSlot;
    walBytes_ = std::move(candidate);
    ++walSeq_;
    ++walRecordCount_;
    nextId_ = assigned + 1;
    walItems_[assigned] = std::move(payload);
    walRemoved_.erase(assigned);

    if (walRecordCount_ >= kWalSoftThreshold) walNeedsCheckpoint_ = true;
    if (walRecordCount_ >= kWalHardThreshold) {
        // 切代失败绝不改判已经落盘成功的本次入库，仅保留 walNeedsCheckpoint_ 延后重试
        checkpoint(true);
    }

    logf("PERF STORE 入库 id=%u 模式=%s 槽=%s WAL条数=%zu 编码=%.3fms 提交=%.3fms",
         r.id, modeLabel_.c_str(), kWalKeys[activeSet_][activeWalSlot_], walRecordCount_,
         perfMs(encoded - started), perfMs(committed - encoded));
    return r.id;
}

bool VaultEngine::remove(uint32_t id) {
    if (!writable_ || !backend_ || !vaultCommitted_) return false;
    if (!liveContains(id)) return false;

    if (walSeq_ == (std::numeric_limits<uint32_t>::max)()) {
        if (!checkpoint(true) || walSeq_ == (std::numeric_limits<uint32_t>::max)()) {
            logf("STORE WAL 序号已满且切代失败，拒绝移除 id=%u", id);
            return false;
        }
    }

    const int nextSlot = 1 - activeWalSlot_;
    const std::vector<uint8_t> empty;
    const std::vector<uint8_t> frame = encodeWalRecordV2(walSeq_ + 1, kWalOpRemove, id, empty);
    if (frame.empty() || walBytes_.size() + frame.size() > kMaxVaultFileBytes) return false;

    std::vector<uint8_t> candidate;
    candidate.reserve(walBytes_.size() + frame.size());
    candidate.insert(candidate.end(), walBytes_.begin(), walBytes_.end());
    candidate.insert(candidate.end(), frame.begin(), frame.end());

    if (!backend_->writeKey(kWalKeys[activeSet_][nextSlot], candidate)) {
        logf("STORE Ping-Pong 移除写槽 %s 失败 id=%u（保持原槽不翻、不锁只读）",
             kWalKeys[activeSet_][nextSlot], id);
        return false;
    }

    activeWalSlot_ = nextSlot;
    walBytes_ = std::move(candidate);
    ++walSeq_;
    ++walRecordCount_;
    walItems_.erase(id);
    if (mainPayloads_.contains(id)) walRemoved_.insert(id);

    if (walRecordCount_ >= kWalSoftThreshold) walNeedsCheckpoint_ = true;
    if (liveIsEmpty() || walRecordCount_ >= kWalHardThreshold) {
        walNeedsCheckpoint_ = true;
        checkpoint(true);   // 切代失败绝不改判已落盘的移除
    }
    return true;
}

// ---------------------------------------------------------------- 单文件原子 Checkpoint

bool VaultEngine::checkpoint(bool /*force*/) {
    if (!writable_ || !backend_) return false;
    if (!vaultCommitted_) return true;

    const auto started = PerfClock::now();
    CompactPayloadTable nextPayloads = mergeTableWithWal(mainPayloads_, walRemoved_, walItems_);
    const int targetSet = 1 - activeSet_;
    const uint64_t targetGen = generation_ + 1;
    const uint64_t targetSnap = generateRandom64();
    uint64_t targetHash = 0;

    const std::vector<uint8_t> nextMainBytes =
        buildGsv2SnapshotFromTable(nextPayloads, nextId_, vaultId_, targetGen, targetSnap, &targetHash);
    if (nextMainBytes.size() > kMaxVaultFileBytes) {
        logf("STORE 切代失败：新主档体积超 100 MiB（%zu 字节）", nextMainBytes.size());
        return false;
    }

    if (!backend_->writeKey(kGsvKeys[targetSet], nextMainBytes)) {
        logf("STORE 单文件切代写入 %s 失败（gen=%llu，原槽完好保留，等待重试）",
             kGsvKeys[targetSet], static_cast<unsigned long long>(targetGen));
        return false;
    }

    // 先接管新主表与元数据，再清空内存 WAL 增量
    mainPayloads_ = std::move(nextPayloads);
    mainItemCount_ = static_cast<uint32_t>(mainPayloads_.size());
    mainBaseNextId_ = nextId_;
    activeSet_ = targetSet;
    generation_ = targetGen;
    snapshotId_ = targetSnap;
    contentHash_ = targetHash;

    walItems_.clear();
    walRemoved_.clear();
    walSeq_ = 0;
    walRecordCount_ = 0;
    walNeedsCheckpoint_ = false;
    activeWalSlot_ = 1;
    walBytes_ = makeEmptyWalV2Bytes(vaultId_, generation_, snapshotId_, contentHash_, mainItemCount_, mainBaseNextId_);
    updateActiveDisplayPath();

    logf("PERF STORE 单文件原子切代完成 %s（gen=%llu 件数=%u 体积=%zu 用时=%.3fms）",
         kGsvKeys[activeSet_], static_cast<unsigned long long>(generation_),
         mainItemCount_, nextMainBytes.size(), perfMs(PerfClock::now() - started));
    return true;
}

// ---------------------------------------------------------------- 统一恢复动作（RetryReload / ForceContinueOldBase / ResetEmptyVault）

StoreRecoveryResult VaultEngine::doForceContinueOldBase(std::vector<ItemRecord>& out, std::string* errOut) {
    if (!backend_ || !hasE301ContinueState_) {
        if (errOut) *errOut = "当前状态不支持以旧存档继续，请先点击「重试加载」[E301]";
        return StoreRecoveryResult::Failed;
    }
    bool ioErr = false;
    if (!destructiveGuardMatchesBackend(ioErr)) {
        if (ioErr) {
            if (errOut) {
                *errOut = (backend_->meta().readErrMsg && backend_->meta().readErrMsg[0])
                              ? backend_->meta().readErrMsg
                              : "复核存档状态失败，已取消操作，请稍后重试 [E208]";
            }
            return StoreRecoveryResult::Failed;
        }
        return reloadAfterDestructiveStateChange(out, errOut);
    }
    const uint64_t targetSnap = generateRandom64();
    uint64_t targetHash = 0;
    const std::vector<uint8_t> bytes =
        buildGsv2SnapshotFromTable(e301BasePayloads_, e301NextId_, e301VaultId_, e301TargetGen_, targetSnap, &targetHash);
    if (bytes.size() > kMaxVaultFileBytes || !backend_->writeKey(kGsvKeys[e301TargetSet_], bytes)) {
        if (errOut) *errOut = "写入推进后的主存档失败，请检查磁盘空间或 Steam 状态后重试 [E301]";
        return StoreRecoveryResult::Failed;
    }

    vaultCommitted_ = true;
    activeSet_ = e301TargetSet_;
    activeWalSlot_ = 1;
    vaultId_ = e301VaultId_;
    generation_ = e301TargetGen_;
    snapshotId_ = targetSnap;
    contentHash_ = targetHash;
    mainItemCount_ = static_cast<uint32_t>(e301BasePayloads_.size());
    nextId_ = e301NextId_;
    mainBaseNextId_ = e301NextId_;
    mainPayloads_ = std::move(e301BasePayloads_);
    walItems_.clear();
    walRemoved_.clear();
    walSeq_ = 0;
    walRecordCount_ = 0;
    walNeedsCheckpoint_ = false;
    walBytes_ = makeEmptyWalV2Bytes(vaultId_, generation_, snapshotId_, contentHash_, mainItemCount_, mainBaseNextId_);

    hasE301ContinueState_ = false;
    destructiveGuard_ = {};
    blockReason_.clear();
    primaryAction_ = StoreRecoveryAction::None;
    secondaryAction_ = StoreRecoveryAction::None;
    primaryLabel_ = nullptr;
    secondaryLabel_ = nullptr;
    secondaryConfirmText_ = nullptr;
    writable_ = true;
    loadedCleanly_ = true;
    hasDisplaySnapshot_ = true;
    notice_ = combineNotices(nullptr, backend_->meta().syncNotice);
    noticeDismissed_ = false;
    updateActiveDisplayPath();

    decodeAllFromTable(mainPayloads_, out);
    descOnVaultOpened(false);
    descMarkNeedsPrune();
    logf("STORE 用户确认以旧存档继续：已写回 %s（gen=%llu，%zu 件）",
         kGsvKeys[activeSet_], static_cast<unsigned long long>(generation_), out.size());
    return StoreRecoveryResult::RecoveredWritable;
}

StoreRecoveryResult VaultEngine::doResetEmptyVault(std::vector<ItemRecord>& out, std::string* errOut) {
    if (!backend_) {
        if (errOut) *errOut = "当前存储后端未就绪，无法重置空仓库 [E308]";
        return StoreRecoveryResult::Failed;
    }
    bool ioErr = false;
    if (!destructiveGuardMatchesBackend(ioErr)) {
        if (ioErr) {
            if (errOut) {
                *errOut = (backend_->meta().readErrMsg && backend_->meta().readErrMsg[0])
                              ? backend_->meta().readErrMsg
                              : "复核存档状态失败，已取消重置，请稍后重试 [E208]";
            }
            return StoreRecoveryResult::Failed;
        }
        return reloadAfterDestructiveStateChange(out, errOut);
    }
    const uint64_t newVaultId = generateRandom64();
    const uint64_t newSnap = generateRandom64();
    uint64_t emptyHash = 0;
    CompactPayloadTable emptyTbl;
    const std::vector<uint8_t> emptyGsv =
        buildGsv2SnapshotFromTable(emptyTbl, 1, newVaultId, 1, newSnap, &emptyHash);
    const std::vector<uint8_t> phGsv = makePlaceholderGsv2Bytes();
    const std::vector<uint8_t> phWal = makePlaceholderWalV2Bytes();

    {
        BackendBatchGuard batch(*backend_);
        // 立即落盘含有效 gen=1 空主档的 vault_1.gsv 作为提交点（绝不触碰旧版 items.gsv）
        if (!backend_->writeKey(kGsvKeys[0], emptyGsv)) {
            if (errOut) *errOut = "写入空仓库主档失败，请检查文件权限或 Steam 状态后重试 [E308]";
            return StoreRecoveryResult::Failed;
        }
        if (!backend_->writeKey(kGsvKeys[1], phGsv)) {
            logf("WARN STORE ResetEmptyVault 写占位 vault_2.gsv 失败（vault_1.gsv 已提交）");
        }
        for (int s = 0; s < 2; ++s) {
            for (int k = 0; k < 2; ++k) {
                if (!backend_->writeKey(kWalKeys[s][k], phWal)) {
                    logf("WARN STORE ResetEmptyVault 写占位 %s 失败（vault_1.gsv 已提交）", kWalKeys[s][k]);
                }
            }
        }
    }

    clearVaultMemory();
    vaultCommitted_ = true;
    activeSet_ = 0;
    activeWalSlot_ = 1;
    vaultId_ = newVaultId;
    generation_ = 1;
    snapshotId_ = newSnap;
    contentHash_ = emptyHash;
    mainItemCount_ = 0;
    nextId_ = 1;
    mainBaseNextId_ = 1;
    walBytes_ = makeEmptyWalV2Bytes(vaultId_, generation_, snapshotId_, contentHash_, 0, 1);
    writable_ = true;
    loadedCleanly_ = true;
    hasDisplaySnapshot_ = true;
    notice_ = combineNotices(nullptr, backend_->meta().syncNotice);
    updateActiveDisplayPath();

    out.clear();
    descOnVaultOpened(true);
    logf("STORE 已重置并落盘干净空仓库（%s，gen=1，vaultId=%llu）",
         modeLabel_.c_str(), static_cast<unsigned long long>(vaultId_));
    return StoreRecoveryResult::RecoveredWritable;
}

StoreRecoveryResult VaultEngine::runRecovery(StoreRecoveryAction action, std::vector<ItemRecord>& outItems,
                                             std::string* errOut) {
    if (errOut) errOut->clear();
    if (action == StoreRecoveryAction::None) return StoreRecoveryResult::Failed;
    if (action != primaryAction_ && action != secondaryAction_) {
        if (errOut) *errOut = "当前状态不支持该恢复操作，请确认最新提示后再试 [E219]";
        return StoreRecoveryResult::Failed;
    }

    if (action == StoreRecoveryAction::RetryReload) {
        if (customTestBackend_ && backend_) {
            loadAll(outItems, false);
        } else {
            const std::string root = lastRoot_;
            const GameCloudState cloudState = lastCloudState_;
            backend_.reset();
            auto opened = createVaultBackend(root, cloudState);
            if (!opened.backend) {
                attachFailedOpen(root, cloudState, std::move(opened.modeLabel),
                                 std::move(opened.blockReason), opened.primaryAction, opened.primaryLabel);
                if (errOut) *errOut = blockReason_;
                outItems.clear();
                return StoreRecoveryResult::Failed;
            }
            if (!opened.cacheDir.empty()) descSetDbPath(opened.cacheDir + "\\items.desc.db");
            descOnVaultOpened(false);
            attachBackend(std::move(opened.backend), root, cloudState, false);
            loadAll(outItems, true);
        }
        if (writable_) return StoreRecoveryResult::RecoveredWritable;
        if (hasDisplaySnapshot_) return StoreRecoveryResult::LoadedReadOnly;
        if (errOut) *errOut = blockReason_;
        return StoreRecoveryResult::Failed;
    }

    if (action == StoreRecoveryAction::ForceContinueOldBase) {
        return doForceContinueOldBase(outItems, errOut);
    }

    if (action == StoreRecoveryAction::ResetEmptyVault) {
        return doResetEmptyVault(outItems, errOut);
    }

    return StoreRecoveryResult::Failed;
}

// ---------------------------------------------------------------- IAGD 批量导入（100% 后端无关，直写对槽主档）

const char* VaultEngine::importIagdBytes(const std::vector<uint8_t>& bytes,
                                         std::vector<ItemRecord>& out, size_t& skipped) {
    constexpr auto invalidHeader =
        "导入失败：导入文件损坏或版本不兼容（文件头校验未通过），请退出游戏移走该文件后重新生成 [E607]";
    constexpr auto invalidRecord =
        "导入失败：导入文件损坏或版本不兼容（装备记录校验未通过），请退出游戏移走该文件后重新生成 [E613]";
    constexpr auto invalidTail =
        "导入失败：导入文件损坏或版本不兼容（尾部长度异常），请退出游戏移走该文件后重新生成 [E614]";

    if (bytes.size() < kWalHeaderSize) return invalidHeader;
    WalHeaderV2 h{};
    memcpy(&h, bytes.data(), sizeof(h));
    const auto saved = h.headerCrc;
    h.headerCrc = 0;
    if (memcmp(h.magic, kWalV2HeaderMagic, 8) || h.version != kWalV2Version ||
        memcmp(h.reserved, "IAGDIMP1", 8) || h.baseVaultId || h.baseGeneration || h.baseSnapshotId ||
        h.baseContentHash || h.baseNextId || !h.baseItemCount || h.baseItemCount > kMaxItems ||
        crc32(reinterpret_cast<const uint8_t*>(&h), sizeof(h)) != saved) {
        return invalidHeader;
    }

    std::unordered_map<std::string, size_t> existing;
    for (const auto& item : out) {
        auto key = extractIagdIdentity(item);
        if (!key.empty()) ++existing[std::move(key)];
    }

    size_t mainSize = 2 * kGsv2AnchorSize;
    for (const auto& slot : mainPayloads_.slots) {
        if (!walRemoved_.count(slot.id) && !walItems_.count(slot.id)) mainSize += kFrameOverhead + slot.length;
    }
    for (const auto& entry : walItems_) mainSize += kFrameOverhead + entry.second.size();

    std::vector<ParsedWalRecord> adds;
    size_t pos = kWalHeaderSize;
    for (uint32_t i = 1; i <= h.baseItemCount; ++i) {
        WalRecordHeader hdr{};
        if (!validWalRecordHeaderAtV2(bytes, pos, hdr, false) || hdr.seq != i || hdr.itemId != i ||
            hdr.op != kWalOpAdd) {
            return invalidRecord;
        }
        pos += kWalRecordHeaderSize;
        const auto* p = bytes.data() + pos;
        pos += hdr.payloadLen;
        ParsedWalRecord rec;
        if (pos > bytes.size() || crc32(p, hdr.payloadLen) != hdr.payloadCrc ||
            !decodeCompactPayload(p, hdr.payloadLen, i, rec.item) || rec.item.stackSize != 1) {
            return invalidRecord;
        }
        const auto key = extractIagdIdentity(rec.item);
        if (key.empty()) return invalidRecord;
        auto it = existing.find(key);
        if (it != existing.end() && it->second) {
            --it->second;
            ++skipped;
            continue;
        }
        if (out.size() + adds.size() >= kMaxItems)
            return "导入暂缓：导入后将超过 50 万件上限，请腾出空间后重启游戏 [E608]";
        const auto limit = (std::numeric_limits<uint32_t>::max)();
        if (nextId_ + adds.size() >= limit)
            return "导入失败：装备库编号已达上限，无法继续添加，原导入文件已保留 [E609]";

        const auto offset = static_cast<uint32_t>(adds.size());
        rec.item.id = nextId_ + offset;
        rec.payload.assign(p, p + hdr.payloadLen);
        mainSize += kFrameOverhead + rec.payload.size();
        adds.push_back(std::move(rec));
    }
    if (pos != bytes.size()) return invalidTail;
    if (adds.empty()) return nullptr;
    if (mainSize > kMaxVaultFileBytes)
        return "导入失败：导入后存档体积过大，请减少本次导入的装备数量 [E610]";

    // 合并全部存量 + 本批新增，直接生成目标主档快照
    std::unordered_map<uint32_t, std::vector<uint8_t>> mergedAdded = walItems_;
    mergedAdded.reserve(walItems_.size() + adds.size() + 1);
    for (const auto& rec : adds) {
        mergedAdded.emplace(rec.item.id, rec.payload);
    }
    CompactPayloadTable nextPayloads = mergeTableWithWal(mainPayloads_, walRemoved_, mergedAdded);
    const uint32_t count = static_cast<uint32_t>(adds.size());
    const uint32_t nextNextId = nextId_ + count;

    if (!vaultCommitted_) {
        // 全新空库首次导入：先写含全量装备的 vault_1.gsv (gen=2) 作为提交点，再尽力补冗余与 4 占位，绝不写旧键 v3 标记
        const uint64_t snap2 = generateRandom64();
        const uint64_t snap1 = generateRandom64();
        uint64_t nextHash = 0;
        const std::vector<uint8_t> gsv1Bytes =
            buildGsv2SnapshotFromTable(nextPayloads, nextNextId, vaultId_, 2, snap2, &nextHash);
        if (gsv1Bytes.size() > kMaxVaultFileBytes)
            return "导入失败：导入后存档体积过大，请减少本次导入的装备数量 [E610]";

        {
            BackendBatchGuard batch(*backend_);
            if (!backend_->writeKey(kGsvKeys[0], gsv1Bytes))
                return "导入失败：写入装备库失败，原导入文件已保留，确认装备库可写后重启游戏即可自动重试 [E611]";

            const std::vector<uint8_t> gsv2Bytes =
                buildGsv2SnapshotFromTable(nextPayloads, nextNextId, vaultId_, 1, snap1);
            const std::vector<uint8_t> phWal = makePlaceholderWalV2Bytes();
            if (!backend_->writeKey(kGsvKeys[1], gsv2Bytes)) {
                logf("WARN IMPORT 首次导入写入冗余 vault_2.gsv 失败（vault_1.gsv 已提交）");
            }
            for (int s = 0; s < 2; ++s) {
                for (int k = 0; k < 2; ++k) {
                    if (!backend_->writeKey(kWalKeys[s][k], phWal)) {
                        logf("WARN IMPORT 首次导入写入占位 %s 失败（vault_1.gsv 已提交）", kWalKeys[s][k]);
                    }
                }
            }
        }

        vaultCommitted_ = true;
        activeSet_ = 0;
        generation_ = 2;
        snapshotId_ = snap2;
        contentHash_ = nextHash;
    } else {
        // 已有库：单文件原子切代写对槽 GSV
        const int targetSet = 1 - activeSet_;
        const uint64_t targetGen = generation_ + 1;
        const uint64_t targetSnap = generateRandom64();
        uint64_t nextHash = 0;
        const std::vector<uint8_t> nextMainBytes =
            buildGsv2SnapshotFromTable(nextPayloads, nextNextId, vaultId_, targetGen, targetSnap, &nextHash);
        if (nextMainBytes.size() > kMaxVaultFileBytes)
            return "导入失败：导入后存档体积过大，请减少本次导入的装备数量 [E610]";
        if (!backend_->writeKey(kGsvKeys[targetSet], nextMainBytes))
            return "导入失败：写入装备库失败，原导入文件已保留，确认装备库可写后重启游戏即可自动重试 [E611]";

        activeSet_ = targetSet;
        generation_ = targetGen;
        snapshotId_ = targetSnap;
        contentHash_ = nextHash;
    }

    mainPayloads_ = std::move(nextPayloads);
    mainItemCount_ = static_cast<uint32_t>(mainPayloads_.size());
    nextId_ = nextNextId;
    mainBaseNextId_ = nextNextId;
    walItems_.clear();
    walRemoved_.clear();
    walSeq_ = 0;
    walRecordCount_ = 0;
    walNeedsCheckpoint_ = false;
    activeWalSlot_ = 1;
    walBytes_ = makeEmptyWalV2Bytes(vaultId_, generation_, snapshotId_, contentHash_, mainItemCount_, mainBaseNextId_);
    updateActiveDisplayPath();

    out.reserve(out.size() + count);
    for (auto& rec : adds) out.push_back(std::move(rec.item));
    return nullptr;
}

void VaultEngine::checkIagdImport(std::vector<ItemRecord>& out) {
    if (lastRoot_.empty()) return;
    const std::string dir = lastRoot_ + "\\import";
    const std::wstring wdir = toWidePath(dir);
    const DWORD attrs = wdir.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wdir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return;

    const std::string source = dir + "\\iagd.wal";
    const std::wstring wsource = toWidePath(source);
    if (!backend_ || backend_->meta().importTag.empty()) {
        if (!wsource.empty() && GetFileAttributesW(wsource.c_str()) != INVALID_FILE_ATTRIBUTES) {
            importMessage_ = "导入暂缓：无法确定目标装备库，请确认当前账号和云存档设置后重启游戏 [E601]";
        }
        return;
    }

    const std::string pending = dir + "\\iagd." + backend_->meta().importTag + ".wal";
    const std::wstring wpending = toWidePath(pending);
    if (wpending.empty()) return;
    if (GetFileAttributesW(wpending.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (wsource.empty() || !MoveFileExW(wsource.c_str(), wpending.c_str(), MOVEFILE_WRITE_THROUGH)) {
            if (!isMissingWinError(GetLastError())) {
                importMessage_ = "导入失败：无法接收导入文件，请检查文件是否被占用或受权限限制后重启游戏 [E602]";
            }
            return;
        }
    }
    if (!writable_) {
        importMessage_ = "导入暂缓：当前装备库暂不可写，请先处理顶部提示后再重启游戏 [E603]";
        return;
    }

    HANDLE file = CreateFileW(wpending.c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        importMessage_ = "导入失败：无法打开导入文件，请关闭占用程序并检查权限后重启游戏 [E605]";
        return;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    DWORD got = 0;
    std::vector<uint8_t> bytes;
    if (GetFileInformationByHandle(file, &info) && info.nNumberOfLinks == 1 &&
        !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_READONLY)) &&
        !info.nFileSizeHigh && info.nFileSizeLow <= kMaxVaultFileBytes) {
        bytes.resize(info.nFileSizeLow);
    }
    const size_t before = out.size();
    size_t skipped = 0;
    if (bytes.empty() || !ReadFile(file, bytes.data(), info.nFileSizeLow, &got, nullptr) || got != bytes.size()) {
        importMessage_ = "导入失败：无法读取导入文件，原文件已保留，请检查文件是否完整可读 [E606]";
    } else if (const char* error = importIagdBytes(bytes, out, skipped)) {
        importMessage_ = error;
    } else {
        FILE_DISPOSITION_INFO done{TRUE};
        const size_t added = out.size() - before;
        importMessage_ = std::string(backend_->meta().displayName) + "导入完成。";
        if (added == 0) {
            importMessage_ += "这批装备共 " + std::to_string(skipped) + " 件，库中都已存在，未重复添加。";
        } else {
            importMessage_ += "新增 " + std::to_string(added) + " 件，跳过已有装备 " + std::to_string(skipped) + " 件。";
        }
        if (!SetFileInformationByHandle(file, FileDispositionInfo, &done, sizeof(done))) {
            importMessage_ += " 导入文件未能自动清理，请退出游戏后手动移走 [E612]";
        }
    }
    CloseHandle(file);
}

// ---------------------------------------------------------------- 全局实例与内部协作

namespace {

VaultEngine g_vault;

}  // namespace

VaultEngine& globalVaultEngine() { return g_vault; }

bool openLocalNoLockForTest(const std::string& dir) {
    descSetDbPath(dir.empty() ? std::string{} : (dir + "\\items.desc.db"));
    descOnVaultOpened(false);
    if (dir.empty()) {
        g_vault.reset();
        return false;
    }
    auto backend = createLocalBackendNoLockForDir(dir);
    g_vault.attachBackend(std::move(backend), dir, GameCloudState::Disabled, false);
    return true;
}

size_t storeWalRecordCountForTest() { return g_vault.walRecordCount(); }
bool storeCheckpointNowForTest() { return g_vault.checkpoint(true); }

bool vaultLiveContainsForDesc(uint32_t id) { return g_vault.liveContains(id); }
bool vaultCanPruneForDesc() { return g_vault.loadedCleanly(); }
uint64_t vaultIdForDesc() { return g_vault.vaultId(); }

}  // namespace store_detail

// ---------------------------------------------------------------- 公开存储门面（store_control.h & core/store_port.h）

std::string storeOpenAndLoad(const std::string& root, GameCloudState gameCloudState,
                             std::vector<ItemRecord>& outItems) {
    outItems.clear();
    auto opened = store_detail::createVaultBackend(root, gameCloudState);
    if (!opened.backend) {
        store_detail::g_vault.attachFailedOpen(root, gameCloudState, std::move(opened.modeLabel),
                                               std::move(opened.blockReason), opened.primaryAction,
                                               opened.primaryLabel);
        // 后端装配失败（如库锁被另一实例占用 E206/E207）时清空描述库路径，避免无锁读写他人缓存目录
        store_detail::descSetDbPath(std::string{});
        store_detail::descOnVaultOpened(false);
        return opened.cacheDir;
    }
    store_detail::descSetDbPath(opened.cacheDir + "\\items.desc.db");
    store_detail::descOnVaultOpened(false);
    store_detail::g_vault.attachBackend(std::move(opened.backend), root, gameCloudState, false);
    store_detail::g_vault.loadAll(outItems, true);
    if (!store_detail::g_vault.importMessage().empty()) {
        logf("STORE %s", store_detail::g_vault.importMessage().c_str());
    }
    return opened.cacheDir;
}

uint32_t storeAppend(ItemRecord& r) { return store_detail::g_vault.append(r); }
bool storeRemove(uint32_t id) { return store_detail::g_vault.remove(id); }
const std::string& storePath() { return store_detail::g_vault.activeDisplayPath(); }

StoreStatus storeStatus() { return store_detail::g_vault.status(); }
void storeDismissNotice() { store_detail::g_vault.dismissNotice(); }

StoreRecoveryResult storeRunRecovery(StoreRecoveryAction action, std::vector<ItemRecord>& outItems,
                                     std::string* errOut) {
    return store_detail::g_vault.runRecovery(action, outItems, errOut);
}

bool storeWritable() { return store_detail::g_vault.writable(); }
uint64_t storeVaultId() { return store_detail::g_vault.vaultId(); }
const std::string& storeImportMessage() { return store_detail::g_vault.importMessage(); }

bool storeCanRemove(uint32_t id) {
    return store_detail::g_vault.writable() && store_detail::g_vault.liveContains(id);
}

bool storeNeedsCheckpoint() { return store_detail::g_vault.needsCheckpoint(); }
bool storeCheckpointIfNeeded() {
    return store_detail::g_vault.needsCheckpoint() ? store_detail::g_vault.checkpoint(false) : true;
}

void storeShutdown() {
    descCloseQueryConn();
    store_detail::g_vault.reset();
}

}  // namespace gdia
