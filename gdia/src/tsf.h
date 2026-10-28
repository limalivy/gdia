#pragma once
// 真独占全屏下的输入法支持（TSF）。
// 目的：让输入法把候选/组合 UI 交给我们画（ITfUIElementSink 返回 fShow=FALSE），
// 从而不产生系统顶层窗口 → 不会把游戏顶出独占全屏。
//
// 安全设计：
//   * 默认关闭，只有存在一次性开关文件时才启用（读完即删，卡死也不会在下次启动复现）；
//   * 所有 TSF 调用都在游戏窗口线程上、且不在 PeekMessage 内部做同步窗口操作；
//   * 任何一步失败只记录日志并放弃，不影响既有输入路径。
#include <windows.h>

#include <string>
#include <vector>

namespace gdia {
namespace tsf {

// 持久开关（%LOCALAPPDATA%\GDIA\tsf_on.txt）。存在则启用；
// 同时用 tsf_armed.txt 做"上次是否干净退出"的判定，崩溃后自动禁用一次。
bool enabledByFlag();

// DLL 正常卸载时调用，清除 armed 标记
void clearArmedMarker();

// 在**游戏窗口线程**上初始化（幂等）。返回是否成功。
bool init(HWND hwnd);

// 面板关闭时调用：把焦点从我们的 TSF 上下文撤掉。
void deactivate();

// 面板打开时调用：把我们创建的上下文设为焦点，输入法随后会往这里组合。
bool activate();

bool ready();

// 更新输入法插入点（客户区坐标），用于候选/组合定位
void setCaretRect(int x, int y);

// 每帧校验输入法焦点是否仍在我们这个上下文，被抢走则重新关联
void ensureFocus();

// 输入法状态：0=未知 1=关闭 2=英文 3=中文
int imeState();

// 已提交的文本（UTF-16）。取走并清空。
std::wstring takeCommitted();

// 组合中的文本（拼音串），用于面板自绘
std::wstring compositionText();

// 把存储内容当作已提交文本交出去
void commitStoreText();

// 当前候选词与选中项（用于面板自绘）。
std::vector<std::wstring> candidates();
int selection();
bool composing();

}  // namespace tsf
}  // namespace gdia
