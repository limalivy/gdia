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

// RAII 批写守卫：确保仅在 beginBatch() 实际开启时成对调用一次 endBatch()，
// 杜绝早退分支遗漏或未开启时误调。
class WriteBatchGuard {
public:
    explicit WriteBatchGuard(bool enable = true) : active_(enable && beginBatch()) {}
    ~WriteBatchGuard() { finish(); }

    WriteBatchGuard(const WriteBatchGuard&) = delete;
    WriteBatchGuard& operator=(const WriteBatchGuard&) = delete;

    bool active() const { return active_; }

    bool finish() {
        if (!active_) return true;
        active_ = false;
        return endBatch();
    }

private:
    bool active_ = false;
};

}  // namespace gdia::steam_cloud
