#pragma once
// 覆盖层输入门控与 IME 状态收口：
// 统一管理渲染线程与 Win32 消息钩子之间的共享请求，替代分散在顶层头文件的裸全局变量。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdint>

#include "core/runtime_state.h"

namespace gdia::overlay {

enum class ClosePanelReason : uint8_t {
    None = 0,
    Escape = 1,
    Button = 2,
};

struct InputGate {
    std::atomic<uint64_t> imeComposeUntil{0};
    std::atomic<bool> escapeRequested{false};
    std::atomic<uint8_t> closePanelReason{static_cast<uint8_t>(ClosePanelReason::None)};

    void markImeStart(uint64_t timeoutMs = 10000) {
        imeComposeUntil.store(GetTickCount64() + timeoutMs, std::memory_order_release);
    }

    void markImeEnd() {
        imeComposeUntil.store(0, std::memory_order_release);
    }

    bool imeComposing() const {
        const uint64_t until = imeComposeUntil.load(std::memory_order_acquire);
        return until != 0 && GetTickCount64() < until;
    }

    void requestEscape() {
        escapeRequested.store(true, std::memory_order_release);
    }

    bool consumeEscape() {
        return escapeRequested.exchange(false, std::memory_order_acq_rel);
    }

    void requestClosePanel(ClosePanelReason reason = ClosePanelReason::Button) {
        if (reason == ClosePanelReason::None) reason = ClosePanelReason::Button;
        closePanelReason.store(static_cast<uint8_t>(reason), std::memory_order_release);
    }

    bool consumeClosePanel(ClosePanelReason* reasonOut = nullptr) {
        const auto raw = static_cast<ClosePanelReason>(
            closePanelReason.exchange(static_cast<uint8_t>(ClosePanelReason::None), std::memory_order_acq_rel));
        if (reasonOut) *reasonOut = raw;
        return raw != ClosePanelReason::None;
    }

    void resetAll() {
        runtime::resetOverlayGate();
        closePanelReason.store(static_cast<uint8_t>(ClosePanelReason::None), std::memory_order_release);
        escapeRequested.store(false, std::memory_order_release);
        markImeEnd();
    }
};

inline InputGate& inputGate() {
    static InputGate gate;
    return gate;
}

// 每条消息或设备轮询只读取一次。不同输入源可以补充刚刚命中的鼠标位置。
struct InputPolicy {
    bool visible = false;
    bool mouse = false;
    bool keyboard = false;

    void includeMouseHit(bool hit) {
        if (visible && hit) mouse = keyboard = true;
    }
};

inline InputPolicy inputPolicy(bool renderAlive) {
    if (!renderAlive || !runtime::overlayReady() || !runtime::panelVisible()) return {};
    const bool mouse = runtime::panelBlockMouse();
    return {true, mouse, mouse || runtime::panelBlockKeyboard() || inputGate().imeComposing()};
}

}  // namespace gdia::overlay
