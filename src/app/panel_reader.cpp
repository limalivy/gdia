#include "app/panel_reader.h"
#include "core/library.h"
#include "core/query_port.h"

namespace gdia::app {
namespace {
class PanelReader final : public overlay::IPanelReader {
public:
    bool readItem(uint32_t id, ItemRecord& out, bool withLines) const override {
        return lib::read(id, out, withLines);
    }

    std::shared_ptr<const ItemList> readSnapshot(uint64_t* versionOut) const override {
        return lib::snapshot(versionOut);
    }

    std::vector<uint32_t> readQueuedIds() const override {
        return lib::queuedIds();
    }

    std::vector<uint32_t> readNonAvailableIds() const override {
        return lib::nonAvailableIds();
    }

    bool queryIds(const DescQueryParams& params, DescQueryIdsResult& out) const override {
        return descQueryIds(params, out);
    }

    bool listTypes(bool hardcore, std::vector<std::string>& outTypes, size_t* modeCount) const override {
        return descListTypes(hardcore, outTypes, modeCount);
    }

    bool fetchRows(const std::vector<uint32_t>& ids, std::vector<DescQueryRow>& outRows) const override {
        return descFetchRows(ids, outRows);
    }

    bool loadLines(uint32_t id, std::vector<TextLine>& outLines) const override {
        return descLoadLines(id, outLines);
    }

    void interruptQuery() const override {
        descInterruptQuery();
    }

    void closeQueryConn() const override {
        descCloseQueryConn();
    }
};
}  // namespace

const overlay::IPanelReader& panelReader() {
    static PanelReader reader;
    return reader;
}
}  // namespace gdia::app
