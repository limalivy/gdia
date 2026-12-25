#pragma once
// ui 层内部共享状态：Present/输入/输入法之间只通过这里交换，不互相 include 实现细节。
#include <windows.h>

namespace gdia {
namespace overlay {

extern bool g_ready;      // ImGui + D3D 初始化完成
extern bool g_visible;    // 面板实际可见（由 session 状态机决定）
extern HWND g_hwnd;
extern WNDPROC g_origWndProc;

// 诊断：由 Update 线程周期性调用，报告 Present/drawFrame 是否还在推进。
void logDiagnosticsHeartbeat();

// 客户区坐标是否落在面板矩形内（input.cpp）
bool pointInPanel(int x, int y);

}  // namespace overlay
}  // namespace gdia
