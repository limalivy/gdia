#pragma once
#include "ui/panel_host.h"
#include "ui/panel_view_state.h"

namespace gdia::overlay {
void drawPanelBanners(IPanelHost& host, const PanelHostSnapshot& snap, PanelViewState& state);
}  // namespace gdia::overlay
