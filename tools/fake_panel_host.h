#pragma once
// 脱离游戏宿主的内存面板替身（供 tests/ui_sim_test.cpp 与 tools/ui_sandbox.cpp 共用）：
// 复用 core/query 与 core/panel_model 实现真实筛选/拼音/属性/分组/排序语义，支持虚拟时钟与故障注入。

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "core/item.h"
#include "core/panel_model.h"
#include "core/query.h"
#include "core/text.h"
#include "ui/panel_host.h"

namespace gdia::tools {

enum class HostCommandKind : uint8_t {
    RequestInsert,
    CancelPendingInserts,
    RequestDelete,
    ClearDeleteFailed,
    RequestStoreRecovery,
    DismissStoreNotice,
    DismissStoreSwitchNotice,
    RequestRefresh,
    ClearRefreshFailed,
    RequestRepairDescIndex,
    SetGroundPickup,
    SetExclusiveFsIme,
    SetLootFilter,
    SavePanelLayout,
    RequestClosePanel,
    CloseQueryConn,
};

struct HostCommand {
    HostCommandKind kind = HostCommandKind::RequestClosePanel;
    uint32_t itemId = 0;
    bool boolVal = false;
    StoreRecoveryAction recoveryAction = StoreRecoveryAction::None;
    loot_filter::Config lootFilter{};
    PanelLayoutPrefs layout{};
};

class FakePanelHost final : public overlay::IPanelHost {
public:
    FakePanelHost() {
        snap_.nowMs = 10000;
        snap_.buildCommit = "simtest0";
        snap_.world.gameConnected = true;
        snap_.world.worldAlive = true;
        snap_.world.hardcore = false;
        snap_.world.gameDataLoaded = true;
        snap_.world.activeModKnown = true;
        snap_.world.activeMod = "";
        snap_.vault.storeInitialized = true;
        snap_.vault.dataVersion = 1;
        snap_.vault.generation = 1;
        snap_.vault.maxItems = 500000;
        snap_.vault.storeModeLabel = "本地库";
        snap_.vault.storeUi.status.writable = true;
        snap_.vault.storeUi.status.modeLabel = "本地库";
        snap_.settings.groundPickupAvailable = true;
        snap_.settings.lootFilterAvailable = true;
        snap_.settings.prefsInitialized = true;
        snap_.settings.exclusiveFsImeSuppress = true;
        items_ = std::make_shared<ItemList>();
        rebuildCache();
    }

    // ---- 直接配置状态与虚拟时钟
    overlay::PanelHostSnapshot& mutableSnapshot() { return snap_; }
    const overlay::PanelHostSnapshot& rawSnapshot() const { return snap_; }
    void advanceMs(uint64_t deltaMs) { snap_.nowMs += deltaMs; }
    void setNowMs(uint64_t ms) { snap_.nowMs = ms; }

    // 注入查询异常 / 偏好保存失败
    DescQueryError injectedQueryError = DescQueryError::None;
    int injectedSqliteRc = 0;
    bool failPickupSave = false;
    bool failImeSave = false;
    bool failLootFilterSave = false;
    bool failLayoutSave = false;
    bool applyMutationsInline = false;  // 沙盒交互模式开启后，点取回/删除/改设置直接反映到内存状态

    int32_t lastRect[4] = {0, 0, 0, 0};
    std::vector<HostCommand> commands;
    mutable int queryCalls = 0;

    void clearCommands() { commands.clear(); }

    bool hasCommand(HostCommandKind k) const {
        return std::any_of(commands.begin(), commands.end(), [k](const HostCommand& c) { return c.kind == k; });
    }

    size_t countCommand(HostCommandKind k) const {
        return static_cast<size_t>(std::count_if(commands.begin(), commands.end(),
                                                 [k](const HostCommand& c) { return c.kind == k; }));
    }

    // ---- 内存装备管理
    uint32_t addItem(ItemRecord item) {
        if (item.id == 0) item.id = nextId_++;
        else nextId_ = std::max(nextId_, item.id + 1);
        if (item.name.empty()) item.name = text::displayName(item);
        const uint32_t assignedId = item.id;
        auto next = std::make_shared<ItemList>(*items_);
        next->push_back(std::make_shared<const ItemRecord>(std::move(item)));
        items_ = std::move(next);
        bumpVersion();
        return assignedId;
    }

    bool removeItem(uint32_t id) {
        auto next = std::make_shared<ItemList>();
        bool removed = false;
        for (const auto& it : *items_) {
            if (it && it->id == id) {
                removed = true;
                continue;
            }
            next->push_back(it);
        }
        if (!removed) return false;
        items_ = std::move(next);
        bumpVersion();
        return true;
    }

    void clearItems(bool bumpGeneration = false) {
        items_ = std::make_shared<ItemList>();
        nextId_ = 1;
        if (bumpGeneration) ++snap_.vault.generation;
        bumpVersion();
    }

    bool setReturnState(uint32_t id, ReturnState st) {
        auto next = std::make_shared<ItemList>();
        next->reserve(items_->size());
        bool found = false;
        for (const auto& it : *items_) {
            if (it && it->id == id) {
                auto copy = std::make_shared<ItemRecord>(*it);
                copy->returnState = st;
                next->push_back(std::move(copy));
                found = true;
            } else {
                next->push_back(it);
            }
        }
        if (!found) return false;
        items_ = std::move(next);
        bumpVersion();
        return true;
    }

    void bumpGeneration() {
        ++snap_.vault.generation;
        bumpVersion();
    }

    void bumpVersion() {
        ++snap_.vault.dataVersion;
        rebuildCache();
    }

    // 批量生成覆盖全品级、双模式、同款分组、镶嵌、飞升、跨Mod、堆叠与彩虹词条的合成测试数据
    void seedStandardDataset(size_t count = 60) {
        clearItems(true);
        struct Preset {
            const char* base;
            const char* name;
            uint32_t level;
            uint32_t rarity;
            const char* statLine;
            bool socketed;
            bool ascended;
            bool hardcore;
            const char* mod;
            uint32_t stack;
        };
        const Preset corePresets[] = {
            {"records/items/gearweapons/swords1h/d001_fire.dbr", "烈焰断钢剑", 94, 7, "+120% 火焰伤害", true, false, false, "", 1},
            {"records/items/gearweapons/swords1h/d002_ice.dbr", "寒冰裂隙刃", 84, 6, "+85% 冰冷伤害", false, false, false, "", 1},
            {"records/items/gearhead/c001_mi_helm.dbr", "双绿特绿战盔", 94, 5, "+42% 闪电抗性", false, true, false, "", 1},
            {"records/items/gearaccessories/rings/d003_ring.dbr", "^R彩虹^Y传奇^-指环", 94, 7, "+150 攻击能力", false, false, false, "", 1},
            {"records/items/gearshoulders/d004_crossmod.dbr", "异界Mod护肩", 75, 7, "+30% 元素抗性", false, false, false, "grim_custom_mod", 1},
            {"records/items/gearweapons/axes1h/b005_stack.dbr", "旧堆叠战斧", 50, 4, "+20% 物理伤害", false, false, false, "", 3},
            {"records/items/gearhead/d006_hc_helm.dbr", "专家模式头盔", 94, 7, "+18% 生命值", false, false, true, "", 1},
        };
        for (const auto& p : corePresets) {
            ItemRecord r;
            r.baseRecord = p.base;
            r.name = p.name;
            r.level = p.level;
            r.hardcore = p.hardcore;
            r.mod = p.mod;
            r.stackSize = p.stack;
            r.seed = nextId_ * 17u;
            if (p.socketed) r.materiaRecord = "records/items/materia/compa_ember.dbr";
            if (p.ascended) r.ascendant1 = "records/items/lootaffixes/ascended/a01.dbr";
            r.lines = {{p.rarity, p.name}, {0, p.statLine}, {0, "+12% 攻击速度"}};
            addItem(std::move(r));
        }

        // 添加 15 件同款传奇胸甲以验证同款分组、分页（12/页）与属性对比弹窗
        for (int i = 0; i < 15; ++i) {
            ItemRecord dup;
            dup.baseRecord = "records/items/geartorso/d010_dup_chest.dbr";
            dup.name = "曙光圣甲";
            dup.level = 94;
            dup.seed = static_cast<uint32_t>(1000 + i);
            char dmgBuf[64];
            std::snprintf(dmgBuf, sizeof(dmgBuf), "+%d%% 火焰伤害", 80 + i * 5);
            char resBuf[64];
            std::snprintf(resBuf, sizeof(resBuf), "+%d%% 火焰抗性", 20 + (i % 4) * 5);
            dup.lines = {{7, "曙光圣甲"}, {0, dmgBuf}, {0, resBuf}};
            if (i == 0) dup.lines.push_back({0, "+5% 移动速度"});
            addItem(std::move(dup));
        }

        // 补足到 count 件用于虚拟滚动页缓存测试
        while (items_->size() < count) {
            const size_t idx = items_->size();
            ItemRecord r;
            const bool isSword = (idx % 2 == 0);
            r.baseRecord = isSword ? ("records/items/gearweapons/swords1h/gen_" + std::to_string(idx) + ".dbr")
                                   : ("records/items/gearlegs/gen_" + std::to_string(idx) + ".dbr");
            r.name = (isSword ? "测试长剑 #" : "测试护腿 #") + std::to_string(idx);
            r.level = static_cast<uint32_t>(10 + (idx % 90));
            const uint32_t cls = static_cast<uint32_t>(3 + (idx % 5));
            r.seed = static_cast<uint32_t>(2000 + idx);
            char stat[64];
            std::snprintf(stat, sizeof(stat), "+%zu%% 物理伤害", 10 + (idx % 80));
            r.lines = {{cls, r.name}, {0, stat}};
            addItem(std::move(r));
        }
    }

    // ---- IPanelHost 实现
    overlay::PanelHostSnapshot snapshot() const override {
        overlay::PanelHostSnapshot out = snap_;
        size_t nNorm = 0, nHard = 0, nQueued = 0;
        for (const auto& it : *items_) {
            if (!it) continue;
            if (it->hardcore) ++nHard;
            else ++nNorm;
            if (it->returnState == ReturnState::Queued) ++nQueued;
        }
        out.vault.totalCount = items_->size();
        out.vault.modeCount = out.world.hardcore ? nHard : nNorm;
        if (applyMutationsInline) out.vault.pendingInsertCount = nQueued;
        else if (out.vault.pendingInsertCount == 0) out.vault.pendingInsertCount = nQueued;
        return out;
    }

    void setPanelRect(int32_t left, int32_t top, int32_t right, int32_t bottom) override {
        lastRect[0] = left;
        lastRect[1] = top;
        lastRect[2] = right;
        lastRect[3] = bottom;
    }

    void requestClosePanel() override {
        commands.push_back({HostCommandKind::RequestClosePanel});
    }

    void requestInsert(uint32_t id) override {
        HostCommand c{HostCommandKind::RequestInsert};
        c.itemId = id;
        commands.push_back(c);
        if (applyMutationsInline) setReturnState(id, ReturnState::Queued);
    }

    void cancelPendingInserts() override {
        commands.push_back({HostCommandKind::CancelPendingInserts});
        if (applyMutationsInline) {
            auto next = std::make_shared<ItemList>();
            next->reserve(items_->size());
            for (const auto& it : *items_) {
                if (it && it->returnState == ReturnState::Queued) {
                    auto copy = std::make_shared<ItemRecord>(*it);
                    copy->returnState = ReturnState::Available;
                    next->push_back(std::move(copy));
                } else {
                    next->push_back(it);
                }
            }
            items_ = std::move(next);
            bumpVersion();
        }
    }

    void requestDelete(uint32_t id) override {
        HostCommand c{HostCommandKind::RequestDelete};
        c.itemId = id;
        commands.push_back(c);
        if (applyMutationsInline) removeItem(id);
    }

    void clearDeleteFailed() override {
        commands.push_back({HostCommandKind::ClearDeleteFailed});
        if (applyMutationsInline) {
            snap_.deletion.status = DeleteStatus::Ready;
            snap_.deletion.failMessage.clear();
        }
    }

    void requestStoreRecovery(StoreRecoveryAction action) override {
        HostCommand c{HostCommandKind::RequestStoreRecovery};
        c.recoveryAction = action;
        commands.push_back(c);
        if (applyMutationsInline) {
            snap_.vault.storeUi.issueText.clear();
            snap_.vault.storeUi.status.writable = true;
            snap_.vault.storeUi.status.blockReason.clear();
            snap_.vault.storeUi.status.primaryAction = StoreRecoveryAction::None;
            snap_.vault.storeUi.status.secondaryAction = StoreRecoveryAction::None;
            snap_.vault.storeUi.pending = false;
            if (action == StoreRecoveryAction::ResetEmptyVault) clearItems(true);
        }
    }

    void dismissStoreNotice() override {
        commands.push_back({HostCommandKind::DismissStoreNotice});
        if (applyMutationsInline) snap_.vault.storeUi.status.notice.clear();
    }

    void dismissStoreSwitchNotice() override {
        commands.push_back({HostCommandKind::DismissStoreSwitchNotice});
        if (applyMutationsInline) snap_.vault.storeSwitchNotice.clear();
    }

    void requestRefresh() override {
        commands.push_back({HostCommandKind::RequestRefresh});
    }

    void clearRefreshFailed() override {
        commands.push_back({HostCommandKind::ClearRefreshFailed});
        if (applyMutationsInline) snap_.refresh.failMessage.clear();
    }

    void requestRepairDescIndex() override {
        commands.push_back({HostCommandKind::RequestRepairDescIndex});
        if (applyMutationsInline) {
            injectedQueryError = DescQueryError::None;
            snap_.vault.descIndexFailedCount = 0;
            snap_.refresh.repairStatus = DescRepairStatus::Succeeded;
            bumpVersion();
        }
    }

    bool setGroundPickupEnabled(bool enabled) override {
        HostCommand c{HostCommandKind::SetGroundPickup};
        c.boolVal = enabled;
        commands.push_back(c);
        snap_.settings.groundPickupEnabled = enabled;
        return !failPickupSave;
    }

    bool setExclusiveFsImeSuppress(bool enabled) override {
        HostCommand c{HostCommandKind::SetExclusiveFsIme};
        c.boolVal = enabled;
        commands.push_back(c);
        snap_.settings.exclusiveFsImeSuppress = enabled;
        return !failImeSave;
    }

    bool setLootFilterConfig(const loot_filter::Config& cfg) override {
        HostCommand c{HostCommandKind::SetLootFilter};
        c.lootFilter = cfg;
        commands.push_back(c);
        snap_.settings.lootFilterConfig = cfg;
        return !failLootFilterSave;
    }

    bool savePanelLayout(const PanelLayoutPrefs& prefs) override {
        HostCommand c{HostCommandKind::SavePanelLayout};
        c.layout = prefs;
        commands.push_back(c);
        if (!failLayoutSave) {
            snap_.settings.panelLayout = prefs;
            snap_.settings.layoutNeedsUpgrade = false;
        }
        return !failLayoutSave;
    }

    const text::Color* textStyleColor(uint32_t cls) const override {
        static const text::Color kCommon{0.92f, 0.92f, 0.92f, 1.0f};
        static const text::Color kMagic{0.95f, 0.85f, 0.25f, 1.0f};
        static const text::Color kRare{0.35f, 0.90f, 0.35f, 1.0f};
        static const text::Color kEpic{0.38f, 0.65f, 1.00f, 1.0f};
        static const text::Color kLegend{0.78f, 0.42f, 1.00f, 1.0f};
        switch (cls) {
        case 3: return &kCommon;
        case 4: return &kMagic;
        case 5: return &kRare;
        case 6: return &kEpic;
        case 7: return &kLegend;
        default: return nullptr;
        }
    }

    uintptr_t itemIconTexture(const ItemRecord&, uint32_t* w, uint32_t* h) override {
        if (w) *w = 0;
        if (h) *h = 0;
        return 0;
    }

    uintptr_t overlayIconTexture(const ItemRecord&, uint32_t* w, uint32_t* h) override {
        if (w) *w = 0;
        if (h) *h = 0;
        return 0;
    }

    bool readItem(uint32_t id, ItemRecord& out, bool withLines) const override {
        for (const auto& it : *items_) {
            if (it && it->id == id) {
                out = *it;
                if (!withLines) out.lines.clear();
                return true;
            }
        }
        return false;
    }

    std::shared_ptr<const ItemList> readSnapshot(uint64_t* versionOut) const override {
        if (versionOut) *versionOut = snap_.vault.dataVersion;
        return items_;
    }

    std::vector<uint32_t> readQueuedIds() const override {
        std::vector<uint32_t> out;
        for (const auto& it : *items_)
            if (it && it->returnState == ReturnState::Queued) out.push_back(it->id);
        return out;
    }

    std::vector<uint32_t> readNonAvailableIds() const override {
        std::vector<uint32_t> out;
        for (const auto& it : *items_)
            if (it && it->returnState != ReturnState::Available) out.push_back(it->id);
        return out;
    }

    bool queryIds(const DescQueryParams& params, DescQueryIdsResult& out) const override {
        ++queryCalls;
        out = {};
        if (injectedQueryError != DescQueryError::None) {
            out.ok = false;
            out.error = injectedQueryError;
            out.sqliteRc = injectedSqliteRc;
            return false;
        }
        std::vector<std::string> types;
        size_t modeCnt = 0;
        listTypes(params.hardcore, types, &modeCnt);

        panel::Query q;
        q.search = params.search;
        q.statName = params.statName;
        q.statMin = params.statMin;
        q.statMax = params.statMax;
        q.type = 0;
        if (!params.typeLabel.empty()) {
            for (size_t i = 0; i < types.size(); ++i) {
                if (types[i] == params.typeLabel) {
                    q.type = static_cast<int>(i) + 1;
                    break;
                }
            }
            if (q.type == 0) {
                out.ok = true;
                out.modeCount = modeCnt;
                return true;
            }
        }
        for (int i = 0; i < 5; ++i) q.rar[i] = params.rar[i];
        q.socketedOnly = params.socketedOnly;
        q.ascendedOnly = params.ascendedOnly;
        q.pinnedId = params.pinnedId;
        q.levelMin = params.levelMin;
        q.levelMax = params.levelMax;
        q.hardcore = params.hardcore;
        q.sort = (params.sort == 4) ? 0 : params.sort;

        const auto rows = panel::compute(*items_, types, q);
        out.ok = true;
        out.modeCount = modeCnt;
        out.ids.reserve(rows.size());
        for (const auto& r : rows) {
            if (r.it) out.ids.push_back(r.it->id);
        }
        return true;
    }

    bool listTypes(bool hardcore, std::vector<std::string>& outTypes, size_t* modeCount) const override {
        panel::buildTypes(*items_, hardcore, outTypes);
        if (modeCount) {
            size_t cnt = 0;
            for (const auto& it : *items_)
                if (it && it->hardcore == hardcore) ++cnt;
            *modeCount = cnt;
        }
        return true;
    }

    bool fetchRows(const std::vector<uint32_t>& ids, std::vector<DescQueryRow>& outRows) const override {
        outRows.clear();
        outRows.reserve(ids.size());
        for (uint32_t id : ids) {
            for (const auto& it : *items_) {
                if (it && it->id == id) {
                    DescQueryRow row;
                    row.id = it->id;
                    row.level = it->level;
                    row.rarityClass = text::rarityOf(*it);
                    row.name = text::displayName(*it);
                    row.labelLines = 1;
                    outRows.push_back(std::move(row));
                    break;
                }
            }
        }
        return true;
    }

    bool loadLines(uint32_t id, std::vector<TextLine>& outLines) const override {
        outLines.clear();
        for (const auto& it : *items_) {
            if (it && it->id == id) {
                outLines = it->lines;
                return true;
            }
        }
        return false;
    }

    void interruptQuery() const override {}

    void closeQueryConn() const override {
        const_cast<FakePanelHost*>(this)->commands.push_back({HostCommandKind::CloseQueryConn});
    }

private:
    void rebuildCache() {
        snap_.vault.totalCount = items_->size();
    }

    overlay::PanelHostSnapshot snap_;
    std::shared_ptr<ItemList> items_;
    uint32_t nextId_ = 1;
};

}  // namespace gdia::tools
