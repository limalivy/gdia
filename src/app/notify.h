#pragma once
// 轻量用户通知通道（游戏内顶部悬浮提示 + 非阻塞系统托盘告警）。
// 独立于顶层 gdia.h，避免底层游戏端口（game/ports）反向依赖顶层头文件或 UI 实现细节。

namespace gdia {

namespace overlay {
// 游戏内顶部悬浮提示（面板关闭时画在 swapchain 上，不抢焦点；分 Info / Warn / Error 三级样式）
void showInfoToast(const char* title, const char* detail, unsigned long long ms = 4500);
void showWarnToast(const char* title, const char* detail, unsigned long long ms = 4500);
void showAlertToast(const char* title, const char* detail, unsigned long long ms = 4500);
}  // namespace overlay

// 非阻塞不兼容告警回调（由生产入口 main.cpp 注册为异步 Windows 托盘气泡，离线测试默认空操作）
using IncompatibleNotifierFn = void (*)(const char* titleUtf8, const char* detailUtf8);
void setIncompatibleNotifier(IncompatibleNotifierFn fn);
void notifyIncompatibleAlert(const char* titleUtf8, const char* detailUtf8);

}  // namespace gdia
