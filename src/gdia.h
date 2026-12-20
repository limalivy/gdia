#pragma once
// GDIA —— Grim Dawn 装备助手（无管理员权限）
// 设计见 DESIGN.md

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/item.h"
#include "platform/log.h"
#include "platform/store_control.h"

namespace gdia {

// ---- 初始化
bool preflight();       // 版本指纹 + 符号/地址自检：不通过就完全不注入
bool resolveSymbols();
bool installHooks();
void initStore(GameCloudState gameCloudState);
bool storeInitialized();

// ---- 游戏主线程（由 GameEngine::Update 钩子调用）
void onGameTick();

// ---- 图标：见 icons.h（单一 owner：文件、GPU 纹理、队列都在那里）
std::string storeDir();   // %LOCALAPPDATA%\GDIB

// ---- 面板侧
// 渲染线程每帧不该深拷贝整个库（1200 件 ≈ 3.2ms，且拷贝时还持着 g_mutex）：
//   数据没变 → dataVersion() 不变，直接复用上一次的快照（只做一次原子读）
//   数据变了 → 再调 snapshotShared 拿新的一份（拷贝只在变化后的那一帧发生）
// snapshot() 是"拷一份走"的老接口，只给一次性场景用（启动补图），不要放进每帧路径。
uint64_t dataVersion();
std::shared_ptr<const ItemList> snapshotShared(uint64_t* version);
std::vector<ItemRecord> snapshot();
size_t libraryMaxItems();
void requestInsert(uint32_t id);
size_t pendingInsertCount();
const char* storeIssue();

struct StoreConflictView {
    bool active = false;
    bool pending = false;
    bool failed = false;
    size_t addCount = 0;
    size_t removeCount = 0;
};
StoreConflictView storeConflictView();
void requestStoreConflictResolution(bool rescueAdds);

struct StoreRescueView {
    bool active = false;
    bool pending = false;
    bool failed = false;
    size_t rescuedCount = 0;
    int damagedFrames = 0;
    bool anchorUnverified = false;
};
StoreRescueView storeRescueView();
void requestStoreRescueConfirm();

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
void requestDelete(uint32_t id);

enum class PickupState { Ready, Saving, Review, Unreadable, Cleaning };
bool groundPickupAvailable();
bool groundPickupEnabled();
bool setGroundPickupEnabled(bool enabled);  // 立即生效，返回本机偏好是否保存成功
PickupState groundPickupState();
bool groundPickupRecordLocked(uint32_t id);
void requestGroundPickupResolution(bool restore);

// ---- 游戏数据指纹 / 缓存重建（面板「刷新缓存」）
// 库里的名称和属性行是捕获那一刻游戏生成的快照；ARZ 或 Text_*.arc 变了就得重建。
bool dataChanged();     // 磁盘数据与本库文本对应的版本不一致
bool refreshBusy();     // 正在重建（期间面板锁定输入）
bool refreshWriting();  // 文本已生成完毕，正在后台写入缓存数据库
long refreshDone();     // 本次已重建件数
long refreshTotal();    // 本次总件数
long refreshFailed();   // 上一次重建失败的件数
void requestRefresh();  // 面板点击 → 游戏线程分帧执行

// 面板挡住鼠标/键盘：渲染线程每帧更新，游戏线程的 GetAsyncKeyState / PeekMessageA 钩子读它
extern volatile long g_panelBlockInput;
extern volatile long g_panelBlockKeyboard;
extern volatile long g_wantPause;   // 面板打开 → 请求暂停游戏时间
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

// 输入法是否处于组合（拼音）阶段（gdia.cpp 里的队列钩子维护）
bool imeComposing();

namespace overlay {
void install();
bool captureReady();  // 首帧呈现且窗口输入可用，才允许从游戏接收新装备

// 队列层拦截下来的鼠标消息由这里喂给 ImGui（此时窗口过程收不到）
void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// P1-03：核对 PeekMessageA 取出的消息是否属于游戏主窗口且位于窗口/渲染线程
bool isGameMessageContext(HWND msgHwnd);

// 游戏内醒目红色警告悬浮提示（面板关闭时画在 swapchain 上，不抢焦点）
void showAlertToast(const char* title, const char* detail, unsigned long long ms = 4500);
}  // namespace overlay

}  // namespace gdia
