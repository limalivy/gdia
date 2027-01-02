// dxgi Present 钩子 + ImGui 面板（渲染线程）。复用 overlay/ 里已验证过的做法。
#include "platform/log.h"
#include "core/runtime_state.h"
#include "ui/present.h"

#include <d3d11.h>
#include <dxgi1_2.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <type_traits>

#include "core/session.h"
#include "platform/win_fonts.h"
#include "platform/win_utf8.h"
#include "ui/ime.h"
#include "ui/input.h"
#include "ui/executable_module.h"
#include "ui/input_gate.h"
#include "ui/internal.h"
#include "ui/panel.h"
#include "platform/icons.h"
#include "ui/panel_style.h"
#include "ui/present_watchdog.h"
#include "ui/toast.h"

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

namespace gdia {
namespace overlay {

static const UINT kIdxPresent = 8;
static const UINT kIdxResize = 13;
static const UINT kIdxPresent1 = 22;

typedef HRESULT(WINAPI* PresentFn)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(WINAPI* Present1Fn)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
typedef HRESULT(WINAPI* ResizeFn)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

struct OverlayRuntime {
    PresentFn o_present = nullptr;
    Present1Fn o_present1 = nullptr;
    ResizeFn o_resize = nullptr;

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    IDXGISwapChain* swapChain = nullptr;  // 已绑定的主交换链身份（避免污染辅助/第三方交换链）
    std::atomic<IDXGISwapChain*> boundSwapChain{nullptr};
    PresentWatchdog watchdog;
    session::State sessionState;
    ULONGLONG nextInitTry = 0;
    bool dxObjectsReady = false;
    IPanelHost* panelHost = nullptr;
    IconPumpFn iconPump = nullptr;

    bool disabled = false;          // 设备丢失后永久停手，绝不再碰 D3D
    std::atomic<HRESULT> pendingDeviceLossHr{S_OK};        // 异线程主链回报的设备丢失错误，由主线程安全消费停用
    std::atomic<const char*> pendingDeviceLossWhat{nullptr};
    std::mutex targetMu;            // 仅保护 bb / rtv 与 resizeInFlight（绝不在持锁期间调 DXGI 或 ImGui 弹窗）
    int resizeInFlight = 0;         // 绑定主链正在执行 ResizeBuffers 的嵌套计数
    ID3D11Texture2D* bb = nullptr;  // 当前 RTV 对应的后缓冲，用于识别交换链重建
    bool cjk = false;
    std::atomic<bool> exclusiveFs{false};  // 交换链是否独占全屏（仅用于日志与 IME 保护）
    bool threadMismatchWarned = false;
    bool f8Held = false;

    unsigned frame = 0;
    HWND hwnd = nullptr;
    WNDPROC origWndProc = nullptr;
    std::atomic<HWND> boundHwnd{nullptr};
    std::atomic<DWORD> boundWinTid{0};

#if GDIB_DEBUG_TRACE
    struct RenderPerfWindow {
        uint32_t frames = 0;
        uint32_t visibleFrames = 0;
        uint32_t slow4 = 0;
        uint32_t slow16 = 0;
        uint32_t resizes = 0;
        uint32_t presentFails = 0;
        double sumMs = 0.0;
        double maxMs = 0.0;
        double maxIconMs = 0.0;
        double maxPanelMs = 0.0;
        double maxGpuMs = 0.0;
        uint64_t lastSpikeLogMs = 0;

        void reset() {
            frames = 0;
            visibleFrames = 0;
            slow4 = 0;
            slow16 = 0;
            resizes = 0;
            presentFails = 0;
            sumMs = 0.0;
            maxMs = 0.0;
            maxIconMs = 0.0;
            maxPanelMs = 0.0;
            maxGpuMs = 0.0;
        }
    };
    RenderPerfWindow renderPerf;
#endif

    void resetForTest() {
        o_present = nullptr;
        o_present1 = nullptr;
        o_resize = nullptr;
        device = nullptr;
        context = nullptr;
        rtv = nullptr;
        swapChain = nullptr;
        boundSwapChain.store(nullptr, std::memory_order_release);
        watchdog.reset();
        sessionState = {};
        nextInitTry = 0;
        runtime::setCaptureReady(false);
        dxObjectsReady = false;
        disabled = false;
        pendingDeviceLossHr.store(S_OK, std::memory_order_release);
        pendingDeviceLossWhat.store(nullptr, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(targetMu);
            resizeInFlight = 0;
            bb = nullptr;
            rtv = nullptr;
        }
        cjk = false;
        exclusiveFs.store(false, std::memory_order_release);
        threadMismatchWarned = false;
        f8Held = false;
        frame = 0;
        hwnd = nullptr;
        origWndProc = nullptr;
        boundHwnd.store(nullptr, std::memory_order_release);
        boundWinTid.store(0, std::memory_order_release);
#if GDIB_DEBUG_TRACE
        renderPerf.reset();
        renderPerf.lastSpikeLogMs = 0;
#endif
    }
};

static OverlayRuntime g_ov;

HWND boundHwnd() { return g_ov.boundHwnd.load(std::memory_order_acquire); }
WNDPROC origWndProc() { return g_ov.origWndProc; }

void setPanelHost(IPanelHost* host) { g_ov.panelHost = host; }
void setIconPump(IconPumpFn fn) { g_ov.iconPump = fn; }

static void releaseTargetLocked() {
    if (g_ov.rtv) { g_ov.rtv->Release(); g_ov.rtv = nullptr; }
    if (g_ov.bb) { g_ov.bb->Release(); g_ov.bb = nullptr; }
}

static void releaseTarget() {
    std::lock_guard<std::mutex> lk(g_ov.targetMu);
    releaseTargetLocked();
}

static void suspendPanel(const char* reason) {
    const bool wasVisible = runtime::panelVisible();
    // I03：非永久渲染失败或呈现停摆暂停绘制时同步解除独占全屏 IME 暂挂，恢复正常帧后再按当前状态重新决策
    // 注意：绝不关闭 runtime::captureReady()，确保切屏/帧生成看门狗/D3D 重置不阻断 P0 存装备。
    ime::syncFullscreenSuppression(g_ov.hwnd, false);
    if (wasVisible || runtime::panelBlockMouse() || runtime::panelBlockKeyboard()) {
        GDIB_TRACE("RENDER", "suspendPanel reason=%s", reason);
        input::resetPanel(g_ov.hwnd, reason);
    }
    runtime::setPanelVisible(false);
    g_ov.sessionState = {};
    if (wasVisible) onPanelHidden();
    input::resetDirectInputFilter();
    inputGate().resetAll();
}

bool isPresentStalled() {
    return g_ov.watchdog.isStalled();
}

bool isPresentAliveForInput() {
    const HWND hw = g_ov.boundHwnd.load(std::memory_order_acquire);
    const bool fgActive = (hw != nullptr) && (GetForegroundWindow() == hw) && !IsIconic(hw);
    return g_ov.watchdog.allowInputBlocking(GetTickCount64(), fgActive);
}

static bool isDeviceLossHr(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET;
}

static void disableOverlay(const char* why, HRESULT hr);

static void latchOffThreadDeviceLoss(HRESULT hr, const char* what) {
    if (!isDeviceLossHr(hr)) return;
    HRESULT expected = S_OK;
    if (g_ov.pendingDeviceLossHr.compare_exchange_strong(expected, hr, std::memory_order_acq_rel)) {
        g_ov.pendingDeviceLossWhat.store(what, std::memory_order_release);
    }
}

static bool consumePendingDeviceLossOnMainThread() {
    const HRESULT hr = g_ov.pendingDeviceLossHr.exchange(S_OK, std::memory_order_acq_rel);
    if (hr == S_OK) return false;
    const char* what = g_ov.pendingDeviceLossWhat.exchange(nullptr, std::memory_order_acq_rel);
    disableOverlay(what ? what : "异线程返回设备丢失", hr);
    return true;
}

void tickPresentWatchdog() {
    if (g_ov.disabled) return;
    if (consumePendingDeviceLossOnMainThread()) return;
    if (!runtime::overlayReady()) return;
    const HWND hw = g_ov.boundHwnd.load(std::memory_order_acquire);
    const bool fgActive = (hw != nullptr) && (GetForegroundWindow() == hw) && !IsIconic(hw);
    const bool hasActiveGuard = runtime::panelVisible() || runtime::panelBlockMouse() ||
                                runtime::panelBlockKeyboard() ||
                                ime::isFullscreenSuppressed();
    const auto action = g_ov.watchdog.onGameUpdate(GetTickCount64(), true, fgActive, hasActiveGuard);
    if (action == PresentWatchdog::Action::ReleaseOffThread) {
        logf("OVERLAY 主交换链 Present 已切换至非主线程，静默释放输入拦截");
        suspendPanel("Present 切换至非主线程");
    } else if (action == PresentWatchdog::Action::ReleaseStalled) {
        logf("OVERLAY 前台持续无 Present 回调，静默释放输入拦截");
        suspendPanel("前台持续无 Present 回调");
    }
}

bool isGameMessageContext(HWND msgHwnd) {
    const HWND hw = g_ov.boundHwnd.load(std::memory_order_acquire);
    const DWORD tid = g_ov.boundWinTid.load(std::memory_order_acquire);
    if (!hw || !tid || !msgHwnd) return false;
    if (GetCurrentThreadId() != tid || tid != runtime::mainThreadId()) return false;
    return msgHwnd == hw || IsChild(hw, msgHwnd) != FALSE;
}

// 设备丢失后永久停手，但必须把面板留下的输入门控清干净：否则输入会被
// hkPeekMessageA / DirectInput 钩子继续吞掉，玩家无法正常操作游戏。
static void disableOverlay(const char* why, HRESULT hr) {
    if (g_ov.disabled) return;
    logf("OVERLAY 设备丢失 0x%08lX → 永久停手（%s）", (unsigned long)hr, why);
    g_ov.disabled = true;
    icons::shutdown();
    runtime::setOverlayReady(false);
    g_ov.boundSwapChain.store(nullptr, std::memory_order_release);
    g_ov.watchdog.reset();
    ime::syncFullscreenSuppression(g_ov.hwnd, false);
    suspendPanel(why);
    releaseTarget();
    g_ov.boundHwnd.store(nullptr, std::memory_order_release);
    g_ov.boundWinTid.store(0, std::memory_order_release);
}



static void* imguiFontAlloc(size_t sz) { return IM_ALLOC(sz); }
static void imguiFontFree(void* ptr) { IM_FREE(ptr); }

static void loadFont(ImGuiIO& io) {
    constexpr float kFontScale = 1.5f;
    constexpr float kFontSize = 20.0f * kFontScale;
    // 游戏本地化直接使用 ☆ 等字符。中文范围之外补齐数学、箭头和图形符号。
    static const ImWchar symbolRanges[] = {0x2070, 0x2BFF, 0};
    static ImVector<ImWchar> glyphRanges;
    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesChineseFull());
    builder.AddRanges(symbolRanges);
    builder.BuildRanges(&glyphRanges);
    // 30px 全中文图集若沿用默认 OversampleH=2 会膨胀到 4096x16384（256MiB），
    // 关闭水平过采样并对齐像素边界：大字号更锐利，同时图集尺寸保持安全范围。
    ImFontConfig fontCfg;
    fontCfg.OversampleH = 1;
    fontCfg.OversampleV = 1;
    fontCfg.PixelSnapH = true;

    const auto fontDirs = platform::systemFontDirs();
    const auto cjkCandidates = platform::findFontCandidates(
        fontDirs, platform::kCjkFontFileNames,
        sizeof(platform::kCjkFontFileNames) / sizeof(platform::kCjkFontFileNames[0]));
    for (const auto& fontPath : cjkCandidates) {
        size_t fontBytes = 0;
        void* fontBuf = platform::readFontFileBuffer(fontPath, fontBytes, imguiFontAlloc, imguiFontFree);
        if (!fontBuf) continue;
        ImFontConfig cfg = fontCfg;
        cfg.FontDataOwnedByAtlas = true;
        if (io.Fonts->AddFontFromMemoryTTF(fontBuf, static_cast<int>(fontBytes), kFontSize, &cfg,
                                           glyphRanges.Data) != nullptr) {
            g_ov.cjk = true;
            logf("FONT 已加载中文字体：%s", platform::win_utf8::toUtf8(fontPath).c_str());
            break;
        }
    }
    if (!g_ov.cjk) {
        logf("WARN FONT 未找到可用中文字体（已扫描 %zu 个字体目录），回退默认 ASCII 字体", fontDirs.size());
        ImFontConfig defaultCfg;
        defaultCfg.SizePixels = 13.0f * kFontScale;
        io.Fonts->AddFontDefault(&defaultCfg);
    }

    const auto symCandidates = platform::findFontCandidates(
        fontDirs, platform::kSymbolFontFileNames,
        sizeof(platform::kSymbolFontFileNames) / sizeof(platform::kSymbolFontFileNames[0]));
    for (const auto& symPath : symCandidates) {
        size_t symBytes = 0;
        void* symBuf = platform::readFontFileBuffer(symPath, symBytes, imguiFontAlloc, imguiFontFree);
        if (!symBuf) continue;
        ImFontConfig config = fontCfg;
        config.MergeMode = true;
        config.FontDataOwnedByAtlas = true;
        if (io.Fonts->AddFontFromMemoryTTF(symBuf, static_cast<int>(symBytes),
                                           g_ov.cjk ? kFontSize : 13.0f * kFontScale, &config,
                                           symbolRanges) != nullptr) {
            break;
        }
    }
}

// 首帧和切屏共用。只发布成对的缓冲与视图，失败时不占用 ResizeBuffers 所需的引用。
static HRESULT ensureTarget(IDXGISwapChain* sc) {
    std::lock_guard<std::mutex> lk(g_ov.targetMu);
    if (g_ov.resizeInFlight > 0) {
        releaseTargetLocked();
        return DXGI_ERROR_WAS_STILL_DRAWING;
    }
    ID3D11Texture2D* bb = nullptr;
    HRESULT hr = sc->GetBuffer(0, IID_ID3D11Texture2D, (void**)&bb);
    if (FAILED(hr) || !bb) {
        if (bb) bb->Release();
        releaseTargetLocked();
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (bb == g_ov.bb && g_ov.rtv) {
        bb->Release();
        return S_OK;
    }
    releaseTargetLocked();
    ID3D11RenderTargetView* view = nullptr;
    hr = g_ov.device->CreateRenderTargetView(bb, nullptr, &view);
    if (FAILED(hr) || !view) {
        if (view) view->Release();
        bb->Release();
        return FAILED(hr) ? hr : E_FAIL;
    }
    g_ov.bb = bb;
    g_ov.rtv = view;
    return S_OK;
}

static bool sameUiThread(DWORD window, DWORD present, DWORD update) {
    return window && window == present && window == update;
}

static void initGraphics(IDXGISwapChain* sc) {
    if (!sc) return;
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (FAILED(sc->GetDesc(&desc)) || !desc.OutputWindow ||
        desc.BufferDesc.Width < 64 || desc.BufferDesc.Height < 64) {
        return;  // 跳过第三方或探测用的极小/无窗口辅助交换链
    }
    DWORD pid = 0;
    const DWORD winThread = GetWindowThreadProcessId(desc.OutputWindow, &pid);
    const uint32_t updateTid = runtime::mainThreadId();
    if (pid != GetCurrentProcessId() || !sameUiThread(winThread, GetCurrentThreadId(), updateTid)) {
        if (updateTid && !g_ov.threadMismatchWarned) {
            g_ov.threadMismatchWarned = true;
            logf("THREAD 窗口、呈现、更新线程不一致，跳过覆盖层初始化");
        }
        return;
    }
#if GDIB_DEBUG_TRACE
    const auto started = PerfClock::now();
    GDIB_PERF_MEM("overlay.initGraphics.begin", 0.0);
#endif
    g_ov.nextInitTry = GetTickCount64() + 1000;
    if (FAILED(sc->GetDevice(IID_ID3D11Device, (void**)&g_ov.device)) || !g_ov.device) {
        logf("OVERLAY GetDevice 失败");
        return;
    }
    g_ov.device->GetImmediateContext(&g_ov.context);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    loadFont(io);
    panelStyle::apply();
    g_ov.hwnd = desc.OutputWindow;
    const bool dxReady = ImGui_ImplDX11_Init(g_ov.device, g_ov.context);
    const bool winReady = dxReady && winThread && pid == GetCurrentProcessId() && ImGui_ImplWin32_Init(g_ov.hwnd);
    const HRESULT targetHr = winReady ? ensureTarget(sc) : E_FAIL;
    // 光标全程使用游戏自己的。窗口过程最后安装，失败时不发布输入或捕获能力。
    io.MouseDrawCursor = false;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
    if (SUCCEEDED(targetHr)) g_ov.origWndProc = input::install(g_ov.hwnd);
    if (!g_ov.origWndProc) {
        logf("OVERLAY 图形或输入初始化失败（RTV=0x%08lX），回滚后重试", (unsigned long)targetHr);
        releaseTarget();
        if (winReady) ImGui_ImplWin32_Shutdown();
        if (dxReady) ImGui_ImplDX11_Shutdown();
        ImGui::DestroyContext();
        g_ov.context->Release();
        g_ov.context = nullptr;
        g_ov.device->Release();
        g_ov.device = nullptr;
        g_ov.hwnd = nullptr;
        if (targetHr == DXGI_ERROR_DEVICE_REMOVED || targetHr == DXGI_ERROR_DEVICE_RESET)
            disableOverlay("初始化 RTV", targetHr);
        return;
    }
    g_ov.boundWinTid.store(winThread, std::memory_order_release);
    g_ov.boundHwnd.store(g_ov.hwnd, std::memory_order_release);
    logf("OVERLAY 输入已接管 hwnd=%p（原 WndProc=%p）", (void*)g_ov.hwnd, (void*)g_ov.origWndProc);
    g_ov.swapChain = sc;
    g_ov.boundSwapChain.store(sc, std::memory_order_release);
    runtime::setOverlayReady(true);
    logf("THREAD Present=%lu Update=%lu Window=%lu", GetCurrentThreadId(),
         static_cast<unsigned long>(runtime::mainThreadId()), winThread);
    toast::showFor(6000);  // 注入成功提示：6 秒

    logf("OVERLAY ready（%s 字体）· 窗口线程=%lu 当前线程=%lu", g_ov.cjk ? "中文" : "ASCII",
         (unsigned long)winThread, (unsigned long)GetCurrentThreadId());
#if GDIB_DEBUG_TRACE
    GDIB_PERF_MEM("overlay.initGraphics.done", perfMs(PerfClock::now() - started));
#endif
}

// ---------------------------------------------------------------- 每帧
static bool f8Pressed(bool& held, bool down, bool foreground) {
    const bool fire = foreground && down && !held;
    held = down;
    return fire;
}

static bool popupOpen() {
    return ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
}
static bool escapeHasOwner() {
    return popupOpen() || ImGui::GetIO().WantTextInput;
}

static void finishEscape(bool wasIme, bool escapeOwned, bool popupAfter) {
    if (!inputGate().consumeEscape()) return;
    if (wasIme) ime::reset(g_ov.hwnd);
    else if (!escapeOwned && !popupAfter) inputGate().requestClosePanel(ClosePanelReason::Escape);
}

static void renderOverlayDrawData(ImDrawData* data) {
    std::lock_guard<std::mutex> lk(g_ov.targetMu);
    if (g_ov.resizeInFlight > 0 || !g_ov.rtv || !g_ov.context) return;
    // 后端自行保存和恢复全部视口。外层只切换输出目标。
    constexpr UINT count = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
    ID3D11RenderTargetView* targets[count]{};
    ID3D11DepthStencilView* depth = nullptr;
    g_ov.context->OMGetRenderTargets(count, targets, &depth);
    g_ov.context->OMSetRenderTargets(1, &g_ov.rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(data);
    g_ov.context->OMSetRenderTargets(count, targets, depth);
    for (auto* target : targets) if (target) target->Release();
    if (depth) depth->Release();
}

static void drawFrame(IDXGISwapChain* sc) {
#if GDIB_DEBUG_TRACE
    const auto frameStarted = PerfClock::now();
#endif
    if (sc) {
        BOOL fs = FALSE;
        if (SUCCEEDED(sc->GetFullscreenState(&fs, nullptr)))
            g_ov.exclusiveFs.store(fs != FALSE, std::memory_order_release);
    }
    if (!runtime::overlayReady() || g_ov.disabled) return;
    const HRESULT targetHr = ensureTarget(sc);
    if (FAILED(targetHr)) {
        const HRESULT dr = g_ov.device->GetDeviceRemovedReason();
        if (FAILED(dr) || targetHr == DXGI_ERROR_DEVICE_REMOVED || targetHr == DXGI_ERROR_DEVICE_RESET)
            disableOverlay("后缓冲不可用", FAILED(dr) ? dr : targetHr);
        else
            suspendPanel("后缓冲不可用");  // 下一次 Present 即使缓冲身份相同也会重试
        return;
    }

    DXGI_SWAP_CHAIN_DESC bd = {};
    if (FAILED(sc->GetDesc(&bd)) || bd.OutputWindow != g_ov.hwnd ||
        !bd.BufferDesc.Width || !bd.BufferDesc.Height) {
        releaseTarget();
        suspendPanel("交换链窗口或尺寸无效");
        return;
    }
    // 后端的 NewFrame 会忽略着色器创建失败。在处理输入前确认资源，失败后下一帧重试。
    if (!g_ov.dxObjectsReady) {
        if (!ImGui_ImplDX11_CreateDeviceObjects()) {
            ImGui_ImplDX11_InvalidateDeviceObjects();
            releaseTarget();
            suspendPanel("绘制资源创建失败");
            return;
        }
        g_ov.dxObjectsReady = true;
    }

    // ---- 会话状态：可见性 / F8 / ESC 全部由 core/session 的纯函数决定
    {
        session::World w;
        w.playerAlive = runtime::worldAlive();
        w.stashOpen = runtime::stashOpen();
        w.refreshBusy = runtime::refreshBusy();

        // F8：只要进了世界且共享仓库没开即允许切换（缓存刷新不阻塞面板开关）
        bool toggle = false;
        {
            const bool down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
            if (f8Pressed(g_ov.f8Held, down, GetForegroundWindow() == g_ov.hwnd) && w.playerAlive) {
                if (w.stashOpen) {
                    logf("F8 被忽略：共享仓库打开中（面板保持关闭）");
                } else {
                    toggle = true;
                }
            }
        }
        // ESC / 关闭按钮：随时收起面板（游戏菜单不弹出）
        ClosePanelReason closeReason = ClosePanelReason::None;
        const bool close = inputGate().consumeClosePanel(&closeReason);

        const bool wasWanted = g_ov.sessionState.wanted;
        g_ov.sessionState = session::step(g_ov.sessionState, w, toggle, close);
        if (toggle) logf("F8 → 面板意图=%s", g_ov.sessionState.wanted ? "开" : "关");
        if (close && wasWanted) {
            if (closeReason == ClosePanelReason::Escape) logf("ESC → 收起面板");
            else logf("关闭按钮 → 收起面板");
        }

        const bool wasVisible = runtime::panelVisible();
        const bool nowVisible = g_ov.sessionState.visible;
        runtime::setPanelVisible(nowVisible);

        // 面板切换时清除上一轮残留的按键和输入法组合。
        if (wasVisible != nowVisible) {
            input::resetPanel(g_ov.hwnd, nowVisible ? "打开" : "收起");
            if (nowVisible) {
                toast::cancel();  // 仅在面板打开瞬间清掉已有悬浮提示，避免吞掉面板内随后触发的告警
            } else {
                onPanelHidden();
                GDIB_TRACE("RENDER", "panel hidden -> IME cleared");
            }
        }
    }

    const bool exclusiveFs = g_ov.exclusiveFs.load(std::memory_order_acquire);
    const bool visibleNow = runtime::panelVisible();
    ime::syncFullscreenSuppression(
        g_ov.hwnd,
        ime::shouldSuppressInExclusiveFullscreen(exclusiveFs, runtime::worldAlive(), visibleNow,
                                                 ime::exclusiveFsSuppressEnabled()));

#if GDIB_DEBUG_TRACE
    const auto iconT0 = PerfClock::now();
#endif
    if (runtime::storeInitialized() && g_ov.iconPump && SUCCEEDED(g_ov.device->GetDeviceRemovedReason())) {
        g_ov.iconPump(g_ov.device);
    }
#if GDIB_DEBUG_TRACE
    const double iconMs = perfMs(PerfClock::now() - iconT0);
#endif

    // 指针是否在面板上（含弹窗/下拉框）→ 决定是否屏蔽游戏鼠标
    if (g_ov.hwnd && visibleNow) {
        POINT pt = {};
        if (GetCursorPos(&pt)) {
            ScreenToClient(g_ov.hwnd, &pt);
            const ImGuiIO& prevIo = ImGui::GetIO();
            const bool want = pointInPanel(pt.x, pt.y) || prevIo.WantCaptureMouse || popupOpen();
            if (want != runtime::panelBlockMouse()) {
                runtime::setPanelBlockMouse(want);
                GDIB_TRACE("RENDER", "pointer %s panel -> game mouse %s", want ? "in" : "left",
                           want ? "blocked" : "restored");
            }
        }
    } else {
        runtime::setPanelBlockMouse(false);
        runtime::setPanelBlockKeyboard(false);
    }


    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();

    ImGui::GetIO().DisplaySize = ImVec2((float)bd.BufferDesc.Width, (float)bd.BufferDesc.Height);

    // NewFrame 内的键盘导航就可能关闭弹窗，必须提前记录本次 Esc 的接收者。
    const bool escapeOwned = escapeHasOwner();
    ImGui::NewFrame();
    if (g_ov.frame == 0) {
        const ImFontAtlas* atlas = ImGui::GetIO().Fonts;
        logf("FRAME 首帧已渲染（exclusive=%d 字体图集=%dx%d）", exclusiveFs ? 1 : 0,
             atlas ? atlas->TexWidth : 0, atlas ? atlas->TexHeight : 0);
    }
#if GDIB_DEBUG_TRACE
    const auto panelT0 = PerfClock::now();
#endif
    if (visibleNow) {
        const bool wasIme = ime::active() || inputGate().imeComposing();
        if (g_ov.panelHost) drawPanel(*g_ov.panelHost);
        const bool hadPopupAfter = popupOpen();
        finishEscape(wasIme, escapeOwned, hadPopupAfter);
        // 键盘与弹窗鼠标拦截与主面板矩形解耦：输入框/弹窗/下拉框活跃期间按键与弹窗点击均不穿透给游戏
        const ImGuiIO& io = ImGui::GetIO();
        runtime::setPanelBlockKeyboard(io.WantCaptureKeyboard || io.WantTextInput || wasIme || hadPopupAfter);
        if (io.WantCaptureMouse || hadPopupAfter) runtime::setPanelBlockMouse(true);
    } else {
        (void)inputGate().consumeEscape();
        runtime::setPanelBlockKeyboard(false);
        toast::drawIfDue(exclusiveFs ? 1L : 0L);
    }
    ImGui::Render();
#if GDIB_DEBUG_TRACE
    const double panelMs = perfMs(PerfClock::now() - panelT0);
    const auto gpuT0 = PerfClock::now();
#endif
    renderOverlayDrawData(ImGui::GetDrawData());
#if GDIB_DEBUG_TRACE
    const double gpuMs = perfMs(PerfClock::now() - gpuT0);
#endif

    const HRESULT dr = g_ov.device->GetDeviceRemovedReason();
    if (dr != S_OK) {
        disableOverlay("Present 绘制后设备丢失", dr);
        return;
    }
    ++g_ov.frame;
    const uint64_t nowMs = GetTickCount64();
    g_ov.watchdog.onValidMainThreadPresent(nowMs);
#if GDIB_DEBUG_TRACE
    const double totalMs = perfMs(PerfClock::now() - frameStarted);
    auto& rp = g_ov.renderPerf;
    ++rp.frames;
    if (visibleNow) ++rp.visibleFrames;
    rp.sumMs += totalMs;
    if (totalMs > rp.maxMs) rp.maxMs = totalMs;
    if (iconMs > rp.maxIconMs) rp.maxIconMs = iconMs;
    if (panelMs > rp.maxPanelMs) rp.maxPanelMs = panelMs;
    if (gpuMs > rp.maxGpuMs) rp.maxGpuMs = gpuMs;
    if (totalMs >= 4.0) ++rp.slow4;
    if (totalMs >= 16.0) ++rp.slow16;

    if (totalMs >= 4.0 && (nowMs - rp.lastSpikeLogMs) >= 500) {
        rp.lastSpikeLogMs = nowMs;
        GDIB_DBG_LOG("RENDER 慢帧 frame=%u total=%.3fms (icon=%.2f panel=%.2f gpu=%.2f) visible=%d res=%ux%u fs=%d",
                     g_ov.frame, totalMs, iconMs, panelMs, gpuMs, visibleNow ? 1 : 0,
                     bd.BufferDesc.Width, bd.BufferDesc.Height, exclusiveFs ? 1 : 0);
    }
    if (g_ov.frame <= 3 || g_ov.frame == 60 || g_ov.frame == 300) {
        char extra[96] = {};
        snprintf(extra, sizeof(extra), "frame=%u storeInit=%d",
                 g_ov.frame, runtime::storeInitialized() ? 1 : 0);
        GDIB_PERF_MEM("overlay.drawFrame", totalMs, extra);
    }
    if (g_ov.frame % 600 == 0) {
        const double avgMs = rp.frames ? (rp.sumMs / rp.frames) : 0.0;
        ProcessMemSample mem{};
        const bool hasMem = sampleProcessMemory(mem);
        GDIB_DBG_LOG("RENDER 汇总 frame=%u visFrames=%u avg=%.3fms max=%.3fms (icon=%.2f panel=%.2f gpu=%.2f) slow4=%u slow16=%u resize=%u fail=%u stalled=%d capReady=%d mem=%.1f/%.1fMiB",
                     g_ov.frame, rp.visibleFrames, avgMs, rp.maxMs, rp.maxIconMs, rp.maxPanelMs, rp.maxGpuMs,
                     rp.slow4, rp.slow16, rp.resizes, rp.presentFails, g_ov.watchdog.isStalled() ? 1 : 0,
                     runtime::captureReady() ? 1 : 0,
                     hasMem ? mem.privateMiB : -1.0, hasMem ? mem.workingSetMiB : -1.0);
        rp.reset();
    }
#endif
}

// ---------------------------------------------------------------- 钩子

static void beforePresent(IDXGISwapChain* sc, bool& isBoundOut, bool& isBoundOffThreadOut) {
    isBoundOut = false;
    isBoundOffThreadOut = false;
    if (runtime::mainThreadId() != GetCurrentThreadId()) {
        // 已绑定主交换链被外部渲染层/帧生成切到非主线程调用：零延迟记为失联，由输入钩子与游戏主线程静默释放拦截
        if (sc && sc == g_ov.boundSwapChain.load(std::memory_order_acquire)) {
            g_ov.watchdog.onBoundSwapChainOffThread();
            isBoundOffThreadOut = true;
        }
        return;
    }
    if (consumePendingDeviceLossOnMainThread()) return;
    if (!g_ov.disabled && !runtime::overlayReady() && GetTickCount64() >= g_ov.nextInitTry) initGraphics(sc);
    if (runtime::overlayReady() && sc && sc != g_ov.swapChain) {
        // 交换链整体替换时仅接受同一游戏窗口、同一设备的有效新链。
        DXGI_SWAP_CHAIN_DESC desc = {};
        if (SUCCEEDED(sc->GetDesc(&desc)) && desc.OutputWindow == g_ov.hwnd &&
            desc.BufferDesc.Width >= 64 && desc.BufferDesc.Height >= 64) {
            ID3D11Device* device = nullptr;
            if (SUCCEEDED(sc->GetDevice(IID_ID3D11Device, (void**)&device)) && device) {
                const bool sameDevice = device == g_ov.device;
                device->Release();
                if (!sameDevice) {
                    // 同一窗口也可能有其他设备的辅助链，只有原设备确实丢失才永久停用。
                    const HRESULT reason = g_ov.device->GetDeviceRemovedReason();
                    if (FAILED(reason)) disableOverlay("原设备已丢失", reason);
                    return;
                }
                releaseTarget();
                g_ov.swapChain = sc;
                g_ov.boundSwapChain.store(sc, std::memory_order_release);
            }
        }
    }
    isBoundOut = (sc != nullptr && sc == g_ov.swapChain);
    if (isBoundOut && runtime::overlayReady() && !g_ov.disabled) drawFrame(sc);
}

static void afterPresent(bool isBound, HRESULT hr, const char* what) {
    if (!isBound) return;
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
#if GDIB_DEBUG_TRACE
        ++g_ov.renderPerf.presentFails;
#endif
        disableOverlay(what, hr);
    } else if (hr != S_OK) {
#if GDIB_DEBUG_TRACE
        ++g_ov.renderPerf.presentFails;
        GDIB_DBG_LOG("RENDER afterPresent 非S_OK hr=0x%08lX what=%s", static_cast<unsigned long>(hr), what);
#endif
        suspendPanel("呈现未成功");
    } else {
        g_ov.watchdog.onValidMainThreadPresent(GetTickCount64());
    }
}

struct PresentCallState {
    int depth = 0;                   // 当前线程 Present/Present1 嵌套深度
    bool boundHandled = false;       // 本次调用栈内已绑定主链是否已完成绘制
    HRESULT boundDeviceLoss = S_OK;  // 主链内层若返回设备丢失/重置，记下供最外层停用
    const char* boundLossWhat = nullptr;
};

static thread_local PresentCallState t_presentState;

struct PresentDepthGuard {
    PresentDepthGuard() { ++t_presentState.depth; }
    ~PresentDepthGuard() {
        if (--t_presentState.depth <= 0) {
            t_presentState.depth = 0;
            t_presentState.boundHandled = false;
            t_presentState.boundDeviceLoss = S_OK;
            t_presentState.boundLossWhat = nullptr;
        }
    }
};

static void recordInnerBoundDeviceLoss(IDXGISwapChain* sc, HRESULT hr, const char* what) {
    if (sc != nullptr && sc == g_ov.swapChain && isDeviceLossHr(hr) && t_presentState.boundDeviceLoss == S_OK) {
        t_presentState.boundDeviceLoss = hr;
        t_presentState.boundLossWhat = what;
    }
}

static void finishPresentCall(bool isBound, HRESULT hr, const char* what) {
    if (!isBound) return;
    if (t_presentState.boundDeviceLoss != S_OK) {
        afterPresent(true, t_presentState.boundDeviceLoss,
                     t_presentState.boundLossWhat ? t_presentState.boundLossWhat : what);
        return;
    }
    afterPresent(true, hr, what);
}

static HRESULT WINAPI hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (flags & DXGI_PRESENT_TEST) return g_ov.o_present(sc, sync, flags);
    PresentDepthGuard guard;
    if (t_presentState.boundHandled) {
        const HRESULT hr = g_ov.o_present(sc, sync, flags);
        recordInnerBoundDeviceLoss(sc, hr, "Present 返回设备丢失");
        return hr;
    }
    bool isBound = false;
    bool isBoundOffThread = false;
    beforePresent(sc, isBound, isBoundOffThread);
    if (isBound) t_presentState.boundHandled = true;
    const HRESULT hr = g_ov.o_present(sc, sync, flags);
    if (isBoundOffThread) latchOffThreadDeviceLoss(hr, "异线程 Present 返回设备丢失");
    finishPresentCall(isBound, hr, "Present 返回设备丢失");
    return hr;
}

static HRESULT WINAPI hkPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                 const DXGI_PRESENT_PARAMETERS* params) {
    if (flags & DXGI_PRESENT_TEST) return g_ov.o_present1(sc, sync, flags, params);
    PresentDepthGuard guard;
    if (t_presentState.boundHandled) {
        const HRESULT hr = g_ov.o_present1(sc, sync, flags, params);
        recordInnerBoundDeviceLoss(sc, hr, "Present1 返回设备丢失");
        return hr;
    }
    bool isBound = false;
    bool isBoundOffThread = false;
    beforePresent(sc, isBound, isBoundOffThread);
    if (isBound) t_presentState.boundHandled = true;
    const HRESULT hr = g_ov.o_present1(sc, sync, flags, params);
    if (isBoundOffThread) latchOffThreadDeviceLoss(hr, "异线程 Present1 返回设备丢失");
    finishPresentCall(isBound, hr, "Present1 返回设备丢失");
    return hr;
}

static HRESULT WINAPI hkResize(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                               UINT flags) {
    const bool onMainThread = (runtime::mainThreadId() == GetCurrentThreadId());
    const IDXGISwapChain* bound = g_ov.boundSwapChain.load(std::memory_order_acquire);
    const bool isBound = (sc != nullptr && (onMainThread ? (sc == g_ov.swapChain) : (sc == bound)));
    if (!isBound) return g_ov.o_resize(sc, count, w, h, fmt, flags);

    // 无论主线程还是异线程，转发绑定主链的 ResizeBuffers 前都必须先释放 bb/rtv，
    // 并在缩放期间阻断主线程重取旧后缓冲（绝不在持锁时调 DXGI，也不在异线程触碰 ImGui）。
    {
        std::lock_guard<std::mutex> lk(g_ov.targetMu);
        ++g_ov.resizeInFlight;
        releaseTargetLocked();
    }
    struct ResizeInFlightGuard {
        ~ResizeInFlightGuard() {
            std::lock_guard<std::mutex> lk(g_ov.targetMu);
            if (g_ov.resizeInFlight > 0) --g_ov.resizeInFlight;
        }
    } resizeGuard;

    if (!onMainThread) {
        g_ov.watchdog.onBoundSwapChainOffThread();
        const HRESULT hr = g_ov.o_resize(sc, count, w, h, fmt, flags);
        latchOffThreadDeviceLoss(hr, "异线程 ResizeBuffers 返回设备丢失");
        return hr;
    }
    if (runtime::overlayReady()) ImGui_ImplDX11_InvalidateDeviceObjects();
    g_ov.dxObjectsReady = false;
#if GDIB_DEBUG_TRACE
    ++g_ov.renderPerf.resizes;
    const auto resizeT0 = PerfClock::now();
#endif
    const HRESULT hr = g_ov.o_resize(sc, count, w, h, fmt, flags);
#if GDIB_DEBUG_TRACE
    GDIB_DBG_LOG("RENDER hkResize %ux%u count=%u fmt=%u flags=0x%X hr=0x%08lX 用时=%.3fms",
                 w, h, count, static_cast<unsigned>(fmt), flags, static_cast<unsigned long>(hr),
                 perfMs(PerfClock::now() - resizeT0));
#endif
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        disableOverlay("ResizeBuffers", hr);
    else if (FAILED(hr))
        suspendPanel("调整缓冲尺寸失败");
    // 下一次取得有效后缓冲后再重建设备资源。
    return hr;
}

// 编译期直接把生产 detour / 原函数指针绑定到 SDK COM 成员签名，防止参数个数或类型漂移
template <typename MemberFn>
struct ComFreeFn;
template <typename Cls, typename Ret, typename... Args>
struct ComFreeFn<Ret (STDMETHODCALLTYPE Cls::*)(Args...)> {
    using Type = Ret(WINAPI*)(Cls*, Args...);
};
static_assert(std::is_same<PresentFn, ComFreeFn<decltype(&IDXGISwapChain::Present)>::Type>::value &&
                  std::is_same<decltype(&hkPresent), PresentFn>::value,
              "PresentFn / hkPresent 必须与 IDXGISwapChain::Present 签名完全一致");
static_assert(std::is_same<Present1Fn, ComFreeFn<decltype(&IDXGISwapChain1::Present1)>::Type>::value &&
                  std::is_same<decltype(&hkPresent1), Present1Fn>::value,
              "Present1Fn / hkPresent1 必须与 IDXGISwapChain1::Present1 签名完全一致");
static_assert(std::is_same<ResizeFn, ComFreeFn<decltype(&IDXGISwapChain::ResizeBuffers)>::Type>::value &&
                  std::is_same<decltype(&hkResize), ResizeFn>::value,
              "ResizeFn / hkResize 必须与 IDXGISwapChain::ResizeBuffers 签名完全一致");

// 槽位可挂钩：目标在已加载非自身模块的 MEM_IMAGE 可执行页里即可。
// 第三方覆盖层（ReShade / DXVK / Special K / Steam 叠加层等）抢先改写槽位时，
// patchSlot 经原子 CAS 把原槽位保存成跳板、我们的钩子排在前面，链式调用底层仍是 dxgi.dll。
static bool slotInLinkableModule(void** vtbl, UINT index, SlotOwner& owner) {
    return vtbl != nullptr && slotOwner(vtbl[index], owner);
}

// 改 vtable 槽位：每轮重新校验槽位归属后，先发布跳板再经 CAS 原子发布钩子。
// 既保证游戏线程在钩子生效瞬间一定能读到有效跳板，也避免并发改写导致的静默覆盖或跳板错配。
static bool patchSlot(void** vtbl, UINT index, void* hook, const char* name, void** outOriginal) {
    if (!vtbl || !hook || !outOriginal) return false;
    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtbl[index], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        logf("OVERLAY WARN VirtualProtect(%s) 失败 err=%lu", name, GetLastError());
        return false;
    }

    void* const savedOriginal = InterlockedCompareExchangePointer(outOriginal, nullptr, nullptr);
    bool wroteOriginal = false;
    bool patched = false;
    bool exhausted = false;
    void* original = nullptr;
    SlotOwner owner;
    constexpr int kMaxRetries = 8;
    for (int attempt = 0; attempt < kMaxRetries; ++attempt) {
        void* expected = InterlockedCompareExchangePointer(&vtbl[index], nullptr, nullptr);
        if (expected == hook) break;  // 已经挂过，保留现有跳板
        if (!slotOwner(expected, owner)) {
            logf("OVERLAY WARN vtable[%u] %s 目标 %p 不在可挂钩模块可执行页，放弃修改",
                 index, name, expected);
            break;
        }
        InterlockedExchangePointer(outOriginal, expected);  // 带内存屏障先发布跳板
        wroteOriginal = true;
        void* prev = InterlockedCompareExchangePointer(&vtbl[index], hook, expected);
        if (prev == expected) {
            original = expected;
            patched = true;
            break;
        }
        if (attempt + 1 == kMaxRetries) exhausted = true;
    }

    if (!patched && wroteOriginal) {
        InterlockedExchangePointer(outOriginal, savedOriginal);
    }
    DWORD ignored = 0;
    VirtualProtect(&vtbl[index], sizeof(void*), oldProtect, &ignored);
    if (!patched) {
        if (exhausted) {
            logf("OVERLAY WARN vtable[%u] %s 并发竞争超过重试上限，放弃修改", index, name);
        }
        return false;
    }
    logf("OVERLAY 已挂钩 vtable[%u] %s（原 %p %s）", index, name, original,
         owner.name[0] ? owner.name : "?");
    return true;
}

bool install(const char** failCodeOut, const char** failReasonOut) {
    if (failCodeOut) *failCodeOut = nullptr;
    if (failReasonOut) *failReasonOut = nullptr;
    auto failInstall = [&](const char* code, const char* reason) {
        if (failCodeOut) *failCodeOut = code;
        if (failReasonOut) *failReasonOut = reason;
        return false;
    };
    // 早期注入（Steam 启动时由 d3dcompiler_43 代理带入）时游戏的 d3d11.dll 还没加载：
    // 等它出现再取 vtable，免得在进程初始化阶段就初始化显卡驱动。
    // 手动注入（游戏已在跑）时这里几乎立即返回。
    const ULONGLONG waitStart = GetTickCount64();
    while (!GetModuleHandleA("d3d11.dll") && GetTickCount64() - waitStart < 15000) Sleep(10);
    const ULONGLONG waited = GetTickCount64() - waitStart;
    if (waited >= 50) logf("OVERLAY 等待 d3d11.dll %lu ms", (unsigned long)waited);

    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "GDIB_Dummy";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(0, "GDIB_Dummy", "", WS_POPUP, 0, 0, 2, 2, nullptr, nullptr, wc.hInstance,
                                nullptr);
    if (!hwnd) {
        logf("OVERLAY 假窗口创建失败 [E111]");
        return failInstall("E111", "无法初始化画面辅助窗口，盒子界面暂不可用（不影响正常游戏）。");
    }

    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 2;
    sd.BufferDesc.Height = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* sc = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                               D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
    if (FAILED(hr) || !sc) {
        logf("OVERLAY 假 swapchain 创建失败 hr=0x%08lX [E112]", (unsigned long)hr);
        DestroyWindow(hwnd);
        return failInstall("E112", "未能检测到 DirectX 11 渲染环境（如使用 DX9 启动请切回默认 64 位 DX11），盒子界面已安全停用。");
    }

    void** vtbl = *(void***)sc;
    SlotOwner presentOwner, resizeOwner;
    if (!slotInLinkableModule(vtbl, kIdxPresent, presentOwner) ||
        !slotInLinkableModule(vtbl, kIdxResize, resizeOwner)) {
        logf("OVERLAY 预检失败：swapchain vtable 槽位不在可挂钩模块可执行页（Present=%p ResizeBuffers=%p），放弃挂载 [E113]",
             vtbl ? vtbl[kIdxPresent] : nullptr, vtbl ? vtbl[kIdxResize] : nullptr);
        sc->Release();
        ctx->Release();
        dev->Release();
        DestroyWindow(hwnd);
        return failInstall("E113", "检测到异常画面渲染层冲突，盒子界面已安全停用（不影响正常游戏）。");
    }
    const HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (presentOwner.module != dxgi || resizeOwner.module != dxgi) {
        // 第三方覆盖层已改写槽位（ReShade / DXVK / Steam 叠加层等）：链式挂钩，排在它前面。
        logf("OVERLAY 检测到第三方交换链钩子 Present=%s ResizeBuffers=%s → 链式挂钩",
             presentOwner.name, resizeOwner.name);
    }
    // 必须先能在 ResizeBuffers 前清理资源，再开放任一种 Present。
    // 若第二步失败，未绑定任何交换链的 Resize 钩子只透传原调用。
    const bool installed =
        patchSlot(vtbl, kIdxResize, (void*)hkResize, "ResizeBuffers", (void**)&g_ov.o_resize) &&
        patchSlot(vtbl, kIdxPresent, (void*)hkPresent, "Present", (void**)&g_ov.o_present);
    IDXGISwapChain1* sc1 = nullptr;
    if (installed && SUCCEEDED(sc->QueryInterface(IID_IDXGISwapChain1, (void**)&sc1)) && sc1) {
        void** vtbl1 = *(void***)sc1;
        SlotOwner present1Owner;
        if (vtbl1 != vtbl) {
            logf("OVERLAY 跳过 Present1：IDXGISwapChain1 虚表(%p) 与主虚表(%p) 不一致",
                 (void*)vtbl1, (void*)vtbl);
        } else if (!slotInLinkableModule(vtbl, kIdxPresent1, present1Owner)) {
            logf("OVERLAY 跳过 Present1：vtable[%u] 目标 %p 不在可挂钩模块可执行页",
                 kIdxPresent1, vtbl[kIdxPresent1]);
        } else {
            if (present1Owner.module != dxgi) {
                logf("OVERLAY 检测到第三方 Present1 钩子（%s）→ 链式挂钩", present1Owner.name);
            }
            patchSlot(vtbl, kIdxPresent1, (void*)hkPresent1, "Present1", (void**)&g_ov.o_present1);
        }
        sc1->Release();
    }

    sc->Release();
    ctx->Release();
    dev->Release();
    DestroyWindow(hwnd);
    if (installed) {
        input::installMessageHook();
        input::installDirectInputHooks();
        logf("OVERLAY 钩子就绪");
        return true;
    }
    logf("OVERLAY 必需钩子安装失败，关闭绘制与新捕获 [E114]");
    return failInstall("E114", "画面挂载受阻（可能与其他画面插件冲突），盒子界面已安全停用（不影响正常游戏）。");
}

}  // namespace overlay
}  // namespace gdia
