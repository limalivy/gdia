// 窗口过程与队列层输入：面板可见时把鼠标/键盘/ESC 从游戏手里截下来喂给 ImGui。
#include "ui/input.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "MinHook.h"
#include "imgui.h"
#include "imgui_internal.h"

#include "gdia.h"
#include "ui/dinput_filter.h"
#include "ui/ime.h"
#include "ui/input_gate.h"
#include "ui/internal.h"
#include "ui/overlay_diag.h"

// imgui 的头文件里刻意把这条声明放进了 #if 0（避免拖入 <windows.h>），
// 官方注释要求使用方自己复制一份声明：
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam,
                                                             LPARAM lParam);

namespace gdia {
namespace overlay {

namespace {
void feedInputChar(unsigned int wp, bool imeChar);
std::wstring g_imeEcho;
size_t g_echoPos[2]{};  // WM_CHAR 与 WM_IME_CHAR 可能各自回显一次
uint64_t g_echoUntil = 0;
}

bool pointInPanel(int x, int y) {
    return x >= g_panelRect.left && x < g_panelRect.right && y >= g_panelRect.top &&
           y < g_panelRect.bottom;
}

void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_ready || !isGameMessageContext(hwnd)) return;
    if (msg == WM_KILLFOCUS) {
        if (ImGui::GetIO().WantTextInput || ime::active() || imeComposing())
            logf("FOCUS 帧=%d 输入期间窗口失焦 输入法组合=%d", ImGui::GetFrameCount(), imeComposing());
        ime::reset(hwnd);
    }
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        g_imeEcho.clear();
        if (wp == VK_ESCAPE) {
            if (lp & 0x40000000) return;
            if (ime::active() || imeComposing()) {
                ime::reset(hwnd);
                (void)inputGate().consumeEscape();
                return;
            }
            inputGate().requestEscape();
        }
    }

    // WM_CHAR 不交给后端：它会按 ANSI 窗口把 wParam 截成单字节（ASCII 正常、中文变 ?）
    if (msg == WM_CHAR || msg == WM_IME_CHAR) {
        // 刚由组合串提交过 → 这批字节是同一批文本，跳过以免重复
        feedInputChar((unsigned int)wp, msg == WM_IME_CHAR);
        return;
    }
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
}

namespace input {
namespace {

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_ready && isGameMessageContext(hwnd)) {
#ifdef GDIB_OVERLAY_DIAGNOSTICS
        if (msg == WM_KILLFOCUS) diag::m.focusLost.add();
        if (msg == WM_SETFOCUS) diag::m.focusGained.add();
        if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wp == VK_F8 && !(lp & 0x40000000))
            diag::m.windowF8.add();
#endif
        if (!g_visible && ime::isFullscreenSuppressed()) {
            LRESULT imeOut = 0;
            if (ime::handleSuppressedMessage(hwnd, msg, wp, lp, g_origWndProc, imeOut)) return imeOut;
        }
    }
    if (g_ready && g_visible && isGameMessageContext(hwnd)) {
        // 输入法消息先交给 ime（它自己决定是否消费）
        LRESULT imeOut = 0;
        if (ime::handleMessage(hwnd, msg, wp, lp, g_origWndProc, imeOut)) return imeOut;

        feedMessage(hwnd, msg, wp, lp);
        if (msg == WM_IME_CHAR || msg == WM_CHAR) {
            GDIB_DIAG(diag::m.windowKey.add());
            return 1;
        }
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
            if (io.WantCaptureMouse || pointInPanel(x, y)) {
                GDIB_DIAG(diag::m.windowMouse.add());
                return 1;
            }
        }
        // 面板开着时 ESC 不传给游戏；交给渲染帧按「IME组合 → 弹窗 → 主面板」逐层消费
        if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP) &&
            wp == VK_ESCAPE) {
            GDIB_DIAG(diag::m.windowKey.add());
            return 1;
        }
        if (io.WantCaptureKeyboard &&
            (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP)) {
            GDIB_DIAG(diag::m.windowKey.add());
            return 1;
        }
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, wp, lp);
}

}  // namespace

WNDPROC install(HWND hwnd) {
    return (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)wndProc);
}

namespace {

// Windows 标准 DirectInput 8A COM 定义（自 DirectX 8 起冻结不变，不依赖任何游戏符号或 SDK 头文件）
constexpr DWORD kDirectInputVersion = 0x0800;
constexpr GUID kIidDirectInput8A = {
    0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}};
constexpr GUID kGuidSysMouse = {
    0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr GUID kGuidSysKeyboard = {
    0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};

constexpr int kDiSlotRelease = 2;
constexpr int kDiSlotCreateDevice = 3;
constexpr int kDiDevSlotGetDeviceState = 9;  // +0x48
constexpr int kDiDevSlotGetDeviceData = 10;  // +0x50
constexpr int kDiDevSlotGetDeviceInfo = 15;  // +0x78
constexpr HRESULT kDiBufferOverflow = 1;     // DI_BUFFEROVERFLOW
constexpr DWORD kDi8DevTypeMouse = 0x12;     // DI8DEVTYPE_MOUSE
constexpr DWORD kDi8DevTypeKeyboard = 0x13;  // DI8DEVTYPE_KEYBOARD

// 与 Windows <dinput.h> 的 DIDEVICEINSTANCEA 完全一致（自 DirectX 8 起冻结为 580 字节）
struct DiDeviceInstanceA {
    DWORD dwSize;
    GUID guidInstance;
    GUID guidProduct;
    DWORD dwDevType;
    char tszInstanceName[260];
    char tszProductName[260];
    GUID guidFFDriver;
    WORD wUsagePage;
    WORD wUsage;
};
static_assert(sizeof(DiDeviceInstanceA) == 580, "DIDEVICEINSTANCEA 必须为 580 字节");

using DirectInput8CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, void*);
using ComReleaseFn = ULONG(WINAPI*)(void*);
using DiCreateDeviceFn = HRESULT(WINAPI*)(void*, REFGUID, void**, void*);
using DiGetDeviceStateFn = HRESULT(WINAPI*)(void*, DWORD, LPVOID);
using DiGetDeviceDataFn = HRESULT(WINAPI*)(void*, DWORD, LPVOID, LPDWORD, DWORD);
using DiGetDeviceInfoFn = HRESULT(WINAPI*)(void*, DiDeviceInstanceA*);

enum class DiDevKind : uint8_t { Unknown = 0, Mouse = 1, Keyboard = 2, Other = 3 };

struct DiDevEntry {
    void* dev = nullptr;
    DiDevKind kind = DiDevKind::Unknown;
};

DiGetDeviceStateFn o_diGetDeviceState = nullptr;
DiGetDeviceDataFn o_diGetDeviceData = nullptr;
DiGetDeviceStateFn o_diKbdGetDeviceState = nullptr;
DiGetDeviceDataFn o_diKbdGetDeviceData = nullptr;
std::atomic<void*> g_diMouseDev{nullptr};
std::atomic<void*> g_diKbdDev{nullptr};
std::atomic<bool> g_diInstalled{false};
std::mutex g_diMu;
DiDevEntry g_diDevTable[16]{};
size_t g_diDevNextSlot = 0;
dinput::FilterState g_diFilter;

// 校验目标地址位于某个已加载 PE 模块的可执行页（兼容原生 dinput8.dll 与 Steam Overlay 等包装层）
bool addrInValidExecModule(const void* addr, char* modNameOut, size_t cap) {
    if (modNameOut && cap > 0) modNameOut[0] = '\0';
    if (!addr) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(addr, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) != 0) return false;
    const DWORD prot = mbi.Protect & 0xFF;
    if (prot != PAGE_EXECUTE && prot != PAGE_EXECUTE_READ && prot != PAGE_EXECUTE_READWRITE &&
        prot != PAGE_EXECUTE_WRITECOPY) {
        return false;
    }
    const unsigned char b = *static_cast<const unsigned char*>(addr);
    if (b == 0x00 || b == 0xCC) return false;
    HMODULE owner = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCSTR>(addr), &owner) ||
        !owner || (void*)owner != mbi.AllocationBase) {
        return false;
    }
    if (modNameOut && cap > 0) {
        char path[MAX_PATH] = {};
        if (GetModuleFileNameA(owner, path, MAX_PATH) > 0) {
            const char* base = std::strrchr(path, '\\');
            base = base ? (base + 1) : path;
            std::snprintf(modNameOut, cap, "%s", base);
        }
    }
    return true;
}

// 实时判定指针是否位于盒子面板或弹窗上，避免快速移入面板即刻点击产生 1 帧漏点
bool shouldBlockDiMouseNow() {
    if (!g_ready || !g_visible || !g_panelVisible) return false;
    if (g_panelBlockInput != 0) return true;
    if (g_hwnd) {
        POINT pt = {};
        if (GetCursorPos(&pt) && ScreenToClient(g_hwnd, &pt) && pointInPanel(pt.x, pt.y)) return true;
    }
    return false;
}

bool shouldBlockDiKeyboardNow() {
    if (!g_ready || !g_visible || !g_panelVisible) return false;
    return g_panelBlockKeyboard != 0 || shouldBlockDiMouseNow();
}

void registerDiDeviceLocked(void* dev, DiDevKind kind) {
    if (!dev || kind == DiDevKind::Unknown) return;
    if (kind == DiDevKind::Mouse) g_diMouseDev.store(dev, std::memory_order_relaxed);
    else if (kind == DiDevKind::Keyboard) g_diKbdDev.store(dev, std::memory_order_relaxed);
    for (auto& e : g_diDevTable) {
        if (e.dev == dev) {
            e.kind = kind;
            return;
        }
    }
    for (auto& e : g_diDevTable) {
        if (!e.dev) {
            e.dev = dev;
            e.kind = kind;
            return;
        }
    }
    g_diDevTable[g_diDevNextSlot % 16] = {dev, kind};
    ++g_diDevNextSlot;
}

DiDevKind lookupDiDeviceLocked(void* dev) {
    if (!dev) return DiDevKind::Unknown;
    for (const auto& e : g_diDevTable) {
        if (e.dev == dev) return e.kind;
    }
    if (dev == g_diMouseDev.load(std::memory_order_relaxed)) return DiDevKind::Mouse;
    if (dev == g_diKbdDev.load(std::memory_order_relaxed)) return DiDevKind::Keyboard;
    return DiDevKind::Unknown;
}

bool ptrReadable(const void* p, size_t bytes) {
    if (!p || bytes == 0 || reinterpret_cast<uintptr_t>(p) < 0x10000u) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
    const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return end >= reinterpret_cast<uintptr_t>(p) + bytes;
}

// I01：设备首次只走 GetDeviceData（尚未调 GetDeviceState）时，通过标准 COM slot 15 GetDeviceInfo 鉴别类型，
// 仅识别鼠标/键盘，其余手柄等设备标记 Other 绝不误拦。
DiDevKind probeDiDeviceKind(void* dev) {
    if (!ptrReadable(dev, sizeof(void*))) return DiDevKind::Unknown;
    void** vt = *reinterpret_cast<void***>(dev);
    if (!ptrReadable(vt, (kDiDevSlotGetDeviceInfo + 1) * sizeof(void*))) return DiDevKind::Unknown;
    void* infoFn = vt[kDiDevSlotGetDeviceInfo];
    if (!addrInValidExecModule(infoFn, nullptr, 0)) return DiDevKind::Unknown;
    DiDeviceInstanceA inst = {};
    inst.dwSize = sizeof(inst);
    const HRESULT hr = reinterpret_cast<DiGetDeviceInfoFn>(infoFn)(dev, &inst);
    if (FAILED(hr)) return DiDevKind::Unknown;
    const DWORD mainType = inst.dwDevType & 0xFFu;
    if (mainType == kDi8DevTypeMouse) return DiDevKind::Mouse;
    if (mainType == kDi8DevTypeKeyboard) return DiDevKind::Keyboard;
    return DiDevKind::Other;
}

HRESULT WINAPI hkDiGetDeviceStateCommon(DiGetDeviceStateFn orig, void* dev, DWORD cbData, LPVOID lpvData) {
    const HRESULT hr = orig(dev, cbData, lpvData);
    if (FAILED(hr) || !lpvData) return hr;

    // I01：仅在原函数成功返回后按 cbData 登记设备身份
    std::lock_guard<std::mutex> lk(g_diMu);
    if (cbData == 16 || cbData == 20) {
        registerDiDeviceLocked(dev, DiDevKind::Mouse);
        const bool block = shouldBlockDiMouseNow();
        GDIB_DIAG(diag::m.diMouse.add(); if (block) diag::m.diMouseGate.add());
        g_diFilter.filterMouseState(cbData, lpvData, block);
    } else if (cbData == 256) {
        registerDiDeviceLocked(dev, DiDevKind::Keyboard);
        const bool block = shouldBlockDiKeyboardNow();
        GDIB_DIAG(diag::m.diKey.add(); if (block) diag::m.diKeyGate.add());
        g_diFilter.filterKeyboardState(cbData, lpvData, g_ready && g_visible && g_panelVisible, block);
    }
    return hr;
}

HRESULT WINAPI hkDiGetDeviceState(void* dev, DWORD cbData, LPVOID lpvData) {
    return hkDiGetDeviceStateCommon(o_diGetDeviceState, dev, cbData, lpvData);
}

HRESULT WINAPI hkDiKbdGetDeviceState(void* dev, DWORD cbData, LPVOID lpvData) {
    return hkDiGetDeviceStateCommon(o_diKbdGetDeviceState, dev, cbData, lpvData);
}

HRESULT WINAPI hkDiGetDeviceDataCommon(DiGetDeviceDataFn orig, void* dev, DWORD cbObjectData, LPVOID rgdod,
                                       LPDWORD pdwInOut, DWORD dwFlags, DiDevKind hintKind = DiDevKind::Unknown) {
    // 始终先调用原函数排空 DirectInput 驱动缓冲，防止关闭面板后积压点击瞬间回放
    const HRESULT hr = orig(dev, cbObjectData, rgdod, pdwInOut, dwFlags);
    if (FAILED(hr) || !pdwInOut || cbObjectData != sizeof(dinput::ObjectData)) return hr;

    DiDevKind kind = DiDevKind::Unknown;
    {
        std::lock_guard<std::mutex> lk(g_diMu);
        kind = lookupDiDeviceLocked(dev);
    }
    if (kind == DiDevKind::Unknown) {
        kind = probeDiDeviceKind(dev);
        if (kind == DiDevKind::Unknown && hintKind != DiDevKind::Unknown) kind = hintKind;
        if (kind != DiDevKind::Unknown) {
            std::lock_guard<std::mutex> lk(g_diMu);
            registerDiDeviceLocked(dev, kind);
        }
    }

    const DWORD count = *pdwInOut;
    const bool peek = (dwFlags & dinput::kDigddPeek) != 0;
    auto* items = static_cast<dinput::ObjectData*>(rgdod);
    GDIB_DIAG(diag::m.diData.add());

    std::lock_guard<std::mutex> lk(g_diMu);
    if (kind == DiDevKind::Mouse) {
        const bool blockMouse = shouldBlockDiMouseNow();
        if (items && count > 0) {
            *pdwInOut = g_diFilter.filterMouseData(items, count, blockMouse, peek);
            GDIB_DIAG((peek ? diag::m.diPeekRemoved : diag::m.diRemoved).add(count - *pdwInOut));
        }
        if (blockMouse && hr == kDiBufferOverflow) return S_OK;
    } else if (kind == DiDevKind::Keyboard) {
        const bool visible = g_ready && g_visible && g_panelVisible;
        const bool blockKbd = shouldBlockDiKeyboardNow();
        if (items && count > 0) {
            *pdwInOut = g_diFilter.filterKeyboardData(items, count, visible, blockKbd, peek);
            GDIB_DIAG((peek ? diag::m.diPeekRemoved : diag::m.diRemoved).add(count - *pdwInOut));
        }
        if (blockKbd && hr == kDiBufferOverflow) return S_OK;
    }
    return hr;
}

HRESULT WINAPI hkDiGetDeviceData(void* dev, DWORD cbObjectData, LPVOID rgdod, LPDWORD pdwInOut, DWORD dwFlags) {
    return hkDiGetDeviceDataCommon(o_diGetDeviceData, dev, cbObjectData, rgdod, pdwInOut, dwFlags);
}

HRESULT WINAPI hkDiKbdGetDeviceData(void* dev, DWORD cbObjectData, LPVOID rgdod, LPDWORD pdwInOut, DWORD dwFlags) {
    return hkDiGetDeviceDataCommon(o_diKbdGetDeviceData, dev, cbObjectData, rgdod, pdwInOut, dwFlags,
                                   DiDevKind::Keyboard);
}

void releaseCom(void* obj) {
    if (!obj) return;
    void** vt = *reinterpret_cast<void***>(obj);
    reinterpret_cast<ComReleaseFn>(vt[kDiSlotRelease])(obj);
}

}  // namespace

bool installDirectInputHooks() {
    if (g_diInstalled.load(std::memory_order_acquire)) return true;

    HMODULE dinput8 = GetModuleHandleA("dinput8.dll");
    if (!dinput8) {
        logf("WARN DINPUT8 未加载，跳过 DirectInput 输入拦截（鼠标点击可能穿透）");
        return false;
    }
    auto createFn = reinterpret_cast<DirectInput8CreateFn>(GetProcAddress(dinput8, "DirectInput8Create"));
    if (!createFn) {
        logf("WARN 找不到 dinput8.dll!DirectInput8Create，跳过 DirectInput 输入拦截");
        return false;
    }

    void* di = nullptr;
    HRESULT hr = createFn(GetModuleHandleW(nullptr), kDirectInputVersion, kIidDirectInput8A, &di, nullptr);
    if (FAILED(hr) || !di) {
        logf("WARN DirectInput8Create 失败 hr=0x%08lX，跳过 DirectInput 输入拦截", (unsigned long)hr);
        return false;
    }

    void** diVt = *reinterpret_cast<void***>(di);
    auto createDev = reinterpret_cast<DiCreateDeviceFn>(diVt[kDiSlotCreateDevice]);
    void* mouseDev = nullptr;
    void* kbdDev = nullptr;
    const HRESULT hrMouse = createDev(di, kGuidSysMouse, &mouseDev, nullptr);
    const HRESULT hrKbd = createDev(di, kGuidSysKeyboard, &kbdDev, nullptr);

    void* targetState = nullptr;
    void* targetData = nullptr;
    if (SUCCEEDED(hrMouse) && mouseDev) {
        void** vt = *reinterpret_cast<void***>(mouseDev);
        targetState = vt[kDiDevSlotGetDeviceState];
        targetData = vt[kDiDevSlotGetDeviceData];
    }
    void* kbdState = nullptr;
    void* kbdData = nullptr;
    if (SUCCEEDED(hrKbd) && kbdDev) {
        void** kvt = *reinterpret_cast<void***>(kbdDev);
        kbdState = kvt[kDiDevSlotGetDeviceState];
        kbdData = kvt[kDiDevSlotGetDeviceData];
    }
    const bool sameKbdVtable = (kbdState == targetState && kbdData == targetData);

    releaseCom(kbdDev);
    releaseCom(mouseDev);
    releaseCom(di);

    char modState[64] = {};
    char modData[64] = {};
    if (!addrInValidExecModule(targetState, modState, sizeof(modState)) ||
        !addrInValidExecModule(targetData, modData, sizeof(modData))) {
        logf("WARN DirectInput8 虚表槽位校验未通过（state=%p data=%p），放弃挂载", targetState, targetData);
        return false;
    }

    auto hookPair = [](void* fnState, void* fnData, void* detState, void* detData, void** origState,
                       void** origData) -> bool {
        const MH_STATUS c1 = MH_CreateHook(fnState, detState, origState);
        const MH_STATUS c2 = MH_CreateHook(fnData, detData, origData);
        if (c1 != MH_OK || c2 != MH_OK) {
            if (c1 == MH_OK) MH_RemoveHook(fnState);
            if (c2 == MH_OK) MH_RemoveHook(fnData);
            return false;
        }
        const MH_STATUS e1 = MH_EnableHook(fnState);
        const MH_STATUS e2 = MH_EnableHook(fnData);
        if ((e1 != MH_OK && e1 != MH_ERROR_ENABLED) || (e2 != MH_OK && e2 != MH_ERROR_ENABLED)) {
            MH_DisableHook(fnState);
            MH_DisableHook(fnData);
            MH_RemoveHook(fnState);
            MH_RemoveHook(fnData);
            return false;
        }
        return true;
    };

    auto hookOne = [](void* fn, void* detour, void** orig) -> bool {
        const MH_STATUS c = MH_CreateHook(fn, detour, orig);
        if (c != MH_OK) return false;
        const MH_STATUS e = MH_EnableHook(fn);
        if (e != MH_OK && e != MH_ERROR_ENABLED) {
            MH_RemoveHook(fn);
            return false;
        }
        return true;
    };

    if (!hookPair(targetState, targetData, (void*)hkDiGetDeviceState, (void*)hkDiGetDeviceData,
                  (void**)&o_diGetDeviceState, (void**)&o_diGetDeviceData)) {
        logf("WARN DirectInput8 MinHook 挂载失败（%s!%p / %s!%p）", modState, targetState, modData, targetData);
        return false;
    }

    // I01：独立检查键鼠各自方法地址，兼容只共享 GetDeviceState 或只共享 GetDeviceData 的封装层
    bool kbdStateHooked = (kbdState == targetState);
    bool kbdDataHooked = (kbdData == targetData);
    if (!kbdStateHooked && kbdState && addrInValidExecModule(kbdState, nullptr, 0)) {
        kbdStateHooked = hookOne(kbdState, (void*)hkDiKbdGetDeviceState, (void**)&o_diKbdGetDeviceState);
    }
    if (!kbdDataHooked && kbdData && addrInValidExecModule(kbdData, nullptr, 0)) {
        kbdDataHooked = hookOne(kbdData, (void*)hkDiKbdGetDeviceData, (void**)&o_diKbdGetDeviceData);
    }
    const bool kbdHooked = kbdStateHooked && kbdDataHooked;

    g_diInstalled.store(true, std::memory_order_release);
    logf("DINPUT8 输入拦截就绪（state=%s!%p data=%s!%p 键鼠共享虚表=%d 键盘拦截=%d）",
         modState, targetState, modData, targetData, sameKbdVtable ? 1 : 0, kbdHooked ? 1 : 0);
    return true;
}

}  // namespace input

namespace {

std::string g_pendingBytes;
uint64_t g_pendingAt = 0;

bool acpIsDbcs() {
    static int cached = -1;
    if (cached < 0) {
        CPINFO info = {};
        cached = (GetCPInfo(GetACP(), &info) && info.MaxCharSize > 1) ? 1 : 0;
    }
    return cached != 0;
}

void emitChar(wchar_t c, bool imeChar) {
    if (!g_imeEcho.empty()) {
        auto& pos = g_echoPos[imeChar ? 1 : 0];
        if (GetTickCount64() <= g_echoUntil && pos < g_imeEcho.size() && g_imeEcho[pos] == c) {
            ++pos;
            return;
        }
        g_imeEcho.clear();
    }
    ImGui::GetIO().AddInputCharacterUTF16((ImWchar16)c);
}

// ANSI 队列的 WM_CHAR 可按字节投递，先匹配待处理的尾字节，再识别新前导字节。
void feedInputChar(unsigned int wp, bool imeChar) {
    if (wp > 0xFF) {   // 已经是完整码位
        g_pendingBytes.clear();
        emitChar(static_cast<wchar_t>(wp), imeChar);
        return;
    }
    // 组合（拼音）阶段的 ASCII 是按键回显，不是提交的文本
    if ((imeComposing() || ime::active()) && wp >= 0x20 && wp < 0x7F) return;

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
    for (int i = 0; i < n; ++i) emitChar(wbuf[i], imeChar);
}

}  // namespace

void input::resetPanel(HWND hwnd, const char* reason) {
    ime::reset(hwnd);
    auto* ctx = ImGui::GetCurrentContext();
    if (!ctx) return;

    // ESC 按下即收起面板，松开时消息可能只到游戏。不要让 ImGui 在下次打开时继续连发。
    const bool escapeDown = ImGui::GetKeyData(ImGuiKey_Escape)->Down;
    ctx->IO.ClearInputKeys();
    ctx->IO.InputQueueSurrogate = 0;

    // ClearInputKeys 不处理尚未分帧投递的事件。保留鼠标和窗口焦点事件及其原始顺序。
    auto& queue = ctx->InputEventsQueue;
    int kept = 0;
    for (const auto& event : queue) {
        if (event.Type == ImGuiInputEventType_Key || event.Type == ImGuiInputEventType_Text) continue;
        queue[kept++] = event;
    }
    const int dropped = queue.Size - kept;
    queue.resize(kept);
    if (escapeDown || dropped)
        logf("FOCUS 帧=%d 面板键盘重置 原因=%s 重置前ESC按下=%d 清除待处理键盘和文字事件=%d",
             ctx->FrameCount, reason, escapeDown, dropped);
}

void input::resetText() {
    inputGate().markImeEnd();
    g_pendingBytes.clear();
    g_imeEcho.clear();
}

void input::commitImeResult(const std::wstring& text) {
    resetText();
    for (wchar_t c : text) ImGui::GetIO().AddInputCharacterUTF16((ImWchar16)c);
    g_imeEcho = text;
    g_echoPos[0] = g_echoPos[1] = 0;
    g_echoUntil = GetTickCount64() + 150;
}

}  // namespace overlay
}  // namespace gdia
