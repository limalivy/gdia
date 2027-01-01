#pragma once
#include "ui/panel_host.h"

namespace gdia::overlay {
// 测试只覆盖场景需要的操作，其余请求交给原宿主。
class PanelHostDelegate : public IPanelHost, public IPanelReader {
public:
    explicit PanelHostDelegate(IPanelHost& inner) : inner_(inner) {}
    const IPanelReader& reader() const override { return *this; }
    PanelHostSnapshot snapshot() const override { return inner_.snapshot(); }
    void setPanelRect(int32_t l, int32_t t, int32_t r, int32_t b) override { inner_.setPanelRect(l, t, r, b); }
    void requestClosePanel() override { inner_.requestClosePanel(); }
    void requestInsert(uint32_t id) override { inner_.requestInsert(id); }
    void cancelPendingInserts() override { inner_.cancelPendingInserts(); }
    void requestDelete(uint32_t id) override { inner_.requestDelete(id); }
    void clearDeleteFailed() override { inner_.clearDeleteFailed(); }
    void requestStoreRecovery(StoreRecoveryAction a) override { inner_.requestStoreRecovery(a); }
    void dismissStoreNotice() override { inner_.dismissStoreNotice(); }
    void dismissStoreSwitchNotice() override { inner_.dismissStoreSwitchNotice(); }
    void requestRefresh() override { inner_.requestRefresh(); }
    void clearRefreshFailed() override { inner_.clearRefreshFailed(); }
    void requestRepairDescIndex() override { inner_.requestRepairDescIndex(); }
    bool setGroundPickupEnabled(bool v) override { return inner_.setGroundPickupEnabled(v); }
    bool setExclusiveFsImeSuppress(bool v) override { return inner_.setExclusiveFsImeSuppress(v); }
    bool setLootFilterConfig(const loot_filter::Config& c) override { return inner_.setLootFilterConfig(c); }
    bool savePanelLayout(const PanelLayoutPrefs& p) override { return inner_.savePanelLayout(p); }
    std::optional<text::Color> textStyleColor(uint32_t c) const override { return inner_.textStyleColor(c); }
    uintptr_t itemIconTexture(const ItemRecord& i, uint32_t* w, uint32_t* h) override { return inner_.itemIconTexture(i, w, h); }
    uintptr_t overlayIconTexture(const ItemRecord& i, uint32_t* w, uint32_t* h) override { return inner_.overlayIconTexture(i, w, h); }
    bool readItem(uint32_t id, ItemRecord& out, bool lines) const override {
        return inner_.reader().readItem(id, out, lines);
    }
    std::shared_ptr<const ItemList> readSnapshot(uint64_t* version) const override {
        return inner_.reader().readSnapshot(version);
    }
    std::vector<uint32_t> readQueuedIds() const override { return inner_.reader().readQueuedIds(); }
    std::vector<uint32_t> readNonAvailableIds() const override { return inner_.reader().readNonAvailableIds(); }
    bool queryIds(const DescQueryParams& p, DescQueryIdsResult& o) const override { return inner_.reader().queryIds(p, o); }
    bool listTypes(bool hc, std::vector<std::string>& t, size_t* mc) const override { return inner_.reader().listTypes(hc, t, mc); }
    bool fetchRows(const std::vector<uint32_t>& ids, std::vector<DescQueryRow>& rows) const override { return inner_.reader().fetchRows(ids, rows); }
    bool loadLines(uint32_t id, std::vector<TextLine>& lines) const override { return inner_.reader().loadLines(id, lines); }
    void interruptQuery() const override { inner_.reader().interruptQuery(); }
    void closeQueryConn() const override { inner_.reader().closeQueryConn(); }
protected:
    IPanelHost& inner_;
};
}  // namespace gdia::overlay
