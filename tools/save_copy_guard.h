#pragma once
// UI 自动化测试与独立沙盒的存档只读复制守卫：
// 硬性保证任何 UI 测试或沙盒绝不直接打开或修改用户真实存档目录（如 %LOCALAPPDATA%\GDIB 或源目录），
// 仅允许将源存档只读复制至 %TEMP% 下的独立隔离副本后再挂载读写。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cwctype>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "platform/win_utf8.h"

namespace gdia::tools {

inline std::wstring normalizeFullPathLower(const std::wstring& raw) {
    if (raw.empty()) return {};
    DWORD need = GetFullPathNameW(raw.c_str(), 0, nullptr, nullptr);
    if (need == 0) return {};
    std::wstring full(need, L'\0');
    const DWORD got = GetFullPathNameW(raw.c_str(), need, &full[0], nullptr);
    if (got == 0 || got >= need) return {};
    full.resize(got);
    for (wchar_t& ch : full) {
        if (ch == L'/') ch = L'\\';
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    while (full.size() > 3 && full.back() == L'\\') full.pop_back();
    return full;
}

inline bool isSameOrSubPath(const std::wstring& candidate, const std::wstring& root) {
    if (candidate.empty() || root.empty()) return false;
    if (candidate == root) return true;
    if (candidate.size() <= root.size()) return false;
    if (candidate.compare(0, root.size(), root) != 0) return false;
    return root.back() == L'\\' || candidate[root.size()] == L'\\';
}

inline std::wstring envDirNormalizedLower(const wchar_t* name) {
    const DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0) return {};
    std::wstring val(n, L'\0');
    const DWORD got = GetEnvironmentVariableW(name, &val[0], n);
    if (got == 0 || got >= n) return {};
    val.resize(got);
    return normalizeFullPathLower(val);
}

inline std::wstring systemTempDirNormalizedLower() {
    wchar_t buf[MAX_PATH * 2] = {};
    const DWORD n = GetTempPathW(MAX_PATH * 2, buf);
    if (n == 0 || n >= MAX_PATH * 2) return {};
    return normalizeFullPathLower(std::wstring(buf, n));
}

// 判断目录是否命中真实用户存档敏感路径（%LOCALAPPDATA%\GDIB 及其子目录，或 Steam\userdata）
inline bool isProtectedLiveSaveDir(const std::string& pathUtf8) {
    const std::wstring norm = normalizeFullPathLower(platform::win_utf8::toWide(pathUtf8));
    if (norm.empty()) return true;
    const std::wstring localAppData = envDirNormalizedLower(L"LOCALAPPDATA");
    if (!localAppData.empty()) {
        const std::wstring liveGdib = normalizeFullPathLower(localAppData + L"\\GDIB");
        if (isSameOrSubPath(norm, liveGdib)) return true;
    }
    if (norm.find(L"\\steam\\userdata\\") != std::wstring::npos ||
        norm.find(L"\\steam\\userdata") == norm.size() - std::wstring(L"\\steam\\userdata").size()) {
        return true;
    }
    return false;
}

// 判断目标目录是否严格位于系统临时目录 %TEMP% 下（且不是 %TEMP% 自身）
inline bool isStrictTempSubdir(const std::string& pathUtf8) {
    const std::wstring norm = normalizeFullPathLower(platform::win_utf8::toWide(pathUtf8));
    const std::wstring tempRoot = systemTempDirNormalizedLower();
    if (norm.empty() || tempRoot.empty()) return false;
    return norm != tempRoot && isSameOrSubPath(norm, tempRoot);
}

inline void removeTempSandboxDir(const std::string& dirUtf8);

inline bool createExclusiveSubdirUnderTemp(const std::wstring& dstW, std::string* errOut) {
    if (CreateDirectoryW(dstW.c_str(), nullptr)) return true;
    DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) {
        if (errOut) *errOut = "安全拦截：目标临时目录已存在，拒绝复用以免污染副本";
        return false;
    }
    if (err == ERROR_PATH_NOT_FOUND) {
        const size_t sep = dstW.find_last_of(L'\\');
        if (sep != std::wstring::npos && sep > 2) {
            const std::string parentUtf8 = platform::win_utf8::toUtf8(dstW.substr(0, sep));
            if (isStrictTempSubdir(parentUtf8) && !isProtectedLiveSaveDir(parentUtf8)) {
                platform::win_utf8::ensureDirUtf8(parentUtf8);
                if (CreateDirectoryW(dstW.c_str(), nullptr)) return true;
                err = GetLastError();
                if (err == ERROR_ALREADY_EXISTS) {
                    if (errOut) *errOut = "安全拦截：目标临时目录已存在，拒绝复用以免污染副本";
                    return false;
                }
            }
        }
    }
    if (errOut) *errOut = "创建临时沙盒目录失败";
    return false;
}

// 安全复制存档到临时隔离目录：
// 1) 拒绝目标目录落在真实用户存档目录、拒绝目标不在 %TEMP% 下、拒绝目标与源目录重合或父子包含；
// 2) 独占新建目标目录（若目标目录已存在直接拒绝，防止残留文件污染新副本）；
// 3) 仅只读复制已知数据文件（6 槽主档/WAL + 检索库 + 偏好文件），绝不复制 library.lock，绝不向源目录写入任何内容；
// 4) 若中途复制失败则自动清理本次新建的半成品目录。
inline bool copySaveToTempSandbox(const std::string& srcDirUtf8, const std::string& dstTempDirUtf8,
                                  std::vector<std::string>* copiedFilesOut = nullptr,
                                  std::string* errOut = nullptr) {
    if (copiedFilesOut) copiedFilesOut->clear();
    if (errOut) errOut->clear();
    auto fail = [&](const char* msg) {
        if (errOut) *errOut = msg;
        return false;
    };

    const std::wstring srcW = normalizeFullPathLower(platform::win_utf8::toWide(srcDirUtf8));
    const std::wstring dstW = normalizeFullPathLower(platform::win_utf8::toWide(dstTempDirUtf8));
    if (srcW.empty() || dstW.empty()) return fail("源目录或目标目录为空");

    const DWORD srcAttr = GetFileAttributesW(srcW.c_str());
    if (srcAttr == INVALID_FILE_ATTRIBUTES || (srcAttr & FILE_ATTRIBUTE_DIRECTORY) == 0)
        return fail("源存档目录不存在");

    if (isProtectedLiveSaveDir(dstTempDirUtf8))
        return fail("安全拦截：禁止将目标目录指向真实用户存档路径");
    if (!isStrictTempSubdir(dstTempDirUtf8))
        return fail("安全拦截：沙盒目标目录必须位于系统临时目录 %TEMP% 下");
    if (isSameOrSubPath(dstW, srcW) || isSameOrSubPath(srcW, dstW))
        return fail("安全拦截：目标目录不得与源存档目录重合或互相包含");

    if (!createExclusiveSubdirUnderTemp(dstW, errOut)) return false;

    static constexpr const char* kVaultFiles[] = {
        "vault_1.gsv", "vault_2.gsv",
        "vault_1a.wal", "vault_1b.wal", "vault_2a.wal", "vault_2b.wal",
        "items.desc.db", "panel.ini",
        // 旧版单槽存档文件名（与 src/platform/store_internal.h 的 kLegacyGsvKey / kLegacyWalKey 一致）
        "items.gsv", "items.wal",
    };

    for (const char* name : kVaultFiles) {
        const std::wstring srcFile = srcW + L"\\" + platform::win_utf8::toWide(name);
        const DWORD attr = GetFileAttributesW(srcFile.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        const std::wstring dstFile = dstW + L"\\" + platform::win_utf8::toWide(name);
        if (!CopyFileW(srcFile.c_str(), dstFile.c_str(), TRUE)) {
            removeTempSandboxDir(dstTempDirUtf8);
            if (copiedFilesOut) copiedFilesOut->clear();
            return fail("只读复制存档文件失败");
        }
        // 确保副本可写（即便源文件被标记为只读）
        SetFileAttributesW(dstFile.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (copiedFilesOut) copiedFilesOut->emplace_back(name);
    }
    return true;
}

// 独占分配一个全新临时目录并完成只读复制（碰到同名自动换名，绝不复用或清理未知旧目录）
inline bool copySaveToNewTempSandbox(const std::string& srcDirUtf8, const std::string& prefixUtf8,
                                     std::string& outTempDirUtf8,
                                     std::vector<std::string>* copiedFilesOut = nullptr,
                                     std::string* errOut = nullptr) {
    outTempDirUtf8.clear();
    if (copiedFilesOut) copiedFilesOut->clear();
    if (errOut) errOut->clear();

    wchar_t tmpRoot[MAX_PATH * 2] = {};
    const DWORD n = GetTempPathW(MAX_PATH * 2, tmpRoot);
    if (n == 0 || n >= MAX_PATH * 2) {
        if (errOut) *errOut = "无法读取系统临时目录 %TEMP%";
        return false;
    }
    std::string base = platform::win_utf8::toUtf8(std::wstring(tmpRoot, n));
    if (!base.empty() && base.back() != '\\' && base.back() != '/') base.push_back('\\');
    const std::string prefix = prefixUtf8.empty() ? std::string("gdib-sandbox") : prefixUtf8;

    static std::atomic<uint64_t> s_seq{0};
    const DWORD pid = GetCurrentProcessId();
    const uint64_t tick = GetTickCount64();
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t seq = s_seq.fetch_add(1, std::memory_order_relaxed);
        const std::string candidate = base + prefix + "-" + std::to_string(pid) + "-" +
                                      std::to_string(tick) + "-" + std::to_string(seq);
        const std::wstring candW = normalizeFullPathLower(platform::win_utf8::toWide(candidate));
        if (!candW.empty() && GetFileAttributesW(candW.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        std::string attemptErr;
        if (copySaveToTempSandbox(srcDirUtf8, candidate, copiedFilesOut, &attemptErr)) {
            outTempDirUtf8 = candidate;
            return true;
        }
        // 仅在目录名撞车时重试，其余安全拦截/源缺失/复制失败立即返回
        if (attemptErr.find("已存在") != std::string::npos) continue;
        if (errOut) *errOut = std::move(attemptErr);
        return false;
    }
    if (errOut) *errOut = "连续 64 次未能分配全新临时沙盒目录";
    return false;
}

// 递归/扁平快照目录内全部文件名与字节内容，供自动化测试断言源存档目录零改动
inline std::map<std::string, std::vector<uint8_t>> snapshotDirBytes(const std::string& dirUtf8) {
    std::map<std::string, std::vector<uint8_t>> out;
    const std::wstring dirW = platform::win_utf8::toWide(dirUtf8);
    if (dirW.empty()) return out;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dirW + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        const std::wstring filePath = dirW + L"\\" + fd.cFileName;
        const std::string key = platform::win_utf8::toUtf8(fd.cFileName);
        std::vector<uint8_t> data;
        HANDLE fh = CreateFileW(filePath.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            if (GetFileSizeEx(fh, &sz) && sz.QuadPart > 0) {
                data.resize(static_cast<size_t>(sz.QuadPart));
                DWORD got = 0;
                ReadFile(fh, data.data(), static_cast<DWORD>(data.size()), &got, nullptr);
                data.resize(got);
            }
            CloseHandle(fh);
        }
        out.emplace(key, std::move(data));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

inline void removeTempSandboxDir(const std::string& dirUtf8) {
    if (!isStrictTempSubdir(dirUtf8) || isProtectedLiveSaveDir(dirUtf8)) return;
    const std::wstring dirW = platform::win_utf8::toWide(dirUtf8);
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dirW + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            const std::wstring sub = dirW + L"\\" + fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                removeTempSandboxDir(platform::win_utf8::toUtf8(sub));
            } else {
                SetFileAttributesW(sub.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(sub.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dirW.c_str());
}

}  // namespace gdia::tools
