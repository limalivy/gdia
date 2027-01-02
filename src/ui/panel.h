#pragma once
// 面板主界面入口（零 Win32、零 D3D11、零 game/platform 头）：
// 视图状态定义位于 ui/panel_view_state.h，支持实机单例与离线测试独立实例。

#include "ui/panel_host.h"
#include "ui/panel_view_state.h"

namespace gdia {
namespace overlay {

PanelViewState& defaultPanelState();

// 宿主解耦绘制入口：由实机 Present 或离线测试/沙盒驱动
void drawPanel(IPanelHost& host, PanelViewState& state);
void drawPanel(IPanelHost& host);

void onPanelHidden(PanelViewState& state);
void onPanelHidden();

// 仅用于精准单组件回归测试的细粒度绘制辅助
namespace panel_detail {
void syncPanelIdentity(IPanelHost& host, const PanelHostSnapshot& snap, PanelViewState& state);
}  // namespace panel_detail

}  // namespace overlay
}  // namespace gdia
