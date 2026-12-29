#pragma once
// 呈现回调存活看门狗与输入 Fail-Open 租约：
// 当第三方驱动/帧生成（如 Smooth Motion）将主交换链 Present 切至其他线程，或替换交换链导致
// hkPresent/hkPresent1 彻底不再回调时，通过三层防线静默释放键鼠/ESC/IME 拦截，避免幽灵面板锁死游戏：
//   1. 已绑定主链切线程即时信号（0 延迟、零误判）；
//   2. 前台且未最小化下的游戏线程看门狗（>= 30 帧 Update 且 >= 2000 ms，切后台/读图不误触发）；
//   3. 输入钩子无锁前台宽限租约（即使 Update 停跑，前台持续 2000 ms 无 Present 亦自动 Fail-Open 透传）。

#include <atomic>
#include <cstdint>

namespace gdia::overlay {

constexpr uint64_t kPresentStallMs = 2000;          // 前台持续 2 秒无有效 Present
constexpr uint32_t kPresentStallUpdateFrames = 30;  // 且至少推进 30 帧前台 Update
constexpr uint64_t kInputLeaseMs = 2000;            // 输入拦截租约与切回前台恢复宽限期

struct PresentWatchdog {
    enum class Action {
        None,
        ReleaseOffThread,  // 已绑定主链 Present 切到异线程
        ReleaseStalled,    // 前台持续推进 Update 但无有效 Present
    };

    std::atomic<uint64_t> lastValidPresentMs{0};
    std::atomic<bool> offThreadDetected{false};
    std::atomic<bool> stalled{false};
    std::atomic<uint64_t> firstFgInputWithoutPresentMs{0};

    // 以下两个计数仅在游戏主线程（Update / Present）访问
    uint64_t fgStallStartMs = 0;
    uint32_t fgUpdatesSincePresent = 0;

    void reset() {
        lastValidPresentMs.store(0, std::memory_order_release);
        offThreadDetected.store(false, std::memory_order_release);
        stalled.store(false, std::memory_order_release);
        firstFgInputWithoutPresentMs.store(0, std::memory_order_release);
        fgStallStartMs = 0;
        fgUpdatesSincePresent = 0;
    }

    // 仅在主线程已绑定主链完成有效绘制或 S_OK 呈现时刷新心跳并解除停摆态
    void onValidMainThreadPresent(uint64_t nowMs) {
        lastValidPresentMs.store(nowMs ? nowMs : 1, std::memory_order_release);
        offThreadDetected.store(false, std::memory_order_release);
        stalled.store(false, std::memory_order_release);
        firstFgInputWithoutPresentMs.store(0, std::memory_order_release);
        fgStallStartMs = 0;
        fgUpdatesSincePresent = 0;
    }

    // 可在任意线程调用：观测到已绑定主链在非主线程调用 Present
    void onBoundSwapChainOffThread() {
        offThreadDetected.store(true, std::memory_order_release);
        stalled.store(true, std::memory_order_release);
    }

    bool isStalled() const {
        return offThreadDetected.load(std::memory_order_acquire) ||
               stalled.load(std::memory_order_acquire);
    }

    // 游戏主线程每帧 Update 调用：后台/最小化清零前台计时，绝不误触发
    Action onGameUpdate(uint64_t nowMs, bool overlayReady, bool foregroundActive, bool hasActiveGuard) {
        if (!overlayReady) {
            fgStallStartMs = 0;
            fgUpdatesSincePresent = 0;
            return Action::None;
        }
        if (offThreadDetected.load(std::memory_order_acquire)) {
            return hasActiveGuard ? Action::ReleaseOffThread : Action::None;
        }
        if (!foregroundActive) {
            fgStallStartMs = 0;
            fgUpdatesSincePresent = 0;
            firstFgInputWithoutPresentMs.store(0, std::memory_order_release);
            return Action::None;
        }
        const uint64_t lastPresent = lastValidPresentMs.load(std::memory_order_acquire);
        if (lastPresent == 0) return Action::None;

        if (fgStallStartMs == 0) fgStallStartMs = nowMs;
        if (fgUpdatesSincePresent < 0xFFFFFFFFu) ++fgUpdatesSincePresent;

        const bool elapsedFg = (nowMs >= fgStallStartMs) && ((nowMs - fgStallStartMs) >= kPresentStallMs);
        const bool elapsedPresent = (nowMs >= lastPresent) && ((nowMs - lastPresent) >= kPresentStallMs);
        if (fgUpdatesSincePresent >= kPresentStallUpdateFrames && elapsedFg && elapsedPresent) {
            stalled.store(true, std::memory_order_release);
            if (hasActiveGuard) return Action::ReleaseStalled;
        }
        return Action::None;
    }

    // 输入拦截点无锁判定：false 表示必须立即 Fail-Open 放行给游戏
    bool allowInputBlocking(uint64_t nowMs, bool foregroundActive) {
        if (isStalled()) return false;
        const uint64_t lastPresent = lastValidPresentMs.load(std::memory_order_acquire);
        if (lastPresent == 0) return false;
        if (nowMs >= lastPresent && (nowMs - lastPresent) <= kInputLeaseMs) return true;

        if (!foregroundActive) {
            firstFgInputWithoutPresentMs.store(0, std::memory_order_release);
            return false;
        }

        // 切回前台首帧给予 kInputLeaseMs 恢复宽限，避免 Alt-Tab 回窗首点穿透面板；
        // 若前台持续满 kInputLeaseMs 仍无有效 Present，自动 Fail-Open 放行。
        uint64_t expected = 0;
        const uint64_t stamp = nowMs ? nowMs : 1;
        if (firstFgInputWithoutPresentMs.compare_exchange_strong(expected, stamp,
                                                                 std::memory_order_acq_rel)) {
            return true;
        }
        if (expected != 0 && nowMs >= expected && (nowMs - expected) >= kInputLeaseMs) {
            stalled.store(true, std::memory_order_release);
            return false;
        }
        return true;
    }
};

}  // namespace gdia::overlay
