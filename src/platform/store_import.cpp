#include "platform/store_internal.h"
#include "platform/log.h"
#include "platform/win_fs.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>

namespace gdia::store_detail {

// ---------------------------------------------------------------- IAGD 批量导入（100% 后端无关，直写对槽主档）

StoreIssue VaultEngine::importIagdBytes(const std::vector<uint8_t>& bytes,
                                         std::vector<ItemRecord>& out, size_t& skipped) {
    if (bytes.size() < kWalHeaderSize) return StoreIssue::ImportHeader;
    WalHeaderV2 h{};
    memcpy(&h, bytes.data(), sizeof(h));
    const auto saved = h.headerCrc;
    h.headerCrc = 0;
    if (memcmp(h.magic, kWalV2HeaderMagic, 8) || h.version != kWalV2Version ||
        memcmp(h.reserved, "IAGDIMP1", 8) || h.baseVaultId || h.baseGeneration || h.baseSnapshotId ||
        h.baseContentHash || h.baseNextId || !h.baseItemCount || h.baseItemCount > kMaxItems ||
        crc32(reinterpret_cast<const uint8_t*>(&h), sizeof(h)) != saved) {
        return StoreIssue::ImportHeader;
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
            return StoreIssue::ImportRecord;
        }
        pos += kWalRecordHeaderSize;
        const auto* p = bytes.data() + pos;
        pos += hdr.payloadLen;
        ParsedWalRecord rec;
        if (pos > bytes.size() || crc32(p, hdr.payloadLen) != hdr.payloadCrc ||
            !decodeCompactPayload(p, hdr.payloadLen, i, rec.item) || rec.item.stackSize != 1) {
            return StoreIssue::ImportRecord;
        }
        const auto key = extractIagdIdentity(rec.item);
        if (key.empty()) return StoreIssue::ImportRecord;
        auto it = existing.find(key);
        if (it != existing.end() && it->second) {
            --it->second;
            ++skipped;
            continue;
        }
        if (out.size() + adds.size() >= kMaxItems)
            return StoreIssue::ImportFull;
        const auto limit = (std::numeric_limits<uint32_t>::max)();
        if (nextId_ + adds.size() >= limit)
            return StoreIssue::ImportId;

        const auto offset = static_cast<uint32_t>(adds.size());
        rec.item.id = nextId_ + offset;
        rec.payload.assign(p, p + hdr.payloadLen);
        mainSize += kFrameOverhead + rec.payload.size();
        adds.push_back(std::move(rec));
    }
    if (pos != bytes.size()) return StoreIssue::ImportTail;
    if (adds.empty()) return StoreIssue::None;
    if (mainSize > kMaxVaultFileBytes)
        return StoreIssue::ImportSize;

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
            return StoreIssue::ImportSize;

        {
            BackendBatchGuard batch(*backend_);
            if (!backend_->writeKey(kGsvKeys[0], gsv1Bytes))
                return StoreIssue::ImportWrite;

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
            return StoreIssue::ImportSize;
        if (!backend_->writeKey(kGsvKeys[targetSet], nextMainBytes))
            return StoreIssue::ImportWrite;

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
    return StoreIssue::None;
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
            imported_.issue = StoreIssue::ImportTarget;
        }
        return;
    }

    const std::string pending = dir + "\\iagd." + backend_->meta().importTag + ".wal";
    const std::wstring wpending = toWidePath(pending);
    if (wpending.empty()) return;
    if (GetFileAttributesW(wpending.c_str()) == INVALID_FILE_ATTRIBUTES) {
        if (wsource.empty() || !MoveFileExW(wsource.c_str(), wpending.c_str(), MOVEFILE_WRITE_THROUGH)) {
            if (!isMissingWinError(GetLastError())) {
                imported_.issue = StoreIssue::ImportClaim;
            }
            return;
        }
    }
    if (!writable_) {
        imported_.issue = StoreIssue::ImportBlocked;
        return;
    }

    HANDLE file = CreateFileW(wpending.c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        imported_.issue = StoreIssue::ImportOpen;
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
        imported_.issue = StoreIssue::ImportRead;
    } else {
        imported_.issue = importIagdBytes(bytes, out, skipped);
        if (imported_.issue == StoreIssue::None) {
            imported_.completed = true;
            imported_.added = static_cast<uint32_t>(out.size() - before);
            imported_.skipped = static_cast<uint32_t>(skipped);
            FILE_DISPOSITION_INFO done{TRUE};
            if (!SetFileInformationByHandle(file, FileDispositionInfo, &done, sizeof(done)))
                imported_.issue = StoreIssue::ImportCleanup;
        }
    }
    CloseHandle(file);
}

}  // namespace gdia::store_detail
