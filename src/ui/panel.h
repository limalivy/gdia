#pragma once
namespace gdia {
namespace overlay {

// 画装备面板（ImGui 调用只能发生在渲染线程的帧内）
void drawPanel(bool* visible);
void onPanelHidden();

}  // namespace overlay
}  // namespace gdia
