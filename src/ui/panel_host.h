#pragma once
#include <optional>
// 面板宿主边界契约：纯数据快照 + 窄操作/查询接口（零 Win32、零 D3D11、零 ImGui、零 game/platform 头）。
// 实机由 app/LivePanelHost 对接真实游戏与存档；离线自动化测试与独立 UI 沙盒由 FakePanelHost 注入。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "core/item.h"
#include "core/loot_filter.h"
#include "core/query_types.h"
#include "core/store_types.h"
#include "core/text.h"
#include "core/user_prefs.h"

namespace gdia {
namespace overlay {

struct ImeBarView {
    int inputMode = 0;  // 0=未知 1=关闭 2=英文 3=中文
    std::string composition;
    std::vector<std::string> candidates;
    int selectedCandidate = -1;
};

struct PanelWorldView {
    bool gameConnected = false;
    bool worldAlive = false;
    bool hardcore = false;
    bool gameDataLoaded = false;
    bool activeModKnown = false;
    std::string activeMod;
    long returnedCount = 0;
};

struct PanelVaultView {
    bool storeInitialized = false;
    uint64_t dataVersion = 0;
    uint64_t generation = 0;
    size_t totalCount = 0;
    size_t modeCount = 0;
    size_t maxItems = 500000;
    size_t pendingInsertCount = 0;
    size_t descIndexFailedCount = 0;
    std::string storeModeLabel;
    std::string storeSwitchNotice;
    StoreRecoveryUiState storeUi;
};

struct PanelRefreshView {
    bool dataChanged = false;
    bool cacheDetailsMissing = false;
    bool canRefreshCache = false;
    bool busy = false;
    bool writing = false;
    long done = 0;
    long total = 0;
    std::string failMessage;
    DescRepairStatus repairStatus = DescRepairStatus::Idle;
    std::string repairFailMessage;
    std::string displayTextDegradeCode;
};

struct PanelDeleteView {
    DeleteStatus status = DeleteStatus::Ready;
    std::string failMessage;
};

struct PanelSettingsView {
    bool groundPickupAvailable = false;
    InteractionPrefs interaction;
    bool lootFilterAvailable = false;
    loot_filter::Config lootFilterConfig;
    bool prefsInitialized = false;
    PanelLayoutPrefs panelLayout;
    bool layoutNeedsUpgrade = false;
};

struct PanelHostSnapshot {
    uint64_t nowMs = 0;
    const char* buildCommit = "unknown";
    PanelWorldView world;
    PanelVaultView vault;
    PanelRefreshView refresh;
    PanelDeleteView deletion;
    PanelSettingsView settings;
    ImeBarView ime;
};

class IPanelReader {
public:
    virtual ~IPanelReader() = default;
    // ---- 只读库存与 SQLite 检索后端（供 PanelQueryStore 及详情卡片使用）
    virtual bool readItem(uint32_t id, ItemRecord& out, bool withLines = true) const = 0;
    virtual std::shared_ptr<const ItemList> readSnapshot(uint64_t* versionOut = nullptr) const = 0;
    virtual std::vector<uint32_t> readQueuedIds() const = 0;
    virtual std::vector<uint32_t> readNonAvailableIds() const = 0;
    virtual bool queryIds(const DescQueryParams& params, DescQueryIdsResult& out) const = 0;
    virtual bool listTypes(bool hardcore, std::vector<std::string>& outTypes,
                           size_t* modeCount = nullptr) const = 0;
    virtual bool fetchRows(const std::vector<uint32_t>& ids, std::vector<DescQueryRow>& outRows) const = 0;
    virtual bool loadLines(uint32_t id, std::vector<TextLine>& outLines) const = 0;
    virtual void interruptQuery() const = 0;
    virtual void closeQueryConn() const = 0;
};

// 一帧内复用同一份只读快照。调用方持有快照期间返回的指针有效。
inline const ItemRecord* findPanelItem(const std::shared_ptr<const ItemList>& items, uint32_t id) {
    if (!items) return nullptr;
    auto it = std::lower_bound(items->begin(), items->end(), id,
                               [](const ItemPtr& p, uint32_t key) { return p->id < key; });
    return it != items->end() && (*it)->id == id ? it->get() : nullptr;
}

class IPanelHost {
public:
    virtual ~IPanelHost() = default;

    // ---- 帧首统一读取宿主只读快照
    virtual PanelHostSnapshot snapshot() const = 0;

    // ---- 面板几何与窗口控制
    virtual void setPanelRect(int32_t left, int32_t top, int32_t right, int32_t bottom) = 0;
    virtual void requestClosePanel() = 0;

    // ---- 业务操作（面板仅提交意图，绝不直改底层存档）
    virtual void requestInsert(uint32_t id) = 0;
    virtual void cancelPendingInserts() = 0;
    virtual void requestDelete(uint32_t id) = 0;
    virtual void clearDeleteFailed() = 0;
    virtual void requestStoreRecovery(StoreRecoveryAction action) = 0;
    virtual void dismissStoreNotice() = 0;
    virtual void dismissStoreSwitchNotice() = 0;

    virtual void requestRefresh() = 0;
    virtual void clearRefreshFailed() = 0;
    virtual void requestRepairDescIndex() = 0;
    virtual void clearRepairFailed() = 0;

    virtual bool setInteraction(const InteractionPrefs& options) = 0;
    virtual bool setLootFilterConfig(const loot_filter::Config& cfg) = 0;
    virtual bool savePanelLayout(const PanelLayoutPrefs& prefs) = 0;

    // ---- 外观与图标（不透明纹理句柄，避免 UI 层依赖 D3D11 头）
    virtual std::optional<text::Color> textStyleColor(uint32_t cls) const = 0;
    virtual uintptr_t itemIconTexture(const ItemRecord& item, uint32_t* w, uint32_t* h) = 0;
    virtual uintptr_t overlayIconTexture(const ItemRecord& item, uint32_t* w, uint32_t* h) = 0;

    virtual const IPanelReader& reader() const = 0;

    // ---- 可选慢查询性能日志（离线模拟默认空操作）
    virtual void logQueryPerf(uint64_t ver, uint64_t seq, size_t matchedRows, size_t modeCount,
                              double elapsedMs) const {
        (void)ver;
        (void)seq;
        (void)matchedRows;
        (void)modeCount;
        (void)elapsedMs;
    }
};

}  // namespace overlay
}  // namespace gdia
