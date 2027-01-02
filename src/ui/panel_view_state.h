#pragma once
// 面板视图状态结构体（零 Win32、零 D3D11、零 ImGui、零 game/platform 头）：
// 独立于 ui/panel.h，使 panel_banners / panel_filters 与 panel 单向依赖、彻底解环。

#include <cstdint>
#include <string>

#include "core/panel_model.h"
#include "core/user_prefs.h"
#include "ui/panel_popups.h"
#include "ui/panel_query.h"

namespace gdia {
namespace overlay {

struct PanelViewState {
    explicit PanelViewState(QueryExecMode queryMode = QueryExecMode::AsyncWorkerDetached)
        : query(queryMode) {}

    // 选中 / 固定（只影响显示，不影响库存）
    uint32_t selected = 0;
    uint32_t pinned = 0;
    int pinnedSide = -1;  // 0=左 1=右
    bool selectedInMatches = false;

    // 会话与模式切库追踪
    uint64_t panelSession = 0;
    int visibleMode = -1;
    uint64_t visibleGeneration = 0;

    // 搜索与筛选输入
    char search[160] = {};
    char statName[80] = {};
    int statMin = panel::kStatMinDefault;
    int statMax = panel::kStatMaxDefault;
    char statMinText[16] = {};
    char statMaxText[16] = {};
    bool statMinInvalid = false;
    bool statMaxInvalid = false;
    bool statRangeEditing = false;
    std::string typeFilter;
    bool rar[5] = {true, true, true, true, true};
    bool socketedOnly = false;
    bool ascendedOnly = false;
    int levelMin = 0;
    int levelMax = 100;

    // 布局偏好
    int sort = 0;
    bool grid = false;
    bool fullscreen = true;
    int split = 300;
    float windowPosX = -1.0f;
    float windowPosY = -1.0f;
    float windowSizeX = 0.0f;
    float windowSizeY = 0.0f;
    float appliedWinPosX = -1.0f;
    float appliedWinPosY = -1.0f;
    float appliedWinSizeX = 0.0f;
    float appliedWinSizeY = 0.0f;
    float lastScreenX = 0.0f;
    float lastScreenY = 0.0f;
    PanelLayoutPrefs savedLayoutPrefs{};
    bool layoutPrefsLoaded = false;

    PanelQueryStore query;
    PanelPopupState popups;

    void clearPinnedItem() {
        pinned = 0;
        pinnedSide = -1;
    }

    void setGridView(bool g) {
        if (g) clearPinnedItem();
        else popups.clearGroupComparison();
        grid = g;
    }

    void clearFilters() {
        search[0] = statName[0] = statMinText[0] = statMaxText[0] = '\0';
        statMin = panel::kStatMinDefault;
        statMax = panel::kStatMaxDefault;
        statMinInvalid = false;
        statMaxInvalid = false;
        statRangeEditing = false;
        levelMin = 0;
        levelMax = 100;
        typeFilter.clear();
        socketedOnly = ascendedOnly = false;
        for (bool& r : rar) r = true;
    }

    void resetAll() {
        selected = 0;
        pinned = 0;
        pinnedSide = -1;
        selectedInMatches = false;
        panelSession = 0;
        visibleMode = -1;
        visibleGeneration = 0;
        clearFilters();
        sort = 0;
        grid = false;
        fullscreen = true;
        split = 300;
        windowPosX = windowPosY = -1.0f;
        windowSizeX = windowSizeY = 0.0f;
        appliedWinPosX = appliedWinPosY = -1.0f;
        appliedWinSizeX = appliedWinSizeY = 0.0f;
        lastScreenX = lastScreenY = 0.0f;
        savedLayoutPrefs = {};
        layoutPrefsLoaded = false;
        query.resetAll();
        popups.resetAll();
    }
};

}  // namespace overlay
}  // namespace gdia
