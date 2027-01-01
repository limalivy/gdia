#pragma once
#include <windows.h>
#include <string>
#include "platform/win_utf8.h"

namespace gdia::platform {
// 返回枚举结束状态。调用方决定目录不存在是否构成错误。
template <class Visit>
DWORD scanDirectory(const std::wstring& pattern, Visit visit) {
    if (pattern.empty()) return ERROR_INVALID_NAME;
    WIN32_FIND_DATAW entry{};
    HANDLE h = FindFirstFileW(pattern.c_str(), &entry);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    do {
        visit(entry);
    } while (FindNextFileW(h, &entry));
    const DWORD error = GetLastError();
    FindClose(h);
    return error == ERROR_NO_MORE_FILES ? ERROR_SUCCESS : error;
}
}  // namespace gdia::platform

namespace gdia::store_detail {
inline std::wstring toWidePath(const std::string& s) {
    return platform::win_utf8::toWide(s);
}

inline std::string toUtf8Path(const std::string& s) {
    const std::string utf8 = platform::win_utf8::pathToUtf8(s);
    return utf8.empty() ? s : utf8;
}

inline bool isMissingWinError(unsigned long error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

inline bool clearReadOnlyAttr(const std::wstring& wpath) {
    if (wpath.empty()) return false;
    const DWORD attrs = GetFileAttributesW(wpath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) ||
        !(attrs & FILE_ATTRIBUTE_READONLY)) return false;
    return SetFileAttributesW(wpath.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY) != 0;
}

inline bool removeDiskFile(const std::string& path) {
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

inline bool replaceDiskFile(const std::wstring& temp, const std::wstring& target) {
    if (MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    return GetLastError() == ERROR_ACCESS_DENIED && clearReadOnlyAttr(target) &&
           MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING);
}
}  // namespace gdia::store_detail
