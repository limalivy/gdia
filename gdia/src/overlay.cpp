// dxgi Present 钩子 + ImGui 面板（渲染线程）。复用 overlay/ 里已验证过的做法。
#include "gdia.h"
#include <imm.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "arc.h"
#include "arz.h"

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
static bool g_panelWanted = false;  // 用户意图（默认关，只有按 F8 才开）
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
// 捕获时拿到的是游戏资源里的 SRV；这里把它复制成我们自己的纹理并读回像素存盘，
// 这样物品在游戏里被销毁、或者下次重启游戏后，图标依然能显示。
struct IconTex {
    ID3D11ShaderResourceView* srv = nullptr;
    uint32_t w = 0;
    uint32_t h = 0;
};
static std::map<uint32_t, IconTex> g_icons;

static void loadIconFromArc(uint32_t itemId, const std::string& texName);
static bool g_iconsLoaded = false;

#pragma pack(push, 1)
struct IconHeader {
    char magic[4];   // "GDII"
    uint32_t version;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t rowPitch;
    uint32_t dataSize;
};
#pragma pack(pop)

static bool isBCFormat(DXGI_FORMAT f) {
    return f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB;
}
static UINT blockRows(DXGI_FORMAT f, UINT height) {
    return isBCFormat(f) ? (height + 3) / 4 : height;
}

static void saveIconFile(uint32_t id, ID3D11Texture2D* tex) {
    D3D11_TEXTURE2D_DESC d = {};
    tex->GetDesc(&d);
    D3D11_TEXTURE2D_DESC s = d;
    s.Usage = D3D11_USAGE_STAGING;
    s.BindFlags = 0;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    s.MiscFlags = 0;
    ID3D11Texture2D* stage = nullptr;
    if (FAILED(g_device->CreateTexture2D(&s, nullptr, &stage))) return;
    g_context->CopyResource(stage, tex);
    D3D11_MAPPED_SUBRESOURCE m = {};
    if (SUCCEEDED(g_context->Map(stage, 0, D3D11_MAP_READ, 0, &m))) {
        IconHeader hdr = {};
        memcpy(hdr.magic, "GDII", 4);
        hdr.version = 1;
        hdr.format = (uint32_t)d.Format;
        hdr.width = d.Width;
        hdr.height = d.Height;
        hdr.rowPitch = m.RowPitch;
        hdr.dataSize = m.RowPitch * blockRows(d.Format, d.Height);
        FILE* f = fopen(iconPath(id).c_str(), "wb");
        if (f) {
            fwrite(&hdr, sizeof(hdr), 1, f);
            fwrite(m.pData, 1, hdr.dataSize, f);
            fclose(f);
            logf("ICON 存盘 id=%u %ux%u fmt=%u pitch=%u", id, d.Width, d.Height, (unsigned)d.Format,
                 m.RowPitch);
        }
        g_context->Unmap(stage, 0);
    }
    stage->Release();
}

// 自检：不需要游戏里的物品，用我们自己造的一张纹理走完整条管线
// （SRV → CopySubresourceRegion → 读回 → 存 .icon → 重新上传），
// 只有 icon_selftest.txt 存在时执行。
static std::vector<PendingIcon> g_selftestPending;

static void selfTestIcons() {
    static bool done = false;
    if (done || !g_device) return;
    done = true;
    std::string flag = iconDir() + "\\..\\icon_selftest.txt";
    if (GetFileAttributesA(flag.c_str()) == INVALID_FILE_ATTRIBUTES) return;

    D3D11_TEXTURE2D_DESC d = {};
    d.Width = 32;
    d.Height = 32;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<uint32_t> px(32 * 32);
    for (int y = 0; y < 32; ++y)
        for (int x = 0; x < 32; ++x)
            px[y * 32 + x] = (((x / 4) + (y / 4)) & 1) ? 0xFF40C040u : 0xFF202020u;
    D3D11_SUBRESOURCE_DATA sd = {};
    sd.pSysMem = px.data();
    sd.SysMemPitch = 32 * 4;
    ID3D11Texture2D* tex = nullptr;
    if (SUCCEEDED(g_device->CreateTexture2D(&d, &sd, &tex))) {
        ID3D11ShaderResourceView* srv = nullptr;
        if (SUCCEEDED(g_device->CreateShaderResourceView(tex, nullptr, &srv))) {
            PendingIcon pi;
            pi.itemId = 1;   // 自检时挂到第 1 件物品上，方便肉眼确认显示效果
            pi.srv = srv;
            g_selftestPending.push_back(pi);
            logf("ICON 自检：已造 32x32 棋盘纹理，进入复制/读回/存盘管线");
        }
        tex->Release();
    }
}

static void pumpIcons() {
    if (g_disabled || !g_device) return;
    if (FAILED(g_device->GetDeviceRemovedReason())) return;
    selfTestIcons();
    std::vector<PendingIcon> pend;
    takePendingIcons(pend);
    if (!g_selftestPending.empty()) {
        pend.insert(pend.end(), g_selftestPending.begin(), g_selftestPending.end());
        g_selftestPending.clear();
    }
    if (pend.empty() || !g_device) return;
    for (const auto& p : pend) {
        if (!p.srv) {                 // 没有 SRV，但知道贴图名 → 从 Items.arc 取
            if (p.texName[0]) loadIconFromArc(p.itemId, p.texName);
            continue;
        }
        ID3D11ShaderResourceView* srv = (ID3D11ShaderResourceView*)p.srv;
        if (!srv) continue;
        ID3D11Resource* res = nullptr;
        srv->GetResource(&res);   // ID3D11View::GetResource 返回 void
        if (!res) {
            srv->Release();
            continue;
        }
        ID3D11Texture2D* src = nullptr;
        if (FAILED(res->QueryInterface(IID_ID3D11Texture2D, (void**)&src)) || !src) {
            res->Release();
            srv->Release();
            continue;
        }
        D3D11_TEXTURE2D_DESC d = {};
        src->GetDesc(&d);
        D3D11_TEXTURE2D_DESC dstDesc = d;
        dstDesc.Usage = D3D11_USAGE_DEFAULT;
        dstDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        dstDesc.CPUAccessFlags = 0;
        dstDesc.MiscFlags = 0;
        dstDesc.ArraySize = 1;
        dstDesc.MipLevels = 1;
        dstDesc.SampleDesc.Count = 1;
        dstDesc.SampleDesc.Quality = 0;
        ID3D11Texture2D* dst = nullptr;
        if (SUCCEEDED(g_device->CreateTexture2D(&dstDesc, nullptr, &dst))) {
            g_context->CopySubresourceRegion(dst, 0, 0, 0, 0, src, 0, nullptr);
            ID3D11ShaderResourceView* view = nullptr;
            if (SUCCEEDED(g_device->CreateShaderResourceView(dst, nullptr, &view))) {
                auto it = g_icons.find(p.itemId);
                if (it != g_icons.end()) it->second.srv->Release();
                g_icons[p.itemId] = IconTex{view, d.Width, d.Height};
                saveIconFile(p.itemId, dst);
            }
            dst->Release();
        }
        src->Release();
        res->Release();
        srv->Release();
    }
}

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
static ID3D11ShaderResourceView* textureFromImage(const gdia::arc::TexImage& img) {
    if (!g_device || !img.dxgiFormat || img.pixels.empty()) return nullptr;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = img.width;
    d.Height = img.height;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = (DXGI_FORMAT)img.dxgiFormat;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd = {};
    sd.pSysMem = img.pixels.data();
    sd.SysMemPitch = img.rowPitch;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_device->CreateTexture2D(&d, &sd, &tex)) || !tex) return nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    g_device->CreateShaderResourceView(tex, nullptr, &srv);
    tex->Release();
    return srv;
}

static void saveIconFromImage(uint32_t itemId, const gdia::arc::TexImage& img) {
    FILE* f = fopen(iconPath(itemId).c_str(), "wb");
    if (!f) return;
    IconHeader hdr = {};
    memcpy(hdr.magic, "GDII", 4);
    hdr.version = 1;
    hdr.format = img.dxgiFormat;
    hdr.width = img.width;
    hdr.height = img.height;
    hdr.rowPitch = img.rowPitch;
    hdr.dataSize = (uint32_t)img.pixels.size();
    fwrite(&hdr, sizeof(hdr), 1, f);
    fwrite(img.pixels.data(), 1, img.pixels.size(), f);
    fclose(f);
}

static void loadIconFromArc(uint32_t itemId, const std::string& texName) {
    std::string real = gdia::arc::resolve(texName);
    if (real.empty()) {
        logf("ARC 找不到贴图: \"%s\"（游戏给的名字）", texName.c_str());
        return;
    }
    if (real != texName) logf("ARC 名字解析: \"%s\" -> \"%s\"", texName.c_str(), real.c_str());
    gdia::arc::TexImage img;
    if (!gdia::arc::loadTex(real, img)) {
        logf("ARC 解包失败: %s", real.c_str());
        return;
    }
    ID3D11ShaderResourceView* srv = textureFromImage(img);
    logf("ARC 取图 %s -> %ux%u fmt=%u srv=%p", real.c_str(), img.width, img.height, img.dxgiFormat,
         (void*)srv);
    if (!srv) return;
    auto it = g_icons.find(itemId);
    if (it != g_icons.end()) it->second.srv->Release();
    g_icons[itemId] = IconTex{srv, img.width, img.height};
    saveIconFromImage(itemId, img);   // 存盘：下次启动直接读文件
}

static void loadIconsOnce() {
    if (g_iconsLoaded || !g_device) return;
    g_iconsLoaded = true;
    const uint64_t t0 = gdia::nowUs();
    const std::string gameDir = findGameDir();
    if (gdia::arc::openAll(gameDir))
        logf("ARC 已打开（%zu 个条目，含资料片包）", gdia::arc::entryCount());
    else
        logf("ARC 打开失败: %s", gameDir.c_str());



    if (gdia::arz::openAll(gameDir))
        logf("ARZ 已打开（%zu 条记录，含资料片库）", gdia::arz::recordCount());
    else
        logf("ARZ 打开失败: %s", gameDir.c_str());

    if (gdia::arc::isOpen() && gdia::arz::isOpen()) {
        const auto items = snapshot();
        int filled = 0, missing = 0;
        for (const auto& it : items) {
            if (GetFileAttributesA(iconPath(it.id).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
            const std::string bmp = gdia::arz::bitmapOf(it.baseRecord);
            if (bmp.empty()) {
                ++missing;
                logf("ICON 无 bitmap 字段: id=%u %s", it.id, it.baseRecord.c_str());
                continue;
            }
            loadIconFromArc(it.id, bmp);
            ++filled;
        }
        logf("ICON 离线补图完成：补齐 %d 件，缺名字 %d 件", filled, missing);
    }

    // hidden.txt：面板启动即隐藏，供自动化测试"点穿"到游戏 UI
    if (GetFileAttributesA((storeDir() + "\\hidden.txt").c_str()) != INVALID_FILE_ATTRIBUTES) {
        g_visible = false;
        logf("OVERLAY 检测到 hidden.txt，面板启动即隐藏（F8 可唤醒）");
    }
    std::string dir = iconDir();
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((dir + "\\*.icon").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::string path = dir + "\\" + fd.cFileName;
        uint32_t id = (uint32_t)atoi(fd.cFileName);
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) continue;
        IconHeader hdr = {};
        std::vector<uint8_t> data;
        if (fread(&hdr, sizeof(hdr), 1, f) == 1 && memcmp(hdr.magic, "GDII", 4) == 0) {
            data.resize(hdr.dataSize);
            if (fread(data.data(), 1, hdr.dataSize, f) == hdr.dataSize && hdr.width && hdr.height) {
                D3D11_TEXTURE2D_DESC d = {};
                d.Width = hdr.width;
                d.Height = hdr.height;
                d.MipLevels = 1;
                d.ArraySize = 1;
                d.Format = (DXGI_FORMAT)hdr.format;
                d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_IMMUTABLE;
                d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                D3D11_SUBRESOURCE_DATA sd = {};
                sd.pSysMem = data.data();
                sd.SysMemPitch = hdr.rowPitch;
                ID3D11Texture2D* tex = nullptr;
                if (SUCCEEDED(g_device->CreateTexture2D(&d, &sd, &tex))) {
                    ID3D11ShaderResourceView* view = nullptr;
                    if (SUCCEEDED(g_device->CreateShaderResourceView(tex, nullptr, &view)))
                        g_icons[id] = IconTex{view, hdr.width, hdr.height};
                    tex->Release();
                }
            }
        }
        fclose(f);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    logf("ICON 已加载 %zu 个（离线补图+读缓存共 %.1f ms）", g_icons.size(),
         (gdia::nowUs() - t0) / 1000.0);
}

// 取一件物品的稀有度（名称行的 textClass），没有就用普通白
static uint32_t rarityOf(const ItemRecord& r) {
    for (const auto& l : r.lines) {
        if ((l.cls >= 2 && l.cls <= 6) || l.cls == 9 || l.cls == 0xD) return l.cls;
    }
    return 2;
}

static int g_selected = -1;   // 当前选中的物品 id（未固定那一栏显示它）
static int g_pinned = -1;     // 被固定（对比参照）的物品 id；<=0 表示没有固定
static int g_pinnedSide = -1; // 固定件所在栏：0=左 1=右

// GD 的文本内嵌 ^X 颜色码（^y 魔法词缀、^g 稀有词缀、^E 物理伤害、^H 随机范围…）。
// 大写比小写更亮；^n / ^- 是复位（^- 恢复上一段颜色）。
static ImVec4 colorForCode(char c, const ImVec4& base) {
    const bool bright = (c >= 'A' && c <= 'Z');
    const char k = bright ? (char)(c - 'A' + 'a') : c;
    ImVec4 v = base;
    switch (k) {
        case 'w': v = ImVec4(0.92f, 0.92f, 0.92f, 1.0f); break;  // 白
        case 'y': v = ImVec4(0.90f, 0.80f, 0.28f, 1.0f); break;  // 黄：魔法词缀
        case 'g': v = ImVec4(0.35f, 0.85f, 0.35f, 1.0f); break;  // 绿：稀有词缀
        case 'c': v = ImVec4(0.40f, 0.85f, 1.00f, 1.0f); break;  // 青：闪电
        case 'b': v = ImVec4(0.40f, 0.55f, 1.00f, 1.0f); break;  // 蓝
        case 'r': v = ImVec4(0.90f, 0.30f, 0.30f, 1.0f); break;  // 红
        case 'o': v = ImVec4(0.95f, 0.65f, 0.20f, 1.0f); break;  // 橙
        case 'e': v = ImVec4(0.88f, 0.62f, 0.38f, 1.0f); break;  // 物理伤害（土黄）
        case 'p': v = ImVec4(0.75f, 0.50f, 0.95f, 1.0f); break;  // 紫
        case 'm': v = ImVec4(0.90f, 0.35f, 0.55f, 1.0f); break;  // 品红：流血
        case 't': v = ImVec4(0.55f, 0.45f, 0.85f, 1.0f); break;  // 虚化
        case 'f': v = ImVec4(0.80f, 0.30f, 0.40f, 1.0f); break;  // 活力
        case 'l': v = ImVec4(0.60f, 0.80f, 1.00f, 1.0f); break;  // 浅蓝
        case 's': v = ImVec4(0.70f, 0.70f, 0.70f, 1.0f); break;  // 银：每秒攻击
        case 'h': v = ImVec4(0.55f, 0.55f, 0.55f, 1.0f); break;  // 灰：随机范围
        case 'z': v = ImVec4(0.80f, 0.80f, 0.55f, 1.0f); break;
        case 'n': return base;                                   // 复位
        default: return base;
    }
    if (bright) {
        v.x = std::min(1.0f, v.x * 1.18f + 0.06f);
        v.y = std::min(1.0f, v.y * 1.18f + 0.06f);
        v.z = std::min(1.0f, v.z * 1.18f + 0.06f);
    }
    return v;
}

// 逐段渲染带 ^X 颜色码的文本；没有颜色码时保持 TextWrapped 的换行行为
static void drawGameText(const std::string& raw, const ImVec4& base) {
    if (raw.find('^') == std::string::npos) {
        ImGui::PushStyleColor(ImGuiCol_Text, base);
        ImGui::TextWrapped("%s", raw.c_str());
        ImGui::PopStyleColor();
        return;
    }

    std::vector<ImVec4> stack;
    ImVec4 cur = base;
    size_t i = 0;
    bool first = true;
    while (i < raw.size()) {
        if (raw[i] == '^' && i + 1 < raw.size()) {
            const char code = raw[i + 1];
            if (code == '-') {
                if (!stack.empty()) {
                    cur = stack.back();
                    stack.pop_back();
                }
            } else {
                stack.push_back(cur);
                cur = colorForCode(code, base);
            }
            i += 2;
            continue;
        }
        size_t j = i;
        while (j < raw.size() && raw[j] != '^') ++j;
        if (j > i) {
            ImGui::PushStyleColor(ImGuiCol_Text, cur);
            if (first)
                ImGui::TextUnformatted(raw.c_str() + i, raw.c_str() + j);
            else {
                ImGui::SameLine(0.0f, 0.0f);
                ImGui::TextUnformatted(raw.c_str() + i, raw.c_str() + j);
            }
            ImGui::PopStyleColor();
            first = false;
        }
        i = j;
    }
    if (first) ImGui::TextUnformatted("");
}

// GD 的文本里内嵌自己的颜色标记（^y、^E、^- 等），面板不做逐段上色，
// 直接剥掉：整行颜色由 textClass 决定，读起来干净。
static std::string gdStripColorCodes(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '^' && i + 1 < s.size()) {
            ++i;
            continue;
        }
        out.push_back(s[i]);
    }
    // 去掉首尾空白
    size_t b = out.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    size_t e = out.find_last_not_of(" \t\r\n");
    return out.substr(b, e - b + 1);
}

// GAME::GameTextClass → 颜色（对齐游戏里的稀有度配色）
static ImVec4 colorForClass(uint32_t cls) {
    switch (cls) {
        case 2: return ImVec4(0.95f, 0.95f, 0.95f, 1.0f);  // 普通
        case 3: return ImVec4(1.00f, 0.90f, 0.30f, 1.0f);  // 魔法（黄）
        case 4: return ImVec4(0.35f, 0.95f, 0.45f, 1.0f);  // 稀有（绿）
        case 5: return ImVec4(0.35f, 0.70f, 1.00f, 1.0f);  // 史诗（蓝）
        case 6: return ImVec4(0.85f, 0.45f, 1.00f, 1.0f);  // 传奇（紫）
        case 7: return ImVec4(0.60f, 0.60f, 0.60f, 1.0f);  // 破损
        case 9: return ImVec4(1.00f, 0.65f, 0.25f, 1.0f);  // 圣物
        case 0xB: return ImVec4(1.00f, 0.80f, 0.30f, 1.0f);
        case 0xD: return ImVec4(1.00f, 0.70f, 0.30f, 1.0f);
        default: return ImVec4(0.82f, 0.82f, 0.82f, 1.0f);
    }
}

// ---------------------------------------------------------------- 搜索

static char lowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

static bool containsCI(const std::string& hay, const char* needle) {
    const size_t n = strlen(needle);
    if (n == 0) return true;
    if (hay.size() < n) return false;
    for (size_t i = 0; i + n <= hay.size(); ++i) {
        size_t k = 0;
        while (k < n && lowerAscii(hay[i + k]) == lowerAscii(needle[k])) ++k;
        if (k == n) return true;
    }
    return false;
}

// 类型过滤的取值：baseRecord 里 items/ 之后的第二段目录（swords1h / melee2h / chest ...）。
// 数据驱动，不维护"路径 → 中文名"的映射表。
static std::string typeKeyOf(const ItemRecord& it) {
    static const char kPrefix[] = "records/items/";
    const std::string& p = it.baseRecord;
    const size_t a = p.find(kPrefix);
    if (a == std::string::npos) return std::string("其他");
    const size_t b = a + sizeof(kPrefix) - 1;
    const size_t s1 = p.find('/', b);
    if (s1 == std::string::npos) return p.substr(b);
    const size_t b2 = s1 + 1;
    const size_t s2 = p.find('/', b2);
    if (s2 == std::string::npos) return p.substr(b2);
    return p.substr(b2, s2 - b2);
}

// 从一行属性文本里取出"当前数值/数值区间"。
//   "69-113 物理伤害"        → [69, 113]   （区间：与筛选范围有交集即命中）
//   "+134% 流血伤害 [131-151]" → [134, 134]  （中括号是浮动范围提示，不算当前值）
//   "-20% 火焰抗性"          → [-20, -20]   （支持负值：装备可能减属性）
//   "每秒攻击 1.93 次"        → [1.93, 1.93]（支持小数）
// 返回 false 表示这一行没有数字（只有文字）。
static bool parseLineValue(const std::string& s, double& lo, double& hi) {
    // 中括号及其后面的浮动范围提示不参与比较
    const size_t cut = s.find('[');
    const std::string t = (cut == std::string::npos) ? s : s.substr(0, cut);

    size_t i = 0;
    while (i < t.size() && !(t[i] >= '0' && t[i] <= '9')) ++i;
    if (i >= t.size()) return false;

    // 首个数字前若紧跟 '-'，视为负值
    const bool neg = (i > 0 && t[i - 1] == '-');

    size_t j = i;
    while (j < t.size() && ((t[j] >= '0' && t[j] <= '9') || t[j] == '.')) ++j;
    double a = atof(t.c_str() + i);
    if (neg) a = -a;

    // "-数字" 紧跟其后 → 区间（如 69-113）
    if (j < t.size() && t[j] == '-' && j + 1 < t.size() && t[j + 1] >= '0' && t[j + 1] <= '9') {
        size_t m = j + 1;
        while (m < t.size() && ((t[m] >= '0' && t[m] <= '9') || t[m] == '.')) ++m;
        const double b = atof(t.c_str() + j + 1);
        lo = (a < b) ? a : b;
        hi = (a < b) ? b : a;
        return true;
    }
    lo = a;
    hi = a;
    return true;
}

// ---- 搜索状态（对齐 iagd ItemSearchRequest 里我们能支撑的部分）
static char g_search[160] = "";
static char g_statName[80] = "";
static const int kStatMinDefault = -999999;   // 下限默认值（不启用数值过滤）
static const int kStatMaxDefault = 999999;    // 上限默认值
static int g_statMin = kStatMinDefault;
static int g_statMax = kStatMaxDefault;
// 界面显示用：空 = 用默认值（不启用该侧边界）
static char g_statMinText[16] = "";
static char g_statMaxText[16] = "";
static int g_typeFilter = 0;                            // 0=全部，>0 为类型表下标+1
static bool g_rar[5] = {true, true, true, true, true};  // 普通/魔法/稀有/史诗/传奇
static int g_levelMin = 1;
static int g_levelMax = 100;
static int g_sort = 0;  // 0=等级降序 1=等级升序 2=名称 3=最近入库

// 稀有度 → g_rar 下标
static int rarityIndex(const ItemRecord& it) {
    switch (rarityOf(it)) {
        case 3: return 1;
        case 4: return 2;
        case 5: return 3;
        case 6: return 4;
        default: return 0;
    }
}

// 关键词：空格分词，全部命中才算。范围 = 显示名 + 各条记录路径 + 每一行属性文本
static bool textMatchesAll(const ItemRecord& it) {
    if (!g_search[0]) return true;
    std::string hay = it.name;
    hay += '\n';
    hay += it.baseRecord;
    hay += '\n';
    hay += it.prefixRecord;
    hay += '\n';
    hay += it.suffixRecord;
    hay += '\n';
    for (const auto& l : it.lines) {
        hay += l.text;
        hay += '\n';
    }
    for (const char* s = g_search; *s;) {
        while (*s == ' ') ++s;
        if (!*s) break;
        const char* e = s;
        while (*e && *e != ' ') ++e;
        const std::string tok(s, e - s);
        if (!containsCI(hay, tok.c_str())) return false;
        s = e;
    }
    return true;
}

// 属性数值门槛：同一行既要含关键词，数值又要 ≥ g_statMin（g_statMin<=0 时只看关键词）
static bool statMatches(const ItemRecord& it) {
    if (!g_statName[0]) return true;
    // 上下限仍是默认值 → 不做数值过滤，只按关键词
    const bool rangeActive = (g_statMin != kStatMinDefault) || (g_statMax != kStatMaxDefault);

    for (const auto& l : it.lines) {
        const std::string clean = gdStripColorCodes(l.text);
        if (!containsCI(clean, g_statName)) continue;
        if (!rangeActive) return true;

        double lo = 0, hi = 0;
        if (!parseLineValue(clean, lo, hi)) continue;   // 这一行没有数字 → 无法比较，跳过
        // 区间**有交集**即命中：[lo,hi] 与 [下限,上限] 相交
        //   单值时退化为 下限 <= v <= 上限
        if (lo <= (double)g_statMax && hi >= (double)g_statMin) return true;
    }
    return false;
}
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

// ---------------------------------------------------------------- 面板
// ---- 性能统计（压力测试用）：只计时、不改行为。每 300 帧汇总一行 PERF。
enum {
    kPerfSnapshot,
    kPerfTypes,
    kPerfFilter,
    kPerfSort,
    kPerfList,
    kPerfDetail,
    kPerfTotal,
    kPerfCount
};
static uint64_t g_perfSum[kPerfCount];
static uint64_t g_perfMax[kPerfCount];
static uint32_t g_perfFrames = 0;

static void perfTick(int slot, uint64_t us) {
    g_perfSum[slot] += us;
    if (us > g_perfMax[slot]) g_perfMax[slot] = us;
}
static void perfFlush(size_t all, size_t matched, uint64_t frameUs);

// 一栏装备详情：栏头两个按钮（固定 / 取回）+ 图标 + 逐行文本
static void drawDetailPane(const ItemRecord* it, int side) {
    if (!it) {
        ImGui::TextDisabled("（没有可显示的物品）");
        ImGui::TextDisabled("把装备拖进共享仓库最后一页，它就会被收进来。");
        return;
    }

    // 复选框：勾上 = 固定这一栏的装备（会顶掉之前固定那件，全局只保留一个）
    bool pinnedHere = (g_pinned == (int)it->id) && (g_pinnedSide == side);
    if (ImGui::Checkbox("固定", &pinnedHere)) {
        if (pinnedHere) {
            g_pinned = (int)it->id;
            g_pinnedSide = side;
        } else {
            g_pinned = -1;
            g_pinnedSide = -1;
            g_selected = (int)it->id;   // 取消后这件继续显示
        }
    }
    ImGui::SameLine(0.0f, 28.0f);   // 与复选框拉开距离，避免误点
    if (ImGui::Button("取回", ImVec2(96, 0))) requestInsert(it->id);
    ImGui::Separator();

    auto iconIt = g_icons.find(it->id);
    if (iconIt != g_icons.end() && iconIt->second.srv) {
        const float maxW = 72.0f, maxH = 96.0f;
        const float w = (float)iconIt->second.w;
        const float h = (float)iconIt->second.h;
        float scale = 1.0f;
        if (w > 0 && h > 0) scale = std::min(maxW / w, maxH / h);
        ImGui::Image((ImTextureID)(intptr_t)iconIt->second.srv, ImVec2(w * scale, h * scale));
        ImGui::SameLine();
    } else {
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImVec2 q(p.x + 56.0f, p.y + 56.0f);
        ImU32 col = ImGui::ColorConvertFloat4ToU32(colorForClass(rarityOf(*it)));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, q, col, 8.0f);
        dl->AddRect(p, q, IM_COL32(0, 0, 0, 140), 8.0f);
        ImGui::Dummy(ImVec2(56.0f, 56.0f));
        ImGui::SameLine();
    }
    ImGui::BeginGroup();
    for (const auto& l : it->lines) {
        if (gdStripColorCodes(l.text).empty()) {
            ImGui::Spacing();
            continue;
        }
        drawGameText(l.text, colorForClass(l.cls));   // 按 ^X 逐段上色
    }
    ImGui::EndGroup();
}
// ---------------------------------------------------------------- 过滤管线
// 面板每帧都跑三段：收集类型表 → 过滤 → 排序。抽成函数是为了让压测（runBench）
// 跑的就是面板本身这份代码，避免"测的和用的不是一套"。
static void collectTypes(const std::vector<ItemRecord>& items, std::vector<std::string>& types) {
    types.clear();
    for (const auto& it : items) {
        std::string k = typeKeyOf(it);
        if (std::find(types.begin(), types.end(), k) == types.end()) types.push_back(k);
    }
    std::sort(types.begin(), types.end());
}

static void filterView(const std::vector<ItemRecord>& items, const std::vector<std::string>& types,
                       std::vector<const ItemRecord*>& view) {
    bool allRar = true;
    for (bool b : g_rar)
        if (!b) allRar = false;

    view.clear();
    view.reserve(items.size());
    for (const auto& it : items) {
        if ((int)it.level < g_levelMin || (int)it.level > g_levelMax) continue;
        if (!allRar && !g_rar[rarityIndex(it)]) continue;
        if (g_typeFilter > 0 && typeKeyOf(it) != types[(size_t)g_typeFilter - 1]) continue;
        if (!textMatchesAll(it)) continue;
        if (!statMatches(it)) continue;
        view.push_back(&it);
    }
}

static void sortView(std::vector<const ItemRecord*>& view) {
    if (g_sort == 0)          // 等级降序
        std::sort(view.begin(), view.end(), [](const ItemRecord* a, const ItemRecord* b) {
            if (a->level != b->level) return a->level > b->level;
            return a->id > b->id;
        });
    else if (g_sort == 1)     // 等级升序
        std::sort(view.begin(), view.end(), [](const ItemRecord* a, const ItemRecord* b) {
            if (a->level != b->level) return a->level < b->level;
            return a->id > b->id;
        });
    else if (g_sort == 2)     // 名称
        std::sort(view.begin(), view.end(),
                  [](const ItemRecord* a, const ItemRecord* b) { return a->name < b->name; });
    else                      // 最近入库
        std::sort(view.begin(), view.end(),
                  [](const ItemRecord* a, const ItemRecord* b) { return a->id > b->id; });
}

static void drawPanel() {
    const uint64_t tPanel = gdia::nowUs();
    const uint64_t tSnap = gdia::nowUs();
    const auto items = snapshot();
    perfTick(kPerfSnapshot, gdia::nowUs() - tSnap);

    // 固定全屏：不要标题栏（不能拖动）、不可移动/缩放/折叠
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize, ImGuiCond_Always);
    ImGui::Begin("GD 装备助手 (GDIA)", &g_visible,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    {
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        g_panelRect.left = (LONG)wp.x;
        g_panelRect.top = (LONG)wp.y;
        g_panelRect.right = (LONG)(wp.x + ws.x);
        g_panelRect.bottom = (LONG)(wp.y + ws.y);
    }

    ImGui::TextColored(ImVec4(0.5f, 1.0f, 0.5f, 1.0f), "库存 %zu 件 · 本次取回 %ld 件 · 待回填 %zu",
                       items.size(), g_returned, pendingInsertCount());
    ImGui::SameLine(0.0f, 20.0f);
    ImGui::TextDisabled("引擎%s · 收货页 = 共享仓库最后一页 · 点「取回」后关面板并打开共享仓库即写入",
                        g_engine ? "就绪" : "等待中");
    ImGui::Separator();

    // 类型表：从库存的记录路径动态收集（无映射表）
    std::vector<std::string> types;
    const uint64_t tTypes = gdia::nowUs();
    collectTypes(items, types);
    perfTick(kPerfTypes, gdia::nowUs() - tTypes);

    // 第 1 行：关键词 + 等级区间 + 排序 + 清除
    ImGui::SetNextItemWidth(380.0f);
    ImGui::InputTextWithHint("##search", "关键词（空格分词，需全部命中：名称/词缀/属性/路径）", g_search,
                             sizeof(g_search));
    ImGui::SameLine();
    ImGui::TextUnformatted("等级");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    ImGui::InputInt("##lmin", &g_levelMin, 0, 0);
    ImGui::SameLine();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    ImGui::InputInt("##lmax", &g_levelMax, 0, 0);
    ImGui::SameLine(0.0f, 20.0f);
    ImGui::TextUnformatted("排序");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f);
    const char* kSorts[] = {"等级降序", "等级升序", "名称", "最近入库"};
    ImGui::Combo("##sort", &g_sort, kSorts, 4);
    ImGui::SameLine(0.0f, 20.0f);
    if (ImGui::Button("清除条件")) {
        g_search[0] = 0;
        g_statName[0] = 0;
        g_statMin = kStatMinDefault;
        g_statMax = kStatMaxDefault;
        g_statMinText[0] = 0;
        g_statMaxText[0] = 0;
        g_typeFilter = 0;
        g_levelMin = 1;
        g_levelMax = 100;
        for (bool& b : g_rar) b = true;
    }

    // 第 2 行：稀有度 + 类型
    const char* kRarNames[] = {"普通", "魔法", "稀有", "史诗", "传奇"};
    for (int i = 0; i < 5; ++i) {
        if (i) ImGui::SameLine();
        ImGui::Checkbox(kRarNames[i], &g_rar[i]);
    }
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextUnformatted("类型");
    ImGui::SameLine();
    std::vector<const char*> typeLabels;
    typeLabels.reserve(types.size() + 1);
    typeLabels.push_back("全部");
    for (const auto& s : types) typeLabels.push_back(s.c_str());
    ImGui::SetNextItemWidth(140.0f);
    if (g_typeFilter >= (int)typeLabels.size()) g_typeFilter = 0;
    ImGui::Combo("##type", &g_typeFilter, typeLabels.data(), (int)typeLabels.size());

    // 第 3 行：属性数值门槛
    ImGui::TextUnformatted("属性含");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.0f);
    ImGui::InputTextWithHint("##stat", "如 物理伤害", g_statName, sizeof(g_statName));
    ImGui::SameLine();
    ImGui::TextUnformatted("数值");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f);
    if (ImGui::InputTextWithHint("##statmin", "下限", g_statMinText, sizeof(g_statMinText),
                                 ImGuiInputTextFlags_CharsDecimal))
        g_statMin = g_statMinText[0] ? atoi(g_statMinText) : kStatMinDefault;
    ImGui::SameLine();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f);
    if (ImGui::InputTextWithHint("##statmax", "上限", g_statMaxText, sizeof(g_statMaxText),
                                 ImGuiInputTextFlags_CharsDecimal))
        g_statMax = g_statMaxText[0] ? atoi(g_statMaxText) : kStatMaxDefault;
    // 两侧都显式填写且填反 → 交换（只有一侧为空时不判断）
    if (g_statMinText[0] && g_statMaxText[0] && g_statMin > g_statMax) {
        const int tmp = g_statMin;
        g_statMin = g_statMax;
        g_statMax = tmp;
        char tmpText[16];
        memcpy(tmpText, g_statMinText, sizeof(tmpText));
        memcpy(g_statMinText, g_statMaxText, sizeof(g_statMinText));
        memcpy(g_statMaxText, tmpText, sizeof(g_statMaxText));
    }

    // 应用过滤 + 排序
    std::vector<const ItemRecord*> view;
    const uint64_t tFilter = gdia::nowUs();
    filterView(items, types, view);
    perfTick(kPerfFilter, gdia::nowUs() - tFilter);
    const uint64_t tSort = gdia::nowUs();
    sortView(view);
    perfTick(kPerfSort, gdia::nowUs() - tSort);

    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextDisabled("匹配 %zu / %zu", view.size(), items.size());
    ImGui::Separator();

    const ItemRecord* sel = nullptr;
    for (const auto* it : view)
        if ((int)it->id == g_selected) sel = it;
    if (!sel && !view.empty()) {
        sel = view.front();
        g_selected = (int)sel->id;
    }

    // ---- 固定件：从**全部库存**里找（即使被当前搜索过滤掉，对比参照也要保留在栏里）
    const ItemRecord* pinned = nullptr;
    if (g_pinned > 0) {
        for (const auto& it : items)
            if ((int)it.id == g_pinned) pinned = &it;
        if (!pinned) {   // 已被取回/删除 → 清掉固定状态
            g_pinned = -1;
            g_pinnedSide = -1;
        }
    }
    if (pinned && g_pinnedSide < 0) g_pinnedSide = 0;

    // 左：结果列表
    const uint64_t tList = gdia::nowUs();
    ImGui::BeginChild("list", ImVec2(420, -34), true);
    if (view.empty()) {
        ImGui::TextDisabled(items.empty() ? "（空）把装备拖进共享仓库最后一页试试" : "（没有匹配的装备）");
    } else {
        for (const auto* it : view) {
            ImGui::PushID((int)it->id);
            const std::string clean = gdStripColorCodes(it->name);
            char label[300];
            snprintf(label, sizeof(label), "Lv%-3u %s%s", it->level, clean.c_str(),
                     (g_pinned == (int)it->id) ? "  [已固定]" : "");
            ImGui::PushStyleColor(ImGuiCol_Text, colorForClass(rarityOf(*it)));
            if (ImGui::Selectable(label, g_selected == (int)it->id)) {
                // 点中的是固定件 → 忽略（不会取消固定、也不切换另一栏）
                if (g_pinned != (int)it->id) g_selected = (int)it->id;
            }
            ImGui::PopStyleColor();
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    perfTick(kPerfList, gdia::nowUs() - tList);
    ImGui::SameLine();

    const uint64_t tDetail = gdia::nowUs();
    // 右：详情。只有"固定件与当前选中不是同一件"时才分两栏——
    // 否则同一件装备会被显示两遍（且两个勾选框都像是"已固定"）。
    const ItemRecord* single = sel ? sel : pinned;
    const bool compare = pinned && single && (pinned->id != single->id);
    if (compare) {
        const float half =
            (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        const ItemRecord* leftIt = (g_pinnedSide == 0) ? pinned : sel;
        const ItemRecord* rightIt = (g_pinnedSide == 0) ? sel : pinned;
        ImGui::BeginChild("detailL", ImVec2(half, -34), true);
        drawDetailPane(leftIt, 0);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("detailR", ImVec2(0, -34), true);
        drawDetailPane(rightIt, 1);
        ImGui::EndChild();
    } else {
        ImGui::BeginChild("detail", ImVec2(0, -34), true);
        // 单栏时把 side 传固定件所在侧，勾选框状态才正确
        drawDetailPane(single, (pinned && g_pinnedSide >= 0) ? g_pinnedSide : 0);
        ImGui::EndChild();
    }
    perfTick(kPerfDetail, gdia::nowUs() - tDetail);
    ImGui::End();

    perfTick(kPerfTotal, gdia::nowUs() - tPanel);
    perfFlush(items.size(), view.size(), gdia::nowUs() - tPanel);
}

// 每 300 帧输出一行汇总（均值和峰值），慢帧单独打一条。
// 只读当前搜索状态，方便把数字和"当时搜的是什么"对上。
static void perfFlush(size_t all, size_t matched, uint64_t frameUs) {
    if (frameUs > 8000) {
        logf("PERF 慢帧 %.1f ms | 全部=%zu 匹配=%zu 关键词=\"%s\" 属性=\"%s\"", frameUs / 1000.0, all,
             matched, g_search, g_statName);
    }
    if (++g_perfFrames < 300) return;
    logf("PERF 面板 %u 帧 | 全部=%zu 匹配=%zu 关键词=\"%s\" 属性=\"%s\" 值=%d~%d 类型=%d 排序=%d",
         g_perfFrames, all, matched, g_search, g_statName, g_statMin, g_statMax, g_typeFilter, g_sort);
    logf("PERF 均值 µs snapshot=%.0f 类型表=%.0f 过滤=%.0f 排序=%.0f 列表=%.0f 详情=%.0f 合计=%.0f",
         (double)g_perfSum[kPerfSnapshot] / g_perfFrames, (double)g_perfSum[kPerfTypes] / g_perfFrames,
         (double)g_perfSum[kPerfFilter] / g_perfFrames, (double)g_perfSum[kPerfSort] / g_perfFrames,
         (double)g_perfSum[kPerfList] / g_perfFrames, (double)g_perfSum[kPerfDetail] / g_perfFrames,
         (double)g_perfSum[kPerfTotal] / g_perfFrames);
    logf("PERF 峰值 µs snapshot=%llu 类型表=%llu 过滤=%llu 排序=%llu 列表=%llu 详情=%llu 合计=%llu",
         (unsigned long long)g_perfMax[kPerfSnapshot], (unsigned long long)g_perfMax[kPerfTypes],
         (unsigned long long)g_perfMax[kPerfFilter], (unsigned long long)g_perfMax[kPerfSort],
         (unsigned long long)g_perfMax[kPerfList], (unsigned long long)g_perfMax[kPerfDetail],
         (unsigned long long)g_perfMax[kPerfTotal]);
    for (int i = 0; i < kPerfCount; ++i) g_perfSum[i] = g_perfMax[i] = 0;
    g_perfFrames = 0;
}

// ---------------------------------------------------------------- 压测（bench.txt）
// overlay 就绪后跑一次离线基准：用的就是面板那份 snapshot/collectTypes/filterView/
// sortView，不碰 D3D、不需要窗口焦点，结果进日志。跑完把搜索条件恢复成默认。
static void runBenchCase(const char* name, const std::vector<ItemRecord>& items, int rounds) {
    std::vector<std::string> types;
    std::vector<const ItemRecord*> view;
    collectTypes(items, types);   // 预热
    filterView(items, types, view);
    sortView(view);

    uint64_t sum = 0, worst = 0;
    for (int i = 0; i < rounds; ++i) {
        const uint64_t t = gdia::nowUs();
        collectTypes(items, types);
        filterView(items, types, view);
        sortView(view);
        const uint64_t d = gdia::nowUs() - t;
        sum += d;
        if (d > worst) worst = d;
    }
    logf("BENCH 案例=\"%s\" 全部=%zu 匹配=%zu 类型数=%zu | 均值 %.0f µs 峰值 %llu µs（%d 轮）", name,
         items.size(), view.size(), types.size(), (double)sum / rounds,
         (unsigned long long)worst, rounds);
}

static void runBenchSnapshot(const std::vector<ItemRecord>& items, int rounds) {
    uint64_t sum = 0, worst = 0;
    for (int i = 0; i < rounds; ++i) {
        const uint64_t t = gdia::nowUs();
        const std::vector<ItemRecord> copy = snapshot();
        const uint64_t d = gdia::nowUs() - t;
        sum += d;
        if (d > worst) worst = d;
        (void)copy;
    }
    logf("BENCH snapshot 复制 %zu 件 | 均值 %.0f µs 峰值 %llu µs（%d 轮）", items.size(),
         (double)sum / rounds, (unsigned long long)worst, rounds);
}

static void runBench() {
    const std::vector<ItemRecord> items = snapshot();
    if (items.empty()) {
        logf("BENCH 跳过：库存为空");
        return;
    }
    logf("BENCH 开始：库存 %zu 件（bench.txt 触发，仅测 CPU，不画 UI）", items.size());
    const uint64_t tAll = gdia::nowUs();

    // 每组都从"干净条件"开始
    auto reset = [] {
        g_search[0] = 0;
        g_statName[0] = 0;
        g_statMin = kStatMinDefault;
        g_statMax = kStatMaxDefault;
        g_typeFilter = 0;
        g_levelMin = 1;
        g_levelMax = 100;
        g_sort = 0;
        for (bool& b : g_rar) b = true;
    };

    runBenchSnapshot(items, 30);

    reset();
    runBenchCase("全量·等级降序", items, 30);

    reset();
    g_sort = 2;
    runBenchCase("全量·名称排序", items, 30);

    reset();
    snprintf(g_search, sizeof(g_search), "sword");
    runBenchCase("关键词 sword", items, 30);

    reset();
    snprintf(g_search, sizeof(g_search), "物理伤害");
    runBenchCase("关键词 物理伤害", items, 30);

    reset();
    snprintf(g_search, sizeof(g_search), "sword 物理");
    runBenchCase("关键词 sword+物理（多词）", items, 30);

    reset();
    snprintf(g_statName, sizeof(g_statName), "物理伤害");
    g_statMin = 100;
    g_statMax = 999999;
    runBenchCase("属性 物理伤害 100~999999", items, 30);

    reset();
    snprintf(g_search, sizeof(g_search), "sword");
    snprintf(g_statName, sizeof(g_statName), "物理伤害");
    g_statMin = 100;
    g_statMax = 999999;
    runBenchCase("关键词+属性（最重）", items, 30);

    reset();
    {
        std::vector<std::string> types;
        collectTypes(items, types);
        g_typeFilter = types.empty() ? 0 : 1;
    }
    runBenchCase("类型过滤（第 1 个类型）", items, 30);

    // 规模扫描：把库存原地复制成 N 件，看过滤/排序随件数怎么涨（合成数据，只看斜率）
    for (size_t n : {size_t(1200), size_t(2400), size_t(4800), size_t(9600)}) {
        std::vector<ItemRecord> big;
        big.reserve(n);
        while (big.size() < n) {
            for (const auto& it : items) {
                big.push_back(it);
                if (big.size() >= n) break;
            }
        }
        reset();
        snprintf(g_search, sizeof(g_search), "sword");
        runBenchCase("规模扫描·关键词 sword", big, 10);
    }

    reset();
    logf("BENCH 结束：总用时 %.1f ms", (gdia::nowUs() - tAll) / 1000.0);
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

    // 帧间隔（渲染线程视角）：压力测试判断"掉帧"用，不影响渲染
    {
        static uint64_t lastUs = 0;
        static uint64_t sumUs = 0;
        static uint32_t nFrames = 0;
        const uint64_t t = gdia::nowUs();
        if (lastUs) {
            sumUs += t - lastUs;
            if (++nFrames >= 300) {
                const double ms = sumUs / 1000.0 / nFrames;
                logf("PERF 帧间隔 %.2f ms（%.1f fps）面板=%s", ms, ms > 0 ? 1000.0 / ms : 0.0,
                     g_visible ? "开" : "关");
                sumUs = 0;
                nFrames = 0;
            }
        }
        lastUs = t;
    }

    // bench.txt：压测模式，overlay 就绪后跑一次（进程内只跑一次）
    {
        static bool benchRan = false;
        if (!benchRan) {
            benchRan = true;
            if (GetFileAttributesA((storeDir() + "\\bench.txt").c_str()) != INVALID_FILE_ATTRIBUTES)
                runBench();
        }
    }

    // ESC：收起面板（游戏菜单不弹出）
    if (g_requestClosePanel) {
        g_requestClosePanel = 0;
        if (g_panelWanted) {
            g_panelWanted = false;
            logf("ESC → 收起面板（游戏菜单不弹出）");
        }
    }

    // F8：只有进了世界、且共享仓库没打开才允许切换
    {
        static bool f8Held = false;
        const bool down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
        if (down && !f8Held && g_worldAlive) {
            if (g_stashOpen) {
                logf("F8 被忽略：共享仓库打开中（面板保持关闭）");
            } else {
                g_panelWanted = !g_panelWanted;
                logf("F8 → 面板意图=%s", g_panelWanted ? "开" : "关");
            }
        }
        f8Held = down;
    }

    const bool wasVisible = g_visible;
    g_visible = g_panelWanted && (g_worldAlive != 0) && (g_stashOpen == 0);
    g_panelVisible = g_visible ? 1 : 0;

    // 面板可见性切换：收起时取消残留组合并清状态；打开时也清一次，避免显示旧内容
    if (wasVisible != g_visible) {
        imeReset(g_hwnd);
        if (!g_visible) logf("面板收起 → 已清理输入法状态");
    }
    g_wantPause = (g_visible && g_worldAlive) ? 1 : 0;

    loadIconsOnce();
    pumpIcons();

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
        drawPanel();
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