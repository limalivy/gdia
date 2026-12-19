#pragma once
// Win32 UTF-8 / UTF-16 编码与基础路径工具（零外部依赖，供主 DLL 与离线测试共用）。
// 统一替代分散在各平台模块中的重复 MultiByteToWideChar / WideCharToMultiByte 实现，
// 避免按含 NUL 长度扣减导致的截断或双编码问题。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cwchar>
#include <string>
#include <string_view>

namespace gdia::platform::win_utf8 {

// 严格按 UTF-8 解码，仅在非合法 UTF-8 时回退至 CP_ACP（兼容历史本地代码页路径）。
inline std::wstring toWide(std::string_view text) {
    if (text.empty()) return {};
    const int srcLen = static_cast<int>(text.size());
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    int need = MultiByteToWideChar(cp, flags, text.data(), srcLen, nullptr, 0);
    if (need <= 0) {
        cp = CP_ACP;
        flags = 0;
        need = MultiByteToWideChar(cp, flags, text.data(), srcLen, nullptr, 0);
        if (need <= 0) return {};
    }
    std::wstring out(static_cast<size_t>(need), L'\0');
    if (MultiByteToWideChar(cp, flags, text.data(), srcLen, &out[0], need) <= 0) return {};
    return out;
}

inline std::string toUtf8(std::wstring_view text) {
    if (text.empty()) return {};
    const int srcLen = static_cast<int>(text.size());
    const int need = WideCharToMultiByte(CP_UTF8, 0, text.data(), srcLen, nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, text.data(), srcLen, &out[0], need, nullptr, nullptr) <= 0) return {};
    return out;
}

inline std::string toUtf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    return toUtf8(std::wstring_view(ws, std::wcslen(ws)));
}

inline std::string pathToUtf8(std::string_view path) {
    const std::wstring w = toWide(path);
    return w.empty() ? std::string() : toUtf8(w);
}

inline std::string readEnvUtf8(const wchar_t* name) {
    if (!name || !*name) return {};
    const DWORD need = GetEnvironmentVariableW(name, nullptr, 0);
    if (need == 0) return {};
    std::wstring wbuf(need, L'\0');
    const DWORD got = GetEnvironmentVariableW(name, &wbuf[0], need);
    if (got == 0 || got >= need) return {};
    wbuf.resize(got);
    return toUtf8(wbuf);
}

inline bool fileExistsUtf8(std::string_view path) {
    const std::wstring w = toWide(path);
    return !w.empty() && GetFileAttributesW(w.c_str()) != INVALID_FILE_ATTRIBUTES;
}

inline bool dirExistsUtf8(std::string_view path) {
    const std::wstring w = toWide(path);
    if (w.empty()) return false;
    const DWORD attr = GetFileAttributesW(w.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

inline void ensureDirUtf8(std::string_view path) {
    const std::wstring w = toWide(path);
    if (!w.empty()) CreateDirectoryW(w.c_str(), nullptr);
}

inline bool deleteFileUtf8(std::string_view path) {
    const std::wstring w = toWide(path);
    return !w.empty() && DeleteFileW(w.c_str()) != 0;
}

// 校验安全单段目录名（例如 Mod 名称），阻止路径穿越或非法分隔符。
inline bool isSafePathSegment(std::string_view name) {
    if (name.empty() || name == "." || name == "..") return false;
    for (char c : name) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|' || static_cast<unsigned char>(c) < 0x20) {
            return false;
        }
    }
    return true;
}

}  // namespace gdia::platform::win_utf8
