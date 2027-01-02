// 存储后端适配与装配工厂：全仓库唯一区分本地磁盘与 Steam Remote Storage 的底层模块。
// 本地与云端均向上层 VaultEngine 提供完全相同的 4 个键值原语，绝不暴露 isSteam()。
#include "platform/store_internal.h"

#include <windows.h>

#include <cstdio>

#include "platform/log.h"
#include "platform/steam_cloud.h"
#include "platform/win_fs.h"

namespace gdia::store_detail {
namespace {

struct ScopedLibraryLock {
    HANDLE handle = INVALID_HANDLE_VALUE;

    ScopedLibraryLock() = default;
    explicit ScopedLibraryLock(HANDLE h) : handle(h) {}
    ~ScopedLibraryLock() { release(); }

    ScopedLibraryLock(const ScopedLibraryLock&) = delete;
    ScopedLibraryLock& operator=(const ScopedLibraryLock&) = delete;
    ScopedLibraryLock(ScopedLibraryLock&& other) noexcept : handle(other.handle) {
        other.handle = INVALID_HANDLE_VALUE;
    }
    ScopedLibraryLock& operator=(ScopedLibraryLock&& other) noexcept {
        if (this != &other) {
            release();
            handle = other.handle;
            other.handle = INVALID_HANDLE_VALUE;
        }
        return *this;
    }

    void release() {
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    }
    bool valid() const { return handle != INVALID_HANDLE_VALUE; }
};

HANDLE acquireLibraryLock(const std::string& lockPath) {
    const std::wstring wlock = toWidePath(lockPath);
    if (wlock.empty()) return INVALID_HANDLE_VALUE;
    HANDLE h = CreateFileW(wlock.c_str(), GENERIC_READ | GENERIC_WRITE,
                           0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED && clearReadOnlyAttr(wlock)) {
        logf("STORE 检测到库锁文件带有只读属性，已自动清理并重试：%s", lockPath.c_str());
        h = CreateFileW(wlock.c_str(), GENERIC_READ | GENERIC_WRITE,
                        0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    return h;
}

class LocalFsBackend final : public IVaultBackend {
public:
    LocalFsBackend(std::string dir, ScopedLibraryLock lock)
        : dir_(std::move(dir)), lock_(std::move(lock)) {
        meta_.logName = "Local";
        meta_.cacheDir = dir_;
        meta_.importTag = "local";
    }

    const BackendMeta& meta() const override { return meta_; }

    std::string describeKey(const char* key) const override {
        return dir_ + "\\" + (key ? key : "");
    }

    ReadStatus readKey(const char* key, std::vector<uint8_t>& out) override {
        out.clear();
        if (!key || !key[0]) return ReadStatus::IoError;
#if GDIB_DEBUG_TRACE
        const auto t0 = PerfClock::now();
#endif
        const std::wstring wpath = toWidePath(dir_ + "\\" + key);
        if (wpath.empty()) return ReadStatus::IoError;
        HANDLE file = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const ReadStatus st = isMissingWinError(GetLastError()) ? ReadStatus::Missing : ReadStatus::IoError;
            GDIB_TRACE("BACKEND", "Local readKey key=%s status=%d err=%lu (%.3fms)",
                       key, static_cast<int>(st), GetLastError(), perfMs(PerfClock::now() - t0));
            return st;
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
            static_cast<uint64_t>(size.QuadPart) > kMaxVaultFileBytes) {
            CloseHandle(file);
            GDIB_TRACE("BACKEND", "Local readKey key=%s invalidSize (%.3fms)", key, perfMs(PerfClock::now() - t0));
            return ReadStatus::IoError;
        }
        // 0 字节存在文件返回 Ok(空)，交由上层按单个损坏槽静默回退，避免误判整库只读。
        if (size.QuadPart == 0) {
            CloseHandle(file);
            GDIB_TRACE("BACKEND", "Local readKey key=%s size=0 (%.3fms)", key, perfMs(PerfClock::now() - t0));
            return ReadStatus::Ok;
        }
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        const bool ok = ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) &&
                        got == out.size();
        CloseHandle(file);
        if (!ok) {
            out.clear();
            GDIB_TRACE("BACKEND", "Local readKey key=%s readFailed (%.3fms)", key, perfMs(PerfClock::now() - t0));
            return ReadStatus::IoError;
        }
        GDIB_TRACE("BACKEND", "Local readKey key=%s bytes=%zu (%.3fms)", key, out.size(),
                   perfMs(PerfClock::now() - t0));
        return ReadStatus::Ok;
    }

    bool writeKey(const char* key, const std::vector<uint8_t>& bytes) override {
        if (!key || !key[0] || bytes.empty() || bytes.size() > kMaxVaultFileBytes) return false;
#if GDIB_DEBUG_TRACE
        const auto t0 = PerfClock::now();
#endif
        const std::wstring wpath = toWidePath(dir_ + "\\" + key);
        const std::wstring wtmp = toWidePath(dir_ + "\\" + key + ".tmp");
        if (wpath.empty() || wtmp.empty()) return false;
        // 先写同目录 .tmp 并完整刷盘，再以 MoveFileExW 替换正式槽，避免刷盘失败或半写残片污染目标槽。
        HANDLE file = CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED && clearReadOnlyAttr(wtmp)) {
            file = CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
        if (file == INVALID_HANDLE_VALUE) {
            GDIB_TRACE("BACKEND", "Local writeKey key=%s openTmpFailed err=%lu (%.3fms)",
                       key, GetLastError(), perfMs(PerfClock::now() - t0));
            return false;
        }
        DWORD put = 0;
        const bool written = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &put, nullptr) &&
                             put == bytes.size() && FlushFileBuffers(file) != 0;
        CloseHandle(file);
        if (!written) {
            DeleteFileW(wtmp.c_str());
            GDIB_TRACE("BACKEND", "Local writeKey key=%s writeOrFlushFailed bytes=%zu (%.3fms)",
                       key, bytes.size(), perfMs(PerfClock::now() - t0));
            return false;
        }
        const bool moved = replaceDiskFile(wtmp, wpath);
        if (!moved) {
            DeleteFileW(wtmp.c_str());
            GDIB_TRACE("BACKEND", "Local writeKey key=%s replaceFailed err=%lu (%.3fms)",
                       key, GetLastError(), perfMs(PerfClock::now() - t0));
            return false;
        }
        GDIB_TRACE("BACKEND", "Local writeKey key=%s bytes=%zu ok (%.3fms)", key, bytes.size(),
                   perfMs(PerfClock::now() - t0));
        return true;
    }

private:
    std::string dir_;
    ScopedLibraryLock lock_;
    BackendMeta meta_;
};

class SteamRemoteBackend final : public IVaultBackend {
public:
    SteamRemoteBackend(uint64_t account, std::string cacheDir, bool cloudSyncOn, ScopedLibraryLock lock)
        : lock_(std::move(lock)), importTag_(std::to_string(account)) {
        meta_.logName = "Steam";
        meta_.cacheDir = std::move(cacheDir);
        meta_.importTag = importTag_;
        meta_.readError = StoreIssue::CloudRead;
        meta_.syncOff = !cloudSyncOn;
    }

    const BackendMeta& meta() const override { return meta_; }

    std::string describeKey(const char* key) const override {
        return std::string("steam://gdib/") + (key ? key : "");
    }

    ReadStatus readKey(const char* key, std::vector<uint8_t>& out) override {
        out.clear();
        if (!key || !key[0]) return ReadStatus::IoError;
#if GDIB_DEBUG_TRACE
        const auto t0 = PerfClock::now();
#endif
        const std::string full = std::string("gdib/") + key;
        const auto rc = steam_cloud::readFile(full.c_str(), out);
        GDIB_TRACE("BACKEND", "Steam readKey key=%s rc=%d bytes=%zu (%.3fms)",
                   full.c_str(), static_cast<int>(rc), out.size(), perfMs(PerfClock::now() - t0));
        if (rc == steam_cloud::ReadResult::Ok) return ReadStatus::Ok;
        if (rc == steam_cloud::ReadResult::Missing) return ReadStatus::Missing;
        return ReadStatus::IoError;
    }

    bool writeKey(const char* key, const std::vector<uint8_t>& bytes) override {
        if (!key || !key[0] || bytes.empty() || bytes.size() > kMaxVaultFileBytes) return false;
#if GDIB_DEBUG_TRACE
        const auto t0 = PerfClock::now();
#endif
        const std::string full = std::string("gdib/") + key;
        const bool ok = steam_cloud::writeFile(full.c_str(), bytes);
        GDIB_TRACE("BACKEND", "Steam writeKey key=%s bytes=%zu ok=%d (%.3fms)",
                   full.c_str(), bytes.size(), ok ? 1 : 0, perfMs(PerfClock::now() - t0));
        if (!ok) {
            uint64_t total = 0, avail = 0;
            if (steam_cloud::getQuota(total, avail)) {
                logf("STEAM 写入失败 key=%s size=%zu（可用配额 %llu / %llu 字节，云同步=%d）",
                     full.c_str(), bytes.size(), static_cast<unsigned long long>(avail),
                     static_cast<unsigned long long>(total), steam_cloud::enabled() ? 1 : 0);
            } else {
                logf("STEAM 写入失败 key=%s size=%zu（云同步=%d）",
                     full.c_str(), bytes.size(), steam_cloud::enabled() ? 1 : 0);
            }
        }
        return ok;
    }

    bool beginBatch() override { return steam_cloud::beginBatch(); }
    bool endBatch() override { return steam_cloud::endBatch(); }

private:
    ScopedLibraryLock lock_;
    std::string importTag_;
    BackendMeta meta_;
};

}  // namespace

BackendOpenResult createVaultBackend(const std::string& root, GameCloudState cloudState) {
    BackendOpenResult res;
    if (root.empty()) {
        res.issue = StoreIssue::MissingRoot;
        return res;
    }

    if (cloudState == GameCloudState::Unknown) {
        res.issue = StoreIssue::CloudUnknown;
        logf("STORE 游戏云存档开关不可读，已锁定只读 [E202]");
        return res;
    }

    if (cloudState == GameCloudState::Disabled) {
        platform::win_utf8::ensureDirUtf8(root);
        ScopedLibraryLock lock(acquireLibraryLock(root + "\\library.lock"));
        if (!lock.valid()) {
            res.cacheDir = root;
            res.issue = StoreIssue::LocalLocked;
            res.primaryAction = StoreRecoveryAction::RetryReload;
            logf("STORE 本地 library.lock 获取失败（dir=%s）[E207]", root.c_str());
            return res;
        }
        res.cacheDir = root;
        res.backend = std::make_unique<LocalFsBackend>(root, std::move(lock));
        logf("STORE 已装配后端：本地库（dir=%s）", root.c_str());
        return res;
    }

    // GameCloudState::Enabled → 仅走 Steam Remote Storage，绝不回退本地装备库
    uint64_t account = 0;
    const auto status = steam_cloud::connect(account);
    if (status == steam_cloud::Status::Unavailable || account == 0) {
        res.issue = StoreIssue::SteamUnavailable;
        logf("STORE 游戏开启云存档但 Steam Remote Storage 不可用 [E205]");
        return res;
    }

    const std::string steamDir = root + "\\steam";
    const std::string cacheDir = steamDir + "\\" + std::to_string(account);
    platform::win_utf8::ensureDirUtf8(root);
    platform::win_utf8::ensureDirUtf8(steamDir);
    platform::win_utf8::ensureDirUtf8(cacheDir);

    ScopedLibraryLock lock(acquireLibraryLock(cacheDir + "\\library.lock"));
    if (!lock.valid()) {
        res.cacheDir = cacheDir;
        res.issue = StoreIssue::CloudLocked;
        res.primaryAction = StoreRecoveryAction::RetryReload;
        logf("STORE Steam library.lock 获取失败（cacheDir=%s）[E206]", cacheDir.c_str());
        return res;
    }

    const bool cloudSyncOn = (status == steam_cloud::Status::Ready);
    uint64_t totalQuota = 0, availQuota = 0;
    if (steam_cloud::getQuota(totalQuota, availQuota)) {
        logf("STORE 已装配后端：Steam 云库（云同步=%s 可用配额=%llu/%llu 字节）",
             cloudSyncOn ? "开" : "关(仅本机Steam目录)",
             static_cast<unsigned long long>(availQuota), static_cast<unsigned long long>(totalQuota));
    } else {
        logf("STORE 已装配后端：Steam 云库（云同步=%s）",
             cloudSyncOn ? "开" : "关(仅本机Steam目录)");
    }

    res.cacheDir = cacheDir;
    res.backend = std::make_unique<SteamRemoteBackend>(account, cacheDir, cloudSyncOn, std::move(lock));
    return res;
}

std::unique_ptr<IVaultBackend> createLocalBackendNoLockForDir(const std::string& dir) {
    platform::win_utf8::ensureDirUtf8(dir);
    return std::make_unique<LocalFsBackend>(dir, ScopedLibraryLock{});
}

}  // namespace gdia::store_detail
