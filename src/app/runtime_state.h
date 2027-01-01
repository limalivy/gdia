#pragma once
// 跨模块共享运行态唯一事实源（零 Windows 头文件依赖，全量原子/锁保护，无裸 extern 全局变量）。
// - 世界侧状态（engine / mainThreadId / worldAlive / hardcore / stashOpen / captured / returned）由 app/frame 与业务模块写入；
// - 覆盖层门控状态（overlayReady / panelVisible / panelBlockMouse / panelBlockKeyboard / panelRect）由 ui/ 写入。
#include <cstdint>

struct ID3D11Device;

namespace gdia {
// 渲染线程只读取会话状态，图标纹理由持有设备的线程更新。
bool storeInitialized();
bool refreshBusy();       // 正在重建缓存（Present 帧状态机期间禁止收起面板）
void pumpGameIcons(ID3D11Device* device);
}  // namespace gdia

namespace gdia::runtime {

struct PanelRect {
    int32_t left = 0;
    int32_t top = 0;
    int32_t right = 0;
    int32_t bottom = 0;

    bool contains(int32_t x, int32_t y) const {
        return x >= left && x < right && y >= top && y < bottom;
    }
};

// ---- 游戏世界与主线程运行态
void* gameEngine();
void setGameEngine(void* engine);

uint32_t mainThreadId();
void setMainThreadId(uint32_t tid);

bool worldAlive();
void setWorldAlive(bool alive);

bool hardcore();
void setHardcore(bool hc);

bool stashOpen();
void setStashOpen(bool open);

long capturedCount();
void incrementCaptured();

long returnedCount();
void incrementReturned();

// ---- 覆盖层渲染与输入门控状态（单一事实源：合并原 g_panelVisible 与 overlay::g_visible）
bool groundPickupAvailable();
bool lootFilterAvailable();
void setHookAvailability(bool ground, bool filter);
bool captureReady();
void setCaptureReady(bool ready);
bool overlayReady();
void setOverlayReady(bool ready);

bool panelVisible();
void setPanelVisible(bool visible);

bool panelBlockMouse();
void setPanelBlockMouse(bool block);

bool panelBlockKeyboard();
void setPanelBlockKeyboard(bool block);

PanelRect panelRect();
void setPanelRect(const PanelRect& rect);
bool pointInPanelRect(int32_t x, int32_t y);

void resetOverlayGate();
void resetForTest();

}  // namespace gdia::runtime
