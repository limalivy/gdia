// d3dcompiler_43.dll 代理（x64）：游戏启动加载 Direct3D11.dll 时由静态导入带入，再把 GDIB.dll 载进本进程。
//
// 为什么选择 d3dcompiler_43.dll：
// 1. 不在 Windows 内核 \KnownDlls 对象目录中（注意：psapi.dll / dxgi.dll 等虽然部分未出现在
//    注册表 KnownDLLs，但会作为传递依赖进入内核 \KnownDlls，导致无法从应用目录加载）。
// 2. 由 Grim Dawn 的 Direct3D11.dll 静态导入（D3DReflect / D3DCompile），而 GDIB 的 D3D11 覆盖层
//    本身也只支持 DX11 路径，Steam 与 GOG 均有效。
// 3. 属于 DirectX SDK 2010 年 6 月冻结组件，全部 Win7/10/11 机器上导出表固定为 17 项永不变更；
//    steamclient64.dll / gameoverlayrenderer64.dll 不导入它，且与 DPYes（winmm.dll）、
//    ReShade / Special K（dxgi.dll / d3d11.dll）、ASI Loader（dinput8.dll / version.dll）零冲突。
//
// 转发方式：使用 x64 纯汇编尾跳桩（naked thunk），首次调用时保存 rcx/rdx/r8/r9 并从
// System32\d3dcompiler_43.dll 解析真实地址（保留调用方 LastError），随后直接 jmp rax。
// 这样完整保留调用方栈上的任意数量参数（如 D3DCompile 的 11 个参数），零栈越界读取、零额外拷贝。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "../platform/game_executable.h"
#include "../platform/instance_guard.h"

// 安装/卸载脚本用于校验 x64\d3dcompiler_43.dll 归属的品牌标识（不额外导出，保持 17 个导出不变）
static const char kGdibProxySignature[] = "GDIB_D3DCOMPILER43_PROXY_V1";

namespace {

LONG g_selfState = 0;
std::atomic<HMODULE> g_real{nullptr};
LONG g_realState = 0;  // 0=未加载，1=加载中，2=已完成（成功或失败）
std::atomic<bool> g_resolveFailed{false};

void logLine(const char* text) {
    wchar_t dir[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, dir);
    if (n == 0 || n >= MAX_PATH) return;
    std::wstring path(dir);
    path += L"gdib_proxy.log";

    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    SetFilePointer(h, 0, nullptr, FILE_END);
    DWORD written = 0;
    WriteFile(h, text, (DWORD)std::strlen(text), &written, nullptr);
    WriteFile(h, "\r\n", 2, &written, nullptr);
    CloseHandle(h);
}

// 真 d3dcompiler_43.dll 从 System32 按绝对路径加载（同名 DLL 从不同目录可共存）。
// 注意：转发函数可能在任意线程首次调用，此处禁止写文件日志。
HMODULE realD3DCompiler() {
    if (HMODULE cached = g_real.load(std::memory_order_acquire)) return cached;
    if (InterlockedCompareExchange(&g_realState, 2, 2) == 2) return nullptr;
    if (InterlockedCompareExchange(&g_realState, 1, 0) == 0) {
        HMODULE loaded = nullptr;
        wchar_t dir[MAX_PATH] = {};
        const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            std::wstring path(dir, n);
            path += L"\\d3dcompiler_43.dll";
            loaded = LoadLibraryW(path.c_str());
        }
        g_real.store(loaded, std::memory_order_release);
        InterlockedExchange(&g_realState, 2);
        return loaded;
    }
    for (int i = 0; i < 3000; ++i) {
        if (InterlockedCompareExchange(&g_realState, 2, 2) == 2) break;
        Sleep(1);
    }
    return g_real.load(std::memory_order_acquire);
}

bool fileExists(const std::wstring& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::wstring gdibDllPath(HMODULE self) {
    wchar_t buf[MAX_PATH * 2] = {};

    // 1) 开发用：环境变量直接指定
    DWORD n = GetEnvironmentVariableW(L"GDIB_DLL", buf, MAX_PATH * 2);
    if (n > 0 && n < MAX_PATH * 2 && fileExists(buf)) return buf;

    // 2) 安装位置：%LOCALAPPDATA%\GDIB\GDIB.dll
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH * 2);
    if (n > 0 && n < MAX_PATH * 2) {
        std::wstring p(buf, n);
        p += L"\\GDIB\\GDIB.dll";
        if (fileExists(p)) return p;
    }

    // 3) 与代理同目录
    n = GetModuleFileNameW(self, buf, MAX_PATH * 2);
    if (n > 0 && n < MAX_PATH * 2) {
        std::wstring p(buf, n);
        const size_t slash = p.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            p.resize(slash + 1);
            p += L"GDIB.dll";
            if (fileExists(p)) return p;
        }
    }
    return std::wstring();
}

std::string toUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string out((size_t)bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], bytes, nullptr, nullptr);
    return out;
}

DWORD WINAPI loaderThread(LPVOID param) {
    if (!gdia::platform::isX64GameProcess()) {
        wchar_t exe[MAX_PATH * 2] = {};
        const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
        char msg[1024];
        std::snprintf(msg, sizeof(msg), "[proxy] host is not x64\\Grim Dawn.exe, skip GDIB (pid=%lu exe=%s)",
                      GetCurrentProcessId(), n > 0 ? toUtf8(std::wstring(exe, n)).c_str() : "?");
        logLine(msg);
        return 0;
    }
    const HMODULE self = (HMODULE)param;
    char buf[1024];
    std::snprintf(buf, sizeof(buf), "[proxy:%s] attached pid=%lu", kGdibProxySignature, GetCurrentProcessId());
    logLine(buf);

    if (gdia::platform::isProcessInstanceActive()) {
        std::snprintf(buf, sizeof(buf), "[proxy] GDIB already active in pid=%lu, skip duplicate load",
                      GetCurrentProcessId());
        logLine(buf);
        return 0;
    }

    const std::wstring dll = gdibDllPath(self);
    if (dll.empty()) {
        logLine("[proxy] GDIB.dll not found (checked GDIB_DLL, %LOCALAPPDATA%\\GDIB\\GDIB.dll, proxy dir)");
        wchar_t local[MAX_PATH * 2] = {};
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH * 2);
        if (n > 0 && n < MAX_PATH * 2) {
            std::wstring oldDll(local, n);
            oldDll += L"\\GDIA\\GDIA.dll";
            if (fileExists(oldDll)) {
                logLine("[proxy] detected legacy %LOCALAPPDATA%\\GDIA\\GDIA.dll; will NOT fall back to old DLL, please install GDIB.dll to %LOCALAPPDATA%\\GDIB\\GDIB.dll");
            }
        }
        return 0;
    }
    std::snprintf(buf, sizeof(buf), "[proxy] loading %s", toUtf8(dll).c_str());
    logLine(buf);

    const HMODULE mod = LoadLibraryW(dll.c_str());
    std::snprintf(buf, sizeof(buf), "[proxy] LoadLibrary %s module=%p err=%lu", mod ? "ok" : "FAILED",
                  (void*)mod, mod ? 0UL : GetLastError());
    logLine(buf);
    if (g_resolveFailed.load(std::memory_order_acquire)) {
        logLine("[proxy] WARN System32\\d3dcompiler_43.dll forward export resolution failed (returned E_FAIL)");
    }
    return 0;
}

}  // namespace

extern "C" void* gdibResolveD3DCompilerExport(void** slot, const char* name) {
    void* fn = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (fn) return fn;
    const DWORD savedErr = GetLastError();
    if (HMODULE m = realD3DCompiler()) {
        fn = (void*)GetProcAddress(m, name);
    }
    if (fn) __atomic_store_n(slot, fn, __ATOMIC_RELEASE);
    else g_resolveFailed.store(true, std::memory_order_release);
    SetLastError(savedErr);
    return fn;
}

// 纯汇编尾跳转发桩：
// 入口 RSP % 16 == 8；压入 4 个整数寄存器（32 B）后 sub rsp, 40（32 B shadow space + 8 B 对齐）
// 使调用 gdibResolveD3DCompilerExport 前满足 16 字节栈对齐；返回后完全还原寄存器与栈，
// 直接 jmp rax 尾跳至真实实现，完整保留任意数量栈参数（如 D3DCompile 的 11 个参数）。
#define FORWARD(name)                                                                              \
    __attribute__((used)) static void* g_slot_##name = nullptr;                                    \
    __attribute__((used)) static const char g_name_##name[] = #name;                               \
    extern "C" __declspec(dllexport) __attribute__((naked)) void name() {                          \
        __asm__ volatile(                                                                          \
            "mov rax, [rip + %c0]\n\t"                                                             \
            "test rax, rax\n\t"                                                                    \
            "jnz 1f\n\t"                                                                           \
            "push rcx\n\t"                                                                         \
            "push rdx\n\t"                                                                         \
            "push r8\n\t"                                                                          \
            "push r9\n\t"                                                                          \
            "sub rsp, 40\n\t"                                                                      \
            "lea rcx, [rip + %c0]\n\t"                                                             \
            "lea rdx, [rip + %c1]\n\t"                                                             \
            "call gdibResolveD3DCompilerExport\n\t"                                                \
            "add rsp, 40\n\t"                                                                      \
            "pop r9\n\t"                                                                           \
            "pop r8\n\t"                                                                           \
            "pop rdx\n\t"                                                                          \
            "pop rcx\n\t"                                                                          \
            "test rax, rax\n\t"                                                                    \
            "jz 2f\n\t"                                                                            \
            "1:\n\t"                                                                               \
            "jmp rax\n\t"                                                                          \
            "2:\n\t"                                                                               \
            "mov eax, 0x80004005\n\t"                                                              \
            "ret\n\t"                                                                              \
            :                                                                                      \
            : "i"(&g_slot_##name), "i"(g_name_##name));                                            \
    }

#include "d3dcompiler_43_exports.inc"

#undef FORWARD

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        // DllMain 里只起线程：LoadLibrary 放到线程里做，别在加载器锁里干活
        if (InterlockedExchange(&g_selfState, 1) == 0) {
            DisableThreadLibraryCalls(instance);
            HANDLE t = CreateThread(nullptr, 0, loaderThread, (LPVOID)instance, 0, nullptr);
            if (t) CloseHandle(t);
        }
    }
    return TRUE;
}
