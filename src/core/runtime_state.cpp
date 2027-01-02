// 跨模块共享运行态唯一存储实现：零裸 extern 全局变量、零 volatile long、零平台头依赖。
#include "core/runtime_state.h"

#include <atomic>
#include <mutex>

namespace gdia {
namespace {

struct RuntimeStateStore {
    std::atomic<void*> engine{nullptr};
    std::atomic<uint32_t> mainTid{0};
    std::atomic<bool> worldAlive{false};
    std::atomic<bool> hardcore{false};
    std::atomic<bool> stashOpen{false};
    std::atomic<bool> storeInitialized{false};
    std::atomic<bool> refreshBusy{false};
    std::atomic<long> captured{0};
    std::atomic<long> returned{0};

    std::atomic<bool> captureReady{false};
    std::atomic<bool> groundPickup{false};
    std::atomic<bool> lootFilter{false};
    std::atomic<bool> overlayReady{false};
    std::atomic<bool> panelVisible{false};
    std::atomic<bool> blockMouse{false};
    std::atomic<bool> blockKeyboard{false};

    std::mutex rectMu;
    runtime::PanelRect rect{};
};

RuntimeStateStore g_rt;

}  // namespace

namespace runtime {

bool groundPickupAvailable() { return g_rt.groundPickup.load(); }
bool lootFilterAvailable() { return g_rt.lootFilter.load(); }
void setHookAvailability(bool ground, bool filter) {
    g_rt.groundPickup.store(ground);
    g_rt.lootFilter.store(filter);
}
bool captureReady() { return g_rt.captureReady.load(); }
void setCaptureReady(bool ready) { g_rt.captureReady.store(ready); }

void* gameEngine() { return g_rt.engine.load(std::memory_order_acquire); }
void setGameEngine(void* engine) { g_rt.engine.store(engine, std::memory_order_release); }

uint32_t mainThreadId() { return g_rt.mainTid.load(std::memory_order_acquire); }
void setMainThreadId(uint32_t tid) { g_rt.mainTid.store(tid, std::memory_order_release); }

bool worldAlive() { return g_rt.worldAlive.load(std::memory_order_acquire); }
void setWorldAlive(bool alive) { g_rt.worldAlive.store(alive, std::memory_order_release); }

bool hardcore() { return g_rt.hardcore.load(std::memory_order_acquire); }
void setHardcore(bool hc) { g_rt.hardcore.store(hc, std::memory_order_release); }

bool stashOpen() { return g_rt.stashOpen.load(std::memory_order_acquire); }
void setStashOpen(bool open) { g_rt.stashOpen.store(open, std::memory_order_release); }

bool storeInitialized() { return g_rt.storeInitialized.load(std::memory_order_acquire); }
void setStoreInitialized(bool initialized) { g_rt.storeInitialized.store(initialized, std::memory_order_release); }

bool refreshBusy() { return g_rt.refreshBusy.load(std::memory_order_acquire); }
void setRefreshBusy(bool busy) { g_rt.refreshBusy.store(busy, std::memory_order_release); }

long capturedCount() { return g_rt.captured.load(std::memory_order_acquire); }
void incrementCaptured() { g_rt.captured.fetch_add(1, std::memory_order_acq_rel); }

long returnedCount() { return g_rt.returned.load(std::memory_order_acquire); }
void incrementReturned() { g_rt.returned.fetch_add(1, std::memory_order_acq_rel); }

bool overlayReady() { return g_rt.overlayReady.load(std::memory_order_acquire); }
void setOverlayReady(bool ready) { g_rt.overlayReady.store(ready, std::memory_order_release); }

bool panelVisible() { return g_rt.panelVisible.load(std::memory_order_acquire); }
void setPanelVisible(bool visible) { g_rt.panelVisible.store(visible, std::memory_order_release); }

bool panelBlockMouse() { return g_rt.blockMouse.load(std::memory_order_acquire); }
void setPanelBlockMouse(bool block) { g_rt.blockMouse.store(block, std::memory_order_release); }

bool panelBlockKeyboard() { return g_rt.blockKeyboard.load(std::memory_order_acquire); }
void setPanelBlockKeyboard(bool block) { g_rt.blockKeyboard.store(block, std::memory_order_release); }

PanelRect panelRect() {
    std::lock_guard<std::mutex> lk(g_rt.rectMu);
    return g_rt.rect;
}

void setPanelRect(const PanelRect& rect) {
    std::lock_guard<std::mutex> lk(g_rt.rectMu);
    g_rt.rect = rect;
}

bool pointInPanelRect(int32_t x, int32_t y) {
    std::lock_guard<std::mutex> lk(g_rt.rectMu);
    return g_rt.rect.contains(x, y);
}

void resetOverlayGate() {
    g_rt.panelVisible.store(false, std::memory_order_release);
    g_rt.blockMouse.store(false, std::memory_order_release);
    g_rt.blockKeyboard.store(false, std::memory_order_release);
}

void resetForTest() {
    g_rt.engine.store(nullptr, std::memory_order_release);
    g_rt.mainTid.store(0, std::memory_order_release);
    g_rt.worldAlive.store(false, std::memory_order_release);
    g_rt.hardcore.store(false, std::memory_order_release);
    g_rt.stashOpen.store(false, std::memory_order_release);
    g_rt.storeInitialized.store(false, std::memory_order_release);
    g_rt.refreshBusy.store(false, std::memory_order_release);
    g_rt.captured.store(0, std::memory_order_release);
    g_rt.returned.store(0, std::memory_order_release);
    setCaptureReady(false);
    setHookAvailability(false, false);
    setOverlayReady(false);
    resetOverlayGate();
    setPanelRect({});
}

}  // namespace runtime
}  // namespace gdia
