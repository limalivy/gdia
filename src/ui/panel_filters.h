#pragma once
#include "ui/panel.h"

namespace gdia::overlay::panel_detail {
void drawToolbar(IPanelHost& host, const PanelHostSnapshot& snap, PanelViewState& state, bool storeBlocked);
void drawTypeFilter(PanelViewState& state, float width);
DescQueryParams currentFilters(PanelViewState& state, int modeKey, bool readOnly);
}  // namespace gdia::overlay::panel_detail
