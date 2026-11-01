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

namespace gdia {

// ---- 日志
void logInit();
void logf(const char* fmt, ...);

// ---- 初始化
bool preflight();       // 版本指纹 + 符号/地址自检：不通过就完全不注入
bool resolveSymbols();
bool installHooks();
void initStore();

// ---- 游戏主线程（由 GameEngine::Update 钩子调用）
void onGameTick();

// ItemReplicaInfo 的字段（按 iagd 的 GrimTypes.h 对齐 GD 1.3.0.8，sizeof == 0x190）
struct TextLine {
    uint32_t cls = 0;   // GAME::GameTextClass
    std::string text;   // UTF-8
};

struct ItemRecord {
    uint32_t id = 0;      // 本地库 id
    uint32_t itemId = 0;  // 游戏内 replica.id
    uint64_t timeMs = 0;
    uint32_t level = 0;
    std::string name;     // 显示名（优先用游戏给的名称行）
    std::string bitmapName;   // 游戏给的贴图名（GetBitmapName），用于从 Items.arc 取图标
    std::vector<TextLine> lines;   // 游戏 GetUIDisplayText 生成的本地化文本（含名称/属性/词缀）

    std::string baseRecord, prefixRecord, suffixRecord, modifierRecord, materiaRecord, relicBonus,
        enchantmentRecord, transmuteRecord, ascendant1, ascendant2;
    std::string mod;      // 当前 mod 名（空 = 原版）
    std::string cloudId;  // 预留：云同步 id

    uint32_t materiaCombines = 0, prefixRarity = 0;   // iagd 字段，本版本恒 0
    bool hardcore = false;                            // 专家模式（iagd IsHardcore）

    uint32_t seed = 0, relicSeed = 0, enchantmentLevel = 0, enchantmentSeed = 0, var1 = 0;
    float velocity[3] = {0, 0, 0};
    uint32_t owner = 0, unknownDropData = 0, stackSize = 0, seedRerolls = 0, affixRerolls = 0;
    uint32_t unknownFoa1 = 0, unknownFoa2 = 0;
};

// ---- 图标（在游戏线程抓到 SRV 指针，交给渲染线程复制到我们自己的纹理）
struct PendingIcon {
    uint32_t itemId = 0;
    void* srv = nullptr;      // ID3D11ShaderResourceView*（游戏资源，可能被复用）
    char texName[256] = {};   // 从 Items.arc 取图时用的贴图名
};
void takePendingIcons(std::vector<PendingIcon>& out);
std::string iconPath(uint32_t id);   // %LOCALAPPDATA%\GDIA\icons\<id>.icon
std::string iconDir();
std::string storeDir();

// ---- 面板侧
// 渲染线程每帧不该深拷贝整个库（1200 件 ≈ 3.2ms，且拷贝时还持着 g_mutex）：
//   数据没变 → dataVersion() 不变，直接复用上一次的快照（只做一次原子读）
//   数据变了 → 再调 snapshotShared 拿新的一份（拷贝只在变化后的那一帧发生）
// snapshot() 是"拷一份走"的老接口，只给一次性场景用（启动补图），不要放进每帧路径。
uint64_t dataVersion();
std::shared_ptr<const std::vector<ItemRecord>> snapshotShared(uint64_t* version);
std::vector<ItemRecord> snapshot();
void requestInsert(uint32_t id);
size_t pendingInsertCount();

// ---- 游戏数据指纹 / 缓存重建（面板「刷新缓存」）
// 库里的名称和属性行是捕获那一刻游戏生成的快照；ARZ 或 Text_*.arc 变了就得重建。
bool dataChanged();     // 磁盘数据与本库文本对应的版本不一致
bool refreshBusy();     // 正在重建（期间面板锁定输入）
long refreshDone();     // 本次已重建件数
long refreshTotal();    // 本次总件数
long refreshFailed();   // 上一次重建失败的件数
void requestRefresh();  // 面板点击 → 游戏线程分帧执行

// 面板挡住鼠标：渲染线程每帧更新，游戏线程的 GetAsyncKeyState 钩子读它
extern volatile long g_panelBlockInput;
extern volatile long g_wantPause;   // 面板打开 → 请求暂停游戏时间
extern volatile long g_worldAlive;  // 角色是否已进入世界（选人/主菜单为 0）
extern volatile long g_panelVisible;   // 面板当前是否可见（渲染线程写）
extern volatile long g_stashOpen;      // **共享**仓库是否打开（个人仓库不影响，不拦）
extern volatile long g_requestClosePanel;  // 队列钩子截到 ESC → 请求收起面板
extern RECT g_panelRect;   // 客户区坐标

extern volatile long g_captured;
extern volatile long g_returned;
extern void* g_engine;

// 输入法是否处于组合（拼音）阶段（gdia.cpp 里的队列钩子维护）
bool imeComposing();

namespace overlay {
void install();

// 队列层拦截下来的鼠标消息由这里喂给 ImGui（此时窗口过程收不到）
void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
}  // namespace overlay

}  // namespace gdia
