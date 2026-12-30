// dxgi Present 钩子 + ImGui 面板（渲染线程）。复用 overlay/ 里已验证过的做法。
#include "gdia.h"

#include <d3d11.h>
#include <dxgi1_2.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <type_traits>

#include "core/session.h"
#include "platform/arc.h"
#include "platform/arz.h"
#include "platform/icons.h"
#include "platform/paths.h"
#include "platform/win_utf8.h"
#include "ui/ime.h"
#include "ui/input.h"
#include "ui/input_gate.h"
#include "ui/internal.h"
#include "ui/panel.h"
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

static PresentFn o_present = nullptr;
static Present1Fn o_present1 = nullptr;
static ResizeFn o_resize = nullptr;

static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static IDXGISwapChain* g_swapChain = nullptr;  // 已绑定的主交换链身份（避免污染辅助/第三方交换链）
static std::atomic<IDXGISwapChain*> g_boundSwapChain{nullptr};
static PresentWatchdog g_presentWatchdog;
static session::State g_sessionState;
static ULONGLONG g_nextInitTry = 0;
static std::atomic<bool> g_captureReady{false};
static bool g_dxObjectsReady = false;

bool captureReady() { return g_captureReady.load(std::memory_order_acquire); }
bool g_ready = false;
static bool g_disabled = false;          // 设备丢失后永久停手，绝不再碰 D3D
static ID3D11Texture2D* g_bb = nullptr;  // 当前 RTV 对应的后缓冲，用于识别交换链重建
bool g_visible = false;      // 实际是否绘制（默认静默）
static bool g_cjk = false;
static volatile long g_exclusiveFs = 0;   // 交换链是否独占全屏（仅用于日志）

static unsigned g_frame = 0;
HWND g_hwnd = nullptr;
WNDPROC g_origWndProc = nullptr;
static std::atomic<HWND> g_boundHwnd{nullptr};
static std::atomic<DWORD> g_boundWinTid{0};

static void releaseTarget() {
    g_captureReady.store(false, std::memory_order_release);
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
    if (g_bb) { g_bb->Release(); g_bb = nullptr; }
}

static void suspendPanel(const char* reason) {
    const bool wasVisible = g_visible;
    g_captureReady.store(false, std::memory_order_release);
    // I03：非永久渲染失败或呈现停摆暂停绘制时同步解除独占全屏 IME 暂挂，恢复正常帧后再按当前状态重新决策
    ime::syncFullscreenSuppression(g_hwnd, false);
    if (g_visible || g_panelVisible || g_panelBlockInput || g_panelBlockKeyboard) {
        logf("FOCUS 暂停绘制并重置输入 原因=%s", reason);
        input::resetPanel(g_hwnd, reason);
    }
    g_visible = false;
    g_sessionState = {};
    if (wasVisible) onPanelHidden();
    input::resetDirectInputFilter();
    inputGate().resetAll();
}

bool isPresentStalled() {
    return g_presentWatchdog.isStalled();
}

bool isPresentAliveForInput() {
    const HWND hw = g_boundHwnd.load(std::memory_order_acquire);
    const bool fgActive = (hw != nullptr) && (GetForegroundWindow() == hw) && !IsIconic(hw);
    return g_presentWatchdog.allowInputBlocking(GetTickCount64(), fgActive);
}

void tickPresentWatchdog() {
    if (!g_ready || g_disabled) return;
    const HWND hw = g_boundHwnd.load(std::memory_order_acquire);
    const bool fgActive = (hw != nullptr) && (GetForegroundWindow() == hw) && !IsIconic(hw);
    const bool hasActiveGuard = g_visible || g_panelVisible || g_panelBlockInput || g_panelBlockKeyboard ||
                                ime::isFullscreenSuppressed() || captureReady();
    const auto action = g_presentWatchdog.onGameUpdate(GetTickCount64(), true, fgActive, hasActiveGuard);
    if (action == PresentWatchdog::Action::ReleaseOffThread) {
        logf("OVERLAY 主交换链 Present 已切换至非主线程，静默释放输入拦截");
        suspendPanel("Present 切换至非主线程");
    } else if (action == PresentWatchdog::Action::ReleaseStalled) {
        logf("OVERLAY 前台持续无 Present 回调，静默释放输入拦截");
        suspendPanel("前台持续无 Present 回调");
    }
}

bool isGameMessageContext(HWND msgHwnd) {
    const HWND hw = g_boundHwnd.load(std::memory_order_acquire);
    const DWORD tid = g_boundWinTid.load(std::memory_order_acquire);
    if (!hw || !tid || !msgHwnd) return false;
    if (GetCurrentThreadId() != tid || tid != static_cast<DWORD>(g_updateTid)) return false;
    return msgHwnd == hw || IsChild(hw, msgHwnd) != FALSE;
}

// 设备丢失后永久停手，但必须把面板留下的输入门控清干净：否则输入会被
// hkPeekMessageA / DirectInput 钩子继续吞掉，玩家无法正常操作游戏。
static void disableOverlay(const char* why, HRESULT hr) {
    if (g_disabled) return;
    logf("OVERLAY 设备丢失 0x%08lX → 永久停手（%s）", (unsigned long)hr, why);
    g_disabled = true;
    g_ready = false;
    g_boundSwapChain.store(nullptr, std::memory_order_release);
    g_presentWatchdog.reset();
    ime::syncFullscreenSuppression(g_hwnd, false);
    suspendPanel(why);
    releaseTarget();
    g_boundHwnd.store(nullptr, std::memory_order_release);
    g_boundWinTid.store(0, std::memory_order_release);
}



static void loadFont(ImGuiIO& io) {
    constexpr float kFontScale = 1.5f;
    constexpr float kFontSize = 20.0f * kFontScale;
    const char* msyh = "C:\\Windows\\Fonts\\msyh.ttc";
    const char* symbols = "C:\\Windows\\Fonts\\seguisym.ttf";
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
    if (GetFileAttributesA(msyh) != INVALID_FILE_ATTRIBUTES) {
        g_cjk = io.Fonts->AddFontFromFileTTF(msyh, kFontSize, &fontCfg, glyphRanges.Data) != nullptr;
    }
    if (!g_cjk) {
        ImFontConfig defaultCfg;
        defaultCfg.SizePixels = 13.0f * kFontScale;
        io.Fonts->AddFontDefault(&defaultCfg);
    }
    if (GetFileAttributesA(symbols) != INVALID_FILE_ATTRIBUTES) {
        ImFontConfig config = fontCfg;
        config.MergeMode = true;
        io.Fonts->AddFontFromFileTTF(symbols, g_cjk ? kFontSize : 13.0f * kFontScale, &config, symbolRanges);
    }
}

// 首帧和切屏共用。只发布成对的缓冲与视图，失败时不占用 ResizeBuffers 所需的引用。
static HRESULT ensureTarget(IDXGISwapChain* sc) {
    ID3D11Texture2D* bb = nullptr;
    HRESULT hr = sc->GetBuffer(0, IID_ID3D11Texture2D, (void**)&bb);
    if (FAILED(hr) || !bb) {
        if (bb) bb->Release();
        releaseTarget();
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (bb == g_bb && g_rtv) {
        bb->Release();
        return S_OK;
    }
    releaseTarget();
    ID3D11RenderTargetView* view = nullptr;
    hr = g_device->CreateRenderTargetView(bb, nullptr, &view);
    if (FAILED(hr) || !view) {
        if (view) view->Release();
        bb->Release();
        return FAILED(hr) ? hr : E_FAIL;
    }
    g_bb = bb;
    g_rtv = view;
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
    if (pid != GetCurrentProcessId() || !sameUiThread(winThread, GetCurrentThreadId(), g_updateTid)) {
        static bool warned = false;
        if (g_updateTid && !warned) {
            warned = true;
            logf("THREAD 窗口、呈现、更新线程不一致，跳过覆盖层初始化");
        }
        return;
    }
    const auto started = PerfClock::now();
    logPerfMem("overlay.initGraphics.begin", 0.0);
    g_nextInitTry = GetTickCount64() + 1000;
    if (FAILED(sc->GetDevice(IID_ID3D11Device, (void**)&g_device)) || !g_device) {
        logf("OVERLAY GetDevice 失败");
        return;
    }
    g_device->GetImmediateContext(&g_context);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    loadFont(io);
    panelStyle::apply();
    g_hwnd = desc.OutputWindow;
    const bool dxReady = ImGui_ImplDX11_Init(g_device, g_context);
    const bool winReady = dxReady && winThread && pid == GetCurrentProcessId() && ImGui_ImplWin32_Init(g_hwnd);
    const HRESULT targetHr = winReady ? ensureTarget(sc) : E_FAIL;
    // 光标全程使用游戏自己的。窗口过程最后安装，失败时不发布输入或捕获能力。
    io.MouseDrawCursor = false;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
    if (SUCCEEDED(targetHr)) g_origWndProc = input::install(g_hwnd);
    if (!g_origWndProc) {
        logf("OVERLAY 图形或输入初始化失败（RTV=0x%08lX），回滚后重试", (unsigned long)targetHr);
        releaseTarget();
        if (winReady) ImGui_ImplWin32_Shutdown();
        if (dxReady) ImGui_ImplDX11_Shutdown();
        ImGui::DestroyContext();
        g_context->Release();
        g_context = nullptr;
        g_device->Release();
        g_device = nullptr;
        g_hwnd = nullptr;
        if (targetHr == DXGI_ERROR_DEVICE_REMOVED || targetHr == DXGI_ERROR_DEVICE_RESET)
            disableOverlay("初始化 RTV", targetHr);
        return;
    }
    g_boundWinTid.store(winThread, std::memory_order_release);
    g_boundHwnd.store(g_hwnd, std::memory_order_release);
    logf("OVERLAY 输入已接管 hwnd=%p（原 WndProc=%p）", (void*)g_hwnd, (void*)g_origWndProc);
    g_swapChain = sc;
    g_boundSwapChain.store(sc, std::memory_order_release);
    g_ready = true;
    logf("THREAD Present=%lu Update=%lu Window=%lu", GetCurrentThreadId(),
         static_cast<DWORD>(g_updateTid), winThread);
    toast::showFor(6000);  // 注入成功提示：6 秒

    logf("OVERLAY ready（%s 字体）· 窗口线程=%lu 当前线程=%lu", g_cjk ? "中文" : "ASCII",
         (unsigned long)winThread, (unsigned long)GetCurrentThreadId());
    logPerfMem("overlay.initGraphics.done", perfMs(PerfClock::now() - started));
}

// ---------------------------------------------------------------- 图标
// 抓取/复制/落盘/释放全部收在 icons.cpp（单一 owner），这里只负责启动时打开资源包、
// 调一次 loadAll，以及每帧调 pump。
static bool g_iconsLoaded = false;

static void loadIconsOnce() {
    if (g_iconsLoaded || !g_device) return;
    g_iconsLoaded = true;
    const auto totalStarted = PerfClock::now();
    logPerfMem("overlay.loadIconsOnce.begin", 0.0);
    const std::string& gameDir = gdia::platform::gameRoot();

    const auto tArc = PerfClock::now();
    if (gdia::arc::openAll(gameDir, gdia::arz::activeMod()))
        logf("ARC 已打开（%zu 个条目，含资料片包）", gdia::arc::entryCount());
    else
        logf("ARC 打开失败: %s", gameDir.c_str());
    {
        char extra[96] = {};
        snprintf(extra, sizeof(extra), "entries=%zu", gdia::arc::entryCount());
        logPerfMem("overlay.arcOpenAll", perfMs(PerfClock::now() - tArc), extra);
    }

    const auto tArz = PerfClock::now();
    if (!gdia::arz::isOpen()) {
        if (gdia::arz::openAll(gameDir))
            logf("ARZ 已打开（%zu 条记录，含资料片库）", gdia::arz::recordCount());
        else
            logf("ARZ 打开失败: %s", gameDir.c_str());
    }
    {
        char extra[96] = {};
        snprintf(extra, sizeof(extra), "records=%zu", gdia::arz::recordCount());
        logPerfMem("overlay.arzOpenAll", perfMs(PerfClock::now() - tArz), extra);
    }

    // 图标改为按贴图路径去重 + 详情页按需懒加载 + LRU 缓存，启动阶段零全库拷贝、零纹理预加载。
    const auto tPrepare = PerfClock::now();
    gdia::icons::prepare(g_device);
    logPerfMem("overlay.iconsPrepare", perfMs(PerfClock::now() - tPrepare));
    logPerfMem("overlay.loadIconsOnce.done", perfMs(PerfClock::now() - totalStarted));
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
    if (wasIme) ime::reset(g_hwnd);
    else if (!escapeOwned && !popupAfter) inputGate().requestClosePanel();
}

static void renderOverlayDrawData(ImDrawData* data) {
    // 后端自行保存和恢复全部视口。外层只切换输出目标。
    constexpr UINT count = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
    ID3D11RenderTargetView* targets[count]{};
    ID3D11DepthStencilView* depth = nullptr;
    g_context->OMGetRenderTargets(count, targets, &depth);
    g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(data);
    g_context->OMSetRenderTargets(count, targets, depth);
    for (auto* target : targets) if (target) target->Release();
    if (depth) depth->Release();
}

static void drawFrame(IDXGISwapChain* sc) {
    const auto frameStarted = PerfClock::now();
    if (sc) {
        BOOL fs = FALSE;
        if (SUCCEEDED(sc->GetFullscreenState(&fs, nullptr))) g_exclusiveFs = fs ? 1 : 0;
    }
    if (!g_ready || g_disabled) return;
    const HRESULT targetHr = ensureTarget(sc);
    if (FAILED(targetHr)) {
        const HRESULT dr = g_device->GetDeviceRemovedReason();
        if (FAILED(dr) || targetHr == DXGI_ERROR_DEVICE_REMOVED || targetHr == DXGI_ERROR_DEVICE_RESET)
            disableOverlay("后缓冲不可用", FAILED(dr) ? dr : targetHr);
        else
            suspendPanel("后缓冲不可用");  // 下一次 Present 即使缓冲身份相同也会重试
        return;
    }

    DXGI_SWAP_CHAIN_DESC bd = {};
    if (FAILED(sc->GetDesc(&bd)) || bd.OutputWindow != g_hwnd ||
        !bd.BufferDesc.Width || !bd.BufferDesc.Height) {
        releaseTarget();
        suspendPanel("交换链窗口或尺寸无效");
        return;
    }
    // 后端的 NewFrame 会忽略着色器创建失败。在处理输入前确认资源，失败后下一帧重试。
    if (!g_dxObjectsReady) {
        if (!ImGui_ImplDX11_CreateDeviceObjects()) {
            ImGui_ImplDX11_InvalidateDeviceObjects();
            releaseTarget();
            suspendPanel("绘制资源创建失败");
            return;
        }
        g_dxObjectsReady = true;
    }

    // ---- 会话状态：可见性 / F8 / ESC 全部由 core/session 的纯函数决定
    {
        session::World w;
        w.playerAlive = g_worldAlive != 0;
        w.stashOpen = g_stashOpen != 0;
        w.refreshBusy = refreshBusy();

        // F8：只有进了世界、且共享仓库没打开才允许切换
        bool toggle = false;
        {
            static bool f8Held = false;
            const bool down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
            if (f8Pressed(f8Held, down, GetForegroundWindow() == g_hwnd) && w.playerAlive && !w.refreshBusy) {
                if (w.stashOpen) {
                    logf("F8 被忽略：共享仓库打开中（面板保持关闭）");
                } else {
                    toggle = true;
                }
            }
        }
        // ESC：收起面板（游戏菜单不弹出）。重建期间不收，进度要一直看得见
        const bool close = inputGate().consumeClosePanel();

        const bool wasWanted = g_sessionState.wanted;
        g_sessionState = session::step(g_sessionState, w, toggle, close);
        if (toggle) logf("F8 → 面板意图=%s", g_sessionState.wanted ? "开" : "关");
        if (close && !w.refreshBusy && wasWanted) logf("收起面板（ESC / 关闭按钮）");

        const bool wasVisible = g_visible;
        g_visible = g_sessionState.visible;
        g_panelVisible = g_visible ? 1 : 0;

        // 面板切换时清除上一轮残留的按键和输入法组合。
        if (wasVisible != g_visible) {
            input::resetPanel(g_hwnd, g_visible ? "打开" : "收起");
            if (g_visible) {
                toast::cancel();  // 仅在面板打开瞬间清掉已有悬浮提示，避免吞掉面板内随后触发的告警
            } else {
                onPanelHidden();
                logf("面板收起 → 已清理输入法状态");
            }
        }
    }

    if (!storeDir().empty()) ime::initExclusiveFsSuppressPref(storeDir());
    ime::syncFullscreenSuppression(
        g_hwnd,
        ime::shouldSuppressInExclusiveFullscreen(g_exclusiveFs != 0, g_worldAlive != 0, g_visible,
                                                 ime::exclusiveFsSuppressEnabled()));

    if (storeInitialized()) {
        loadIconsOnce();
        if (SUCCEEDED(g_device->GetDeviceRemovedReason())) icons::pump(g_device);
    }

    // 指针是否在面板上（含弹窗/下拉框）→ 决定是否屏蔽游戏鼠标
    if (g_hwnd && g_visible) {
        POINT pt = {};
        if (GetCursorPos(&pt)) {
            ScreenToClient(g_hwnd, &pt);
            const ImGuiIO& prevIo = ImGui::GetIO();
            const long want = (pointInPanel(pt.x, pt.y) || prevIo.WantCaptureMouse || popupOpen()) ? 1 : 0;
            if (want != g_panelBlockInput) {
                g_panelBlockInput = want;
                logf("指针%s面板 → 游戏鼠标%s", want ? "在" : "离开", want ? "屏蔽" : "恢复");
            }
        }
    } else {
        g_panelBlockInput = 0;
        g_panelBlockKeyboard = 0;
    }


    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();

    ImGui::GetIO().DisplaySize = ImVec2((float)bd.BufferDesc.Width, (float)bd.BufferDesc.Height);

    // NewFrame 内的键盘导航就可能关闭弹窗，必须提前记录本次 Esc 的接收者。
    const bool escapeOwned = escapeHasOwner();
    ImGui::NewFrame();
    if (g_frame == 0) {
        const ImFontAtlas* atlas = ImGui::GetIO().Fonts;
        logf("FRAME 首帧已渲染（exclusive=%ld 字体图集=%dx%d）", (long)g_exclusiveFs,
             atlas ? atlas->TexWidth : 0, atlas ? atlas->TexHeight : 0);
    }
    if (g_visible) {
        const bool wasIme = ime::active() || imeComposing();
        drawPanel(&g_visible);
        const bool hadPopupAfter = popupOpen();
        finishEscape(wasIme, escapeOwned, hadPopupAfter);
        // 键盘与弹窗鼠标拦截与主面板矩形解耦：输入框/弹窗/下拉框活跃期间按键与弹窗点击均不穿透给游戏
        const ImGuiIO& io = ImGui::GetIO();
        g_panelBlockKeyboard = (io.WantCaptureKeyboard || io.WantTextInput || ime::active() || hadPopupAfter) ? 1 : 0;
        if (io.WantCaptureMouse || hadPopupAfter) g_panelBlockInput = 1;
    } else {
        (void)inputGate().consumeEscape();
        g_panelBlockKeyboard = 0;
        toast::drawIfDue((long)g_exclusiveFs);
    }
    ImGui::Render();

    renderOverlayDrawData(ImGui::GetDrawData());

    const HRESULT dr = g_device->GetDeviceRemovedReason();
    if (dr != S_OK) {
        disableOverlay("Present 绘制后设备丢失", dr);
        return;
    }
    ++g_frame;
    g_presentWatchdog.onValidMainThreadPresent(GetTickCount64());
    if (g_frame <= 3 || g_frame == 60 || g_frame == 300) {
        char extra[96] = {};
        snprintf(extra, sizeof(extra), "frame=%u storeInit=%d iconsLoaded=%d",
                 g_frame, storeInitialized() ? 1 : 0, g_iconsLoaded ? 1 : 0);
        logPerfMem("overlay.drawFrame", perfMs(PerfClock::now() - frameStarted), extra);
    }
    if (g_frame % 600 == 0) {
        ProcessMemSample mem{};
        if (sampleProcessMemory(mem)) {
            logf("OVERLAY 已绘制 %u 帧（私有=%.1fMiB 工作集=%.1fMiB 峰值=%.1fMiB）",
                 g_frame, mem.privateMiB, mem.workingSetMiB, mem.peakWorkingSetMiB);
        } else {
            logf("OVERLAY 已绘制 %u 帧", g_frame);
        }
    }
}

// ---------------------------------------------------------------- 钩子

static void beforePresent(IDXGISwapChain* sc, bool& isBoundOut) {
    if (static_cast<DWORD>(g_updateTid) != GetCurrentThreadId()) {
        // 已绑定主交换链被外部渲染层/帧生成切到非主线程调用：零延迟记为失联，由输入钩子与游戏主线程静默释放拦截
        if (sc && sc == g_boundSwapChain.load(std::memory_order_acquire)) {
            g_presentWatchdog.onBoundSwapChainOffThread();
        }
        return;
    }
    if (!g_disabled && !g_ready && GetTickCount64() >= g_nextInitTry) initGraphics(sc);
    if (g_ready && sc && sc != g_swapChain) {
        // 交换链整体替换时仅接受同一游戏窗口、同一设备的有效新链。
        DXGI_SWAP_CHAIN_DESC desc = {};
        if (SUCCEEDED(sc->GetDesc(&desc)) && desc.OutputWindow == g_hwnd &&
            desc.BufferDesc.Width >= 64 && desc.BufferDesc.Height >= 64) {
            ID3D11Device* device = nullptr;
            if (SUCCEEDED(sc->GetDevice(IID_ID3D11Device, (void**)&device)) && device) {
                const bool sameDevice = device == g_device;
                device->Release();
                if (!sameDevice) {
                    // 同一窗口也可能有其他设备的辅助链，只有原设备确实丢失才永久停用。
                    const HRESULT reason = g_device->GetDeviceRemovedReason();
                    if (FAILED(reason)) disableOverlay("原设备已丢失", reason);
                    return;
                }
                releaseTarget();
                g_swapChain = sc;
                g_boundSwapChain.store(sc, std::memory_order_release);
            }
        }
    }
    isBoundOut = (sc != nullptr && sc == g_swapChain);
    if (isBoundOut && g_ready && !g_disabled) drawFrame(sc);
}

static void afterPresent(bool isBound, HRESULT hr, const char* what) {
    if (!isBound) return;
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        disableOverlay(what, hr);
    } else if (hr != S_OK) {
        suspendPanel("呈现未成功");
    } else {
        g_presentWatchdog.onValidMainThreadPresent(GetTickCount64());
        g_captureReady.store(g_ready && g_origWndProc && g_dxObjectsReady && g_bb && g_rtv,
                             std::memory_order_release);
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

static bool isDeviceLossHr(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET;
}

static void recordInnerBoundDeviceLoss(IDXGISwapChain* sc, HRESULT hr, const char* what) {
    if (sc != nullptr && sc == g_swapChain && isDeviceLossHr(hr) && t_presentState.boundDeviceLoss == S_OK) {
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
    if (flags & DXGI_PRESENT_TEST) return o_present(sc, sync, flags);
    PresentDepthGuard guard;
    if (t_presentState.boundHandled) {
        const HRESULT hr = o_present(sc, sync, flags);
        recordInnerBoundDeviceLoss(sc, hr, "Present 返回设备丢失");
        return hr;
    }
    bool isBound = false;
    beforePresent(sc, isBound);
    if (isBound) t_presentState.boundHandled = true;
    const HRESULT hr = o_present(sc, sync, flags);
    finishPresentCall(isBound, hr, "Present 返回设备丢失");
    return hr;
}

static HRESULT WINAPI hkPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                 const DXGI_PRESENT_PARAMETERS* params) {
    if (flags & DXGI_PRESENT_TEST) return o_present1(sc, sync, flags, params);
    PresentDepthGuard guard;
    if (t_presentState.boundHandled) {
        const HRESULT hr = o_present1(sc, sync, flags, params);
        recordInnerBoundDeviceLoss(sc, hr, "Present1 返回设备丢失");
        return hr;
    }
    bool isBound = false;
    beforePresent(sc, isBound);
    if (isBound) t_presentState.boundHandled = true;
    const HRESULT hr = o_present1(sc, sync, flags, params);
    finishPresentCall(isBound, hr, "Present1 返回设备丢失");
    return hr;
}

static HRESULT WINAPI hkResize(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                               UINT flags) {
    const bool isBound = (sc != nullptr && sc == g_swapChain);
    if (!isBound) return o_resize(sc, count, w, h, fmt, flags);
    releaseTarget();
    if (g_ready) ImGui_ImplDX11_InvalidateDeviceObjects();
    g_dxObjectsReady = false;
    const HRESULT hr = o_resize(sc, count, w, h, fmt, flags);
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

// 槽位目标所在模块（仅用于诊断日志）。正常情况下是 dxgi.dll 自己的 Present/ResizeBuffers；
// ReShade、DXVK、Special K 或 Steam 叠加层等第三方覆盖层可能将槽位指向其自身模块函数。
struct SlotOwner {
    HMODULE module = nullptr;
    char name[64] = {};
};

static HMODULE currentModule() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&currentModule), &self);
    return self;
}

// 目标必须位于已加载非自身模块的 MEM_IMAGE 可读可执行页里，且首字节非 0xCC/0x00，才允许挂钩。
// 注：使用 UNCHANGED_REFCOUNT 假定第三方覆盖层模块在交换链生命周期内保持驻留。
static bool slotOwner(void* target, SlotOwner& owner) {
    owner = SlotOwner{};
    if (!target) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(target, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        mbi.Type != MEM_IMAGE) {
        return false;
    }
    const DWORD prot = mbi.Protect & 0xFF;
    if ((mbi.Protect & PAGE_GUARD) != 0 ||
        (prot != PAGE_EXECUTE_READ && prot != PAGE_EXECUTE_READWRITE &&
         prot != PAGE_EXECUTE_WRITECOPY)) {
        return false;
    }
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(target), &mod) ||
        !mod || mbi.AllocationBase != static_cast<void*>(mod)) {
        return false;
    }
    if (mod == currentModule()) return false;
    const unsigned char first = *reinterpret_cast<const unsigned char*>(target);
    if (first == 0xCC || first == 0x00) return false;
    owner.module = mod;
    wchar_t path[MAX_PATH * 2] = {};
    const DWORD len = GetModuleFileNameW(mod, path, MAX_PATH * 2);
    if (len > 0 && len < MAX_PATH * 2) {
        const wchar_t* base = path;
        for (const wchar_t* p = path; *p; ++p) {
            if (*p == L'\\' || *p == L'/') base = p + 1;
        }
        const std::string utf8 = gdia::platform::win_utf8::toUtf8(base);
        snprintf(owner.name, sizeof(owner.name), "%s", utf8.empty() ? "?" : utf8.c_str());
    } else {
        snprintf(owner.name, sizeof(owner.name), "?");
    }
    return true;
}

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
        patchSlot(vtbl, kIdxResize, (void*)hkResize, "ResizeBuffers", (void**)&o_resize) &&
        patchSlot(vtbl, kIdxPresent, (void*)hkPresent, "Present", (void**)&o_present);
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
            patchSlot(vtbl, kIdxPresent1, (void*)hkPresent1, "Present1", (void**)&o_present1);
        }
        sc1->Release();
    }

    sc->Release();
    ctx->Release();
    dev->Release();
    DestroyWindow(hwnd);
    if (installed) {
        input::installDirectInputHooks();
        logf("OVERLAY 钩子就绪");
        return true;
    }
    logf("OVERLAY 必需钩子安装失败，关闭绘制与新捕获 [E114]");
    return failInstall("E114", "画面挂载受阻（可能与其他画面插件冲突），盒子界面已安全停用（不影响正常游戏）。");
}

}  // namespace overlay
}  // namespace gdia
