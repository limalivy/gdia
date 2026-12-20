#pragma once
#include <windows.h>
#include <string>

namespace gdia {
namespace overlay {
namespace input {

// 子类化游戏窗口过程，返回原过程（面板的鼠标/键盘/ESC 拦截都在这里）
WNDPROC install(HWND hwnd);
void resetText();
void commitImeResult(const std::wstring& text);

}  // namespace input
}  // namespace overlay
}  // namespace gdia
