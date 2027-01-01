#include "platform/item_codec.h"
#include "platform/log.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_set>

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

}  // namespace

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

}  // namespace gdia::store_detail
