#pragma once
// Windows 系统字体目录动态解析与宽字符读取：
// 1. 不硬编码 C:\Windows\Fonts，自动适配任意系统盘符（D:\Windows、E:\Windows 等）及 Win10/11 用户级字体目录；
// 2. 通过 CreateFileW 读取字体字节，绕开 MinGW 下 ImGui ImFileOpen 退化为 ANSI fopen 不支持中文路径的问题；
// 3. 校验最小体积与 TTF/OTF/TTC 魔数，坏文件自动跳过并沿回退链继续查找可用中文字体。

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gdia::platform {

inline constexpr const wchar_t* kCjkFontFileNames[] = {
    L"msyh.ttc",    // 微软雅黑（Win8/10/11 标准）
    L"msyh.ttf",    // 微软雅黑（Win7 / 旧版精简系统）
    L"msyhl.ttc",   // 微软雅黑细体
    L"simhei.ttf",  // 黑体
    L"simsun.ttc",  // 宋体
    L"Deng.ttf",    // 等线（Win10/11 常见）
};

inline constexpr const wchar_t* kSymbolFontFileNames[] = {
    L"seguisym.ttf",
};

namespace win_fonts_detail {

inline bool samePathInsensitive(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size()) return false;
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
}

inline void appendUniqueDir(std::vector<std::wstring>& dirs, std::wstring dir) {
    while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    if (dir.empty()) return;
    for (const auto& existing : dirs) {
        if (samePathInsensitive(existing, dir)) return;
    }
    dirs.push_back(std::move(dir));
}

inline bool isRegularFileW(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

inline bool hasValidFontMagic(const uint8_t* data, size_t size) {
    if (!data || size <= 100) return false;
    // TrueType (00 01 00 00), OpenType ('OTTO'), TrueType Collection ('ttcf'), Apple TrueType ('true')
    const bool ttf = (data[0] == 0x00 && data[1] == 0x01 && data[2] == 0x00 && data[3] == 0x00);
    const bool otf = (data[0] == 'O' && data[1] == 'T' && data[2] == 'T' && data[3] == 'O');
    const bool ttc = (data[0] == 't' && data[1] == 't' && data[2] == 'c' && data[3] == 'f');
    const bool apple = (data[0] == 't' && data[1] == 'r' && data[2] == 'u' && data[3] == 'e');
    return ttf || otf || ttc || apple;
}

}  // namespace win_fonts_detail

// 动态获取当前 Windows 的字体搜索目录（优先系统字体目录，次选 GetWindowsDirectoryW\Fonts，再兜底当前用户字体目录）
inline std::vector<std::wstring> systemFontDirs() {
    std::vector<std::wstring> dirs;

    PWSTR knownFonts = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Fonts, 0, nullptr, &knownFonts)) && knownFonts) {
        win_fonts_detail::appendUniqueDir(dirs, knownFonts);
        CoTaskMemFree(knownFonts);
    }

    wchar_t winDir[MAX_PATH] = {};
    const UINT winLen = GetWindowsDirectoryW(winDir, MAX_PATH);
    if (winLen > 0 && winLen < MAX_PATH) {
        std::wstring fallback(winDir, winLen);
        while (!fallback.empty() && (fallback.back() == L'\\' || fallback.back() == L'/')) fallback.pop_back();
        fallback += L"\\Fonts";
        win_fonts_detail::appendUniqueDir(dirs, std::move(fallback));
    }

    wchar_t localApp[MAX_PATH * 2] = {};
    const DWORD localLen = GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH * 2);
    if (localLen > 0 && localLen < MAX_PATH * 2) {
        std::wstring userFonts(localApp, localLen);
        while (!userFonts.empty() && (userFonts.back() == L'\\' || userFonts.back() == L'/')) userFonts.pop_back();
        userFonts += L"\\Microsoft\\Windows\\Fonts";
        win_fonts_detail::appendUniqueDir(dirs, std::move(userFonts));
    }

    return dirs;
}

// 按文件名优先级依次在候选目录中收集存在的字体文件（文件名外层优先：保证 msyh 优先于 simsun）
inline std::vector<std::wstring> findFontCandidates(const std::vector<std::wstring>& dirs,
                                                    const wchar_t* const* fileNames, size_t fileCount) {
    std::vector<std::wstring> out;
    if (!fileNames || fileCount == 0) return out;
    for (size_t i = 0; i < fileCount; ++i) {
        const wchar_t* name = fileNames[i];
        if (!name || !name[0]) continue;
        for (const auto& dir : dirs) {
            if (dir.empty()) continue;
            std::wstring full = dir;
            if (full.back() != L'\\' && full.back() != L'/') full.push_back(L'\\');
            full += name;
            if (win_fonts_detail::isRegularFileW(full)) {
                out.push_back(std::move(full));
            }
        }
    }
    return out;
}

// 使用 CreateFileW 读取字体文件并校验 TTF/OTF/TTC 魔数，通过调用方提供的分配器（如 IM_ALLOC）返回缓冲区。
// 失败时保证不泄漏内存并返回 nullptr。
inline void* readFontFileBuffer(const std::wstring& path, size_t& outSize,
                                void* (*allocFn)(size_t), void (*freeFn)(void*)) {
    outSize = 0;
    if (path.empty() || !allocFn || !freeFn) return nullptr;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;

    LARGE_INTEGER fileSize{};
    constexpr uint64_t kMaxFontBytes = 128ULL * 1024ULL * 1024ULL;
    if (!GetFileSizeEx(h, &fileSize) || fileSize.QuadPart <= 100 ||
        static_cast<uint64_t>(fileSize.QuadPart) > kMaxFontBytes) {
        CloseHandle(h);
        return nullptr;
    }

    const size_t total = static_cast<size_t>(fileSize.QuadPart);
    void* buf = allocFn(total);
    if (!buf) {
        CloseHandle(h);
        return nullptr;
    }

    size_t readTotal = 0;
    auto* dst = static_cast<uint8_t*>(buf);
    while (readTotal < total) {
        const size_t rem = total - readTotal;
        const DWORD chunk = static_cast<DWORD>(rem > 0x1000000u ? 0x1000000u : rem);
        DWORD got = 0;
        if (!ReadFile(h, dst + readTotal, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            freeFn(buf);
            return nullptr;
        }
        readTotal += got;
    }
    CloseHandle(h);

    if (!win_fonts_detail::hasValidFontMagic(dst, total)) {
        freeFn(buf);
        return nullptr;
    }
    outSize = total;
    return buf;
}

}  // namespace gdia::platform
