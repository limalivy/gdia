// 存储后端适配与装配工厂：全仓库唯一区分本地磁盘与 Steam Remote Storage 的底层模块。
// 本地与云端均向上层 VaultEngine 提供完全相同的 4 个键值原语，绝不暴露 isSteam()。
#include "platform/store_internal.h"

#include <windows.h>

#include <cstdio>

#include "platform/log.h"
#include "platform/steam_cloud.h"
#include "platform/win_utf8.h"

namespace gdia::store_detail {
namespace {

constexpr const char* kLocalReadErr =
    "读取本地装备存档失败（文件可能被占用或权限受限），关闭占用程序后点击「重试加载」[E208]";
constexpr const char* kSteamReadErr =
    "读取 Steam 云存档失败（可能正在同步或暂不可用），等待同步完成后点击「重试加载」[E212]";

constexpr const char* kLocalHalfSyncHint =
    "检测到本地装备存档存在更新但主档未同步到位 [E301]：建议先排查网盘/同步工具或关闭占用后点「重试加载」；"
    "若多次重试仍无果，可点击下方按钮以当前完好旧存档继续。";
constexpr const char* kLocalStubSyncHint =
    "检测到旧版存档已升级到新版格式，但新版主存档尚未完整就位 [E301]：请等待同步完成后点击「重试加载」。";

constexpr const char* kSteamHalfSyncHint =
    "检测到 Steam 云存档尚未同步完整 [E301]：推荐先退出游戏等待 Steam 云同步完成后重开，或点击「重试加载」；"
    "若多次重开仍无法同步到最新主档，可点击下方按钮放弃未同步改动并以当前旧存档继续。";
constexpr const char* kSteamStubSyncHint =
    "检测到另一台设备已升级存档格式，但新版云存档尚未同步到本机 [E301]：请先退出游戏等待 Steam 云同步完成后重开，或点击「重试加载」。";

constexpr const char* kSteamSyncOffNotice =
    "Steam 云同步已关闭，当前仅保存在本机 Steam 目录。重新开启后，请等 Steam 显示同步完成再换电脑 [W113]";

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
        meta_.displayName = "本地库";
        meta_.cacheDir = dir_;
        meta_.importTag = "local";
        meta_.readErrMsg = kLocalReadErr;
        meta_.halfSyncHint = kLocalHalfSyncHint;
        meta_.stubSyncHint = kLocalStubSyncHint;
        meta_.syncNotice = nullptr;
    }

    const BackendMeta& meta() const override { return meta_; }

    std::string describeKey(const char* key) const override {
        return dir_ + "\\" + (key ? key : "");
    }

    ReadStatus readKey(const char* key, std::vector<uint8_t>& out) override {
        out.clear();
        if (!key || !key[0]) return ReadStatus::IoError;
        const std::wstring wpath = toWidePath(dir_ + "\\" + key);
        if (wpath.empty()) return ReadStatus::IoError;
        HANDLE file = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            return isMissingWinError(GetLastError()) ? ReadStatus::Missing : ReadStatus::IoError;
        }
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
            static_cast<uint64_t>(size.QuadPart) > kMaxVaultFileBytes) {
            CloseHandle(file);
            return ReadStatus::IoError;
        }
        // 0 字节存在文件返回 Ok(空)，交由上层按单个损坏槽静默回退，避免误判整库只读。
        if (size.QuadPart == 0) {
            CloseHandle(file);
            return ReadStatus::Ok;
        }
        out.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        const bool ok = ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) &&
                        got == out.size();
        CloseHandle(file);
        if (!ok) {
            out.clear();
            return ReadStatus::IoError;
        }
        return ReadStatus::Ok;
    }

    bool writeKey(const char* key, const std::vector<uint8_t>& bytes) override {
        if (!key || !key[0] || bytes.empty() || bytes.size() > kMaxVaultFileBytes) return false;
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
        if (file == INVALID_HANDLE_VALUE) return false;
        DWORD put = 0;
        const bool written = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &put, nullptr) &&
                             put == bytes.size() && FlushFileBuffers(file) != 0;
        CloseHandle(file);
        if (!written) {
            DeleteFileW(wtmp.c_str());
            return false;
        }
        bool moved = MoveFileExW(wtmp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        if (!moved && GetLastError() == ERROR_ACCESS_DENIED && clearReadOnlyAttr(wpath)) {
            moved = MoveFileExW(wtmp.c_str(), wpath.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        }
        if (!moved) {
            DeleteFileW(wtmp.c_str());
            return false;
        }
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
        meta_.displayName = "Steam 云库";
        meta_.cacheDir = std::move(cacheDir);
        meta_.importTag = importTag_;
        meta_.readErrMsg = kSteamReadErr;
        meta_.halfSyncHint = kSteamHalfSyncHint;
        meta_.stubSyncHint = kSteamStubSyncHint;
        meta_.syncNotice = cloudSyncOn ? nullptr : kSteamSyncOffNotice;
    }

    const BackendMeta& meta() const override { return meta_; }

    std::string describeKey(const char* key) const override {
        return std::string("steam://gdib/") + (key ? key : "");
    }

    ReadStatus readKey(const char* key, std::vector<uint8_t>& out) override {
        out.clear();
        if (!key || !key[0]) return ReadStatus::IoError;
        const std::string full = std::string("gdib/") + key;
        const auto rc = steam_cloud::readFile(full.c_str(), out);
        if (rc == steam_cloud::ReadResult::Ok) return ReadStatus::Ok;
        if (rc == steam_cloud::ReadResult::Missing) return ReadStatus::Missing;
        return ReadStatus::IoError;
    }

    bool writeKey(const char* key, const std::vector<uint8_t>& bytes) override {
        if (!key || !key[0] || bytes.empty() || bytes.size() > kMaxVaultFileBytes) return false;
        const std::string full = std::string("gdib/") + key;
        const bool ok = steam_cloud::writeFile(full.c_str(), bytes);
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

std::wstring toWidePath(const std::string& s) {
    return platform::win_utf8::toWide(s);
}

std::string toUtf8Path(const std::string& s) {
    const std::string utf8 = platform::win_utf8::pathToUtf8(s);
    return utf8.empty() ? s : utf8;
}

bool isMissingWinError(unsigned long error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

bool clearReadOnlyAttr(const std::wstring& wpath) {
    if (wpath.empty()) return false;
    const DWORD attrs = GetFileAttributesW(wpath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) ||
        !(attrs & FILE_ATTRIBUTE_READONLY)) return false;
    return SetFileAttributesW(wpath.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY) != 0;
}

bool removeDiskFile(const std::string& path) {
    const std::wstring wpath = toWidePath(path);
    if (wpath.empty()) return false;
    if (DeleteFileW(wpath.c_str())) return true;
    const DWORD err = GetLastError();
    if (isMissingWinError(err)) return true;
    if (err == ERROR_ACCESS_DENIED && clearReadOnlyAttr(wpath)) {
        return DeleteFileW(wpath.c_str()) || isMissingWinError(GetLastError());
    }
    return false;
}

BackendOpenResult createVaultBackend(const std::string& root, GameCloudState cloudState) {
    BackendOpenResult res;
    if (root.empty()) {
        res.modeLabel = "未知模式";
        res.blockReason = "打开装备库失败（无法读取系统用户目录），请检查系统环境变量后重启游戏 [E201]";
        return res;
    }

    if (cloudState == GameCloudState::Unknown) {
        res.modeLabel = "未知模式";
        res.blockReason = "无法读取游戏云存档设置，已暂停装备存取以防误切存档（请重启游戏或更新盒子）[E202]";
        logf("STORE 游戏云存档开关不可读，已锁定只读 [E202]");
        return res;
    }

    if (cloudState == GameCloudState::Disabled) {
        platform::win_utf8::ensureDirUtf8(root);
        ScopedLibraryLock lock(acquireLibraryLock(root + "\\library.lock"));
        if (!lock.valid()) {
            res.modeLabel = "本地库";
            res.cacheDir = root;
            res.blockReason = "本地装备库已被另一个游戏实例或程序占用，关闭占用后点击「重试加载」[E207]";
            res.primaryAction = StoreRecoveryAction::RetryReload;
            res.primaryLabel = "重试加载";
            logf("STORE 本地 library.lock 获取失败（dir=%s）[E207]", root.c_str());
            return res;
        }
        res.cacheDir = root;
        res.modeLabel = "本地库";
        res.backend = std::make_unique<LocalFsBackend>(root, std::move(lock));
        logf("STORE 已装配后端：本地库（dir=%s）", root.c_str());
        return res;
    }

    // GameCloudState::Enabled → 仅走 Steam Remote Storage，绝不回退本地装备库
    uint64_t account = 0;
    const auto status = steam_cloud::connect(account);
    if (status == steam_cloud::Status::Unavailable || account == 0) {
        res.modeLabel = "Steam 云库";
        res.blockReason = "游戏开启了云存档，但未检测到 Steam 接口（请退出并通过 Steam 启动游戏，或回主菜单关闭「云存档」改用本地库）[E205]";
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
        res.modeLabel = "Steam 云库";
        res.cacheDir = cacheDir;
        res.blockReason = "Steam 装备库缓存目录已被另一个游戏实例或程序占用，关闭占用后点击「重试加载」[E206]";
        res.primaryAction = StoreRecoveryAction::RetryReload;
        res.primaryLabel = "重试加载";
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
    res.modeLabel = "Steam 云库";
    res.backend = std::make_unique<SteamRemoteBackend>(account, cacheDir, cloudSyncOn, std::move(lock));
    return res;
}

std::unique_ptr<IVaultBackend> createLocalBackendNoLockForDir(const std::string& dir) {
    platform::win_utf8::ensureDirUtf8(dir);
    return std::make_unique<LocalFsBackend>(dir, ScopedLibraryLock{});
}

}  // namespace gdia::store_detail
