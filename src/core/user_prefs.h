#pragma once
// 本机用户偏好纯数据结构（核心层零平台/Win32 依赖，供 UI、业务层与平台 INI 读写共享）。
#include <algorithm>
#include <cstdint>

#include "core/loot_filter.h"

namespace gdia {

struct PanelLayoutPrefs {
    bool fullscreen = true;
    bool grid = false;
    int sort = 0;       // 0=等级降序 1=等级升序 2=名称 3=最近入库 4=数量降序
    int split = 300;    // 左侧列表占比千分比 [150, 800]
    int winX = -1;
    int winY = -1;
    int winW = 0;
    int winH = 0;

    bool operator==(const PanelLayoutPrefs& o) const {
        return fullscreen == o.fullscreen && grid == o.grid && sort == o.sort && split == o.split &&
               winX == o.winX && winY == o.winY && winW == o.winW && winH == o.winH;
    }
    bool operator!=(const PanelLayoutPrefs& o) const { return !(*this == o); }
};

inline PanelLayoutPrefs sanitizePanelLayout(PanelLayoutPrefs p) {
    p.sort = std::clamp(p.sort, 0, 4);
    p.split = std::clamp(p.split, 150, 800);
    return p;
}

struct InteractionPrefs {
    bool groundPickup = false;
    bool exclusiveFsImeSuppress = true;
};

struct UserPrefs {
    PanelLayoutPrefs layout;
    InteractionPrefs interaction;
    loot_filter::Config lootFilter;
};

}  // namespace gdia
