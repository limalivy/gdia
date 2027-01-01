#pragma once
// 本机用户偏好唯一读写入口（%LOCALAPPDATA%\GDIB\panel.ini，全量 UTF-16 W 版路径读写）。
// 业务层与 UI 层严禁直接调用 Win32 GetPrivateProfile*/WritePrivateProfile*。
#include <string>

#include "core/user_prefs.h"

namespace gdia::platform::user_prefs {

// 返回指定目录下的 panel.ini 路径
std::string prefsFilePath(const std::string& dir);

// 无状态文件读写（供初始化与离线单测直接调用）
PanelLayoutPrefs loadPanelLayout(const std::string& dir, bool* needsUpgradeOut = nullptr);
bool savePanelLayout(const std::string& dir, const PanelLayoutPrefs& layout);

bool loadGroundPickup(const std::string& dir);
bool saveGroundPickup(const std::string& dir, bool enabled);

bool loadExclusiveFsImeSuppress(const std::string& dir);
bool saveExclusiveFsImeSuppress(const std::string& dir, bool enabled);

loot_filter::Config loadLootFilter(const std::string& dir);
bool saveLootFilter(const std::string& dir, const loot_filter::Config& cfg);

// 会话级本机偏好单点管理（在 initStore 拿到目录后一次性加载，全仓共享）
void init(const std::string& dir);
bool initialized();
UserPrefs snapshot();

PanelLayoutPrefs panelLayout();
bool layoutNeedsUpgrade();
bool setPanelLayout(const PanelLayoutPrefs& layout);

bool groundPickup();
bool setGroundPickup(bool enabled);

bool exclusiveFsImeSuppress();
bool setExclusiveFsImeSuppress(bool enabled);

loot_filter::Config lootFilter();
bool setLootFilter(const loot_filter::Config& cfg);

void resetForTest();

}  // namespace gdia::platform::user_prefs
