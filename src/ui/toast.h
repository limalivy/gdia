#pragma once
namespace gdia {
namespace overlay {
namespace toast {

void showFor(unsigned long long ms);   // 就绪提示（6 秒）
void cancel();                         // 面板打开时取消悬浮提示
void drawIfDue(long exclusiveFs);      // 到期才画；由 Present 每帧调用

// 虚拟时钟入口（供离线 UI 模拟测试验证三档 Toast 淡入/淡出/取消，零 Sleep）
void showForAt(unsigned long long ms, unsigned long long nowMs);
void showInfoAt(const char* title, const char* detail, unsigned long long ms, unsigned long long nowMs);
void showWarnAt(const char* title, const char* detail, unsigned long long ms, unsigned long long nowMs);
void showAlertAt(const char* title, const char* detail, unsigned long long ms, unsigned long long nowMs);
bool drawIfDueAt(long exclusiveFs, unsigned long long nowMs, float* alphaOut = nullptr);
void resetForTest();

}  // namespace toast
}  // namespace overlay
}  // namespace gdia
