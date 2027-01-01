// GSV2 / WAL v2 纯数据编解码层：零文件 I/O、零 Steam 依赖。
// 规范见 docs/store-format.md 与 docs/store-v3-design.md。
#include "platform/store_internal.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <unordered_set>

#include "platform/log.h"

namespace gdia::store_detail {
namespace {

Gsv2FrameHeader makeFrameHeader(uint32_t itemId, uint16_t payLen) {
    Gsv2FrameHeader hdr{};
    memcpy(hdr.sync, kFrameSync, 4);
    hdr.frameVer = kFrameVersion;
    hdr.frameFlags = 0;
    hdr.payLen = payLen;
    hdr.itemId = itemId;
    hdr.hdrCrc = crc32(reinterpret_cast<const uint8_t*>(&hdr), 12);
    return hdr;
}

void appendGsv2FrameRaw(std::vector<uint8_t>& out, uint32_t itemId, const uint8_t* payload, size_t payLen) {
    const Gsv2FrameHeader hdr = makeFrameHeader(itemId, static_cast<uint16_t>(payLen));
    uint32_t st = crc32Update(0xFFFFFFFFu, reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr));
    if (payLen > 0) st = crc32Update(st, payload, payLen);
    const uint32_t payCrc = st ^ 0xFFFFFFFFu;

    const size_t base = out.size();
    out.resize(base + kFrameHeaderSize + payLen + kFrameTailSize);
    memcpy(out.data() + base, &hdr, kFrameHeaderSize);
    if (payLen > 0) memcpy(out.data() + base + kFrameHeaderSize, payload, payLen);
    memcpy(out.data() + base + kFrameHeaderSize + payLen, &payCrc, kFrameTailSize);
}

Gsv2Anchor makeRawAnchor(const uint8_t magic[8], uint16_t formatVer, uint16_t flags,
                         uint32_t nextId, uint64_t vaultId, uint64_t generation,
                         uint64_t snapshotId, uint64_t contentHash, uint64_t streamBytes,
                         uint32_t itemCount) {
    Gsv2Anchor a{};
    memcpy(a.magic, magic, 8);
    a.formatVer = formatVer;
    a.flags = flags;
    a.nextId = nextId;
    a.vaultId = vaultId;
    a.generation = generation;
    a.snapshotId = snapshotId;
    a.contentHash = contentHash;
    a.streamBytes = streamBytes;
    a.itemCount = itemCount;
    a.crc32 = crc32(reinterpret_cast<const uint8_t*>(&a), 60);
    return a;
}

bool validAnchorCrcAndMagic(const Gsv2Anchor& a, const uint8_t expectedMagic[8]) {
    return memcmp(a.magic, expectedMagic, 8) == 0 &&
           a.crc32 == crc32(reinterpret_cast<const uint8_t*>(&a), 60);
}

bool anchorsConsistent(const Gsv2Anchor& h, const Gsv2Anchor& f) {
    return h.formatVer == f.formatVer && h.flags == f.flags && h.nextId == f.nextId &&
           h.vaultId == f.vaultId && h.generation == f.generation && h.snapshotId == f.snapshotId &&
           h.contentHash == f.contentHash && h.streamBytes == f.streamBytes && h.itemCount == f.itemCount;
}

bool validFrameHeaderAt(const std::vector<uint8_t>& bytes, size_t pos, size_t limit, Gsv2FrameHeader& hdr) {
    if (pos + kFrameHeaderSize > limit) return false;
    if (memcmp(bytes.data() + pos, kFrameSync, 4) != 0) return false;
    memcpy(&hdr, bytes.data() + pos, kFrameHeaderSize);
    if (hdr.frameVer != kFrameVersion || hdr.frameFlags != 0) return false;
    if (hdr.payLen < kMinPayloadLen || hdr.payLen > kMaxPayloadLen) return false;
    if (hdr.itemId == 0 || hdr.itemId == (std::numeric_limits<uint32_t>::max)()) return false;
    return crc32(reinterpret_cast<const uint8_t*>(&hdr), 12) == hdr.hdrCrc;
}

bool parseTwoDigits(uint8_t hi, uint8_t lo, uint32_t& out) {
    if (hi < '0' || hi > '9' || lo < '0' || lo > '9') return false;
    out = static_cast<uint32_t>((hi - '0') * 10 + (lo - '0'));
    return true;
}

}  // namespace

// ---------------------------------------------------------------- CompactPayloadTable

const CompactPayloadTable::Slot* CompactPayloadTable::find(uint32_t id) const {
    auto it = std::lower_bound(slots.begin(), slots.end(), id,
                               [](const Slot& s, uint32_t key) { return s.id < key; });
    return (it != slots.end() && it->id == id) ? &(*it) : nullptr;
}

bool CompactPayloadTable::finalizeSortedRejectDuplicates() {
    bool strictlySorted = true;
    for (size_t i = 1; i < slots.size(); ++i) {
        if (slots[i].id <= slots[i - 1].id) {
            strictlySorted = false;
            break;
        }
    }
    if (strictlySorted) return true;
    std::stable_sort(slots.begin(), slots.end(),
                     [](const Slot& a, const Slot& b) { return a.id < b.id; });
    for (size_t i = 1; i < slots.size(); ++i) {
        if (slots[i].id == slots[i - 1].id) return false;
    }
    return true;
}

// ---------------------------------------------------------------- 校验、摘要与随机 ID

uint64_t generateRandom64() {
    using RtlGenRandomFn = BOOLEAN(WINAPI*)(PVOID, ULONG);
    static RtlGenRandomFn rtlRandom = []() -> RtlGenRandomFn {
        HMODULE mod = GetModuleHandleA("advapi32.dll");
        if (!mod) mod = LoadLibraryA("advapi32.dll");
        return mod ? reinterpret_cast<RtlGenRandomFn>(reinterpret_cast<void*>(GetProcAddress(mod, "SystemFunction036")))
                   : nullptr;
    }();
    uint64_t v = 0;
    if (rtlRandom && rtlRandom(&v, sizeof(v)) && v != 0) return v;
    static std::atomic<uint64_t> seq{1};
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    v = splitMix64(static_cast<uint64_t>(qpc.QuadPart) ^ t ^
                   (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                   static_cast<uint64_t>(GetCurrentThreadId()) ^ seq.fetch_add(1, std::memory_order_relaxed));
    return v ? v : 1ULL;
}

uint64_t computeContentHashTable(const CompactPayloadTable& table) {
    uint64_t h = 0xCBF29CE484222325ULL;
    auto mixBytes = [&h](const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 0x100000001B3ULL;
        }
    };
    const uint64_t count = table.slots.size();
    mixBytes(reinterpret_cast<const uint8_t*>(&count), sizeof(count));
    for (const auto& s : table.slots) {
        const uint32_t id = s.id;
        const uint32_t len = s.length;
        mixBytes(reinterpret_cast<const uint8_t*>(&id), sizeof(id));
        mixBytes(reinterpret_cast<const uint8_t*>(&len), sizeof(len));
        if (len > 0) mixBytes(table.dataOf(s), len);
        h = splitMix64(h);
    }
    return splitMix64(h ^ 0x4753563248415348ULL);
}

uint64_t emptyContentHash() {
    static const uint64_t kEmpty = [] {
        CompactPayloadTable empty;
        return computeContentHashTable(empty);
    }();
    return kEmpty;
}

// ---------------------------------------------------------------- GSV2 帧与主档编解码

CompactPayloadTable tableFromMap(const std::unordered_map<uint32_t, std::vector<uint8_t>>& map) {
    CompactPayloadTable t;
    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> ordered;
    ordered.reserve(map.size());
    size_t totalBytes = 0;
    for (const auto& kv : map) {
        ordered.emplace_back(kv.first, &kv.second);
        totalBytes += kv.second.size();
    }
    std::sort(ordered.begin(), ordered.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    t.slots.reserve(ordered.size());
    t.arena.reserve(totalBytes);
    for (const auto& e : ordered) {
        t.appendRaw(e.first, e.second->data(), static_cast<uint16_t>(e.second->size()));
    }
    return t;
}

CompactPayloadTable mergeTableWithWal(const CompactPayloadTable& base,
                                      const std::unordered_set<uint32_t>& removed,
                                      const std::unordered_map<uint32_t, std::vector<uint8_t>>& added) {
    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> walSorted;
    walSorted.reserve(added.size());
    size_t addedBytes = 0;
    for (const auto& kv : added) {
        walSorted.emplace_back(kv.first, &kv.second);
        addedBytes += kv.second.size();
    }
    std::sort(walSorted.begin(), walSorted.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    CompactPayloadTable out;
    out.slots.reserve(base.size() + walSorted.size());
    out.arena.reserve(base.arena.size() + addedBytes);

    size_t bi = 0, wi = 0;
    while (bi < base.slots.size() || wi < walSorted.size()) {
        if (wi == walSorted.size() || (bi < base.slots.size() && base.slots[bi].id < walSorted[wi].first)) {
            const auto& s = base.slots[bi++];
            if (removed.count(s.id)) continue;
            out.appendRaw(s.id, base.dataOf(s), s.length);
        } else if (bi < base.slots.size() && base.slots[bi].id == walSorted[wi].first) {
            ++bi;
            const auto& w = walSorted[wi++];
            out.appendRaw(w.first, w.second->data(), static_cast<uint16_t>(w.second->size()));
        } else {
            const auto& w = walSorted[wi++];
            out.appendRaw(w.first, w.second->data(), static_cast<uint16_t>(w.second->size()));
        }
    }
    return out;
}

std::vector<uint8_t> buildGsv2SnapshotFromTable(const CompactPayloadTable& table,
                                                uint32_t nextId, uint64_t vaultId, uint64_t generation,
                                                uint64_t snapshotId, uint64_t* contentHashOut) {
    const uint64_t contentHash = computeContentHashTable(table);
    if (contentHashOut) *contentHashOut = contentHash;

    const size_t estStream = table.arena.size() + table.slots.size() * kFrameOverhead;
    std::vector<uint8_t> out;
    out.reserve(kGsv2AnchorSize * 2 + estStream);
    out.resize(kGsv2AnchorSize, 0);
    for (const auto& s : table.slots) {
        appendGsv2FrameRaw(out, s.id, table.dataOf(s), s.length);
    }

    const uint64_t streamBytes = out.size() - kGsv2AnchorSize;
    const uint32_t itemCount = static_cast<uint32_t>(table.slots.size());
    const Gsv2Anchor hdr = makeRawAnchor(kGsv2HeaderMagic, kGsv2Version, 0, nextId, vaultId, generation,
                                         snapshotId, contentHash, streamBytes, itemCount);
    const Gsv2Anchor ftr = makeRawAnchor(kGsv2FooterMagic, kGsv2Version, 0, nextId, vaultId, generation,
                                         snapshotId, contentHash, streamBytes, itemCount);
    memcpy(out.data(), &hdr, kGsv2AnchorSize);
    const size_t ftrOff = out.size();
    out.resize(ftrOff + kGsv2AnchorSize);
    memcpy(out.data() + ftrOff, &ftr, kGsv2AnchorSize);
    return out;
}

std::vector<uint8_t> buildGsv2Snapshot(const std::unordered_map<uint32_t, std::vector<uint8_t>>& items,
                                       uint32_t nextId, uint64_t vaultId, uint64_t generation,
                                       uint64_t snapshotId, uint64_t* contentHashOut) {
    const CompactPayloadTable table = tableFromMap(items);
    return buildGsv2SnapshotFromTable(table, nextId, vaultId, generation, snapshotId, contentHashOut);
}

std::vector<uint8_t> makePlaceholderGsv2Bytes() {
    const uint64_t emptyHash = emptyContentHash();
    const Gsv2Anchor hdr = makeRawAnchor(kGsv2HeaderMagic, kGsv2Version, 0, 1, 0, 0, 0, emptyHash, 0, 0);
    const Gsv2Anchor ftr = makeRawAnchor(kGsv2FooterMagic, kGsv2Version, 0, 1, 0, 0, 0, emptyHash, 0, 0);
    std::vector<uint8_t> out(kGsv2AnchorSize * 2);
    memcpy(out.data(), &hdr, kGsv2AnchorSize);
    memcpy(out.data() + kGsv2AnchorSize, &ftr, kGsv2AnchorSize);
    return out;
}

std::vector<uint8_t> makeUpgradeStubGsv2Bytes() {
    const Gsv2Anchor hdr = makeRawAnchor(kGsv2HeaderMagic, kGsv2UpgradeStubVersion, kGsv2UpgradeStubFlags,
                                         0, 0, 0, 0, 0, 0, 0);
    const Gsv2Anchor ftr = makeRawAnchor(kGsv2FooterMagic, kGsv2UpgradeStubVersion, kGsv2UpgradeStubFlags,
                                         0, 0, 0, 0, 0, 0, 0);
    std::vector<uint8_t> out(kGsv2AnchorSize * 2);
    memcpy(out.data(), &hdr, kGsv2AnchorSize);
    memcpy(out.data() + kGsv2AnchorSize, &ftr, kGsv2AnchorSize);
    return out;
}

bool isUpgradeStubGsv2(const std::vector<uint8_t>& bytes) {
    if (bytes.size() != kGsv2AnchorSize * 2) return false;
    Gsv2Anchor hdr{};
    Gsv2Anchor ftr{};
    memcpy(&hdr, bytes.data(), kGsv2AnchorSize);
    memcpy(&ftr, bytes.data() + kGsv2AnchorSize, kGsv2AnchorSize);
    if (!validAnchorCrcAndMagic(hdr, kGsv2HeaderMagic) || !validAnchorCrcAndMagic(ftr, kGsv2FooterMagic))
        return false;
    if (!anchorsConsistent(hdr, ftr)) return false;
    return hdr.formatVer == kGsv2UpgradeStubVersion && hdr.flags == kGsv2UpgradeStubFlags &&
           hdr.nextId == 0 && hdr.vaultId == 0 && hdr.generation == 0 && hdr.snapshotId == 0 &&
           hdr.contentHash == 0 && hdr.streamBytes == 0 && hdr.itemCount == 0;
}

uint32_t detectUnsupportedMainVersion(const std::vector<uint8_t>& bytes) {
    if (bytes.size() >= 12) {
        if (memcmp(bytes.data(), kGsv2HeaderMagic, 8) == 0) {
            uint16_t ver = 0;
            memcpy(&ver, bytes.data() + 8, 2);
            if (ver > kGsv2Version) return ver;
        }
        if (bytes[0] == 0x89 && memcmp(bytes.data() + 1, "GDSV", 4) == 0 &&
            bytes[6] == 0x0D && bytes[7] == 0x0A && bytes[5] >= '3' && bytes[5] <= '9') {
            uint16_t ver = 0;
            memcpy(&ver, bytes.data() + 8, 2);
            const uint32_t digitVer = static_cast<uint32_t>(bytes[5] - '0');
            return (ver > kGsv2Version && ver <= 9999) ? ver : digitVer;
        }
        if (memcmp(bytes.data(), "GDIASV", 6) == 0) {
            uint32_t magicVer = 0;
            const bool hasMagicVer = parseTwoDigits(bytes[6], bytes[7], magicVer);
            uint32_t hdrVer = 0;
            memcpy(&hdrVer, bytes.data() + 8, 4);
            if (hdrVer > kGsv2Version && hdrVer <= 9999) return hdrVer;
            if (hasMagicVer && magicVer > kGsv2Version) return magicVer;
        }
    }
    if (bytes.size() >= kGsv2AnchorSize) {
        const uint8_t* tail = bytes.data() + bytes.size() - kGsv2AnchorSize;
        if (memcmp(tail, kGsv2FooterMagic, 8) == 0) {
            uint16_t ver = 0;
            memcpy(&ver, tail + 8, 2);
            if (ver > kGsv2Version) return ver;
        }
    }
    return 0;
}

uint32_t detectUnsupportedWalVersion(const std::vector<uint8_t>& bytes) {
    if (bytes.size() >= 12 &&
        (memcmp(bytes.data(), "GDIAWH", 6) == 0 || memcmp(bytes.data(), "GDIBWH", 6) == 0)) {
        uint32_t magicVer = 0;
        const bool hasMagicVer = parseTwoDigits(bytes[6], bytes[7], magicVer);
        uint32_t hdrVer = 0;
        memcpy(&hdrVer, bytes.data() + 8, 4);
        if (hdrVer > kWalV2Version && hdrVer <= 9999) return hdrVer;
        if (hasMagicVer && magicVer > kWalV2Version) return magicVer;
    }
    return 0;
}

Gsv2StrictResult parseGsv2Strict(const std::vector<uint8_t>& bytes) {
    Gsv2StrictResult res;
    if (bytes.size() < kGsv2AnchorSize * 2) return res;

    Gsv2Anchor hdr{};
    Gsv2Anchor ftr{};
    memcpy(&hdr, bytes.data(), kGsv2AnchorSize);
    memcpy(&ftr, bytes.data() + bytes.size() - kGsv2AnchorSize, kGsv2AnchorSize);
    if (!validAnchorCrcAndMagic(hdr, kGsv2HeaderMagic) || !validAnchorCrcAndMagic(ftr, kGsv2FooterMagic))
        return res;
    if (!anchorsConsistent(hdr, ftr)) return res;
    if (hdr.formatVer != kGsv2Version || hdr.flags != 0) return res;
    if (hdr.streamBytes > bytes.size() - kGsv2AnchorSize * 2) return res;
    if (bytes.size() != kGsv2AnchorSize * 2 + static_cast<size_t>(hdr.streamBytes)) return res;

    // 合法空占位文件（generation == 0 且 0 件空流）
    if (hdr.generation == 0) {
        if (hdr.itemCount == 0 && hdr.streamBytes == 0 && hdr.contentHash == emptyContentHash()) {
            res.kind = Gsv2Kind::Placeholder;
            res.anchor = hdr;
        }
        return res;
    }

    if (hdr.vaultId == 0 || hdr.snapshotId == 0) return res;

    const size_t streamStart = kGsv2AnchorSize;
    const size_t streamEnd = streamStart + static_cast<size_t>(hdr.streamBytes);
    const size_t reserveCount = (std::min)(static_cast<size_t>(hdr.itemCount), static_cast<size_t>(1000000u));
    res.items.reserve(reserveCount);
    res.payloads.slots.reserve(reserveCount);
    if (streamEnd > streamStart) res.payloads.arena.reserve(streamEnd - streamStart);

    size_t pos = streamStart;
    while (pos < streamEnd) {
        Gsv2FrameHeader fh{};
        if (!validFrameHeaderAt(bytes, pos, streamEnd, fh)) return Gsv2StrictResult{};
        const size_t frameSize = kFrameOverhead + fh.payLen;
        if (pos + frameSize > streamEnd) return Gsv2StrictResult{};
        uint32_t storedCrc = 0;
        memcpy(&storedCrc, bytes.data() + pos + kFrameHeaderSize + fh.payLen, kFrameTailSize);
        const uint32_t actualCrc = crc32(bytes.data() + pos, kFrameHeaderSize + fh.payLen);
        if (actualCrc != storedCrc) return Gsv2StrictResult{};
        ItemRecord item;
        const uint8_t* payPtr = bytes.data() + pos + kFrameHeaderSize;
        if (!decodeCompactPayload(payPtr, fh.payLen, fh.itemId, item)) return Gsv2StrictResult{};

        res.items.push_back(std::move(item));
        res.payloads.appendRaw(fh.itemId, payPtr, fh.payLen);
        if (fh.itemId > res.maxItemId) res.maxItemId = fh.itemId;
        pos += frameSize;
    }

    if (pos != streamEnd || res.items.size() != hdr.itemCount) return Gsv2StrictResult{};
    if (!res.payloads.finalizeSortedRejectDuplicates()) return Gsv2StrictResult{};
    if (computeContentHashTable(res.payloads) != hdr.contentHash) return Gsv2StrictResult{};
    if (hdr.nextId == 0 || (res.maxItemId > 0 && hdr.nextId <= res.maxItemId)) return Gsv2StrictResult{};

    res.kind = Gsv2Kind::Valid;
    res.anchor = hdr;
    return res;
}

// ---------------------------------------------------------------- WAL v2 编解码与连续前缀解析

WalHeaderV2 makeWalHeaderV2(uint64_t vaultId, uint64_t generation, uint64_t snapshotId,
                            uint64_t contentHash, uint32_t itemCount, uint32_t nextId) {
    WalHeaderV2 h{};
    memcpy(h.magic, kWalV2HeaderMagic, 8);
    h.version = kWalV2Version;
    h.baseVaultId = vaultId;
    h.baseGeneration = generation;
    h.baseSnapshotId = snapshotId;
    h.baseContentHash = contentHash;
    h.baseItemCount = itemCount;
    h.baseNextId = nextId;
    h.headerCrc = crc32(reinterpret_cast<const uint8_t*>(&h), sizeof(h));
    return h;
}

std::vector<uint8_t> makeEmptyWalV2Bytes(uint64_t vaultId, uint64_t generation, uint64_t snapshotId,
                                         uint64_t contentHash, uint32_t itemCount, uint32_t nextId) {
    const WalHeaderV2 h = makeWalHeaderV2(vaultId, generation, snapshotId, contentHash, itemCount, nextId);
    std::vector<uint8_t> bytes(kWalHeaderSize);
    memcpy(bytes.data(), &h, sizeof(h));
    return bytes;
}

std::vector<uint8_t> makePlaceholderWalV2Bytes() {
    return makeEmptyWalV2Bytes(0, 0, 0, 0, 0, 0);
}

std::vector<uint8_t> encodeWalRecordV2(uint32_t seq, WalOp op, uint32_t itemId,
                                       const std::vector<uint8_t>& payload) {
    if (payload.size() > kMaxPayloadLen) return {};
    WalRecordHeader hdr{};
    memcpy(hdr.sync, kWalV2RecordMagic, 8);
    hdr.seq = seq;
    hdr.op = static_cast<uint8_t>(op);
    hdr.flags = 0;
    hdr.payloadLen = static_cast<uint16_t>(payload.size());
    hdr.itemId = itemId;
    hdr.headerCrc = crc32(reinterpret_cast<const uint8_t*>(&hdr), 20);
    hdr.payloadCrc = payload.empty() ? 0u : crc32(payload.data(), payload.size());

    std::vector<uint8_t> frame(kWalRecordHeaderSize + payload.size());
    memcpy(frame.data(), &hdr, sizeof(hdr));
    if (!payload.empty()) memcpy(frame.data() + kWalRecordHeaderSize, payload.data(), payload.size());
    return frame;
}

bool validWalRecordHeaderAtV2(const std::vector<uint8_t>& bytes, size_t pos, WalRecordHeader& hdr,
                              bool allowCheckpoint) {
    if (pos + kWalRecordHeaderSize > bytes.size()) return false;
    if (memcmp(bytes.data() + pos, kWalV2RecordMagic, 8) != 0) return false;
    memcpy(&hdr, bytes.data() + pos, sizeof(hdr));
    if (hdr.flags != 0 || hdr.payloadLen > kMaxPayloadLen) return false;
    if (crc32(reinterpret_cast<const uint8_t*>(&hdr), 20) != hdr.headerCrc) return false;
    if (hdr.op == kWalOpAdd) {
        return hdr.payloadLen >= kMinPayloadLen && hdr.itemId != 0 &&
               hdr.itemId != (std::numeric_limits<uint32_t>::max)();
    }
    if (hdr.op == kWalOpRemove) {
        return hdr.payloadLen == 0 && hdr.itemId != 0 &&
               hdr.itemId != (std::numeric_limits<uint32_t>::max)();
    }
    if (allowCheckpoint && hdr.op == kWalOpCheckpoint) {
        return hdr.payloadLen == sizeof(WalCheckpointV2) && hdr.itemId == 0;
    }
    return false;
}

WalPrefixResult parseWalV2Prefix(const std::vector<uint8_t>& bytes, bool allowLegacyCheckpoint) {
    WalPrefixResult res;
    if (bytes.size() < kWalHeaderSize) return res;

    WalHeaderV2 h{};
    memcpy(&h, bytes.data(), sizeof(h));
    if (memcmp(h.magic, kWalV2HeaderMagic, 8) != 0 || h.version != kWalV2Version) return res;
    WalHeaderV2 copy = h;
    copy.headerCrc = 0;
    if (crc32(reinterpret_cast<const uint8_t*>(&copy), sizeof(copy)) != h.headerCrc) return res;

    // 合法空占位 WAL（baseGeneration == 0 且恰好 64 B）
    if (h.baseGeneration == 0) {
        if (bytes.size() == kWalHeaderSize && h.baseVaultId == 0 && h.baseSnapshotId == 0 &&
            h.baseContentHash == 0 && h.baseItemCount == 0 && h.baseNextId == 0) {
            res.kind = WalKind::Placeholder;
            res.header = h;
            res.complete = true;
            res.validPrefixBytes = kWalHeaderSize;
        }
        return res;
    }

    if (h.baseVaultId == 0 || h.baseSnapshotId == 0) return res;

    res.kind = WalKind::Valid;
    res.header = h;
    res.validPrefixBytes = kWalHeaderSize;

    size_t pos = kWalHeaderSize;
    uint32_t expectedSeq = 1;
    while (pos < bytes.size()) {
        WalRecordHeader hdr{};
        if (!validWalRecordHeaderAtV2(bytes, pos, hdr, allowLegacyCheckpoint)) break;
        if (hdr.seq != expectedSeq) break;
        const size_t frameSize = kWalRecordHeaderSize + hdr.payloadLen;
        if (pos + frameSize > bytes.size()) break;
        const uint8_t* payPtr = bytes.data() + pos + kWalRecordHeaderSize;
        const uint32_t actualCrc = hdr.payloadLen ? crc32(payPtr, hdr.payloadLen) : 0u;
        if (actualCrc != hdr.payloadCrc) break;

        ParsedWalRecord rec;
        rec.seq = hdr.seq;
        rec.op = static_cast<WalOp>(hdr.op);
        rec.itemId = hdr.itemId;
        if (rec.op == kWalOpAdd) {
            if (!decodeCompactPayload(payPtr, hdr.payloadLen, hdr.itemId, rec.item)) break;
            rec.payload.assign(payPtr, payPtr + hdr.payloadLen);
            ++res.businessRecords;
            if (hdr.itemId > res.maxSeenItemId) res.maxSeenItemId = hdr.itemId;
        } else if (rec.op == kWalOpRemove) {
            ++res.businessRecords;
            if (hdr.itemId > res.maxSeenItemId) res.maxSeenItemId = hdr.itemId;
        }
        res.records.push_back(std::move(rec));
        res.maxSeq = hdr.seq;
        pos += frameSize;
        res.validPrefixBytes = pos;
        if (expectedSeq == (std::numeric_limits<uint32_t>::max)()) break;
        ++expectedSeq;
    }

    res.complete = (pos == bytes.size());
    return res;
}

}  // namespace gdia::store_detail
