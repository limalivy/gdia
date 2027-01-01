#include "platform/steam_cloud.h"

#include <windows.h>

#include <cctype>
#include <cstring>

namespace gdia::steam_cloud {
namespace {

constexpr uint32_t kGrimDawnAppId = 219990;

using GetInterface = void* (*)();
using IsEnabled = bool (*)(void*);
using FileExists = bool (*)(void*, const char*);
using FileSize = int32_t (*)(void*, const char*);
using FileRead = int32_t (*)(void*, const char*, void*, int32_t);
using FileWrite = bool (*)(void*, const char*, const void*, int32_t);
using GetQuotaFn = bool (*)(void*, uint64_t*, uint64_t*);
using BatchFn = bool (*)(void*);

// 全部 Steamworks RemoteStorage 动态绑定收拢为单结构体，connect() 开头整体清零避免部分残留
struct SteamRemoteBindings {
    void* storage = nullptr;
    IsEnabled accountEnabled = nullptr;
    IsEnabled appEnabled = nullptr;
    FileExists exists = nullptr;
    FileSize size = nullptr;
    FileRead read = nullptr;
    FileWrite write = nullptr;
    GetQuotaFn getQuota = nullptr;
    BatchFn beginBatch = nullptr;
    BatchFn endBatch = nullptr;
};

SteamRemoteBindings g_steam;

template <typename Fn>
Fn load(HMODULE module, const char* name) {
    return reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(module, name)));
}

// 从已加载的 steam_api64.dll 内存 PE 导出表按前缀匹配最高版本号工厂函数
// （例如 SteamAPI_SteamRemoteStorage_v016 / v017），免疫未来 Steamworks SDK 升级导致尾号漂移。
template <typename Fn>
Fn loadVersioned(HMODULE module, const char* prefix) {
    if (!module || !prefix || !prefix[0]) return nullptr;
    const auto* base = reinterpret_cast<const uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    const auto& expDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!expDir.VirtualAddress || expDir.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) return nullptr;

    const auto* exp = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + expDir.VirtualAddress);
    if (!exp->NumberOfNames || !exp->AddressOfNames) return nullptr;
    const auto* names = reinterpret_cast<const uint32_t*>(base + exp->AddressOfNames);
    const size_t pfxLen = std::strlen(prefix);

    const char* bestName = nullptr;
    int bestVer = -1;
    for (uint32_t i = 0; i < exp->NumberOfNames; ++i) {
        if (!names[i]) continue;
        const char* sym = reinterpret_cast<const char*>(base + names[i]);
        if (std::strncmp(sym, prefix, pfxLen) != 0) continue;
        const char* p = sym + pfxLen;
        if (!std::isdigit(static_cast<unsigned char>(*p))) continue;
        int ver = 0;
        while (std::isdigit(static_cast<unsigned char>(*p))) {
            ver = ver * 10 + (*p - '0');
            ++p;
        }
        if (*p != '\0') continue;
        if (ver > bestVer) {
            bestVer = ver;
            bestName = sym;
        }
    }
    return bestName ? load<Fn>(module, bestName) : nullptr;
}

}  // namespace

Status connect(uint64_t& account) {
    account = 0;
    g_steam = {};
    // 复用游戏已经初始化的会话。Steam 初始化、回调和关闭仍由游戏负责。
    HMODULE steam = GetModuleHandleW(L"steam_api64.dll");
    if (!steam) return Status::Unavailable;
    const auto getStorage = loadVersioned<GetInterface>(steam, "SteamAPI_SteamRemoteStorage_v");
    const auto getUser = loadVersioned<GetInterface>(steam, "SteamAPI_SteamUser_v");
    const auto getUtils = loadVersioned<GetInterface>(steam, "SteamAPI_SteamUtils_v");
    const auto getSteamId = load<uint64_t (*)(void*)>(steam, "SteamAPI_ISteamUser_GetSteamID");
    const auto getAppId = load<uint32_t (*)(void*)>(steam, "SteamAPI_ISteamUtils_GetAppID");
    g_steam.accountEnabled = load<IsEnabled>(steam, "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount");
    g_steam.appEnabled = load<IsEnabled>(steam, "SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp");
    g_steam.exists = load<FileExists>(steam, "SteamAPI_ISteamRemoteStorage_FileExists");
    g_steam.size = load<FileSize>(steam, "SteamAPI_ISteamRemoteStorage_GetFileSize");
    g_steam.read = load<FileRead>(steam, "SteamAPI_ISteamRemoteStorage_FileRead");
    g_steam.write = load<FileWrite>(steam, "SteamAPI_ISteamRemoteStorage_FileWrite");
    g_steam.getQuota = load<GetQuotaFn>(steam, "SteamAPI_ISteamRemoteStorage_GetQuota");
    // 批写起止接口必须成对存在才启用，防止单边失配。
    g_steam.beginBatch = load<BatchFn>(steam, "SteamAPI_ISteamRemoteStorage_BeginFileWriteBatch");
    g_steam.endBatch = load<BatchFn>(steam, "SteamAPI_ISteamRemoteStorage_EndFileWriteBatch");
    if (!g_steam.beginBatch || !g_steam.endBatch) {
        g_steam.beginBatch = nullptr;
        g_steam.endBatch = nullptr;
    }
    if (!getStorage || !getUser || !getUtils || !getSteamId || !getAppId ||
        !g_steam.accountEnabled || !g_steam.appEnabled || !g_steam.exists ||
        !g_steam.size || !g_steam.read || !g_steam.write) {
        g_steam = {};
        return Status::Unavailable;
    }

    g_steam.storage = getStorage();
    void* user = getUser();
    void* utils = getUtils();
    if (!g_steam.storage || !user || !utils || getAppId(utils) != kGrimDawnAppId) {
        g_steam = {};
        return Status::Unavailable;
    }
    account = getSteamId(user);
    if (!account) {
        g_steam = {};
        return Status::Unavailable;
    }
    return enabled() ? Status::Ready : Status::Disabled;
}

bool enabled() {
    return g_steam.storage && g_steam.accountEnabled && g_steam.appEnabled &&
           g_steam.accountEnabled(g_steam.storage) && g_steam.appEnabled(g_steam.storage);
}

ReadResult readFile(const char* name, std::vector<uint8_t>& bytes) {
    bytes.clear();
    if (!g_steam.storage || !g_steam.exists || !g_steam.size || !g_steam.read || !name || !name[0])
        return ReadResult::IoError;
    // 必须先检查 FileExists：实机观察删档后 GetFileSize 可能短暂滞留旧长度。
    if (!g_steam.exists(g_steam.storage, name)) return ReadResult::Missing;
    const int32_t size = g_steam.size(g_steam.storage, name);
    if (size < 0 || static_cast<size_t>(size) > kMaxBytes) return ReadResult::IoError;
    if (size == 0) return ReadResult::Ok;
    bytes.resize(static_cast<size_t>(size));
    if (g_steam.read(g_steam.storage, name, bytes.data(), size) != size) {
        bytes.clear();
        return ReadResult::IoError;
    }
    return ReadResult::Ok;
}

bool writeFile(const char* name, const std::vector<uint8_t>& bytes) {
    return g_steam.storage && g_steam.write && name && name[0] && !bytes.empty() && bytes.size() <= kMaxBytes &&
           g_steam.write(g_steam.storage, name, bytes.data(), static_cast<int32_t>(bytes.size()));
}

bool getQuota(uint64_t& totalBytes, uint64_t& availableBytes) {
    totalBytes = 0;
    availableBytes = 0;
    return g_steam.storage && g_steam.getQuota && g_steam.getQuota(g_steam.storage, &totalBytes, &availableBytes);
}

bool beginBatch() { return g_steam.storage && g_steam.beginBatch && g_steam.endBatch && g_steam.beginBatch(g_steam.storage); }

bool endBatch() { return g_steam.storage && g_steam.beginBatch && g_steam.endBatch && g_steam.endBatch(g_steam.storage); }

}  // namespace gdia::steam_cloud
