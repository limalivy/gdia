#include "platform/store_internal.h"
#include "platform/log.h"
#include "platform/win_fs.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>

namespace gdia::store_detail {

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
    logf("UPGRADE 已无感完成旧版单槽存档升级（%s，共 %zu 件，含旧日志 %zu 条，vaultId=%llu）",
         modeLabel_.c_str(), out.size(), replayedLegacyWal, static_cast<unsigned long long>(vaultId_));
    return LegacyUpgradeOutcome::Upgraded;
}

}  // namespace gdia::store_detail
