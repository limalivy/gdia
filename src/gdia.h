#pragma once
// GDIB —— Grim Dawn Item Box（恐怖黎明装备盒子，无管理员权限）
// 仅保留跨模块启动、钩子与覆盖层协作的最小公共声明；业务/面板细节由各模块头文件与 IPanelHost 承担。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <string>

#include "app/notify.h"
#include "app/runtime_state.h"
#include "core/item.h"
#include "core/store_types.h"
#include "platform/log.h"

struct ID3D11Device;

namespace gdia {

#define GDIB_STRINGIFY_IMPL(x) #x
#define GDIB_STRINGIFY(x) GDIB_STRINGIFY_IMPL(x)
#ifdef GDIB_GIT_COMMIT_RAW
inline constexpr const char* kBuildGitCommit = GDIB_STRINGIFY(GDIB_GIT_COMMIT_RAW);
#else
inline constexpr const char* kBuildGitCommit = "unknown";
#endif

// ---- 初始化与运行期跨层入口
bool installHooks();
bool storeInitialized();
std::string storeDir();   // %LOCALAPPDATA%\GDIB
bool refreshBusy();       // 正在重建缓存（Present 帧状态机期间禁止收起面板）
void pumpGameIcons(ID3D11Device* device);

// ---- 可选游戏钩子能力位与输入法组合态（由 game/hooks.cpp 提供）
bool groundPickupAvailable();
bool lootFilterAvailable();
bool imeComposing();

namespace overlay {

class IPanelHost;

void setPanelHost(IPanelHost* host);
bool install(const char** failCodeOut = nullptr, const char** failReasonOut = nullptr);
bool captureReady();  // 首帧呈现且窗口输入可用，才允许从游戏接收新装备

// 队列层拦截下来的鼠标消息由这里喂给 ImGui（此时窗口过程收不到）
void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// P1-03：核对 PeekMessageA 取出的消息是否属于游戏主窗口且位于窗口/渲染线程
bool isGameMessageContext(HWND msgHwnd);

// 呈现回调存活看门狗与无锁输入租约：主链 Present 切线程或前台停摆时静默释放输入拦截，避免幽灵面板锁死游戏
void tickPresentWatchdog();
bool isPresentAliveForInput();
bool isPresentStalled();

}  // namespace overlay

}  // namespace gdia
