#pragma once

// 仅在 -OverlayDiagnostics 构建中启用。生产构建完全移除这些观测点。
#ifndef GDIB_OVERLAY_DIAGNOSTICS
#define GDIB_DIAG(...) do {} while (false)
#else
#define GDIB_DIAG(...) do { __VA_ARGS__; } while (false)

#include <atomic>
#include "gdia.h"

struct ID3D11Device;

namespace gdia::overlay::diag {

// 入口可来自多个线程。增量只在 Update 取走，其他线程不写文件、不保留 COM 引用。
struct Counter {
    std::atomic<unsigned> value{0};
    void add(unsigned n = 1) { value.fetch_add(n, std::memory_order_relaxed); }
    unsigned take() { return value.exchange(0, std::memory_order_relaxed); }
    void peak(unsigned n) {
        unsigned old = value.load(std::memory_order_relaxed);
        while (old < n && !value.compare_exchange_weak(old, n, std::memory_order_relaxed)) {}
    }
};

struct Metrics {
    Counter update, updateDone, present[2], test[2], nested, maxDepth, returned, nonOk;
    Counter wrongThread, notReady, badDesc, wrongWindow, tiny, noDevice, wrongDevice;
    Counter rebind, newBuffer, draw, drawn, panel, boundOk, valid, stale, suspended;
    Counter resize, boundResize, resizeDone, resizeFail, focusLost, focusGained;
    Counter poll, down, toggled, queueF8, windowF8, escAsked, escHandled, escOwned, closeHandled;
    Counter queueMouse, queueKey, windowMouse, windowKey, diMouse, diKey, diMouseGate, diKeyGate;
    Counter diData, diRemoved, diPeekRemoved, longestGap, slowestReturn;
    std::atomic<ULONGLONG> lastCall{0}, lastDraw{0}, lastValid{0}, escStart{0};
    std::atomic<DWORD> tid{0}, rejectedTid{0}, resizeTid{0};
    std::atomic<HWND> window{nullptr};
    std::atomic<unsigned> generation{0}, chain{0}, device{0}, lastChain{0}, rejectedChain{0};
    std::atomic<unsigned> flags{0}, sync{0}, width{0}, height{0}, effect{0}, buffers{0};
    std::atomic<unsigned> resizeWidth{0}, resizeHeight{0}, vertices{0};
    std::atomic<HRESULT> lastError{S_OK}, lastBoundResult{S_OK}, resizeResult{S_OK}, lastFailure{S_OK};
    std::atomic<int> exclusive{-1}, ready{0}, wanted{0}, visible{0}, text{0}, popup{0};
};

inline Metrics m;
unsigned objectId(const void* ptr);
void adapterInfo(ID3D11Device* device);
void onUpdate();

struct PresentSample {
    ULONGLONG start;
    unsigned generation = 0;
    PresentSample(const void* chain, bool present1, UINT sync, UINT flags);
    void finish(bool bound, bool drawn, HRESULT hr);
};

}  // namespace gdia::overlay::diag
#endif
