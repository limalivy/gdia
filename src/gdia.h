#pragma once
// GDIB —— Grim Dawn Item Box（恐怖黎明装备盒子，无管理员权限）
// 设计见 DESIGN.md

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/item.h"
#include "core/loot_filter.h"
#include "platform/log.h"
#include "platform/store_control.h"

namespace gdia {

#define GDIB_STRINGIFY_IMPL(x) #x
#define GDIB_STRINGIFY(x) GDIB_STRINGIFY_IMPL(x)
#ifdef GDIB_GIT_COMMIT_RAW
inline constexpr const char* kBuildGitCommit = GDIB_STRINGIFY(GDIB_GIT_COMMIT_RAW);
#else
inline constexpr const char* kBuildGitCommit = "unknown";
#endif

// ---- 初始化
bool preflight();       // 必需导出与节区属性自检：不通过就完全不注入
bool resolveSymbols();
bool installHooks();
void initStore(GameCloudState gameCloudState);
bool storeInitialized();

// ---- 图标：见 icons.h（按需 ARC 懒加载 + LRU GPU 纹理缓存）
std::string storeDir();   // %LOCALAPPDATA%\GDIB

// ---- 面板侧
uint64_t dataVersion();
size_t libraryMaxItems();
void requestInsert(uint32_t id);
void cancelPendingInserts();
size_t pendingInsertCount();
const char* storeIssue();
bool activeWorldModKnown();
std::string activeWorldMod();

struct UnifiedConflictUiState {
    StoreConflictReport report;
    bool pending = false;
    bool failed = false;
    std::string failReason;
    std::string activeHistoryId;   // 非空表示当前弹窗在对比指定历史备份
};
UnifiedConflictUiState unifiedConflictUiState();
void requestUnifiedConflictAction(StoreConflictAction action);
void dismissVersionSwitchNotice();
void requestHistoryRefresh();
std::vector<StoreHistoryEntry> cachedHistoryEntries();
void requestHistoryCompare(const std::string& historyId);
void clearHistoryCompare();
void requestHistoryApply(const std::string& historyId, StoreConflictAction action);
std::string storeModeLabel();
std::string storeSwitchNotice();
void dismissStoreSwitchNotice();

struct StoreLegacyGuardView {
    bool active = false;
    bool pending = false;
    bool failed = false;
    LegacyGuardKind kind = LegacyGuardKind::None;
    size_t addedCount = 0;
    size_t missingCount = 0;
    std::string backupPath;
};
StoreLegacyGuardView storeLegacyGuardView();
void requestStoreLegacyRelock();

enum class DeleteStatus { Ready, Pending, Failed };
DeleteStatus deleteStatus();
const char* deleteFailMessage();
void requestDelete(uint32_t id);
void clearDeleteFailed();

bool gameDataLoaded();  // 当前世界/Mod 的 ARZ 数据库是否已成功打开

bool groundPickupAvailable();
bool groundPickupEnabled();
bool setGroundPickupEnabled(bool enabled);  // 立即生效，返回本机偏好是否保存成功

bool lootFilterAvailable();
loot_filter::Config lootFilterConfig();
bool setLootFilterConfig(const loot_filter::Config& cfg);  // 立即生效，返回本机偏好是否保存成功

// ---- 游戏数据指纹 / 缓存重建（面板「刷新缓存」）
// 库里的名称和属性行是捕获那一刻游戏生成的快照；ARZ 或 Text_*.arc 变了就得重建。
bool dataChanged();     // 磁盘数据与本库文本对应的版本不一致
bool canRefreshCache(); // 当前是否满足刷新缓存的全部前置条件（有本 Mod 装备、非只读且接口就绪）
bool refreshBusy();     // 正在重建（期间面板锁定输入）
bool refreshWriting();  // 文本已生成完毕，正在后台写入缓存数据库
long refreshDone();     // 本次已重建件数
long refreshTotal();    // 本次总件数
long refreshFailed();   // 上一次重建失败的件数
bool refreshWriteFailed(); // 上一次后台写盘失败
const char* refreshFailMessage(); // 上一次刷新失败或中止的精确提示（含问题编号，无异常返回 nullptr）
void clearRefreshFailed(); // 关闭上次刷新失败提示
void requestRefresh();  // 面板点击 → 游戏线程分帧执行

// 本地检索索引快速修复（直接从内存装备本体重建干净 items.desc.db，不依赖游戏造物、不改动装备主档）
enum class DescRepairStatus { Idle, Running, Succeeded, Failed };
DescRepairStatus descRepairStatus();
const char* descRepairFailMessage(); // 检索索引修复失败时的精确提示（含问题编号）
void requestRepairDescIndex();

// 面板挡住鼠标/键盘：渲染线程每帧更新，游戏线程的 PeekMessageA 与 DirectInput 钩子读它
extern volatile long g_panelBlockInput;
extern volatile long g_panelBlockKeyboard;
extern volatile long g_worldAlive;  // 角色是否已进入世界（选人/主菜单为 0）
extern volatile long g_hardcore;    // 当前角色是否专家模式（HC）：1=专家 0=普通
extern volatile long g_panelVisible;   // 面板当前是否可见（渲染线程写）
extern volatile long g_stashOpen;      // **共享**仓库是否打开（个人仓库不影响，不拦）
extern volatile long g_requestClosePanel;  // 直接请求收起面板（降级路径/分层 ESC 兜底）
extern volatile long g_requestEscape;      // 队列/窗口过程截到 ESC → 由 UI 按层消费（组合态/弹窗/主面板）
extern RECT g_panelRect;   // 客户区坐标

extern volatile long g_captured;
extern volatile long g_updateTid;   // Update 钩子所在线程（诊断：与 Present 比对）
extern volatile long g_returned;
extern void* g_engine;

// 输入法是否处于组合（拼音）阶段（game/hooks.cpp 里的队列钩子维护）
bool imeComposing();

namespace overlay {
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
