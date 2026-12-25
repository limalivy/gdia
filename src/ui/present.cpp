// dxgi Present 钩子 + ImGui 面板（渲染线程）。复用 overlay/ 里已验证过的做法。
#include "gdia.h"
#include <imm.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "platform/arc.h"
#include "platform/arz.h"
#include "core/panel_model.h"
#include "core/session.h"
#include "core/query.h"
#include "core/text.h"
#include "platform/icons.h"
#include "platform/paths.h"
#include "platform/win_utf8.h"
#include "ui/ime.h"
#include "ui/input.h"
#include "ui/input_gate.h"
#include "ui/internal.h"
#include "ui/panel.h"
#include "ui/panel_style.h"
#include "ui/toast.h"

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

// imgui 的头文件里刻意把这条声明放进了 #if 0（避免拖入 <windows.h>），
// 官方注释要求使用方自己复制一份声明：
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam,
                                                             LPARAM lParam);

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

// 诊断：Present/drawFrame 是否还活着，以及最后一次走到哪里。只在 Present/Update 线程读写。
static std::atomic<ULONGLONG> g_diagLastPresentMs{0};
static std::atomic<ULONGLONG> g_diagLastDrawMs{0};
static std::atomic<unsigned long long> g_diagPresentCalls{0};
static std::atomic<unsigned long long> g_diagDrawCalls{0};

static bool diagThrottled(ULONGLONG& lastMs, ULONGLONG intervalMs) {
    const ULONGLONG now = GetTickCount64();
    if (lastMs != 0 && now - lastMs < intervalMs) return false;
    lastMs = now;
    return true;
}

static void releaseTarget() {
    g_captureReady.store(false, std::memory_order_release);
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
    if (g_bb) { g_bb->Release(); g_bb = nullptr; }
}

static void suspendPanel(const char* reason) {
    g_captureReady.store(false, std::memory_order_release);
    if (g_visible || g_panelVisible || g_panelBlockInput || g_panelBlockKeyboard) {
        logf("FOCUS 暂停绘制并重置输入 原因=%s", reason);
        input::resetPanel(g_hwnd, reason);
    }
    g_visible = false;
    inputGate().resetAll();
}

bool isGameMessageContext(HWND msgHwnd) {
    const HWND hw = g_boundHwnd.load(std::memory_order_acquire);
    const DWORD tid = g_boundWinTid.load(std::memory_order_acquire);
    if (!hw || !tid || !msgHwnd) return false;
    if (GetCurrentThreadId() != tid || tid != static_cast<DWORD>(g_updateTid)) return false;
    return msgHwnd == hw || IsChild(hw, msgHwnd) != FALSE;
}

// 设备丢失后永久停手，但必须把面板留下的状态清干净：否则游戏会停在暂停态，
// 输入还被 hkGetAsyncKeyState / hkPeekMessageA 继续吞掉，玩家只能杀进程。
static void disableOverlay(const char* why, HRESULT hr) {
    if (g_disabled) return;
    logf("OVERLAY 设备丢失 0x%08lX → 永久停手（%s）", (unsigned long)hr, why);
    g_disabled = true;
    g_ready = false;
    suspendPanel(why);
    releaseTarget();
    g_boundHwnd.store(nullptr, std::memory_order_release);
    g_boundWinTid.store(0, std::memory_order_release);
}



// 只在面板可见且 ImGui 想要输入时吞消息，其余全部原样转发给游戏
// 判断某个点是否在面板矩形内（矩形是客户区坐标）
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
    gdia::icons::prepare(g_device, g_context);
    logPerfMem("overlay.iconsPrepare", perfMs(PerfClock::now() - tPrepare));
    logPerfMem("overlay.loadIconsOnce.done", perfMs(PerfClock::now() - totalStarted));

#ifdef GDIB_ENABLE_TEST_FLAGS
    // hidden.txt：面板启动即隐藏，供自动化测试"点穿"到游戏 UI（仅测试构建生效）
    if (gdia::platform::win_utf8::fileExistsUtf8(storeDir() + "\\hidden.txt")) {
        g_visible = false;
        logf("OVERLAY 检测到 hidden.txt，面板启动即隐藏（F8 可唤醒）");
    }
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
    const ULONGLONG diagNow = GetTickCount64();
    g_diagLastDrawMs.store(diagNow, std::memory_order_relaxed);
    g_diagDrawCalls.fetch_add(1, std::memory_order_relaxed);
    const auto frameStarted = PerfClock::now();
    if (sc) {
        BOOL fs = FALSE;
        if (SUCCEEDED(sc->GetFullscreenState(&fs, nullptr))) g_exclusiveFs = fs ? 1 : 0;
    }
    if (!g_ready || g_disabled) {
        static ULONGLONG lastSkip = 0;
        if (diagThrottled(lastSkip, 5000))
            logf("DIAG drawFrame 早退 阶段=ready disabled=%d ready=%d sc=%p frame=%u",
                 g_disabled ? 1 : 0, g_ready ? 1 : 0, (void*)sc, g_frame);
        return;
    }
    const HRESULT targetHr = ensureTarget(sc);
    if (FAILED(targetHr)) {
        const HRESULT dr = g_device->GetDeviceRemovedReason();
        if (FAILED(dr) || targetHr == DXGI_ERROR_DEVICE_REMOVED || targetHr == DXGI_ERROR_DEVICE_RESET)
            disableOverlay("后缓冲不可用", FAILED(dr) ? dr : targetHr);
        else
            suspendPanel("后缓冲不可用");  // 下一次 Present 即使缓冲身份相同也会重试
        static ULONGLONG lastTargetFail = 0;
        if (diagThrottled(lastTargetFail, 2000))
            logf("DIAG drawFrame 早退 阶段=后缓冲 hr=0x%08lX device_reason=0x%08lX sc=%p frame=%u visible=%d",
                 (unsigned long)targetHr, (unsigned long)dr, (void*)sc, g_frame, g_visible ? 1 : 0);
        return;
    }

    DXGI_SWAP_CHAIN_DESC bd = {};
    const HRESULT descHr = sc->GetDesc(&bd);
    if (FAILED(descHr) || bd.OutputWindow != g_hwnd ||
        !bd.BufferDesc.Width || !bd.BufferDesc.Height) {
        releaseTarget();
        suspendPanel("交换链窗口或尺寸无效");
        static ULONGLONG lastDescFail = 0;
        if (diagThrottled(lastDescFail, 2000))
            logf("DIAG drawFrame 早退 阶段=交换链描述 desc_hr=0x%08lX window=%p game_hwnd=%p size=%ux%u sc=%p frame=%u visible=%d",
                 (unsigned long)descHr, (void*)bd.OutputWindow, (void*)g_hwnd,
                 (unsigned)bd.BufferDesc.Width, (unsigned)bd.BufferDesc.Height,
                 (void*)sc, g_frame, g_visible ? 1 : 0);
        return;
    }
    // 后端的 NewFrame 会忽略着色器创建失败。在处理输入前确认资源，失败后下一帧重试。
    if (!g_dxObjectsReady) {
        if (!ImGui_ImplDX11_CreateDeviceObjects()) {
            ImGui_ImplDX11_InvalidateDeviceObjects();
            releaseTarget();
            suspendPanel("绘制资源创建失败");
            static ULONGLONG lastObjectFail = 0;
            if (diagThrottled(lastObjectFail, 2000))
                logf("DIAG drawFrame 早退 阶段=绘制资源重建 sc=%p frame=%u visible=%d device_reason=0x%08lX",
                     (void*)sc, g_frame, g_visible ? 1 : 0,
                     (unsigned long)g_device->GetDeviceRemovedReason());
            return;
        }
        g_dxObjectsReady = true;
    }

    // ---- 会话状态：可见性 / 暂停 / F8 / ESC 全部由 core/session 的纯函数决定
    {
        static session::State s;
        session::World w;
        w.engineReady = true;
        w.playerAlive = g_worldAlive != 0;
        w.stashOpen = g_stashOpen != 0;
        w.refreshBusy = refreshBusy();

        // F8：只有进了世界、且共享仓库没打开才允许切换
        bool toggle = false;
        {
            static bool f8Held = false;
            const bool down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
            const bool foreground = GetForegroundWindow() == g_hwnd;
            const bool wasHeld = f8Held;
            const bool edge = f8Pressed(f8Held, down, foreground);
            if (!wasHeld && down) {
                if (!foreground) {
                    logf("DIAG F8 被忽略 原因=不在前台 foreground=%p game_hwnd=%p",
                         (void*)GetForegroundWindow(), (void*)g_hwnd);
                } else if (!w.playerAlive) {
                    logf("DIAG F8 被忽略 原因=世界未就绪 frame=%u", g_frame);
                } else if (w.refreshBusy) {
                    logf("DIAG F8 被忽略 原因=刷新缓存进行中 frame=%u", g_frame);
                }
            }
            if (edge && w.playerAlive && !w.refreshBusy) {
                if (w.stashOpen) {
                    logf("F8 被忽略：共享仓库打开中（面板保持关闭）");
                } else {
                    toggle = true;
                }
            }
        }
        // ESC：收起面板（游戏菜单不弹出）。重建期间不收，进度要一直看得见
        const bool close = inputGate().consumeClosePanel();

        const bool wasWanted = s.wanted;
        s = session::step(s, w, toggle, close);
        if (toggle) logf("F8 → 面板意图=%s", s.wanted ? "开" : "关");
        if (close && !w.refreshBusy && wasWanted) logf("ESC → 收起面板（游戏菜单不弹出）");

        const bool wasVisible = g_visible;
        g_visible = s.visible;
        g_panelVisible = g_visible ? 1 : 0;
        g_wantPause = s.paused ? 1 : 0;

        // 面板切换时清除上一轮残留的按键和输入法组合。
        if (wasVisible != g_visible) {
            logf("DIAG 面板可见性切换 %d→%d wanted=%d world=%d stash=%d refresh=%d foreground=%d frame=%u",
                 wasVisible ? 1 : 0, g_visible ? 1 : 0, s.wanted ? 1 : 0,
                 w.playerAlive ? 1 : 0, w.stashOpen ? 1 : 0, w.refreshBusy ? 1 : 0,
                 GetForegroundWindow() == g_hwnd ? 1 : 0, g_frame);
            input::resetPanel(g_hwnd, g_visible ? "打开" : "收起");
            if (!g_visible) {
                onPanelHidden();
                logf("面板收起 → 已清理输入法状态");
            }
        }
    }

    if (storeInitialized()) {
        loadIconsOnce();
        if (SUCCEEDED(g_device->GetDeviceRemovedReason())) icons::pump(g_device, g_context);
    }

    // 指针是否在面板上 → 决定是否屏蔽游戏鼠标
    if (g_hwnd && g_visible) {
        POINT pt = {};
        if (GetCursorPos(&pt)) {
            ScreenToClient(g_hwnd, &pt);
            const long want = pointInPanel(pt.x, pt.y) ? 1 : 0;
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
        toast::cancel();  // 面板打开过就不再提示
        const bool wasIme = ime::active() || imeComposing();
        drawPanel(&g_visible);
        const bool hadPopupAfter = popupOpen();
        finishEscape(wasIme, escapeOwned, hadPopupAfter);
        // 键盘拦截与鼠标位置解耦：输入框/弹窗/IME 活跃期间即使鼠标移出面板，按键仍不穿透给游戏
        const ImGuiIO& io = ImGui::GetIO();
        g_panelBlockKeyboard = (io.WantCaptureKeyboard || io.WantTextInput || ime::active() || hadPopupAfter) ? 1 : 0;
    } else {
        (void)inputGate().consumeEscape();
        g_panelBlockKeyboard = 0;
        toast::drawIfDue((long)g_exclusiveFs);
    }
    ImGui::Render();

    renderOverlayDrawData(ImGui::GetDrawData());
    {
        static bool lastDrawnVisible = false;
        if (lastDrawnVisible != g_visible) {
            const ImDrawData* dd = ImGui::GetDrawData();
            logf("DIAG 绘制帧 visible=%d vtx=%d idx=%d cmd_lists=%d panel=(%ld,%ld)-(%ld,%ld) frame=%u",
                 g_visible ? 1 : 0, dd ? dd->TotalVtxCount : 0, dd ? dd->TotalIdxCount : 0,
                 dd ? dd->CmdListsCount : 0, (long)g_panelRect.left, (long)g_panelRect.top,
                 (long)g_panelRect.right, (long)g_panelRect.bottom, g_frame);
            lastDrawnVisible = g_visible;
        }
    }

    const HRESULT dr = g_device->GetDeviceRemovedReason();
    if (dr != S_OK) {
        disableOverlay("Present 绘制后设备丢失", dr);
        return;
    }
    ++g_frame;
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
    const ULONGLONG diagNow = GetTickCount64();
    g_diagLastPresentMs.store(diagNow, std::memory_order_relaxed);
    g_diagPresentCalls.fetch_add(1, std::memory_order_relaxed);
    const DWORD presentTid = GetCurrentThreadId();
    if (static_cast<DWORD>(g_updateTid) != presentTid) {
        static ULONGLONG lastTidFail = 0;
        if (diagThrottled(lastTidFail, 5000))
            logf("DIAG Present 早退 阶段=线程不匹配 present_tid=%lu update_tid=%lu sc=%p",
                 (unsigned long)presentTid, (unsigned long)g_updateTid, (void*)sc);
        return;
    }
    if (!g_disabled && !g_ready && GetTickCount64() >= g_nextInitTry) initGraphics(sc);
    if (g_ready && sc && sc != g_swapChain) {
        // 交换链整体替换时仅接受同一游戏窗口、同一设备的有效新链。
        DXGI_SWAP_CHAIN_DESC desc = {};
        const HRESULT descHr = sc->GetDesc(&desc);
        IDXGISwapChain* oldSc = g_swapChain;
        bool accepted = false;
        bool sameDevice = false;
        HRESULT getDeviceHr = E_FAIL;
        HRESULT oldDeviceReason = S_OK;
        if (SUCCEEDED(descHr) && desc.OutputWindow == g_hwnd &&
            desc.BufferDesc.Width >= 64 && desc.BufferDesc.Height >= 64) {
            ID3D11Device* device = nullptr;
            getDeviceHr = sc->GetDevice(IID_ID3D11Device, (void**)&device);
            if (SUCCEEDED(getDeviceHr) && device) {
                sameDevice = device == g_device;
                device->Release();
                if (!sameDevice) {
                    // 同一窗口也可能有其他设备的辅助链，只有原设备确实丢失才永久停用。
                    oldDeviceReason = g_device->GetDeviceRemovedReason();
                    if (FAILED(oldDeviceReason)) disableOverlay("原设备已丢失", oldDeviceReason);
                } else {
                    releaseTarget();
                    g_swapChain = sc;
                    accepted = true;
                }
            }
        }
        if (accepted) {
            logf("DIAG 已重绑交换链 sc=%p old_sc=%p window=%p size=%ux%u device=%p frame=%u",
                 (void*)sc, (void*)oldSc, (void*)desc.OutputWindow,
                 (unsigned)desc.BufferDesc.Width, (unsigned)desc.BufferDesc.Height,
                 (void*)g_device, g_frame);
        } else {
            static ULONGLONG lastUnboundLog = 0;
            if (diagThrottled(lastUnboundLog, 5000))
                logf("DIAG Present 未绑定 sc=%p bound_sc=%p desc_hr=0x%08lX window=%p game_hwnd=%p size=%ux%u get_device_hr=0x%08lX same_device=%d old_device_reason=0x%08lX",
                     (void*)sc, (void*)g_swapChain, (unsigned long)descHr,
                     (void*)desc.OutputWindow, (void*)g_hwnd, (unsigned)desc.BufferDesc.Width,
                     (unsigned)desc.BufferDesc.Height, (unsigned long)getDeviceHr,
                     sameDevice ? 1 : 0, (unsigned long)oldDeviceReason);
        }
    }
    isBoundOut = (sc != nullptr && sc == g_swapChain);
    if (isBoundOut && g_ready && !g_disabled) drawFrame(sc);
}

void logDiagnosticsHeartbeat() {
    if (!g_ready || g_disabled) return;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG lastPresent = g_diagLastPresentMs.load(std::memory_order_relaxed);
    const ULONGLONG lastDraw = g_diagLastDrawMs.load(std::memory_order_relaxed);
    const ULONGLONG silentPresent = lastPresent == 0 ? now : now - lastPresent;
    const ULONGLONG silentDraw = lastDraw == 0 ? now : now - lastDraw;
    if (silentPresent < 3000 && silentDraw < 3000) return;
    static ULONGLONG lastHeartbeat = 0;
    if (lastHeartbeat != 0 && now - lastHeartbeat < 10000) return;
    lastHeartbeat = now;
    logf("DIAG 心跳 停滞=%d ready=%d disabled=%d visible=%d 距Present=%llums 距drawFrame=%llums Present次数=%llu drawFrame次数=%llu frame=%u window=%p",
         (silentPresent >= 3000 || silentDraw >= 3000) ? 1 : 0, g_ready ? 1 : 0,
         g_disabled ? 1 : 0, g_visible ? 1 : 0, (unsigned long long)silentPresent,
         (unsigned long long)silentDraw,
         (unsigned long long)g_diagPresentCalls.load(std::memory_order_relaxed),
         (unsigned long long)g_diagDrawCalls.load(std::memory_order_relaxed),
         g_frame, (void*)g_hwnd);
}

static void afterPresent(bool isBound, HRESULT hr, const char* what) {
    if (!isBound) return;
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        disableOverlay(what, hr);
    } else if (hr != S_OK) {
        static ULONGLONG lastPresentFail = 0;
        if (diagThrottled(lastPresentFail, 5000))
            logf("DIAG Present 返回非 S_OK hr=0x%08lX 路径=%s visible=%d frame=%u",
                 (unsigned long)hr, what, g_visible ? 1 : 0, g_frame);
        suspendPanel("呈现未成功");
    } else {
        g_captureReady.store(g_ready && g_origWndProc && g_dxObjectsReady && g_bb && g_rtv,
                             std::memory_order_release);
    }
}

static HRESULT WINAPI hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (flags & DXGI_PRESENT_TEST) return o_present(sc, sync, flags);
    bool isBound = false;
    beforePresent(sc, isBound);
    const HRESULT hr = o_present(sc, sync, flags);
    afterPresent(isBound, hr, "Present 返回设备丢失");
    return hr;
}

static HRESULT WINAPI hkPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                 const DXGI_PRESENT_PARAMETERS* params) {
    if (flags & DXGI_PRESENT_TEST) return o_present1(sc, sync, flags, params);
    bool isBound = false;
    beforePresent(sc, isBound);
    const HRESULT hr = o_present1(sc, sync, flags, params);
    afterPresent(isBound, hr, "Present1 返回设备丢失");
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

// 槽位必须指向 dxgi.dll（IDXGISwapChain 的实现）才动它
static bool slotInDxgi(void** vtbl, UINT index) {
    void* p = vtbl[index];
    HMODULE dxgi = GetModuleHandleA("dxgi.dll");
    if (!p || !dxgi) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    return mbi.AllocationBase == (void*)dxgi;
}

// 改 vtable 槽位：先把跳板回填给调用方，再把钩子发布到 vtable。
// 顺序不能反——游戏线程可能在我们改完 vtable、还没给 o_present 赋值时调用 Present，
// 那一下就会跳到空指针（补丁在 worker 线程执行，Present 在游戏线程）。
static bool patchSlot(void** vtbl, UINT index, void* hook, const char* name, void** outOriginal) {
    void* original = vtbl[index];
    if (original == hook) return false;   // 已经挂过，保留现有跳板
    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtbl[index], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        logf("OVERLAY WARN VirtualProtect(%s) 失败 err=%lu", name, GetLastError());
        return false;
    }
    InterlockedExchangePointer(outOriginal, original);   // 带内存屏障先发布跳板
    InterlockedExchangePointer(&vtbl[index], hook);      // 带内存屏障再发布钩子
    DWORD ignored = 0;
    VirtualProtect(&vtbl[index], sizeof(void*), oldProtect, &ignored);
    logf("OVERLAY 已挂钩 vtable[%u] %s（原 %p）", index, name, original);
    return true;
}

void install() {
    // 早期注入（Steam 启动时由 winmm 代理带入）时游戏的 d3d11.dll 还没加载：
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
        logf("OVERLAY 假窗口创建失败");
        return;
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
        logf("OVERLAY 假 swapchain 创建失败 hr=0x%08lX", (unsigned long)hr);
        DestroyWindow(hwnd);
        return;
    }

    void** vtbl = *(void***)sc;
    if (!slotInDxgi(vtbl, kIdxPresent) || !slotInDxgi(vtbl, kIdxResize)) {
        logf("OVERLAY 预检失败：swapchain vtable 槽位不在 dxgi.dll，放弃挂载");
        sc->Release();
        ctx->Release();
        dev->Release();
        DestroyWindow(hwnd);
        return;
    }
    // 必须先能在 ResizeBuffers 前清理资源，再开放任一种 Present。
    // 若第二步失败，未绑定任何交换链的 Resize 钩子只透传原调用。
    const bool installed =
        patchSlot(vtbl, kIdxResize, (void*)hkResize, "ResizeBuffers", (void**)&o_resize) &&
        patchSlot(vtbl, kIdxPresent, (void*)hkPresent, "Present", (void**)&o_present);
    IDXGISwapChain1* sc1 = nullptr;
    if (installed && SUCCEEDED(sc->QueryInterface(IID_IDXGISwapChain1, (void**)&sc1)) && sc1) {
        if (*(void***)sc1 == vtbl && slotInDxgi(vtbl, kIdxPresent1))
            patchSlot(vtbl, kIdxPresent1, (void*)hkPresent1, "Present1", (void**)&o_present1);
        sc1->Release();
    }

    sc->Release();
    ctx->Release();
    dev->Release();
    DestroyWindow(hwnd);
    logf(installed ? "OVERLAY 钩子就绪" : "OVERLAY 必需钩子安装失败，关闭绘制与新捕获");
}

}  // namespace overlay
}  // namespace gdia
