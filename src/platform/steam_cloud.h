#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gdia::steam_cloud {

constexpr size_t kMaxBytes = 100u * 1024u * 1024u;

enum class Status { Disabled, Ready, Unavailable };
enum class ReadResult : uint8_t { Ok, Missing, IoError };

Status connect(uint64_t& account);
bool enabled();
// 必须先检查 FileExists：不存在返回 Missing；存在且为 0 字节返回 Ok（空字节数组）；读失败或超限返回 IoError。
ReadResult readFile(const char* name, std::vector<uint8_t>& bytes);
// 阶段 0 实机已验证：游戏内开云而 Steam 关同步时原生 FileWrite 仍可正常读写本机 Steam 目录，
// 因此不再按 enabled() 阻断写入，仅把关闭同步作为非阻塞提示 [W113]。
bool writeFile(const char* name, const std::vector<uint8_t>& bytes);
bool getQuota(uint64_t& totalBytes, uint64_t& availableBytes);
bool beginBatch();
bool endBatch();

}  // namespace gdia::steam_cloud
