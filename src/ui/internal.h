#pragma once
// ui 层内部共享接口：Present/输入/输入法之间只通过访问器交换，禁止裸 extern 全局变量。
// 面板可见态与初始化就绪态已统一收敛至 core/runtime_state.h（单一事实源）。
#include <windows.h>

namespace gdia {
namespace overlay {

HWND boundHwnd();
WNDPROC origWndProc();

// 客户区坐标是否落在面板矩形内（input.cpp）
bool pointInPanel(int x, int y);

// 窗口消息与呈现状态由输入层和绘制层共用。
void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
bool isGameMessageContext(HWND msgHwnd);
bool isPresentAliveForInput();
bool isPresentStalled();

}  // namespace overlay
}  // namespace gdia
