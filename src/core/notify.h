#pragma once
// 轻量用户通知通道（游戏内顶部悬浮提示，零平台/UI 头依赖）。

namespace gdia {

namespace overlay {
// 游戏内顶部悬浮提示（面板关闭时画在 swapchain 上，不抢焦点；分 Info / Warn / Error 三级样式）
void showInfoToast(const char* title, const char* detail, unsigned long long ms = 4500);
void showWarnToast(const char* title, const char* detail, unsigned long long ms = 4500);
void showAlertToast(const char* title, const char* detail, unsigned long long ms = 4500);
}  // namespace overlay

}  // namespace gdia
