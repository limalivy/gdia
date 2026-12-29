#include "ui/overlay_diag.h"

#ifdef GDIB_OVERLAY_DIAGNOSTICS
#include <d3d11.h>
#include "ui/input_gate.h"

namespace gdia::overlay::diag {
namespace {
thread_local unsigned depth = 0;

long long age(ULONGLONG now, ULONGLONG then) {
    if (!then) return -1;
    return now >= then ? static_cast<long long>(now - then) : 0;
}

long readFlag(volatile long& v) { return InterlockedCompareExchange(&v, 0, 0); }
}  // namespace

// 只比较地址，不解引用。编号用于本次运行的关联，地址重用时不能证明对象生命周期。
unsigned objectId(const void* ptr) {
    if (!ptr) return 0;
    static std::atomic<const void*> ids[32]{};
    for (unsigned i = 0; i < 32; ++i) {
        auto seen = ids[i].load(std::memory_order_relaxed);
        if (!seen && ids[i].compare_exchange_strong(seen, ptr, std::memory_order_relaxed)) return i + 1;
        if (seen == ptr) return i + 1;
    }
    return 33;  // 超出容量只记为其他，不在高频路径分配
}

void adapterInfo(ID3D11Device* device) {
    IDXGIDevice* dx = nullptr;
    if (FAILED(device->QueryInterface(IID_IDXGIDevice, reinterpret_cast<void**>(&dx))) || !dx) return;
    IDXGIAdapter* adapter = nullptr;
    const HRESULT hr = dx->GetAdapter(&adapter);
    dx->Release();
    if (FAILED(hr) || !adapter) return;
    DXGI_ADAPTER_DESC desc{};
    if (SUCCEEDED(adapter->GetDesc(&desc))) {
        char name[512]{};
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
        LARGE_INTEGER ver{};
        const HRESULT versionHr = adapter->CheckInterfaceSupport(IID_IDXGIDevice, &ver);
        logf("OVL-D1 显卡=%s 厂商=%04X 型号=%04X DXGI驱动版本=%u.%u.%u.%u 版本查询=0x%08lX",
             name, desc.VendorId, desc.DeviceId, HIWORD(ver.HighPart), LOWORD(ver.HighPart),
             HIWORD(ver.LowPart), LOWORD(ver.LowPart), static_cast<unsigned long>(versionHr));
    }
    adapter->Release();
}

PresentSample::PresentSample(const void* chain, bool present1, UINT sync, UINT flags)
    : start(GetTickCount64()) {
    m.present[present1].add();
    if (flags & DXGI_PRESENT_TEST) m.test[present1].add();
    if (++depth > 1) m.nested.add();
    m.maxDepth.peak(depth);
    m.lastCall.store(start, std::memory_order_relaxed);
    m.tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    m.lastChain.store(objectId(chain), std::memory_order_relaxed);
    m.sync.store(sync, std::memory_order_relaxed);
    m.flags.store(flags, std::memory_order_relaxed);
}

void PresentSample::finish(bool bound, bool drawn, HRESULT hr) {
    --depth;
    const auto now = GetTickCount64();
    m.returned.add();
    m.slowestReturn.peak(static_cast<unsigned>(now - start));
    if (hr != S_OK) {
        m.nonOk.add();
        m.lastError = hr;
    }
    if (!bound) return;
    m.lastBoundResult = hr;
    if (hr != S_OK) return;
    m.boundOk.add();
    if (!drawn) return;
    // 下游调用中可能嵌套换链或 Resize。只计同一代真正走完绘制且呈现成功的调用。
    if (generation != m.generation.load()) {
        m.stale.add();
        return;
    }
    m.valid.add();
    const auto prior = m.lastValid.exchange(now);
    if (prior && now >= prior) m.longestGap.peak(static_cast<unsigned>(now - prior));
}

// 从 Update 汇总。即使所有呈现入口消失也会继续记录，不访问 ImGui 或旧交换链。
void onUpdate() {
    m.update.add();
    const auto now = GetTickCount64();
    static const auto start = now;
    static std::atomic<ULONGLONG> last{start};
    auto prev = last.load(std::memory_order_relaxed);
    if (now < prev || now - prev < 1000 || !last.compare_exchange_strong(prev, now)) return;

    const auto t = now - start;
    const auto validAge = age(now, m.lastValid.load());
    const auto maxGap = m.longestGap.take();
    const char* state = validAge < 0 ? "等待首帧" : validAge >= 2000 ? "有效帧中断" :
                        maxGap >= 2000 ? "长间隔后恢复" : "有有效帧";
    logf("OVL-D1 帧 t=%llu dt=%llu %s 更新=%u 完成更新=%u Present=%u Present1=%u TEST=%u/%u "
         "嵌套=%u 最大层数=%u 返回=%u 非S_OK=%u 最近异常=0x%08lX 最慢调用=%u "
         "绘制进入=%u 完成=%u 画面板=%u 绑定成功=%u 跨代返回=%u 有效=%u "
         "距入口=%lld 距绘制=%lld 距有效=%lld 最大有效间隔=%u",
         t, now - prev, state, m.update.take(), m.updateDone.take(), m.present[0].take(), m.present[1].take(),
         m.test[0].take(), m.test[1].take(), m.nested.take(), m.maxDepth.take(), m.returned.take(),
         m.nonOk.take(), static_cast<unsigned long>(m.lastError.load()), m.slowestReturn.take(),
         m.draw.take(), m.drawn.take(), m.panel.take(), m.boundOk.take(), m.stale.take(), m.valid.take(),
         age(now, m.lastCall.load()), age(now, m.lastDraw.load()), validAge, maxGap);

    const HWND hw = m.window.load();
    logf("OVL-D1 呈现 t=%llu 最近线程=%lu 异线程=%u 最近异线程=%lu 未就绪=%u "
         "绑定链=%u 最近链=%u 最近拒绝链=%u 设备=%u 窗口=%u 代次=%u 换链=%u 新后缓冲=%u "
         "描述失败=%u 异窗=%u 过小=%u 取设备失败=%u 异设备=%u 挂起=%u "
         "最近绑定结果=0x%08lX 最近资源错误=0x%08lX 同步=%u 标志=0x%X",
         t, m.tid.load(), m.wrongThread.take(), m.rejectedTid.load(), m.notReady.take(),
         m.chain.load(), m.lastChain.load(), m.rejectedChain.load(), m.device.load(), objectId(hw),
         m.generation.load(), m.rebind.take(), m.newBuffer.take(), m.badDesc.take(), m.wrongWindow.take(),
         m.tiny.take(), m.noDevice.take(), m.wrongDevice.take(), m.suspended.take(),
         static_cast<unsigned long>(m.lastBoundResult.load()), static_cast<unsigned long>(m.lastFailure.load()),
         m.sync.load(), m.flags.load());

    logf("OVL-D1 窗口 t=%llu 有效=%d 前台=%d 最小化=%d 失焦=%u 获焦=%u 独占=%d "
         "缓冲=%ux%u 数量=%u 交换模式=%u 顶点=%u Resize=%u 绑定Resize=%u 返回=%u 失败=%u "
         "最近Resize线程=%lu 请求=%ux%u 结果=0x%08lX",
         t, !!IsWindow(hw), hw && GetForegroundWindow() == hw, hw && IsIconic(hw),
         m.focusLost.take(), m.focusGained.take(), m.exclusive.load(), m.width.load(), m.height.load(),
         m.buffers.load(), m.effect.load(), m.vertices.load(), m.resize.take(), m.boundResize.take(),
         m.resizeDone.take(), m.resizeFail.take(), m.resizeTid.load(), m.resizeWidth.load(), m.resizeHeight.load(),
         static_cast<unsigned long>(m.resizeResult.load()));

    const long pending = readFlag(g_requestEscape);
    logf("OVL-D1 输入 t=%llu 就绪=%d 世界=%ld 开仓=%ld 重建=%d 意图=%d 可见=%d/%ld "
         "拦鼠=%ld 拦键=%ld 接收=%d 文本=%d 弹窗=%d 组合=%d F8队列=%u F8窗口=%u "
         "F8轮询=%u 按下采样=%u 切换=%u ESC登记=%u 消费=%u 子控件=%u 待处理=%ld 等待=%lld "
         "待关闭=%ld 取关闭=%u 队列拦鼠键=%u/%u 窗口拦鼠键=%u/%u DI状态鼠键=%u/%u "
         "DI屏蔽判定鼠键=%u/%u DI缓冲调用=%u 过滤事件=%u 预读过滤=%u",
         t, m.ready.load(), readFlag(g_worldAlive), readFlag(g_stashOpen), refreshBusy(),
         m.wanted.load(), m.visible.load(), readFlag(g_panelVisible), readFlag(g_panelBlockInput),
         readFlag(g_panelBlockKeyboard), captureReady(), m.text.load(), m.popup.load(), inputGate().imeComposing(),
         m.queueF8.take(), m.windowF8.take(), m.poll.take(), m.down.take(), m.toggled.take(),
         m.escAsked.take(), m.escHandled.take(), m.escOwned.take(), pending,
         pending ? age(now, m.escStart.load()) : -1LL, readFlag(g_requestClosePanel), m.closeHandled.take(),
         m.queueMouse.take(), m.queueKey.take(), m.windowMouse.take(), m.windowKey.take(),
         m.diMouse.take(), m.diKey.take(), m.diMouseGate.take(), m.diKeyGate.take(),
         m.diData.take(), m.diRemoved.take(), m.diPeekRemoved.take());
}
}  // namespace gdia::overlay::diag
#endif
