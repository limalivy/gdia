#pragma once
namespace gdia {
namespace overlay {
namespace toast {

void showFor(unsigned long long ms);   // 就绪提示（6 秒）
void cancel();                         // 面板打开时取消悬浮提示
void drawIfDue(long exclusiveFs);      // 到期才画；由 Present 每帧调用

}  // namespace toast
}  // namespace overlay
}  // namespace gdia
