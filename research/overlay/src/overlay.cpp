// D3D11 overlay demo：hook IDXGISwapChain::Present，用 ImGui 在游戏画面里画一段文字。
// 只做“能显示”这一件事：不拦输入、不做交互、不支持卸载。
//
// 原理：
//   1) 起一个隐藏窗口 + 假 device/swapchain，从 dxgi 的 swapchain vtable 里拿到 Present 的真实地址；
//   2) 直接把 vtable[8] (Present) / [13] (ResizeBuffers) / [22] (Present1) 改写成我们的函数
//      （改的是 dxgi.dll 里那张共享的 vtable 内存，游戏已创建好的 swapchain 也会走到我们的钩子）；
//   3) 在 Present 里用 swapchain 自己的 device 初始化 ImGui，每帧画完文字再把控制权交还原始 Present。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstdarg>
#include <cstdio>

#include "imgui.h"
#include "imgui_impl_dx11.h"

// vtable 槽位（IDXGISwapChain / IDXGISwapChain1）
static const UINT kIdxPresent = 8;
static const UINT kIdxResize = 13;
static const UINT kIdxPresent1 = 22;

typedef HRESULT(WINAPI* PresentFn)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(WINAPI* Present1Fn)(IDXGISwapChain1*, UINT, const DXGI_PRESENT_PARAMETERS*);
typedef HRESULT(WINAPI* ResizeFn)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

static PresentFn oPresent = nullptr;
static Present1Fn oPresent1 = nullptr;
static ResizeFn oResize = nullptr;

static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static bool g_initTried = false;   // 初始化只尝试一次，避免每帧刷日志
static bool g_imguiReady = false;
static bool g_cjkFont = false;
static unsigned g_frames = 0;

// ----------------------------------------------------------------- 日志
static FILE* g_log = nullptr;

static void Log(const char* fmt, ...) {
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static void OpenLog() {
    char path[MAX_PATH];
    char tmp[MAX_PATH];
    DWORD n = GetTempPathA(MAX_PATH, tmp);
    if (n == 0 || n >= MAX_PATH) return;
    wsprintfA(path, "%sgdoverlay.log", tmp);
    g_log = fopen(path, "w");
    Log("=== GDOverlay demo loaded, pid %lu, dll %p ===", GetCurrentProcessId(), (void*)&OpenLog);
}

// ----------------------------------------------------------------- ImGui
static void LoadFont(ImGuiIO& io) {
    const char* msyh = "C:\\Windows\\Fonts\\msyh.ttc";
    if (GetFileAttributesA(msyh) != INVALID_FILE_ATTRIBUTES) {
        g_cjkFont = io.Fonts->AddFontFromFileTTF(msyh, 20.0f, nullptr,
                                                 io.Fonts->GetGlyphRangesChineseSimplifiedCommon()) != nullptr;
    }
    if (!g_cjkFont) io.Fonts->AddFontDefault();
    Log("font: %s", g_cjkFont ? "msyh.ttc (CJK)" : "default (ASCII only)");
}

// 来自 swapchain 的画面尺寸可能随窗口变化，所以每帧都重建 RTV 的尺寸依据
static bool CreateRTV(IDXGISwapChain* sc) {
    ID3D11Texture2D* backbuffer = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_ID3D11Texture2D, (void**)&backbuffer)) || !backbuffer) return false;
    HRESULT hr = g_device->CreateRenderTargetView(backbuffer, nullptr, &g_rtv);
    backbuffer->Release();
    return SUCCEEDED(hr);
}

static void InitGraphics(IDXGISwapChain* sc) {
    g_initTried = true;

    if (FAILED(sc->GetDevice(IID_ID3D11Device, (void**)&g_device)) || !g_device) {
        Log("FATAL: swapchain::GetDevice failed");
        return;
    }
    g_device->GetImmediateContext(&g_context);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // 不在游戏目录里写 imgui.ini
    io.LogFilename = nullptr;
    LoadFont(io);

    ImGui_ImplDX11_Init(g_device, g_context);
    if (!CreateRTV(sc)) {
        Log("WARN: CreateRenderTargetView failed on init");
        return;
    }
    g_imguiReady = true;

    DXGI_SWAP_CHAIN_DESC desc = {};
    sc->GetDesc(&desc);
    Log("ImGui ready: device %p context %p, swapchain %ux%u fmt %d hwnd %p",
        (void*)g_device, (void*)g_context, desc.BufferDesc.Width, desc.BufferDesc.Height,
        (int)desc.BufferDesc.Format, (void*)desc.OutputWindow);
}

static void DrawFrame(IDXGISwapChain* sc) {
    ID3D11Texture2D* backbuffer = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_ID3D11Texture2D, (void**)&backbuffer)) || !backbuffer) return;

    D3D11_TEXTURE2D_DESC bd = {};
    backbuffer->GetDesc(&bd);
    backbuffer->Release();

    if (!g_rtv && !CreateRTV(sc)) return;

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)bd.Width, (float)bd.Height);
    io.DeltaTime = 1.0f / 60.0f;

    ImGui_ImplDX11_NewFrame();
    ImGui::NewFrame();

    ImGui::SetNextWindowPos(ImVec2(40.0f, 40.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.60f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    ImGui::Begin("##gdoverlay", nullptr, flags);
    if (g_cjkFont)
        ImGui::TextColored(ImVec4(0.45f, 1.0f, 0.45f, 1.0f), "GD Overlay 演示：已经画进游戏里了");
    else
        ImGui::TextColored(ImVec4(0.45f, 1.0f, 0.45f, 1.0f), "GD Overlay demo: drawing inside the game");
    ImGui::Text("ImGui %s / D3D11 / %.0f FPS / frame %u", IMGUI_VERSION, io.Framerate, g_frames);
    ImGui::Text("pid %lu", GetCurrentProcessId());
    ImGui::End();
    ImGui::Render();

    D3D11_VIEWPORT vp = {};
    vp.Width = (float)bd.Width;
    vp.Height = (float)bd.Height;
    vp.MaxDepth = 1.0f;
    g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_context->RSSetViewports(1, &vp);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    if (++g_frames % 600 == 0) Log("drawn %u frames", g_frames);
}

// ----------------------------------------------------------------- 钩子
static HRESULT WINAPI hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!g_initTried) {
        Log("first Present -> init (this=%p)", (void*)sc);
        InitGraphics(sc);
    }
    if (g_imguiReady) DrawFrame(sc);
    return oPresent(sc, sync, flags);
}

static HRESULT WINAPI hkPresent1(IDXGISwapChain1* sc, UINT sync, const DXGI_PRESENT_PARAMETERS* params) {
    if (!g_initTried) {
        Log("first Present1 -> init (this=%p)", (void*)sc);
        InitGraphics(sc);
    }
    if (g_imguiReady) DrawFrame(sc);
    return oPresent1(sc, sync, params);
}

static HRESULT WINAPI hkResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                                      UINT flags) {
    // 换分辨率/切全屏会走这里：先放掉后缓冲相关的对象，否则 ResizeBuffers 会失败
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
    if (g_imguiReady) ImGui_ImplDX11_InvalidateDeviceObjects();
    return oResize(sc, count, w, h, fmt, flags);
}

// ----------------------------------------------------------------- 改 vtable
static void* PatchSlot(void** vtable, UINT index, void* hook, const char* name) {
    void* original = vtable[index];
    if (original == hook) return original;

    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        Log("WARN: VirtualProtect(%s) failed, err %lu", name, GetLastError());
        return original;
    }
    vtable[index] = hook;
    DWORD ignored = 0;
    VirtualProtect(&vtable[index], sizeof(void*), oldProtect, &ignored);
    Log("patched vtable[%u] %s: %p -> %p", index, name, original, hook);
    return original;
}

static void InstallHooks() {
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "GDOverlayDummy";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(0, "GDOverlayDummy", "", WS_POPUP, 0, 0, 2, 2, nullptr, nullptr,
                                wc.hInstance, nullptr);
    if (!hwnd) {
        Log("FATAL: dummy window failed, err %lu", GetLastError());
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

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swapchain = nullptr;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                               D3D11_SDK_VERSION, &sd, &swapchain, &device, &level, &context);
    if (FAILED(hr) || !swapchain) {
        Log("FATAL: dummy D3D11CreateDeviceAndSwapChain hr=0x%08lx", (unsigned long)hr);
        DestroyWindow(hwnd);
        return;
    }

    void** vtable = *(void***)swapchain;
    Log("dummy swapchain %p, vtable %p", (void*)swapchain, (void*)vtable);
    oPresent = (PresentFn)PatchSlot(vtable, kIdxPresent, (void*)hkPresent, "Present");
    oResize = (ResizeFn)PatchSlot(vtable, kIdxResize, (void*)hkResizeBuffers, "ResizeBuffers");

    IDXGISwapChain1* swapchain1 = nullptr;
    if (SUCCEEDED(swapchain->QueryInterface(IID_IDXGISwapChain1, (void**)&swapchain1)) && swapchain1) {
        if (*(void***)swapchain1 == vtable)
            oPresent1 = (Present1Fn)PatchSlot(vtable, kIdxPresent1, (void*)hkPresent1, "Present1");
        swapchain1->Release();
    }
    Log("hooks installed: Present=%p Resize=%p Present1=%p", (void*)oPresent, (void*)oResize,
        (void*)oPresent1);

    swapchain->Release();
    context->Release();
    device->Release();
    DestroyWindow(hwnd);
}

static DWORD WINAPI WorkerThread(LPVOID) {
    OpenLog();
    InstallHooks();
    Log("waiting for the game to present...");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        // 不能在 DllMain 里建 D3D 设备（loader lock），丢给独立线程
        HANDLE thread = CreateThread(nullptr, 0, WorkerThread, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}
