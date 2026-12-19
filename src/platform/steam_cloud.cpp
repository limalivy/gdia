#include "platform/steam_cloud.h"

#include <windows.h>

namespace gdia::steam_cloud {
namespace {

constexpr uint32_t kGrimDawnAppId = 219990;

using GetInterface = void* (*)();
using IsEnabled = bool (*)(void*);
using FileExists = bool (*)(void*, const char*);
using FileSize = int32_t (*)(void*, const char*);
using FileRead = int32_t (*)(void*, const char*, void*, int32_t);
using FileWrite = bool (*)(void*, const char*, const void*, int32_t);
using FileTimestamp = int64_t (*)(void*, const char*);
using BatchFn = bool (*)(void*);

void* g_storage = nullptr;
IsEnabled g_accountEnabled = nullptr;
IsEnabled g_appEnabled = nullptr;
FileExists g_exists = nullptr;
FileSize g_size = nullptr;
FileRead g_read = nullptr;
FileWrite g_write = nullptr;
FileTimestamp g_timestamp = nullptr;
BatchFn g_beginBatch = nullptr;
BatchFn g_endBatch = nullptr;

template <typename Fn>
Fn load(HMODULE module, const char* name) {
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(module, name)));
}

}  // namespace

Status connect(uint64_t& account) {
    account = 0;
    g_storage = nullptr;
    // 复用游戏已经初始化的会话。Steam 初始化、回调和关闭仍由游戏负责。
    HMODULE steam = GetModuleHandleW(L"steam_api64.dll");
    if (!steam) return Status::Unavailable;
    const auto getStorage = load<GetInterface>(steam, "SteamAPI_SteamRemoteStorage_v016");
    const auto getUser = load<GetInterface>(steam, "SteamAPI_SteamUser_v023");
    const auto getUtils = load<GetInterface>(steam, "SteamAPI_SteamUtils_v011");
    const auto getSteamId = load<uint64_t (*)(void*)>(steam, "SteamAPI_ISteamUser_GetSteamID");
    const auto getAppId = load<uint32_t (*)(void*)>(steam, "SteamAPI_ISteamUtils_GetAppID");
    g_accountEnabled = load<IsEnabled>(steam, "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount");
    g_appEnabled = load<IsEnabled>(steam, "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp");
    g_exists = load<FileExists>(steam, "SteamAPI_ISteamRemoteStorage_FileExists");
    g_size = load<FileSize>(steam, "SteamAPI_ISteamRemoteStorage_GetFileSize");
    g_read = load<FileRead>(steam, "SteamAPI_ISteamRemoteStorage_FileRead");
    g_write = load<FileWrite>(steam, "SteamAPI_ISteamRemoteStorage_FileWrite");
    // 可选增强接口：缺失时自动降级（时间戳返回 0，批处理为空操作）。
    g_timestamp = load<FileTimestamp>(steam, "SteamAPI_ISteamRemoteStorage_GetFileTimestamp");
    g_beginBatch = load<BatchFn>(steam, "SteamAPI_ISteamRemoteStorage_BeginFileWriteBatch");
    g_endBatch = load<BatchFn>(steam, "SteamAPI_ISteamRemoteStorage_EndFileWriteBatch");
    if (!getStorage || !getUser || !getUtils || !getSteamId || !getAppId ||
        !g_accountEnabled || !g_appEnabled || !g_exists || !g_size || !g_read || !g_write) {
        return Status::Unavailable;
    }

    g_storage = getStorage();
    void* user = getUser();
    void* utils = getUtils();
    if (!g_storage || !user || !utils || getAppId(utils) != kGrimDawnAppId) {
        g_storage = nullptr;
        return Status::Unavailable;
    }
    account = getSteamId(user);
    if (!account) {
        g_storage = nullptr;
        return Status::Unavailable;
    }
    return enabled() ? Status::Ready : Status::Disabled;
}

bool enabled() {
    return g_storage && g_accountEnabled && g_appEnabled &&
           g_accountEnabled(g_storage) && g_appEnabled(g_storage);
}

bool readFile(const char* name, std::vector<uint8_t>& bytes) {
    bytes.clear();
    if (!g_storage || !g_exists || !g_size || !g_read || !name || !name[0]) return false;
    if (!g_exists(g_storage, name)) return true;
    const int32_t size = g_size(g_storage, name);
    if (size <= 0 || static_cast<size_t>(size) > kMaxBytes) return false;
    bytes.resize(static_cast<size_t>(size));
    return g_read(g_storage, name, bytes.data(), size) == size;
}

bool writeFile(const char* name, const std::vector<uint8_t>& bytes) {
    return g_storage && g_write && name && name[0] && !bytes.empty() && bytes.size() <= kMaxBytes &&
           enabled() && g_write(g_storage, name, bytes.data(), static_cast<int32_t>(bytes.size()));
}

int64_t fileTimestamp(const char* name) {
    if (!g_storage || !g_exists || !g_timestamp || !name || !name[0]) return 0;
    if (!g_exists(g_storage, name)) return 0;
    const int64_t ts = g_timestamp(g_storage, name);
    return ts > 0 ? ts : 0;
}

bool beginBatch() { return g_storage && (!g_beginBatch || g_beginBatch(g_storage)); }

bool endBatch() { return g_storage && (!g_endBatch || g_endBatch(g_storage)); }

}  // namespace gdia::steam_cloud
