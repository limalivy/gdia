// 测试宿主：一个最小的 D3D11 窗口程序。
// 用途：不启动游戏也能验证 overlay 的行为，尤其是"交换链被重建"这种会搞坏 GPU 的路径。
//
// 行为：
//   - 清屏 + Present（vsync 节流）
//   - 收到 WM_SIZE 就销毁并重建 swapchain（模拟游戏切分辨率/进出全屏/加载关卡）
//   - ESC 退出
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdarg>
#include <cstdio>
#include <cmath>

static FILE* g_log = nullptr;
static HWND g_hwnd = nullptr;
static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static IDXGISwapChain* g_swapchain = nullptr;
static unsigned g_frames = 0;
static unsigned g_rebuilds = 0;

static void Log(const char* fmt, ...) {
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static void ReleaseTargets() {
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
    if (g_swapchain) {
        g_swapchain->Release();
        g_swapchain = nullptr;
    }
}

static bool CreateSwapChain(int width, int height) {
    if (!g_device) {
        DXGI_SWAP_CHAIN_DESC sd = {};
        sd.BufferCount = 1;
        sd.BufferDesc.Width = (UINT)width;
        sd.BufferDesc.Height = (UINT)height;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = g_hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                   D3D11_SDK_VERSION, &sd, &g_swapchain, &g_device, &level,
                                                   &g_context);
        if (FAILED(hr)) {
            Log("FATAL: 首次创建设备失败 hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        Log("设备已创建");
    } else {
        IDXGIDevice* dxgiDevice = nullptr;
        IDXGIAdapter* adapter = nullptr;
        IDXGIFactory* factory = nullptr;
        if (FAILED(g_device->QueryInterface(IID_IDXGIDevice, (void**)&dxgiDevice)) || !dxgiDevice) return false;
        if (FAILED(dxgiDevice->GetAdapter(&adapter)) || !adapter) {
            dxgiDevice->Release();
            return false;
        }
        if (FAILED(adapter->GetParent(IID_IDXGIFactory, (void**)&factory)) || !factory) {
            adapter->Release();
            dxgiDevice->Release();
            return false;
        }
        DXGI_SWAP_CHAIN_DESC sd = {};
        sd.BufferCount = 1;
        sd.BufferDesc.Width = (UINT)width;
        sd.BufferDesc.Height = (UINT)height;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = g_hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        HRESULT hr = factory->CreateSwapChain(g_device, &sd, &g_swapchain);
        factory->Release();
        adapter->Release();
        dxgiDevice->Release();
        if (FAILED(hr)) {
            Log("FATAL: 重建 swapchain 失败 hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        Log("swapchain 已重建 %dx%d（第 %u 次）", width, height, ++g_rebuilds);
    }

    ID3D11Texture2D* backbuffer = nullptr;
    if (FAILED(g_swapchain->GetBuffer(0, IID_ID3D11Texture2D, (void**)&backbuffer)) || !backbuffer) return false;
    HRESULT hr = g_device->CreateRenderTargetView(backbuffer, nullptr, &g_rtv);
    backbuffer->Release();
    return SUCCEEDED(hr);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        PostQuitMessage(0);
        return 0;
    }
    if (msg == WM_SIZE && wp != SIZE_MINIMIZED && g_device) {
        int w = LOWORD(lp), h = HIWORD(lp);
        if (w > 0 && h > 0) {
            Log("WM_SIZE %dx%d -> 销毁并重建交换链", w, h);
            ReleaseTargets();
            if (!CreateSwapChain(w, h)) PostQuitMessage(1);
        }
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

int main() {
    char path[MAX_PATH], tmp[MAX_PATH];
    if (GetTempPathA(MAX_PATH, tmp)) {
        wsprintfA(path, "%stesthost.log", tmp);
        g_log = fopen(path, "w");
    }

    WNDCLASSA wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "TestHostWindow";
    wc.hCursor = LoadCursorA(nullptr, (LPCSTR)IDC_ARROW);
    RegisterClassA(&wc);

    RECT rc = {0, 0, 800, 600};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    g_hwnd = CreateWindowExA(0, "TestHostWindow", "GDIA TestHost (ESC 退出，拉伸窗口=重建交换链)",
                             WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left,
                             rc.bottom - rc.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_hwnd) return 1;
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    if (!CreateSwapChain(800, 600)) return 1;
    Log("testhost ready: pid %lu hwnd %p", GetCurrentProcessId(), (void*)g_hwnd);

    MSG msg = {};
    DWORD start = GetTickCount();
    while (msg.message != WM_QUIT) {
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (msg.message == WM_QUIT) break;
        if (!g_swapchain || !g_rtv || !g_context) {
            Sleep(16);
            continue;
        }

        const float t = (GetTickCount() - start) / 1000.0f;
        const float color[4] = {0.10f + 0.06f * sinf(t), 0.12f + 0.06f * sinf(t * 1.3f),
                                0.16f + 0.06f * sinf(t * 0.7f), 1.0f};
        g_context->ClearRenderTargetView(g_rtv, color);
        HRESULT hr = g_swapchain->Present(1, 0);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            Log("FATAL: 设备丢失 hr=0x%08lX", (unsigned long)hr);
            break;
        }
        if (++g_frames % 300 == 0) Log("presented %u frames", g_frames);
        Sleep(1);
    }

    Log("exit after %u frames（重建 %u 次）", g_frames, g_rebuilds);
    ReleaseTargets();
    if (g_context) g_context->Release();
    if (g_device) g_device->Release();
    return 0;
}
