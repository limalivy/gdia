#pragma once
// 全屏下的中文输入法（IMM32 自绘 UI）。禁止移动/隐藏系统输入法窗口（会系统级死锁）。
#include <windows.h>

#include <string>

#include "ui/panel_host.h"

namespace gdia {
namespace overlay {
namespace ime {

// 面板收起时清状态并取消残留组合
void reset(HWND hwnd);

// 输入法当前是否存在未提交的组合串或候选列表
bool active();

// 采集当前 IMM32 组合串、候选列表与输入模式供面板底部栏渲染
ImeBarView currentBarView();

// 独占全屏防输入法切出保护（仅在 exclusiveFullscreen && inWorld && !panelVisible && enabled 时生效）
constexpr bool shouldSuppressInExclusiveFullscreen(bool exclusiveFs, bool worldAlive, bool panelVisible,
                                                   bool settingEnabled) {
    return exclusiveFs && worldAlive && !panelVisible && settingEnabled;
}
bool exclusiveFsSuppressEnabled();
bool setExclusiveFsSuppressEnabled(bool enabled);
bool isFullscreenSuppressed();
void syncFullscreenSuppression(HWND hwnd, bool shouldSuppress);

// 处理 WM_IME_*；命中返回 true 并写 out（给游戏的返回值）。
// orig 是游戏原窗口过程：WM_IME_SETCONTEXT 需要转发并清掉“显示系统候选项”标志。
bool handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, WNDPROC orig, LRESULT& out);
// 面板关闭但处于独占全屏防切出保护时，额外清除系统 IME UI 标志并吞掉残留 IME 消息
bool handleSuppressedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, WNDPROC orig, LRESULT& out);

// 底部输入法状态/候选栏高度（随当前字体与样式自适应）
float barHeight();

// 在面板底部绘制输入法组合串与候选词（非组合态显示输入法状态）
void drawBar(float height);

void resetForTest();

}  // namespace ime
}  // namespace overlay
}  // namespace gdia
