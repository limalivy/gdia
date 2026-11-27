#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gdia::steam_cloud {

constexpr size_t kMaxBytes = 100u * 1024u * 1024u;

enum class Status { Disabled, Ready, Unavailable };

Status connect(uint64_t& account);
bool enabled();
// 文件确实不存在时成功并返回空内容，其他读失败返回 false。
bool read(std::vector<uint8_t>& bytes);
bool write(const std::vector<uint8_t>& bytes);

}  // namespace gdia::steam_cloud
