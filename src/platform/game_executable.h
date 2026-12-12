#pragma once

#include <windows.h>

namespace gdia::platform {

inline bool isX64GameProcess() {
    constexpr wchar_t suffix[] = L"\\x64\\Grim Dawn.exe";
    constexpr int suffixLength = sizeof(suffix) / sizeof(suffix[0]) - 1;
    constexpr DWORD capacity = MAX_PATH * 2;
    wchar_t path[capacity];
    const DWORD length = GetModuleFileNameW(nullptr, path, capacity);
    return length >= static_cast<DWORD>(suffixLength) && length < capacity &&
           CompareStringOrdinal(path + length - suffixLength, suffixLength, suffix, suffixLength, TRUE) == CSTR_EQUAL;
}

}  // namespace gdia::platform
