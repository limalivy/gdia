#pragma once
// 主档与本机检索库共享的单件编码及内容标识。编码与既有 GSV2 / WAL 一致。
#include "core/item.h"

namespace gdia::store_detail {
inline constexpr size_t kMinPayloadLen = 8;
inline constexpr size_t kMaxPayloadLen = 4096;
inline constexpr size_t kMaxStrV2 = 255;

struct Hash128 {
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    bool operator==(const Hash128& o) const { return h1 == o.h1 && h2 == o.h2; }
    bool operator!=(const Hash128& o) const { return !(*this == o); }
};
uint32_t crc32Update(uint32_t state, const uint8_t* p, size_t n);
uint32_t crc32(const uint8_t* p, size_t n);
uint64_t splitMix64(uint64_t x);
Hash128 computeStrongHash128(const std::vector<uint8_t>& bytes);
bool validUnknownExtBytes(const std::vector<uint8_t>& ext);
bool encodeCompactPayload(const ItemRecord& r, std::vector<uint8_t>& out);
bool decodeCompactPayload(const uint8_t* p, size_t len, uint32_t itemId, ItemRecord& out);
std::string extractIagdIdentity(const ItemRecord& r);
}  // namespace gdia::store_detail
