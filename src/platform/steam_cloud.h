#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gdia::steam_cloud {

constexpr size_t kMaxBytes = 100u * 1024u * 1024u;
constexpr char kMainFile[] = "gdia/items.gsv";
constexpr char kWalFile[] = "gdia/items.wal";

enum class Status { Disabled, Ready, Unavailable };

Status connect(uint64_t& account);
bool enabled();
// 文件确实不存在时成功并返回空内容，其他读失败返回 false。
bool readFile(const char* name, std::vector<uint8_t>& bytes);
bool writeFile(const char* name, const std::vector<uint8_t>& bytes);
bool beginBatch();
bool endBatch();

}  // namespace gdia::steam_cloud
