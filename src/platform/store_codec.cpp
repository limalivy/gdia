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

constexpr uint8_t kCtrlPickupUpperGuid = 0x7Fu;

// GSV2 规范固化的只读静态路径前缀表（永久冻结索引，0x7F 留给 pickup:{GUID}）
constexpr const char* kStaticPrefixes[] = {
    "",                                                 // 0x00: 无前缀兜底
    "records/",                                         // 0x01
    "records/items/",                                   // 0x02
    "records/items/lootaffixes/",                       // 0x03
    "records/items/lootaffixes/prefix/",                // 0x04
    "records/items/lootaffixes/suffix/",                // 0x05
    "records/items/lootaffixes/crafting/",              // 0x06
    "records/items/lootaffixes/completionrelics/",      // 0x07
    "records/items/lootaffixes/ascended/",              // 0x08
    "records/items/lootaffixes/ascended/mastery/",      // 0x09
    "records/items/lootaffixes/prefixunique/",          // 0x0A
    "records/items/lootaffixes/suffixunique/",          // 0x0B
    "records/items/gearweapons/",                       // 0x0C
    "records/items/gearweapons/melee2h/",               // 0x0D
    "records/items/gearweapons/focus/",                 // 0x0E
    "records/items/gearweapons/shields/",               // 0x0F
    "records/items/gearweapons/caster/",                // 0x10
    "records/items/gearweapons/guns2h/",                // 0x11
    "records/items/gearweapons/guns1h/",                // 0x12
    "records/items/gearweapons/swords1h/",              // 0x13
    "records/items/gearweapons/axe1h/",                 // 0x14
    "records/items/gearweapons/blunt1h/",               // 0x15
    "records/items/gearaccessories/",                   // 0x16
    "records/items/gearaccessories/medals/",            // 0x17
    "records/items/gearaccessories/necklaces/",         // 0x18
    "records/items/gearaccessories/rings/",             // 0x19
    "records/items/gearaccessories/waist/",             // 0x1A
    "records/items/gearshoulders/",                     // 0x1B
    "records/items/gearhead/",                          // 0x1C
    "records/items/gearrelic/",                         // 0x1D
    "records/items/geartorso/",                         // 0x1E
    "records/items/gearlegs/",                          // 0x1F
    "records/items/gearfeet/",                          // 0x20
    "records/items/gearhands/",                         // 0x21
    "records/items/upgraded/",                          // 0x22
    "records/items/upgraded/gearweapons/",              // 0x23
    "records/items/upgraded/gearweapons/melee2h/",      // 0x24
    "records/items/upgraded/gearweapons/shields/",      // 0x25
    "records/items/upgraded/gearweapons/focus/",        // 0x26
    "records/items/upgraded/gearweapons/caster/",       // 0x27
    "records/items/upgraded/gearweapons/swords1h/",     // 0x28
    "records/items/upgraded/gearweapons/axe1h/",        // 0x29
    "records/items/upgraded/gearweapons/blunt1h/",      // 0x2A
    "records/items/upgraded/gearweapons/guns1h/",       // 0x2B
    "records/items/upgraded/gearweapons/guns2h/",       // 0x2C
    "records/items/upgraded/gearaccessories/",          // 0x2D
    "records/items/upgraded/gearaccessories/medals/",   // 0x2E
    "records/items/upgraded/gearaccessories/necklaces/",// 0x2F
    "records/items/upgraded/gearaccessories/rings/",    // 0x30
    "records/items/upgraded/gearaccessories/waist/",    // 0x31
    "records/items/upgraded/gearshoulders/",            // 0x32
    "records/items/upgraded/gearhead/",                 // 0x33
    "records/items/upgraded/geartorso/",                // 0x34
    "records/items/upgraded/gearlegs/",                 // 0x35
    "records/items/upgraded/gearfeet/",                 // 0x36
    "records/items/upgraded/gearhands/",                // 0x37
    "records/items/awakened/",                          // 0x38
    "records/items/awakened/gearweapons/",              // 0x39
    "records/items/awakened/gearaccessories/",          // 0x3A
    "records/items/materia/",                           // 0x3B
    "records/items/enchantments/",                      // 0x3C
    "records/items/faction/",                           // 0x3D
    "records/items/misc/",                              // 0x3E
    "records/endlessdungeon/items/",                    // 0x3F
    "records/storyelements/",                           // 0x40
    "pickup:",                                          // 0x41
};
constexpr size_t kStaticPrefixCount = sizeof(kStaticPrefixes) / sizeof(kStaticPrefixes[0]);
static_assert(kStaticPrefixCount <= kCtrlPickupUpperGuid, "静态前缀表不得占用 0x7F 特殊控制字节");

enum FieldBit : uint32_t {
    kBitPrefixRecord     = 1u << 0,
    kBitSuffixRecord     = 1u << 1,
    kBitCloudId          = 1u << 2,
    kBitModifierRecord   = 1u << 3,
    kBitRelicBonus       = 1u << 4,
    kBitRawFlags         = 1u << 5,
    kBitAscendant1       = 1u << 6,
    kBitSeedRerolls      = 1u << 7,
    kBitRelicSeed        = 1u << 8,
    kBitMateriaRecord    = 1u << 9,
    kBitVar1             = 1u << 10,
    kBitTransmuteRecord  = 1u << 11,
    kBitStackSize        = 1u << 12,
    kBitAffixRerolls     = 1u << 13,
    kBitEnchantmentRec   = 1u << 14,
    kBitEnchantmentSeed  = 1u << 15,
    kBitEnchantmentLevel = 1u << 16,
    kBitAscendant2       = 1u << 17,
    kBitMateriaCombines  = 1u << 18,
    kBitPrefixRarity     = 1u << 19,
    kBitMod              = 1u << 20,
    kBitReserved0        = 1u << 21,
    kBitReserved1        = 1u << 22,
    kBitReservedMask     = 0x7F800000u,
    kBitHasExtension     = 1u << 31,
};

void putU32Le(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
}

void putVarU32(std::vector<uint8_t>& v, uint32_t x) {
    while (x >= 0x80u) {
        v.push_back(static_cast<uint8_t>((x & 0x7Fu) | 0x80u));
        x >>= 7;
    }
    v.push_back(static_cast<uint8_t>(x));
}

void putVarU64(std::vector<uint8_t>& v, uint64_t x) {
    while (x >= 0x80ULL) {
        v.push_back(static_cast<uint8_t>((x & 0x7FULL) | 0x80ULL));
        x >>= 7;
    }
    v.push_back(static_cast<uint8_t>(x));
}

bool parseUpperHexNibble(char c, uint8_t& out) {
    if (c >= '0' && c <= '9') { out = static_cast<uint8_t>(c - '0'); return true; }
    if (c >= 'A' && c <= 'F') { out = static_cast<uint8_t>(c - 'A' + 10); return true; }
    return false;
}

bool tryEncodePickupUpperGuid(std::string_view sv, uint8_t out[16]) {
    if (sv.size() != 45 || sv.substr(0, 8) != "pickup:{" || sv[44] != '}') return false;
    if (sv[16] != '-' || sv[21] != '-' || sv[26] != '-' || sv[31] != '-') return false;
    static constexpr uint8_t kHexOffsets[16] = {8, 10, 12, 14, 17, 19, 22, 24, 27, 29, 32, 34, 36, 38, 40, 42};
    for (int i = 0; i < 16; ++i) {
        uint8_t hi = 0, lo = 0;
        if (!parseUpperHexNibble(sv[kHexOffsets[i]], hi) ||
            !parseUpperHexNibble(sv[kHexOffsets[i] + 1], lo))
            return false;
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return true;
}

std::string decodePickupUpperGuid(const uint8_t in[16]) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out = "pickup:{";
    out.reserve(45);
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out.push_back('-');
        out.push_back(kHex[(in[i] >> 4) & 0xFu]);
        out.push_back(kHex[in[i] & 0xFu]);
    }
    out.push_back('}');
    return out;
}

bool putCompactStr(std::vector<uint8_t>& v, const std::string& s) {
    if (s.size() > kMaxStrV2) {
        logf("STORE 字段超长（%zu > %zu）：%s", s.size(), kMaxStrV2, s.substr(0, 40).c_str());
        return false;
    }
    std::string_view sv(s);
    uint8_t guid[16];
    if (tryEncodePickupUpperGuid(sv, guid)) {
        v.push_back(kCtrlPickupUpperGuid);
        v.insert(v.end(), guid, guid + 16);
        return true;
    }
    uint8_t ctrl = 0;
    if (sv.size() >= 4 && sv.substr(sv.size() - 4) == ".dbr") {
        ctrl |= 0x80u;
        sv.remove_suffix(4);
    }
    size_t bestIdx = 0;
    size_t bestLen = 0;
    for (size_t i = 1; i < kStaticPrefixCount; ++i) {
        const std::string_view pref(kStaticPrefixes[i]);
        if (pref.size() > bestLen && sv.size() >= pref.size() && sv.substr(0, pref.size()) == pref) {
            bestIdx = i;
            bestLen = pref.size();
        }
    }
    ctrl |= static_cast<uint8_t>(bestIdx & 0x7Fu);
    sv.remove_prefix(bestLen);
    if (sv.size() > 255) return false;
    v.push_back(ctrl);
    v.push_back(static_cast<uint8_t>(sv.size()));
    v.insert(v.end(), sv.begin(), sv.end());
    return true;
}

struct CompactRd {
    const uint8_t* p;
    size_t left;
    bool ok = true;

    uint32_t u32Fixed() {
        if (left < 4) { ok = false; return 0; }
        uint32_t x = 0;
        memcpy(&x, p, 4);
        p += 4;
        left -= 4;
        return x;
    }
    uint32_t varU32() {
        uint32_t res = 0;
        int shift = 0;
        for (int i = 0; i < 5; ++i) {
            if (left < 1) { ok = false; return 0; }
            const uint8_t b = *p++;
            --left;
            if (i == 4 && (b & 0xF0u) != 0) { ok = false; return 0; }
            res |= static_cast<uint32_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) return res;
            shift += 7;
        }
        ok = false;
        return 0;
    }
    uint64_t varU64() {
        uint64_t res = 0;
        int shift = 0;
        for (int i = 0; i < 10; ++i) {
            if (left < 1) { ok = false; return 0; }
            const uint8_t b = *p++;
            --left;
            if (i == 9 && (b & 0xFEu) != 0) { ok = false; return 0; }
            res |= static_cast<uint64_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0) return res;
            shift += 7;
        }
        ok = false;
        return 0;
    }
    std::string compactStr() {
        if (left < 1) { ok = false; return {}; }
        const uint8_t ctrl = *p++;
        --left;
        if (ctrl == kCtrlPickupUpperGuid) {
            if (left < 16) { ok = false; return {}; }
            std::string out = decodePickupUpperGuid(p);
            p += 16;
            left -= 16;
            return out;
        }
        if (left < 1) { ok = false; return {}; }
        const uint8_t bodyLen = *p++;
        --left;
        const size_t prefIdx = ctrl & 0x7Fu;
        const bool hasDbr = (ctrl & 0x80u) != 0;
        if (prefIdx >= kStaticPrefixCount || left < bodyLen) { ok = false; return {}; }
        const std::string_view pref(kStaticPrefixes[prefIdx]);
        const size_t total = pref.size() + bodyLen + (hasDbr ? 4u : 0u);
        if (total > kMaxStrV2) { ok = false; return {}; }
        std::string out;
        out.reserve(total);
        out.append(pref.data(), pref.size());
        out.append(reinterpret_cast<const char*>(p), bodyLen);
        if (hasDbr) out.append(".dbr", 4);
        p += bodyLen;
        left -= bodyLen;
        return out;
    }
};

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

void CompactPayloadTable::finalizeSorted() {
    bool strictlySorted = true;
    for (size_t i = 1; i < slots.size(); ++i) {
        if (slots[i].id <= slots[i - 1].id) {
            strictlySorted = false;
            break;
        }
    }
    if (strictlySorted) return;
    std::stable_sort(slots.begin(), slots.end(),
                     [](const Slot& a, const Slot& b) { return a.id < b.id; });
    size_t w = 0;
    for (size_t i = 0; i < slots.size(); ++i) {
        if (w > 0 && slots[w - 1].id == slots[i].id) slots[w - 1] = slots[i];
        else slots[w++] = slots[i];
    }
    slots.resize(w);
}

// ---------------------------------------------------------------- 校验、摘要与随机 ID

uint32_t crc32Update(uint32_t state, const uint8_t* p, size_t n) {
    struct CrcTable {
        uint32_t t[8][256]{};
    };
    static const CrcTable kTable = []() {
        CrcTable tbl{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            tbl.t[0][i] = c;
        }
        for (int t = 1; t < 8; ++t)
            for (uint32_t i = 0; i < 256; ++i)
                tbl.t[t][i] = (tbl.t[t - 1][i] >> 8) ^ tbl.t[0][tbl.t[t - 1][i] & 0xFF];
        return tbl;
    }();
    const auto& table = kTable.t;
    uint32_t c = state;
    while (n >= 8) {
        uint32_t lo = 0, hi = 0;
        memcpy(&lo, p, 4);
        memcpy(&hi, p + 4, 4);
        c ^= lo;
        c = table[7][c & 0xFF] ^ table[6][(c >> 8) & 0xFF] ^ table[5][(c >> 16) & 0xFF] ^
            table[4][c >> 24] ^ table[3][hi & 0xFF] ^ table[2][(hi >> 8) & 0xFF] ^
            table[1][(hi >> 16) & 0xFF] ^ table[0][hi >> 24];
        p += 8;
        n -= 8;
    }
    while (n--) c = table[0][(c ^ *p++) & 0xFF] ^ (c >> 8);
    return c;
}

uint32_t crc32(const uint8_t* p, size_t n) {
    return crc32Update(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

uint64_t splitMix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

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

Hash128 computeStrongHash128(const std::vector<uint8_t>& bytes) {
    uint64_t a = 0xCBF29CE484222325ULL ^ splitMix64(bytes.size());
    uint64_t b = 0x9E3779B97F4A7C15ULL ^ splitMix64(bytes.size() ^ 0xA5A5A5A5A5A5A5A5ULL);
    size_t i = 0;
    while (i + 8 <= bytes.size()) {
        uint64_t w = 0;
        memcpy(&w, bytes.data() + i, 8);
        a ^= splitMix64(w + i);
        a *= 0x100000001B3ULL;
        b ^= splitMix64(w ^ (b >> 17) ^ static_cast<uint64_t>(i * 0x9E3779B9ULL));
        b = (b << 29) | (b >> 35);
        i += 8;
    }
    for (; i < bytes.size(); ++i) {
        a ^= bytes[i];
        a *= 0x100000001B3ULL;
        b ^= splitMix64(static_cast<uint64_t>(bytes[i]) + (i << 8));
    }
    const uint32_t c = crc32(bytes.data(), bytes.size());
    return {splitMix64(a ^ c), splitMix64(b ^ (static_cast<uint64_t>(c) << 32) ^ bytes.size())};
}

uint64_t computeContentHash(const std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>>& ordered) {
    uint64_t h = 0xCBF29CE484222325ULL;
    auto mixBytes = [&h](const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 0x100000001B3ULL;
        }
    };
    const uint64_t count = ordered.size();
    mixBytes(reinterpret_cast<const uint8_t*>(&count), sizeof(count));
    for (const auto& entry : ordered) {
        const uint32_t id = entry.first;
        const uint32_t len = static_cast<uint32_t>(entry.second->size());
        mixBytes(reinterpret_cast<const uint8_t*>(&id), sizeof(id));
        mixBytes(reinterpret_cast<const uint8_t*>(&len), sizeof(len));
        if (len > 0) mixBytes(entry.second->data(), len);
        h = splitMix64(h);
    }
    return splitMix64(h ^ 0x4753563248415348ULL);
}

uint64_t computeContentHashFromMap(const std::unordered_map<uint32_t, std::vector<uint8_t>>& items) {
    std::vector<std::pair<uint32_t, const std::vector<uint8_t>*>> ordered;
    ordered.reserve(items.size());
    for (const auto& kv : items) ordered.emplace_back(kv.first, &kv.second);
    std::sort(ordered.begin(), ordered.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return computeContentHash(ordered);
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

// ---------------------------------------------------------------- GSV2 紧凑载荷编解码

bool validUnknownExtBytes(const std::vector<uint8_t>& ext) {
    if (ext.empty()) return true;
    CompactRd rd{ext.data(), ext.size()};
    while (rd.left > 0 && rd.ok) {
        rd.varU32();
        const uint32_t len = rd.varU32();
        if (!rd.ok || len > rd.left) return false;
        rd.p += len;
        rd.left -= len;
    }
    return rd.ok && rd.left == 0;
}

bool encodeCompactPayload(const ItemRecord& r, std::vector<uint8_t>& v) {
    v.clear();
    if (r.baseRecord.empty()) return false;
    if (!validUnknownExtBytes(r.unknownExt)) return false;

    const uint32_t flags = (r.rawFlags & ~1u) | (r.hardcore ? 1u : 0u);
    uint32_t mask = 0;
    if (!r.prefixRecord.empty()) mask |= kBitPrefixRecord;
    if (!r.suffixRecord.empty()) mask |= kBitSuffixRecord;
    if (!r.cloudId.empty()) mask |= kBitCloudId;
    if (!r.modifierRecord.empty()) mask |= kBitModifierRecord;
    if (!r.relicBonus.empty()) mask |= kBitRelicBonus;
    if (flags != 0) mask |= kBitRawFlags;
    if (!r.ascendant1.empty()) mask |= kBitAscendant1;
    if (r.seedRerolls != 0) mask |= kBitSeedRerolls;
    if (r.relicSeed != 0) mask |= kBitRelicSeed;
    if (!r.materiaRecord.empty()) mask |= kBitMateriaRecord;
    if (r.var1 != 0) mask |= kBitVar1;
    if (!r.transmuteRecord.empty()) mask |= kBitTransmuteRecord;
    if (r.stackSize != 1) mask |= kBitStackSize;
    if (r.affixRerolls != 0) mask |= kBitAffixRerolls;
    if (!r.enchantmentRecord.empty()) mask |= kBitEnchantmentRec;
    if (r.enchantmentSeed != 0) mask |= kBitEnchantmentSeed;
    if (r.enchantmentLevel != 0) mask |= kBitEnchantmentLevel;
    if (!r.ascendant2.empty()) mask |= kBitAscendant2;
    if (r.materiaCombines != 0) mask |= kBitMateriaCombines;
    if (r.prefixRarity != 0) mask |= kBitPrefixRarity;
    if (!r.mod.empty()) mask |= kBitMod;
    if (r.reserved0 != 0) mask |= kBitReserved0;
    if (r.reserved1 != 0) mask |= kBitReserved1;
    if (!r.unknownExt.empty()) mask |= kBitHasExtension;

    v.reserve(128);
    putVarU32(v, mask);
    putU32Le(v, r.seed);
    putVarU64(v, r.timeMs);
    if (!putCompactStr(v, r.baseRecord)) return false;

    if (mask & kBitPrefixRecord) { if (!putCompactStr(v, r.prefixRecord)) return false; }
    if (mask & kBitSuffixRecord) { if (!putCompactStr(v, r.suffixRecord)) return false; }
    if (mask & kBitCloudId) { if (!putCompactStr(v, r.cloudId)) return false; }
    if (mask & kBitModifierRecord) { if (!putCompactStr(v, r.modifierRecord)) return false; }
    if (mask & kBitRelicBonus) { if (!putCompactStr(v, r.relicBonus)) return false; }
    if (mask & kBitRawFlags) putVarU32(v, flags);
    if (mask & kBitAscendant1) { if (!putCompactStr(v, r.ascendant1)) return false; }
    if (mask & kBitSeedRerolls) putVarU32(v, r.seedRerolls);
    if (mask & kBitRelicSeed) putU32Le(v, r.relicSeed);
    if (mask & kBitMateriaRecord) { if (!putCompactStr(v, r.materiaRecord)) return false; }
    if (mask & kBitVar1) putVarU32(v, r.var1);
    if (mask & kBitTransmuteRecord) { if (!putCompactStr(v, r.transmuteRecord)) return false; }
    if (mask & kBitStackSize) putVarU32(v, r.stackSize);
    if (mask & kBitAffixRerolls) putVarU32(v, r.affixRerolls);
    if (mask & kBitEnchantmentRec) { if (!putCompactStr(v, r.enchantmentRecord)) return false; }
    if (mask & kBitEnchantmentSeed) putU32Le(v, r.enchantmentSeed);
    if (mask & kBitEnchantmentLevel) putVarU32(v, r.enchantmentLevel);
    if (mask & kBitAscendant2) { if (!putCompactStr(v, r.ascendant2)) return false; }
    if (mask & kBitMateriaCombines) putVarU32(v, r.materiaCombines);
    if (mask & kBitPrefixRarity) putVarU32(v, r.prefixRarity);
    if (mask & kBitMod) { if (!putCompactStr(v, r.mod)) return false; }
    if (mask & kBitReserved0) putVarU32(v, r.reserved0);
    if (mask & kBitReserved1) putVarU32(v, r.reserved1);
    if (mask & kBitHasExtension) v.insert(v.end(), r.unknownExt.begin(), r.unknownExt.end());

    if (v.size() < kMinPayloadLen || v.size() > kMaxPayloadLen) {
        logf("STORE 载荷长度越界（%zu，范围 [%zu, %zu]）", v.size(), kMinPayloadLen, kMaxPayloadLen);
        return false;
    }
    return true;
}

bool decodeCompactPayload(const uint8_t* p, size_t len, uint32_t itemId, ItemRecord& r) {
    if (len < kMinPayloadLen || len > kMaxPayloadLen) return false;
    CompactRd rd{p, len};
    r = ItemRecord{};
    r.id = itemId;
    r.stackSize = 1;
    const uint32_t mask = rd.varU32();
    if (!rd.ok || (mask & kBitReservedMask) != 0) return false;

    r.seed = rd.u32Fixed();
    r.timeMs = rd.varU64();
    r.baseRecord = rd.compactStr();
    if (!rd.ok || r.baseRecord.empty()) return false;

    if (mask & kBitPrefixRecord) r.prefixRecord = rd.compactStr();
    if (mask & kBitSuffixRecord) r.suffixRecord = rd.compactStr();
    if (mask & kBitCloudId) r.cloudId = rd.compactStr();
    if (mask & kBitModifierRecord) r.modifierRecord = rd.compactStr();
    if (mask & kBitRelicBonus) r.relicBonus = rd.compactStr();
    if (mask & kBitRawFlags) {
        r.rawFlags = rd.varU32();
        r.hardcore = (r.rawFlags & 1u) != 0;
    }
    if (mask & kBitAscendant1) r.ascendant1 = rd.compactStr();
    if (mask & kBitSeedRerolls) r.seedRerolls = rd.varU32();
    if (mask & kBitRelicSeed) r.relicSeed = rd.u32Fixed();
    if (mask & kBitMateriaRecord) r.materiaRecord = rd.compactStr();
    if (mask & kBitVar1) r.var1 = rd.varU32();
    if (mask & kBitTransmuteRecord) r.transmuteRecord = rd.compactStr();
    if (mask & kBitStackSize) r.stackSize = rd.varU32();
    if (mask & kBitAffixRerolls) r.affixRerolls = rd.varU32();
    if (mask & kBitEnchantmentRec) r.enchantmentRecord = rd.compactStr();
    if (mask & kBitEnchantmentSeed) r.enchantmentSeed = rd.u32Fixed();
    if (mask & kBitEnchantmentLevel) r.enchantmentLevel = rd.varU32();
    if (mask & kBitAscendant2) r.ascendant2 = rd.compactStr();
    if (mask & kBitMateriaCombines) r.materiaCombines = rd.varU32();
    if (mask & kBitPrefixRarity) r.prefixRarity = rd.varU32();
    if (mask & kBitMod) r.mod = rd.compactStr();
    if (mask & kBitReserved0) r.reserved0 = rd.varU32();
    if (mask & kBitReserved1) r.reserved1 = rd.varU32();
    if (!rd.ok) return false;

    if (mask & kBitHasExtension) {
        if (rd.left == 0) return false;
        const uint8_t* extStart = rd.p;
        const size_t extLen = rd.left;
        while (rd.left > 0 && rd.ok) {
            rd.varU32();
            const uint32_t tlvLen = rd.varU32();
            if (!rd.ok || tlvLen > rd.left) return false;
            rd.p += tlvLen;
            rd.left -= tlvLen;
        }
        if (!rd.ok || rd.left != 0) return false;
        r.unknownExt.assign(extStart, extStart + extLen);
    }
    return rd.ok && rd.left == 0;
}

std::string extractIagdIdentity(const ItemRecord& r) {
    CompactRd rd{r.unknownExt.data(), r.unknownExt.size()};
    while (rd.left) {
        const auto tag = rd.varU32();
        const auto len = rd.varU32();
        if (!rd.ok || len > rd.left) return {};
        if (tag == 0x49414744u && len == 36) return std::string(reinterpret_cast<const char*>(rd.p), 32);
        rd.p += len;
        rd.left -= len;
    }
    return {};
}

// ---------------------------------------------------------------- GSV2 帧与主档编解码

uint32_t computeFramePayCrc(uint32_t itemId, const uint8_t* data, size_t len) {
    const Gsv2FrameHeader hdr = makeFrameHeader(itemId, static_cast<uint16_t>(len));
    uint32_t st = crc32Update(0xFFFFFFFFu, reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr));
    if (len > 0 && data) st = crc32Update(st, data, len);
    return st ^ 0xFFFFFFFFu;
}

uint32_t computeFramePayCrc(uint32_t itemId, const std::vector<uint8_t>& payload) {
    return computeFramePayCrc(itemId, payload.data(), payload.size());
}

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
        const uint32_t payCrc = computeFramePayCrc(e.first, *e.second);
        t.appendRaw(e.first, e.second->data(), static_cast<uint16_t>(e.second->size()), payCrc);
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
            out.appendRaw(s.id, base.dataOf(s), s.length, s.payCrc);
        } else if (bi < base.slots.size() && base.slots[bi].id == walSorted[wi].first) {
            ++bi;
            const auto& w = walSorted[wi++];
            const uint32_t payCrc = computeFramePayCrc(w.first, *w.second);
            out.appendRaw(w.first, w.second->data(), static_cast<uint16_t>(w.second->size()), payCrc);
        } else {
            const auto& w = walSorted[wi++];
            const uint32_t payCrc = computeFramePayCrc(w.first, *w.second);
            out.appendRaw(w.first, w.second->data(), static_cast<uint16_t>(w.second->size()), payCrc);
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
        res.payloads.appendRaw(fh.itemId, payPtr, fh.payLen, storedCrc);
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
