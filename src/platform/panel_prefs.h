#pragma once

#include <windows.h>
#include <string>

#include "platform/paths.h"

namespace gdia::platform {

inline std::string panelPrefsPath(const std::string& dir) {
    return dir.empty() ? std::string{} : dir + "\\panel.ini";
}

// 独立于 Panel/Layout，旧版布局和缺失、无效的开关值均不会开启自动入库。
inline bool loadGroundPickupPref(const std::string& dir) {
    const auto path = pathToWide(panelPrefsPath(dir));
    if (path.empty()) return false;
    wchar_t value[4] = {};
    return GetPrivateProfileStringW(L"Pickup", L"Enabled", L"", value, 4, path.c_str()) == 1 &&
           value[0] == L'1';
}

inline bool saveGroundPickupPref(const std::string& dir, bool enabled) {
    const auto path = pathToWide(panelPrefsPath(dir));
    return !path.empty() && WritePrivateProfileStringW(L"Pickup", L"Enabled", enabled ? L"1" : L"0", path.c_str());
}

// 独占全屏下防输入法把游戏顶出全屏：默认开启（仅显式写入 "0" 时关闭），独立于布局与地面拾取配置。
inline bool loadExclusiveFsImeSuppressPref(const std::string& dir) {
    const auto path = pathToWide(panelPrefsPath(dir));
    if (path.empty()) return true;
    wchar_t value[4] = {};
    if (GetPrivateProfileStringW(L"IME", L"SuppressInExclusiveFullscreen", L"", value, 4, path.c_str()) == 1 &&
        value[0] == L'0') {
        return false;
    }
    return true;
}

inline bool saveExclusiveFsImeSuppressPref(const std::string& dir, bool enabled) {
    const auto path = pathToWide(panelPrefsPath(dir));
    return !path.empty() &&
           WritePrivateProfileStringW(L"IME", L"SuppressInExclusiveFullscreen", enabled ? L"1" : L"0", path.c_str());
}

}  // namespace gdia::platform
