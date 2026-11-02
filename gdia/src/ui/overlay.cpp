// dxgi Present 钩子 + ImGui 面板（渲染线程）。复用 overlay/ 里已验证过的做法。
#include "gdia.h"
#include <imm.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "platform/arc.h"
#include "platform/arz.h"
#include "core/panel_model.h"
#include "core/session.h"
#include "core/query.h"
#include "core/text.h"
#include "platform/icons.h"
#include "ui/panel.h"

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
typedef HRESULT(WINAPI* Present1Fn)(IDXGISwapChain1*, UINT, const DXGI_PRESENT_PARAMETERS*);
typedef HRESULT(WINAPI* ResizeFn)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

static PresentFn o_present = nullptr;
static Present1Fn o_present1 = nullptr;
static ResizeFn o_resize = nullptr;

static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static bool g_initTried = false;
static bool g_ready = false;
static bool g_disabled = false;          // 设备丢失后永久停手，绝不再碰 D3D
static ID3D11Texture2D* g_bb = nullptr;  // 当前 RTV 对应的后缓冲，用于识别交换链重建
static bool g_visible = false;      // 实际是否绘制（默认静默）
static bool g_cjk = false;

static unsigned g_frame = 0;
static ULONGLONG g_toastUntil = 0;  // 注入成功提示的结束时刻（0 = 不显示）
static bool g_toastLogged = false;
static HWND g_hwnd = nullptr;
static WNDPROC g_origWndProc = nullptr;



// 只在面板可见且 ImGui 想要输入时吞消息，其余全部原样转发给游戏
// 判断某个点是否在面板矩形内（矩形是客户区坐标）
static bool pointInPanel(int x, int y) {
    return x >= g_panelRect.left && x < g_panelRect.right && y >= g_panelRect.top &&
           y < g_panelRect.bottom;
}

// ---------------------------------------------------------------- IMM32 自绘输入法 UI
// 照 SDL3 的成熟做法（src/video/windows/SDL_windowskeyboard.c）：
//   * WM_IME_SETCONTEXT 里清掉 ISC_SHOWUI* 标志 → 系统不弹组合/候选窗口（正规通道，无跨进程窗口操作）
//   * WM_IME_STARTCOMPOSITION 仍要 trap，Windows 清标志后也可能弹组合对话框
//   * WM_IME_COMPOSITION 里自己读 GCS_COMPSTR / GCS_RESULTSTR
//   * 候选用 ImmGetCandidateListW 自取，画在面板里
static std::wstring g_comp;                 // 组合串（拼音）
static std::vector<std::wstring> g_cands;   // 候选词
static int g_candSel = 0;

static std::wstring imeStr(HIMC ctx, DWORD what) {
    const LONG n = ::ImmGetCompositionStringW(ctx, what, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring s((size_t)n / sizeof(wchar_t), L'\0');
    ::ImmGetCompositionStringW(ctx, what, &s[0], n);
    return s;
}

// 输入法状态：0=未知 1=关闭 2=英文 3=中文（纯 IMM32 查询）
static int imeStateLocal() {
    if (!g_hwnd) return 0;
    HIMC ctx = ::ImmGetContext(g_hwnd);
    if (!ctx) return 0;
    const BOOL open = ::ImmGetOpenStatus(ctx);
    DWORD conv = 0, sent = 0;
    ::ImmGetConversionStatus(ctx, &conv, &sent);
    ::ImmReleaseContext(g_hwnd, ctx);
    if (!open) return 1;
    if (conv & IME_CMODE_NATIVE) return 3;
    return 2;
}
static void imeReadCandidates(HWND hwnd) {
    g_cands.clear();
    HIMC ctx = ::ImmGetContext(hwnd);
    if (!ctx) return;
    const DWORD bytes = ::ImmGetCandidateListW(ctx, 0, nullptr, 0);
    if (bytes > 0) {
        std::vector<char> buf(bytes, 0);
        LPCANDIDATELIST list = (LPCANDIDATELIST)buf.data();
        if (::ImmGetCandidateListW(ctx, 0, list, bytes) > 0) {
            g_candSel = (int)list->dwSelection;
            for (DWORD i = 0; i < list->dwCount && i < 9; ++i) {
                if (list->dwOffset[i] >= bytes) break;
                g_cands.push_back(std::wstring((const wchar_t*)(buf.data() + list->dwOffset[i])));
            }
        }
    }
    ::ImmReleaseContext(hwnd, ctx);
}
// 清空自绘输入法状态。若输入法仍在组合，主动取消（CPS_CANCEL）：
// 我们在 WM_IME_STARTCOMPOSITION 里返回了 1（接管了组合 UI），面板一关就必须收尾，
// 否则组合会残留在游戏一侧，且下次打开面板会显示上一次的残留候选。
static void imeReset(HWND hwnd) {
    const bool wasComposing = !g_comp.empty() || !g_cands.empty();
    g_comp.clear();
    g_cands.clear();
    g_candSel = 0;
    if (wasComposing && hwnd) {
        HIMC ctx = ::ImmGetContext(hwnd);
        if (ctx) {
            ::ImmNotifyIME(ctx, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ::ImmReleaseContext(hwnd, ctx);
        }
    }
}

static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_ready && g_visible) {
        // ---- 自绘输入法 UI：告诉系统不要弹出组合/候选窗口（SDL3 同款做法）
        if (msg == WM_IME_SETCONTEXT) {
            const LPARAM masked =
                lp & ~(LPARAM)(ISC_SHOWUICOMPOSITIONWINDOW | ISC_SHOWUIALLCANDIDATEWINDOW);
            return CallWindowProcW(g_origWndProc, hwnd, msg, wp, masked);
        }
        if (msg == WM_IME_STARTCOMPOSITION) {
            g_comp.clear();
            g_cands.clear();
            return 1;   // 拦住：Windows 清标志后仍可能弹组合对话框
        }
        if (msg == WM_IME_COMPOSITION) {
            HIMC ctx = ::ImmGetContext(hwnd);
            if (ctx) {
                if (lp & GCS_RESULTSTR) {
                    const std::wstring done = imeStr(ctx, GCS_RESULTSTR);
                    if (!done.empty()) {
                        ImGuiIO& ioo = ImGui::GetIO();
                        for (wchar_t c : done) ioo.AddInputCharacterUTF16((ImWchar16)c);
                    }
                    g_comp.clear();
                    g_cands.clear();
                }
                if (lp & GCS_COMPSTR) g_comp = imeStr(ctx, GCS_COMPSTR);
                ::ImmReleaseContext(hwnd, ctx);
            }
            return 1;
        }
        if (msg == WM_IME_ENDCOMPOSITION) {
            g_comp.clear();
            g_cands.clear();
            return 1;
        }
        if (msg == WM_IME_NOTIFY) {
            imeReadCandidates(hwnd);
            return 1;
        }

        ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
        ImGuiIO& io = ImGui::GetIO();

        if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
            // 滚轮用屏幕坐标，其它用客户区坐标
            int x = (int)(short)LOWORD(lp);
            int y = (int)(short)HIWORD(lp);
            if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
                POINT pt = {x, y};
                ScreenToClient(hwnd, &pt);
                x = pt.x;
                y = pt.y;
            }
            // 只要指针在面板上，一律不往游戏那边传（避免拖动角色/触发技能）
            if (io.WantCaptureMouse || pointInPanel(x, y)) return 1;
        }
        // 面板开着时 ESC 不传给游戏
        if (g_visible && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wp == VK_ESCAPE) {
            g_requestClosePanel = 1;
            return 1;
        }
        if (io.WantCaptureKeyboard &&
            (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR || msg == WM_SYSKEYDOWN ||
             msg == WM_SYSKEYUP))
            return 1;
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, wp, lp);
}

static void loadFont(ImGuiIO& io) {
    const char* msyh = "C:\\Windows\\Fonts\\msyh.ttc";
    if (GetFileAttributesA(msyh) != INVALID_FILE_ATTRIBUTES) {
        // 常用 2500 字不够：幽/缚/· 等会缺字形被画成 '?'，用完整 CJK 范围
        g_cjk = io.Fonts->AddFontFromFileTTF(msyh, 20.0f, nullptr,
                                             io.Fonts->GetGlyphRangesChineseFull()) != nullptr;
    }
    if (!g_cjk) io.Fonts->AddFontDefault();
}

static bool createRTV(IDXGISwapChain* sc) {
    ID3D11Texture2D* backbuffer = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_ID3D11Texture2D, (void**)&backbuffer)) || !backbuffer) return false;
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
    HRESULT hr = g_device->CreateRenderTargetView(backbuffer, nullptr, &g_rtv);
    if (g_bb) g_bb->Release();
    g_bb = backbuffer;   // 接管引用，用于逐帧比对
    return SUCCEEDED(hr);
}

static void initGraphics(IDXGISwapChain* sc) {
    g_initTried = true;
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
    ImGui_ImplDX11_Init(g_device, g_context);

    DXGI_SWAP_CHAIN_DESC desc = {};
    sc->GetDesc(&desc);
    g_hwnd = desc.OutputWindow;
    if (g_hwnd) {
        ImGui_ImplWin32_Init(g_hwnd);
        // 软光标只在面板打开时开（见 drawFrame）：面板背景会把游戏自己的光标盖住，需要它；
        // 其余时候（比如注入成功提示）游戏光标本来就在，再画一个就是"双箭头"，掉帧时还会脱节。
        // 光标全程用游戏自己的：不画 ImGui 的软光标（那是第二个箭头，掉帧时还会脱节），
        // 也不让 ImGui 调 SetCursor 去改/藏系统光标（游戏自己管）。
        io.MouseDrawCursor = false;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NoMouseCursorChange;
        g_origWndProc =
            (WNDPROC)SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, (LONG_PTR)wndProc);
        logf("OVERLAY 输入已接管 hwnd=%p（原 WndProc=%p）", (void*)g_hwnd, (void*)g_origWndProc);
    } else {
        logf("OVERLAY 拿不到窗口句柄，面板只能看不能点");
    }

    if (!createRTV(sc)) {
        logf("OVERLAY 建 RTV 失败");
        return;
    }
    g_ready = true;
    g_toastUntil = GetTickCount64() + 6000;  // 注入成功提示：6 秒

    DWORD pid = 0;
    const DWORD winThread = g_hwnd ? GetWindowThreadProcessId(g_hwnd, &pid) : 0;
    logf("OVERLAY ready（%s 字体）· 窗口线程=%lu 当前线程=%lu", g_cjk ? "中文" : "ASCII",
         (unsigned long)winThread, (unsigned long)GetCurrentThreadId());
}

// ---------------------------------------------------------------- 图标
// 抓取/复制/落盘/释放全部收在 icons.cpp（单一 owner），这里只负责启动时打开资源包、
// 调一次 loadAll，以及每帧调 pump。
static bool g_iconsLoaded = false;

static std::string findGameDir() {
    char exe[MAX_PATH] = {};
    if (!GetModuleFileNameA(nullptr, exe, MAX_PATH)) return std::string();
    std::string dir(exe);
    size_t slash = dir.find_last_of("\\/");
    if (slash != std::string::npos) dir = dir.substr(0, slash);
    // 游戏 exe 在 x64 子目录里，资源/数据库在上一级
    if (dir.size() >= 3 && dir.compare(dir.size() - 3, 3, "x64") == 0) {
        size_t up = dir.find_last_of("\\/");
        if (up != std::string::npos) dir = dir.substr(0, up);
    }
    return dir;
}
static void loadIconsOnce() {
    if (g_iconsLoaded || !g_device) return;
    g_iconsLoaded = true;
    const std::string gameDir = findGameDir();
    if (gdia::arc::openAll(gameDir))
        logf("ARC 已打开（%zu 个条目，含资料片包）", gdia::arc::entryCount());
    else
        logf("ARC 打开失败: %s", gameDir.c_str());

    if (gdia::arz::openAll(gameDir))
        logf("ARZ 已打开（%zu 条记录，含资料片库）", gdia::arz::recordCount());
    else
        logf("ARZ 打开失败: %s", gameDir.c_str());

    // 图标本体（读 icons\*.icon，缺图的按 ARZ 的 bitmap 字段从 Items.arc 补）交给 icons 模块
    gdia::icons::loadAll(g_device, g_context, snapshot());

    // hidden.txt：面板启动即隐藏，供自动化测试"点穿"到游戏 UI
    if (GetFileAttributesA((storeDir() + "\\hidden.txt").c_str()) != INVALID_FILE_ATTRIBUTES) {
        g_visible = false;
        logf("OVERLAY 检测到 hidden.txt，面板启动即隐藏（F8 可唤醒）");
    }
}

// 取一件物品的稀有度（名称行的 textClass），没有就用普通白

static int g_selected = -1;   // 当前选中的物品 id（未固定那一栏显示它）
static int g_pinned = -1;     // 被固定（对比参照）的物品 id；<=0 表示没有固定
static int g_pinnedSide = -1; // 固定件所在栏：0=左 1=右

// ---------------------------------------------------------------- 字符输入
static volatile long g_exclusiveFs = 0;   // 交换链是否独占全屏（仅用于面板提示）

static std::string g_pendingBytes;
static uint64_t g_pendingAt = 0;

// 系统 ANSI 代码页是否双字节（936/950/932…）
static bool acpIsDbcs() {
    static int cached = -1;
    if (cached < 0) {
        CPINFO info = {};
        cached = (GetCPInfo(GetACP(), &info) && info.MaxCharSize > 1) ? 1 : 0;
    }
    return cached != 0;
}

// 输入法按当前代码页**逐字节**投递（GBK 一个字拆成两条消息），所以要攒够再解码。
// 注意顺序：先看是否在等尾字节，再判断是不是新的前导字节 —— GBK 尾字节范围是 0x40–0xFE，
// IsDBCSLeadByteEx 对尾字节也返回真，顺序反了会把每对字节当成两个前导字节。
static void feedInputChar(HWND hwnd, unsigned int wp) {
    ImGuiIO& io = ImGui::GetIO();
    if (wp > 0xFF) {   // 已经是完整码位
        io.AddInputCharacterUTF16((ImWchar16)(wp & 0xFFFF));
        return;
    }
    // 组合（拼音）阶段的 ASCII 是按键回显，不是提交的文本
    if (imeComposing() && wp >= 0x20 && wp < 0x7F) return;

    const char b = (char)wp;
    const uint64_t now = GetTickCount64();
    if (!g_pendingBytes.empty() && now - g_pendingAt > 300) g_pendingBytes.clear();

    std::string bytes;
    if (!g_pendingBytes.empty()) {
        bytes = g_pendingBytes;
        bytes.push_back(b);
        g_pendingBytes.clear();
    } else if (acpIsDbcs() && IsDBCSLeadByteEx(GetACP(), (BYTE)b)) {
        g_pendingBytes.assign(1, b);
        g_pendingAt = now;
        return;
    } else {
        bytes.assign(1, b);
    }

    wchar_t wbuf[8] = {};
    int n = MultiByteToWideChar(GetACP(), 0, bytes.data(), (int)bytes.size(), wbuf, 8);
    if (n == 0 && bytes.size() > 1) n = MultiByteToWideChar(GetACP(), 0, &b, 1, wbuf, 8);
    for (int i = 0; i < n; ++i) io.AddInputCharacterUTF16((ImWchar16)wbuf[i]);
}

static std::string w2u(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string o((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &o[0], n, nullptr, nullptr);
    return o;
}

// 注入成功提示：直接画在游戏自己的 swapchain 上，不创建窗口 →
// 不会切出全屏、不抢焦点、不吃鼠标键盘；面板打开时让位。
static void drawToast(double t) {
    ImGuiIO& io = ImGui::GetIO();
    const double fadeIn = t < 0.25 ? t / 0.25 : 1.0;
    const double fadeOut = t > 5.2 ? (6.0 - t) / 0.8 : 1.0;
    double a = fadeIn * fadeOut;
    if (a < 0.0) a = 0.0;
    if (a > 1.0) a = 1.0;
    const float alpha = (float)a;

    if (!g_toastLogged) {
        g_toastLogged = true;
        logf("TOAST 注入成功提示（exclusive=%ld 尺寸 %.0fx%.0f）", (long)g_exclusiveFs, io.DisplaySize.x,
             io.DisplaySize.y);
    }

    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.06f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.80f * alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 10.0f));
    ImGui::Begin("##gdia_toast", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::TextUnformatted("GDIA 注入成功");
    ImGui::TextDisabled("F8 打开物品仓库（游戏内、共享仓库关闭时可用）");
    ImGui::End();
    ImGui::PopStyleVar(4);
}

// ---------------------------------------------------------------- 每帧
static void drawFrame(IDXGISwapChain* sc) {
    if (sc) {
        BOOL fs = FALSE;
        if (SUCCEEDED(sc->GetFullscreenState(&fs, nullptr))) g_exclusiveFs = fs ? 1 : 0;
    }
    if (!g_ready || g_disabled) return;

    // 线程模型校验（一次）：Update 与 Present 同线程，输入才能直接喂给 ImGui。
    // 这条日志就是答案——不同线程时下面所有“跨线程读写”的假设都不成立。
    {
        static bool checked = false;
        if (!checked && g_updateTid != 0 && g_frame > 0) {
            checked = true;
            const unsigned long t = (unsigned long)GetCurrentThreadId();
            const unsigned long u = (unsigned long)g_updateTid;
            if (t == u)
                logf("THREAD Present=%lu Update=%lu（同线程：输入可直接喂 ImGui）", t, u);
            else
                logf("THREAD 警告 Present=%lu ≠ Update=%lu（跨线程：输入/面板矩形有竞态）", t, u);
        }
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
            if (down && !f8Held && w.playerAlive && !w.refreshBusy) {
                if (w.stashOpen) {
                    logf("F8 被忽略：共享仓库打开中（面板保持关闭）");
                } else {
                    toggle = true;
                }
            }
            f8Held = down;
        }
        // ESC：收起面板（游戏菜单不弹出）。重建期间不收，进度要一直看得见
        const bool close = (g_requestClosePanel != 0);
        if (close) g_requestClosePanel = 0;

        const bool wasWanted = s.wanted;
        s = session::step(s, w, toggle, close);
        if (toggle) logf("F8 → 面板意图=%s", s.wanted ? "开" : "关");
        if (close && !w.refreshBusy && wasWanted) logf("ESC → 收起面板（游戏菜单不弹出）");

        const bool wasVisible = g_visible;
        g_visible = s.visible;
        g_panelVisible = g_visible ? 1 : 0;
        g_wantPause = s.paused ? 1 : 0;

        // 面板可见性切换：收起时取消残留组合并清状态；打开时也清一次，避免显示旧内容
        if (wasVisible != g_visible) {
            imeReset(g_hwnd);
            if (!g_visible) logf("面板收起 → 已清理输入法状态");
        }
    }

    loadIconsOnce();
    if (SUCCEEDED(g_device->GetDeviceRemovedReason())) icons::pump(g_device, g_context);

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
    }


    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();

    DXGI_SWAP_CHAIN_DESC bd = {};
    if (SUCCEEDED(sc->GetDesc(&bd)) && bd.BufferDesc.Width > 0 && bd.BufferDesc.Height > 0) {
        ImGui::GetIO().DisplaySize = ImVec2((float)bd.BufferDesc.Width, (float)bd.BufferDesc.Height);
    }

    ImGui::NewFrame();
    if (g_frame == 0) logf("FRAME 首帧已渲染（exclusive=%ld）", (long)g_exclusiveFs);
    if (g_visible) {
        g_toastUntil = 0;  // 面板打开过就不再提示
        drawPanel(&g_visible);
    } else if (g_toastUntil && GetTickCount64() < g_toastUntil) {
        drawToast((double)(GetTickCount64() - (g_toastUntil - 6000)) / 1000.0);
    }
    ImGui::Render();

    // 后缓冲身份变化（交换链重建/切分辨率）→ 重建 RTV，否则会花屏
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_ID3D11Texture2D, (void**)&bb)) || !bb) return;
    if (bb != g_bb) {
        if (g_bb) g_bb->Release();
        g_bb = bb;
        bb->AddRef();
        if (g_rtv) {
            g_rtv->Release();
            g_rtv = nullptr;
        }
        g_device->CreateRenderTargetView(bb, nullptr, &g_rtv);
    }
    bb->Release();
    if (!g_rtv) return;

    D3D11_VIEWPORT vp = {};
    vp.Width = (float)bd.BufferDesc.Width;
    vp.Height = (float)bd.BufferDesc.Height;
    vp.MaxDepth = 1.0f;
    g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_context->RSSetViewports(1, &vp);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    const HRESULT dr = g_device->GetDeviceRemovedReason();
    if (dr != S_OK) {
        logf("OVERLAY 设备丢失 0x%08lX → 永久停手", (unsigned long)dr);
        g_disabled = true;
        return;
    }
    if (++g_frame % 600 == 0) logf("OVERLAY 已绘制 %u 帧", g_frame);
}

// ---------------------------------------------------------------- 钩子

static HRESULT WINAPI hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!g_initTried) initGraphics(sc);
    if (g_ready && !g_disabled) drawFrame(sc);
    const HRESULT hr = o_present(sc, sync, flags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        logf("Present 返回 0x%08lX → 永久停手", (unsigned long)hr);
        g_disabled = true;
    }
    return hr;
}

static HRESULT WINAPI hkPresent1(IDXGISwapChain1* sc, UINT sync, const DXGI_PRESENT_PARAMETERS* params) {
    if (!g_initTried) initGraphics(sc);
    if (g_ready && !g_disabled) drawFrame(sc);
    const HRESULT hr = o_present1(sc, sync, params);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        logf("Present1 返回 0x%08lX → 永久停手", (unsigned long)hr);
        g_disabled = true;
    }
    return hr;
}

static HRESULT WINAPI hkResize(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                               UINT flags) {
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
    if (g_bb) {
        g_bb->Release();
        g_bb = nullptr;
    }
    if (g_ready) ImGui_ImplDX11_InvalidateDeviceObjects();
    const HRESULT hr = o_resize(sc, count, w, h, fmt, flags);
    if (g_ready) ImGui_ImplDX11_CreateDeviceObjects();
    return hr;
}

// 槽位必须指向 dxgi.dll（IDXGISwapChain 的实现）才动它
static bool slotInDxgi(void** vtbl, UINT index) {
    void* p = vtbl[index];
    HMODULE dxgi = GetModuleHandleA("dxgi.dll");
    if (!p || !dxgi) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return false;
    return mbi.AllocationBase == (void*)dxgi;
}

// 改 vtable 槽位（返回原函数）
static void* patchSlot(void** vtbl, UINT index, void* hook, const char* name) {
    void* original = vtbl[index];
    if (original == hook) return original;
    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtbl[index], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        logf("OVERLAY WARN VirtualProtect(%s) 失败 err=%lu", name, GetLastError());
        return original;
    }
    vtbl[index] = hook;
    DWORD ignored = 0;
    VirtualProtect(&vtbl[index], sizeof(void*), oldProtect, &ignored);
    logf("OVERLAY 已挂钩 vtable[%u] %s（原 %p）", index, name, original);
    return original;
}
void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_ready) return;


    // WM_CHAR 不交给后端：它会按 ANSI 窗口把 wParam 截成单字节（ASCII 正常、中文变 ?）
    if (msg == WM_CHAR || msg == WM_IME_CHAR) {
        // 刚由组合串提交过 → 这批字节是同一批文本，跳过以免重复

        feedInputChar(hwnd, (unsigned int)wp);
        return;
    }
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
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
    wc.lpszClassName = "GDIA_Dummy";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(0, "GDIA_Dummy", "", WS_POPUP, 0, 0, 2, 2, nullptr, nullptr, wc.hInstance,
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
    o_present = (PresentFn)patchSlot(vtbl, kIdxPresent, (void*)hkPresent, "Present");
    o_resize = (ResizeFn)patchSlot(vtbl, kIdxResize, (void*)hkResize, "ResizeBuffers");
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(IID_IDXGISwapChain1, (void**)&sc1)) && sc1) {
        if (*(void***)sc1 == vtbl && slotInDxgi(vtbl, kIdxPresent1))
            o_present1 = (Present1Fn)patchSlot(vtbl, kIdxPresent1, (void*)hkPresent1, "Present1");
        sc1->Release();
    }

    sc->Release();
    ctx->Release();
    dev->Release();
    DestroyWindow(hwnd);
    logf("OVERLAY 钩子就绪");
}

}  // namespace overlay
}  // namespace gdia