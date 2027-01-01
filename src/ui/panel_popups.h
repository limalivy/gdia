#pragma once
// 面板弹窗、详情卡片、同款对比与设置对话框（零 Win32、零 D3D11、零 game/platform 头、零函数内 static）。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/compare.h"
#include "core/item.h"
#include "core/store_types.h"
#include "ui/panel_host.h"

namespace gdia {
namespace overlay {

inline constexpr uint64_t kDeleteDebounceMs = 200;
inline constexpr size_t kComparisonPageSize = 12;

enum class ComparisonDrag : uint8_t { Idle, Pressed, Panning };

struct ComparisonColumn {
    uint32_t id = 0;
    uint32_t level = 0;
    uint32_t rarityClass = 3;
    std::string name;
};

struct GroupComparison {
    std::string title;
    std::vector<ComparisonColumn> columns;
    std::vector<compare::Row> rows;
    compare::Summary summary;
    std::vector<int> order;
    size_t firstNumber = 1;
    size_t sortRow = 0;
    int direction = 0;
    uint64_t session = 0;
    bool hardcore = false;
    bool onlyDifferences = true;
    ComparisonDrag drag = ComparisonDrag::Idle;
};

struct GroupPaneCache {
    uint32_t previousId = 0;
    uint64_t previousVer = 0;
    uint64_t previousSeq = 0;
    int previousMode = -1;
    size_t page = 0;
    bool linesIncomplete = false;
    uint64_t retryAfterMs = 0;
    std::vector<ItemRecord> records;

    void reset() {
        previousId = 0;
        previousVer = 0;
        previousSeq = 0;
        previousMode = -1;
        page = 0;
        linesIncomplete = false;
        retryAfterMs = 0;
        records.clear();
    }
};

struct PanelPopupState {
    uint64_t deleteEnabledAt = 0;  // 所有详情栏共用，切换装备时仍然生效
    uint32_t confirmDelete = 0;
    std::string confirmName;

    StoreRecoveryAction confirmRecoveryAction = StoreRecoveryAction::None;
    std::string confirmRecoveryTitle;
    std::string confirmRecoveryText;

    GroupComparison groupComparison;
    GroupPaneCache groupPane;

    std::string dismissedImportMessage;
    uint64_t dismissedImportGen = 0;

    bool pickupSaveFailed = false;
    bool imeSaveFailed = false;
    bool lootFilterSaveFailed = false;

    bool modalOpen = false;

    void clearGroupComparison() { groupComparison = {}; }

    void onHide() {
        confirmDelete = 0;
        confirmName.clear();
        clearGroupComparison();
        confirmRecoveryAction = StoreRecoveryAction::None;
        confirmRecoveryTitle.clear();
        confirmRecoveryText.clear();
    }

    void onIdentityChanged() {
        onHide();
        groupPane.reset();
    }

    void resetAll() {
        *this = PanelPopupState{};
    }
};

struct DetailPaneBinding {
    bool grid = false;
    uint32_t* selected = nullptr;
    uint32_t* pinned = nullptr;
    int* pinnedSide = nullptr;
};

void drawDetailPane(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                    const DetailPaneBinding& binding, const ItemRecord* it, int side,
                    bool returnBlocked, bool deleteBlocked, bool refreshing);

void drawItemCard(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                  const DetailPaneBinding& binding, const ItemRecord* item, int side,
                  bool returnBlocked, bool deleteBlocked, bool refreshing);

void drawGroupComparison(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                         uint64_t panelSession, bool blocked, bool refreshing);

bool drawGroupPane(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                   const DetailPaneBinding& binding, uint32_t id, const std::vector<uint32_t>& members,
                   uint64_t appliedSeq, uint64_t panelSession, bool returnBlocked, bool deleteBlocked,
                   bool refreshing);

void handleDeleteShortcut(PanelPopupState& popups, const ItemRecord* sel, bool blocked,
                          bool inGridGroupedItem, uint64_t nowMs);

void drawDeleteConfirmation(IPanelHost& host, PanelPopupState& popups, bool blocked);

void drawImportNotice(const PanelVaultView& vault, PanelPopupState& popups);

void drawStoreRecoveryBanner(IPanelHost& host, PanelPopupState& popups, bool busy,
                             const StoreRecoveryUiState& ui);

void drawSettingsPopup(IPanelHost& host, const PanelHostSnapshot& snap, PanelPopupState& popups,
                       bool storeBlocked, bool& fullscreen);

}  // namespace overlay
}  // namespace gdia
