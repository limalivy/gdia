#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gdia::steam_cloud {

constexpr size_t kMaxBytes = 100u * 1024u * 1024u;
constexpr char kMainFile[] = "gdib/items.gsv";
constexpr char kWalFile[] = "gdib/items.wal";
constexpr char kMigrationMetaFile[] = "gdib/migration.meta";
// 旧版 GDIA（origin/main v1 及开发版）只读迁移源与禁写墓碑键
constexpr char kLegacyMainFile[] = "gdia/items.gsv";
constexpr char kLegacyWalFile[] = "gdia/items.wal";

enum class Status { Disabled, Ready, Unavailable };

Status connect(uint64_t& account);
bool enabled();
// 文件确实不存在时成功并返回空内容，其他读失败返回 false。
bool readFile(const char* name, std::vector<uint8_t>& bytes);
bool writeFile(const char* name, const std::vector<uint8_t>& bytes);
// 返回 Steam Remote Storage 中该文件的 Unix 秒时间戳；接口缺失或文件不存在返回 0。
int64_t fileTimestamp(const char* name);
bool beginBatch();
bool endBatch();

}  // namespace gdia::steam_cloud
