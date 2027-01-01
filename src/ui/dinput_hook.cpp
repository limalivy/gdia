// DirectInput 8A COM 设备输入拦截（鼠标点击/滚轮与键盘过滤），与 Win32 WndProc 独立拆分。
#include "ui/input.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "MinHook.h"

#include "gdia.h"
#include "ui/dinput_filter.h"
#include "ui/internal.h"

namespace gdia {
namespace overlay {
namespace input {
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

struct DirectInputState {
    DiGetDeviceStateFn origGetDeviceState = nullptr;
    DiGetDeviceDataFn origGetDeviceData = nullptr;
    DiGetDeviceStateFn origKbdGetDeviceState = nullptr;
    DiGetDeviceDataFn origKbdGetDeviceData = nullptr;
    std::atomic<void*> mouseDev{nullptr};
    std::atomic<void*> kbdDev{nullptr};
    std::atomic<bool> installed{false};
    std::mutex mu;
    DiDevEntry devTable[16]{};
    size_t devNextSlot = 0;
    dinput::FilterState filter;
};

DirectInputState g_di;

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
        !owner || reinterpret_cast<void*>(owner) != mbi.AllocationBase) {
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
    if (!isPresentAliveForInput() || !runtime::overlayReady() || !runtime::panelVisible()) return false;
    if (runtime::panelBlockMouse()) return true;
    if (HWND hw = boundHwnd()) {
        POINT pt = {};
        if (GetCursorPos(&pt) && ScreenToClient(hw, &pt) && pointInPanel(pt.x, pt.y)) return true;
    }
    return false;
}

bool shouldBlockDiKeyboardNow() {
    if (!isPresentAliveForInput() || !runtime::overlayReady() || !runtime::panelVisible()) return false;
    return runtime::panelBlockKeyboard() || shouldBlockDiMouseNow();
}

void registerDiDeviceLocked(void* dev, DiDevKind kind) {
    if (!dev || kind == DiDevKind::Unknown) return;
    if (kind == DiDevKind::Mouse) g_di.mouseDev.store(dev, std::memory_order_relaxed);
    else if (kind == DiDevKind::Keyboard) g_di.kbdDev.store(dev, std::memory_order_relaxed);
    for (auto& e : g_di.devTable) {
        if (e.dev == dev) {
            e.kind = kind;
            return;
        }
    }
    for (auto& e : g_di.devTable) {
        if (!e.dev) {
            e.dev = dev;
            e.kind = kind;
            return;
        }
    }
    g_di.devTable[g_di.devNextSlot % 16] = {dev, kind};
    ++g_di.devNextSlot;
}

DiDevKind lookupDiDeviceLocked(void* dev) {
    if (!dev) return DiDevKind::Unknown;
    for (const auto& e : g_di.devTable) {
        if (e.dev == dev) return e.kind;
    }
    if (dev == g_di.mouseDev.load(std::memory_order_relaxed)) return DiDevKind::Mouse;
    if (dev == g_di.kbdDev.load(std::memory_order_relaxed)) return DiDevKind::Keyboard;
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

    const bool renderAlive = isPresentAliveForInput();
    // I01：仅在原函数成功返回后按 cbData 登记设备身份
    std::lock_guard<std::mutex> lk(g_di.mu);
    if (cbData == 16 || cbData == 20) {
        registerDiDeviceLocked(dev, DiDevKind::Mouse);
        if (!renderAlive) {
            if (isPresentStalled()) g_di.filter.reset();
            return hr;
        }
        g_di.filter.filterMouseState(cbData, lpvData, shouldBlockDiMouseNow());
    } else if (cbData == 256) {
        registerDiDeviceLocked(dev, DiDevKind::Keyboard);
        if (!renderAlive) {
            if (isPresentStalled()) g_di.filter.reset();
            return hr;
        }
        g_di.filter.filterKeyboardState(cbData, lpvData, runtime::overlayReady() && runtime::panelVisible(),
                                        shouldBlockDiKeyboardNow());
    }
    return hr;
}

HRESULT WINAPI hkDiGetDeviceState(void* dev, DWORD cbData, LPVOID lpvData) {
    return hkDiGetDeviceStateCommon(g_di.origGetDeviceState, dev, cbData, lpvData);
}

HRESULT WINAPI hkDiKbdGetDeviceState(void* dev, DWORD cbData, LPVOID lpvData) {
    return hkDiGetDeviceStateCommon(g_di.origKbdGetDeviceState, dev, cbData, lpvData);
}

HRESULT WINAPI hkDiGetDeviceDataCommon(DiGetDeviceDataFn orig, void* dev, DWORD cbObjectData, LPVOID rgdod,
                                       LPDWORD pdwInOut, DWORD dwFlags, DiDevKind hintKind = DiDevKind::Unknown) {
    // 始终先调用原函数排空 DirectInput 驱动缓冲，防止关闭面板后积压点击瞬间回放
    const HRESULT hr = orig(dev, cbObjectData, rgdod, pdwInOut, dwFlags);
    if (FAILED(hr) || !pdwInOut || cbObjectData != sizeof(dinput::ObjectData)) return hr;

    DiDevKind kind = DiDevKind::Unknown;
    {
        std::lock_guard<std::mutex> lk(g_di.mu);
        kind = lookupDiDeviceLocked(dev);
    }
    if (kind == DiDevKind::Unknown) {
        kind = probeDiDeviceKind(dev);
        if (kind == DiDevKind::Unknown && hintKind != DiDevKind::Unknown) kind = hintKind;
        if (kind != DiDevKind::Unknown) {
            std::lock_guard<std::mutex> lk(g_di.mu);
            registerDiDeviceLocked(dev, kind);
        }
    }

    const DWORD count = *pdwInOut;
    const bool peek = (dwFlags & dinput::kDigddPeek) != 0;
    auto* items = static_cast<dinput::ObjectData*>(rgdod);

    const bool renderAlive = isPresentAliveForInput();
    std::lock_guard<std::mutex> lk(g_di.mu);
    if (!renderAlive) {
        if (isPresentStalled()) g_di.filter.reset();
        return hr;
    }
    if (kind == DiDevKind::Mouse) {
        const bool blockMouse = shouldBlockDiMouseNow();
        if (items && count > 0) {
            *pdwInOut = g_di.filter.filterMouseData(items, count, blockMouse, peek);
        }
        if (blockMouse && hr == kDiBufferOverflow) return S_OK;
    } else if (kind == DiDevKind::Keyboard) {
        const bool visible = runtime::overlayReady() && runtime::panelVisible();
        const bool blockKbd = shouldBlockDiKeyboardNow();
        if (items && count > 0) {
            *pdwInOut = g_di.filter.filterKeyboardData(items, count, visible, blockKbd, peek);
        }
        if (blockKbd && hr == kDiBufferOverflow) return S_OK;
    }
    return hr;
}

HRESULT WINAPI hkDiGetDeviceData(void* dev, DWORD cbObjectData, LPVOID rgdod, LPDWORD pdwInOut, DWORD dwFlags) {
    return hkDiGetDeviceDataCommon(g_di.origGetDeviceData, dev, cbObjectData, rgdod, pdwInOut, dwFlags);
}

HRESULT WINAPI hkDiKbdGetDeviceData(void* dev, DWORD cbObjectData, LPVOID rgdod, LPDWORD pdwInOut, DWORD dwFlags) {
    return hkDiGetDeviceDataCommon(g_di.origKbdGetDeviceData, dev, cbObjectData, rgdod, pdwInOut, dwFlags,
                                   DiDevKind::Keyboard);
}

void releaseCom(void* obj) {
    if (!obj) return;
    void** vt = *reinterpret_cast<void***>(obj);
    reinterpret_cast<ComReleaseFn>(vt[kDiSlotRelease])(obj);
}

}  // namespace

bool installDirectInputHooks() {
    if (g_di.installed.load(std::memory_order_acquire)) return true;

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

    if (!hookPair(targetState, targetData, reinterpret_cast<void*>(hkDiGetDeviceState),
                  reinterpret_cast<void*>(hkDiGetDeviceData),
                  reinterpret_cast<void**>(&g_di.origGetDeviceState),
                  reinterpret_cast<void**>(&g_di.origGetDeviceData))) {
        logf("WARN DirectInput8 MinHook 挂载失败（%s!%p / %s!%p）", modState, targetState, modData, targetData);
        return false;
    }

    // I01：独立检查键鼠各自方法地址，兼容只共享 GetDeviceState 或只共享 GetDeviceData 的封装层
    bool kbdStateHooked = (kbdState == targetState);
    bool kbdDataHooked = (kbdData == targetData);
    if (!kbdStateHooked && kbdState && addrInValidExecModule(kbdState, nullptr, 0)) {
        kbdStateHooked = hookOne(kbdState, reinterpret_cast<void*>(hkDiKbdGetDeviceState),
                                 reinterpret_cast<void**>(&g_di.origKbdGetDeviceState));
    }
    if (!kbdDataHooked && kbdData && addrInValidExecModule(kbdData, nullptr, 0)) {
        kbdDataHooked = hookOne(kbdData, reinterpret_cast<void*>(hkDiKbdGetDeviceData),
                                reinterpret_cast<void**>(&g_di.origKbdGetDeviceData));
    }
    const bool kbdHooked = kbdStateHooked && kbdDataHooked;

    g_di.installed.store(true, std::memory_order_release);
    logf("DINPUT8 输入拦截就绪（state=%s!%p data=%s!%p 键鼠共享虚表=%d 键盘拦截=%d）",
         modState, targetState, modData, targetData, sameKbdVtable ? 1 : 0, kbdHooked ? 1 : 0);
    return true;
}

void resetDirectInputFilter() {
    std::lock_guard<std::mutex> lk(g_di.mu);
    g_di.filter.reset();
}

}  // namespace input
}  // namespace overlay
}  // namespace gdia
