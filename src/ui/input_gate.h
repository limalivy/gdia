#pragma once
// 覆盖层输入门控与 IME 状态收口：
// 统一管理渲染线程与 Win32 消息钩子之间的共享状态，替代分散在多处的裸原子与全局变量操作。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdint>

#include "gdia.h"
#include "ui/overlay_diag.h"

namespace gdia::overlay {

struct InputGate {
    std::atomic<uint64_t> imeComposeUntil{0};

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
        [[maybe_unused]] const auto pending = InterlockedExchange(&g_requestEscape, 1);
        GDIB_DIAG(diag::m.escAsked.add(); if (!pending) diag::m.escStart = GetTickCount64());
    }

    bool consumeEscape() {
        const bool taken = InterlockedExchange(&g_requestEscape, 0) != 0;
        GDIB_DIAG(if (taken) diag::m.escHandled.add());
        return taken;
    }

    void requestClosePanel() {
        InterlockedExchange(&g_requestClosePanel, 1);
    }

    bool consumeClosePanel() {
        return InterlockedExchange(&g_requestClosePanel, 0) != 0;
    }

    void resetAll() {
        g_panelVisible = 0;
        g_panelBlockInput = 0;
        g_panelBlockKeyboard = 0;
        InterlockedExchange(&g_requestClosePanel, 0);
        InterlockedExchange(&g_requestEscape, 0);
        markImeEnd();
    }
};

inline InputGate& inputGate() {
    static InputGate gate;
    return gate;
}

}  // namespace gdia::overlay
