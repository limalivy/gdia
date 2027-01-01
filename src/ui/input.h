#pragma once
#include <windows.h>
#include <string>

namespace gdia {
namespace overlay {
namespace input {

using PeekMessageFn = decltype(&PeekMessageA);
void installMessageHook();
BOOL readMessage(PeekMessageFn next, LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove);

// 子类化游戏窗口过程，返回原过程（面板的鼠标/键盘/ESC 拦截都在这里）
WNDPROC install(HWND hwnd);
// 挂钩系统 dinput8.dll 的 IDirectInputDevice8A::GetDeviceState / GetDeviceData，
// 阻断面板打开时 DirectInput 鼠标点击/滚轮与键盘输入穿透给游戏（零游戏 DLL 符号依赖）
bool installDirectInputHooks();
// 只在面板切换和异常挂起时使用，普通的输入法取消不应清空键盘。
void resetPanel(HWND hwnd, const char* reason);
void resetDirectInputFilter();
void resetText();
void commitImeResult(const std::wstring& text);
void resetForTest();

}  // namespace input
}  // namespace overlay
}  // namespace gdia
