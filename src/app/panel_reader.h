#pragma once
#include "ui/panel_host.h"

namespace gdia::app {
// 实机与本地副本共享读取实现，写操作仍由各宿主管理。
const overlay::IPanelReader& panelReader();
}  // namespace gdia::app
