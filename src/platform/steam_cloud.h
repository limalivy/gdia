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

// RAII 批写守卫：确保仅在 beginBatch() 实际开启时成对调用一次 endBatch()。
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
