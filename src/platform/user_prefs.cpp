// 本机用户偏好唯一实现：统一管理 %LOCALAPPDATA%\GDIB\panel.ini 全部 4 组偏好（全量 UTF-16 W 版接口）。
#include "platform/user_prefs.h"

#include <windows.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <mutex>

#include "platform/log.h"
#include "platform/paths.h"
#include "platform/win_utf8.h"

namespace gdia::platform::user_prefs {
namespace {

struct UserPrefsState {
    std::mutex mu;
    std::string dir;
    bool loaded = false;
    bool layoutUpgradePending = false;
    UserPrefs prefs;
};

UserPrefsState g_state;

}  // namespace

std::string prefsFilePath(const std::string& dir) {
    return dir.empty() ? std::string{} : dir + "\\panel.ini";
}

PanelLayoutPrefs loadPanelLayout(const std::string& dir, bool* needsUpgradeOut) {
    if (needsUpgradeOut) *needsUpgradeOut = false;
    PanelLayoutPrefs out;
    const auto path = pathToWide(prefsFilePath(dir));
    if (path.empty()) return out;

    wchar_t wdata[160] = {};
    const DWORD n = GetPrivateProfileStringW(L"Panel", L"Layout", L"", wdata, 160, path.c_str());
    if (n == 0) return out;
    const std::string data = win_utf8::toUtf8(std::wstring_view(wdata, n));

    std::array<int, 9> vals{};
    char extra = 0;
    const bool versioned = std::sscanf(data.c_str(), "v2 %d %d %d %d %d %d %d %d %c",
                                       &vals[0], &vals[1], &vals[2], &vals[3],
                                       &vals[4], &vals[5], &vals[6], &vals[7], &extra) == 8;
    const int fields = versioned ? 8
                                 : std::sscanf(data.c_str(), "%d %d %d %d %d %d %d %d %d %c",
                                               &vals[0], &vals[1], &vals[2], &vals[3], &vals[4],
                                               &vals[5], &vals[6], &vals[7], &vals[8], &extra);
    if (fields == 8 || fields == 9) {
        out.fullscreen = vals[0] != 0;
        out.grid = vals[1] != 0;
        out.sort = vals[2];
        out.split = vals[3];
        // 九字段旧版在分栏后曾有已移除的旧分栏；无版本八字段可能已写回错位尺寸，不复用其坐标。
        if (versioned || fields == 9) {
            const size_t pos = versioned ? 4 : 5;
            out.winX = vals[pos];
            out.winY = vals[pos + 1];
            out.winW = vals[pos + 2];
            out.winH = vals[pos + 3];
        }
        if (needsUpgradeOut) *needsUpgradeOut = !versioned;
    }
    return sanitizePanelLayout(out);
}

bool savePanelLayout(const std::string& dir, const PanelLayoutPrefs& raw) {
    const auto path = pathToWide(prefsFilePath(dir));
    if (path.empty()) return false;
    const PanelLayoutPrefs p = sanitizePanelLayout(raw);
    wchar_t wdata[160] = {};
    std::swprintf(wdata, 160, L"v2 %d %d %d %d %d %d %d %d",
                  p.fullscreen ? 1 : 0, p.grid ? 1 : 0, p.sort, p.split,
                  p.winX, p.winY, p.winW, p.winH);
    return WritePrivateProfileStringW(L"Panel", L"Layout", wdata, path.c_str()) != 0;
}

bool loadGroundPickup(const std::string& dir) {
    const auto path = pathToWide(prefsFilePath(dir));
    if (path.empty()) return false;
    wchar_t value[4] = {};
    return GetPrivateProfileStringW(L"Pickup", L"Enabled", L"", value, 4, path.c_str()) == 1 &&
           value[0] == L'1';
}

bool saveGroundPickup(const std::string& dir, bool enabled) {
    const auto path = pathToWide(prefsFilePath(dir));
    return !path.empty() &&
           WritePrivateProfileStringW(L"Pickup", L"Enabled", enabled ? L"1" : L"0", path.c_str()) != 0;
}

bool loadExclusiveFsImeSuppress(const std::string& dir) {
    const auto path = pathToWide(prefsFilePath(dir));
    if (path.empty()) return true;
    wchar_t value[4] = {};
    if (GetPrivateProfileStringW(L"IME", L"SuppressInExclusiveFullscreen", L"", value, 4, path.c_str()) == 1 &&
        value[0] == L'0') {
        return false;
    }
    return true;
}

bool saveExclusiveFsImeSuppress(const std::string& dir, bool enabled) {
    const auto path = pathToWide(prefsFilePath(dir));
    return !path.empty() &&
           WritePrivateProfileStringW(L"IME", L"SuppressInExclusiveFullscreen",
                                      enabled ? L"1" : L"0", path.c_str()) != 0;
}

loot_filter::Config loadLootFilter(const std::string& dir) {
    loot_filter::Config cfg;
    const auto path = pathToWide(prefsFilePath(dir));
    if (path.empty()) return cfg;

    auto readInt = [&](const wchar_t* key, int fallback) {
        wchar_t buf[16] = {};
        const DWORD n = GetPrivateProfileStringW(L"LootFilter", key, L"", buf, 16, path.c_str());
        if (n == 0) return fallback;
        wchar_t* end = nullptr;
        const long v = std::wcstol(buf, &end, 10);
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

bool saveLootFilter(const std::string& dir, const loot_filter::Config& rawCfg) {
    const auto path = pathToWide(prefsFilePath(dir));
    if (path.empty()) return false;
    const loot_filter::Config cfg = loot_filter::sanitizeConfig(rawCfg);
    const int mask = (cfg.showMonsterInfrequent ? (1 << 0) : 0) |
                     (cfg.showEpic ? (1 << 1) : 0) |
                     (cfg.showLegendary ? (1 << 2) : 0);
    const auto writeInt = [&](const wchar_t* key, int v) {
        wchar_t buf[16] = {};
        std::swprintf(buf, 16, L"%d", v);
        return WritePrivateProfileStringW(L"LootFilter", key, buf, path.c_str()) != 0;
    };
    return writeInt(L"Enabled", cfg.enabled ? 1 : 0) &&
           writeInt(L"MaxOwnedToShow", cfg.maxOwnedToShow) &&
           writeInt(L"RarityMask", mask) &&
           writeInt(L"MiAffixMode", cfg.miAffixMode == loot_filter::AffixMatchMode::BaseOnly ? 0 : 1) &&
           writeInt(L"ForceShowUniqueAffix", cfg.forceShowUniqueAffix ? 1 : 0) &&
           writeInt(L"ForceShowAscendant", cfg.forceShowAscendant ? 1 : 0);
}

void init(const std::string& dir) {
    bool needsUpgrade = false;
    UserPrefs loaded;
    if (!dir.empty()) {
        loaded.layout = loadPanelLayout(dir, &needsUpgrade);
        loaded.interaction.groundPickup = loadGroundPickup(dir);
        loaded.interaction.exclusiveFsImeSuppress = loadExclusiveFsImeSuppress(dir);
        loaded.lootFilter = loadLootFilter(dir);
    }
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        g_state.dir = dir;
        g_state.prefs = loaded;
        g_state.layoutUpgradePending = needsUpgrade;
        g_state.loaded = !dir.empty();
    }
    logf("地面拾取自动入库设置：%s", loaded.interaction.groundPickup ? "开" : "关");
    logf("IME 独占全屏防切出设置：%s", loaded.interaction.exclusiveFsImeSuppress ? "开" : "关");
}

bool initialized() {
    std::lock_guard<std::mutex> lk(g_state.mu);
    return g_state.loaded;
}

PanelLayoutPrefs panelLayout() {
    std::lock_guard<std::mutex> lk(g_state.mu);
    return g_state.prefs.layout;
}

bool layoutNeedsUpgrade() {
    std::lock_guard<std::mutex> lk(g_state.mu);
    return g_state.layoutUpgradePending;
}

bool setPanelLayout(const PanelLayoutPrefs& raw) {
    const PanelLayoutPrefs p = sanitizePanelLayout(raw);
    std::string dir;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        g_state.prefs.layout = p;
        dir = g_state.dir;
    }
    if (dir.empty()) return false;
    const bool ok = savePanelLayout(dir, p);
    if (ok) {
        std::lock_guard<std::mutex> lk(g_state.mu);
        g_state.layoutUpgradePending = false;
    }
    return ok;
}

InteractionPrefs interaction() {
    std::lock_guard<std::mutex> lk(g_state.mu);
    return g_state.prefs.interaction;
}

bool setInteraction(const InteractionPrefs& options) {
    std::string dir;
    InteractionPrefs previous;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        previous = g_state.prefs.interaction;
        g_state.prefs.interaction = options;
        dir = g_state.dir;
    }
    if (dir.empty()) return false;
    // 本次游戏立即生效。只写发生变化的键，保留现有 INI 格式和其它偏好。
    const bool pickupOk = previous.groundPickup == options.groundPickup ||
                          saveGroundPickup(dir, options.groundPickup);
    const bool imeOk = previous.exclusiveFsImeSuppress == options.exclusiveFsImeSuppress ||
                       saveExclusiveFsImeSuppress(dir, options.exclusiveFsImeSuppress);
    return pickupOk && imeOk;
}

loot_filter::Config lootFilter() {
    std::lock_guard<std::mutex> lk(g_state.mu);
    return g_state.prefs.lootFilter;
}

bool setLootFilter(const loot_filter::Config& raw) {
    const loot_filter::Config cfg = loot_filter::sanitizeConfig(raw);
    std::string dir;
    {
        std::lock_guard<std::mutex> lk(g_state.mu);
        g_state.prefs.lootFilter = cfg;
        dir = g_state.dir;
    }
    return !dir.empty() && saveLootFilter(dir, cfg);
}

void resetForTest() {
    std::lock_guard<std::mutex> lk(g_state.mu);
    g_state.dir.clear();
    g_state.loaded = false;
    g_state.layoutUpgradePending = false;
    g_state.prefs = UserPrefs{};
}

}  // namespace gdia::platform::user_prefs
