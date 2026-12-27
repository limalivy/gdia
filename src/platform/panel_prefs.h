#pragma once

#include <windows.h>
#include <cstdlib>
#include <string>

#include "core/loot_filter.h"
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

// 地面装备过滤偏好（独立于布局、自动入库与输入法配置，默认关闭）。
inline loot_filter::Config loadLootFilterPref(const std::string& dir) {
    loot_filter::Config cfg;
    const auto path = pathToWide(panelPrefsPath(dir));
    if (path.empty()) return cfg;

    auto readInt = [&](const wchar_t* key, int fallback) {
        wchar_t buf[16] = {};
        const DWORD n = GetPrivateProfileStringW(L"LootFilter", key, L"", buf, 16, path.c_str());
        if (n == 0) return fallback;
        wchar_t* end = nullptr;
        const long v = wcstol(buf, &end, 10);
        return (end && *end == L'\0') ? static_cast<int>(v) : fallback;
    };

    cfg.enabled = readInt(L"Enabled", 0) == 1;
    cfg.maxOwnedToShow = readInt(L"MaxOwnedToShow", loot_filter::kDefaultOwnedThreshold);
    const int mask = readInt(L"RarityMask", (1 << 1) | (1 << 2));  // 默认：史诗 + 传奇
    cfg.showMonsterInfrequent = (mask & (1 << 0)) != 0;
    cfg.showEpic = (mask & (1 << 1)) != 0;
    cfg.showLegendary = (mask & (1 << 2)) != 0;
    cfg.miAffixMode = (readInt(L"MiAffixMode", 1) == 0) ? loot_filter::AffixMatchMode::BaseOnly
                                                        : loot_filter::AffixMatchMode::BaseAndAffixes;
    cfg.forceShowUniqueAffix = readInt(L"ForceShowUniqueAffix", 1) != 0;
    cfg.forceShowAscendant = readInt(L"ForceShowAscendant", 1) != 0;
    return loot_filter::sanitizeConfig(cfg);
}

inline bool saveLootFilterPref(const std::string& dir, const loot_filter::Config& rawCfg) {
    const auto path = pathToWide(panelPrefsPath(dir));
    if (path.empty()) return false;
    const loot_filter::Config cfg = loot_filter::sanitizeConfig(rawCfg);
    const int mask = (cfg.showMonsterInfrequent ? (1 << 0) : 0) |
                     (cfg.showEpic ? (1 << 1) : 0) |
                     (cfg.showLegendary ? (1 << 2) : 0);
    const auto writeInt = [&](const wchar_t* key, int v) {
        wchar_t buf[16] = {};
        swprintf(buf, 16, L"%d", v);
        return WritePrivateProfileStringW(L"LootFilter", key, buf, path.c_str()) != 0;
    };
    return writeInt(L"Enabled", cfg.enabled ? 1 : 0) &&
           writeInt(L"MaxOwnedToShow", cfg.maxOwnedToShow) &&
           writeInt(L"RarityMask", mask) &&
           writeInt(L"MiAffixMode", cfg.miAffixMode == loot_filter::AffixMatchMode::BaseOnly ? 0 : 1) &&
           writeInt(L"ForceShowUniqueAffix", cfg.forceShowUniqueAffix ? 1 : 0) &&
           writeInt(L"ForceShowAscendant", cfg.forceShowAscendant ? 1 : 0);
}

}  // namespace gdia::platform
