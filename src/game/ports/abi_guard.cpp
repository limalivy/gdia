#include "game/ports/abi_guard.h"

#include <atomic>
#include "game/abi/msvc_abi.h"

namespace gdia::game::ports {
namespace {
std::atomic<bool> g_replicaLayoutMismatch{false};
std::atomic<bool> g_displayTextLayoutMismatch{false};
std::atomic<const char*> g_displayTextDegradeCode{nullptr};
std::atomic<bool> g_selfTestFailed{false};
std::atomic<const char*> g_abiLockCode{nullptr};
std::atomic<size_t> g_gameTextLineStride{kDefaultGameTextLineStride};
std::atomic<bool> g_gameTextLineStrideProbed{false};
std::atomic<AbiAlert> g_onAlert{nullptr};
}  // namespace

void setAbiAlert(AbiAlert callback) { g_onAlert.store(callback); }

bool latchAbiFailure(AbiFailure failure, const char* code, bool duringSelfTest) {
    if (failure == AbiFailure::DisplayText) {
        // 展示文本属于 P3 辅助能力：异常时仅局部停用文本生成，绝不锁死 P0 存装备与 P1 取装备。
        g_displayTextLayoutMismatch.store(true, std::memory_order_release);
        const char* expected = nullptr;
        return g_displayTextDegradeCode.compare_exchange_strong(expected, code);
    }
    if (failure == AbiFailure::Replica) g_replicaLayoutMismatch.store(true, std::memory_order_release);
    if (duringSelfTest || failure == AbiFailure::SelfTest) g_selfTestFailed.store(true, std::memory_order_release);
    const char* expected = nullptr;
    if (!g_abiLockCode.compare_exchange_strong(expected, code)) return false;
    if (auto alert = g_onAlert.load()) alert(code);
    return true;
}

bool replicaLayoutMismatch() {
    return g_replicaLayoutMismatch.load(std::memory_order_acquire);
}

bool displayTextLayoutMismatch() {
    return g_displayTextLayoutMismatch.load(std::memory_order_acquire);
}

const char* displayTextDegradeCode() {
    return g_displayTextDegradeCode.load(std::memory_order_acquire);
}

size_t gameTextLineStride() {
    return g_gameTextLineStride.load(std::memory_order_acquire);
}

bool gameTextLineStrideProbed() {
    return g_gameTextLineStrideProbed.load(std::memory_order_acquire);
}

void setGameTextLineStride(size_t stride) {
    g_gameTextLineStride.store(isValidGameTextLineStride(stride) ? stride : kDefaultGameTextLineStride,
                               std::memory_order_release);
    g_gameTextLineStrideProbed.store(true, std::memory_order_release);
}

bool selfTestFailed() {
    return g_selfTestFailed.load(std::memory_order_acquire);
}

bool abiReadOnlyLock() { return abiLockCode() != nullptr; }
const char* abiLockCode() { return g_abiLockCode.load(); }

void resetAbiGuardsForTest() {
    g_replicaLayoutMismatch.store(false, std::memory_order_release);
    g_displayTextLayoutMismatch.store(false, std::memory_order_release);
    g_displayTextDegradeCode.store(nullptr, std::memory_order_release);
    g_selfTestFailed.store(false, std::memory_order_release);
    g_abiLockCode.store(nullptr, std::memory_order_release);
    g_gameTextLineStride.store(kDefaultGameTextLineStride, std::memory_order_release);
    g_gameTextLineStrideProbed.store(false, std::memory_order_release);
}

}  // namespace gdia::game::ports
