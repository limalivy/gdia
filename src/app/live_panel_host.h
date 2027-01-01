#pragma once
// 实机面板宿主适配器：把真实游戏状态、存档会话、刷新、过滤、图标与 IMM32 输入法绑定到 IPanelHost。
// 位于最上层 app/，ui/ 绝不反向 include 本文件。

#include "ui/panel_host.h"

namespace gdia {
namespace app {

overlay::IPanelHost& livePanelHost();

}  // namespace app
}  // namespace gdia
