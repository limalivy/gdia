// winmm.dll 代理（x64）：游戏启动时由加载器带入，再把 GDIB.dll 载进本进程。
//
// 为什么要导出全部 180 个函数：Steam 注入进游戏进程的 steamclient64.dll /
// gameoverlayrenderer64.dll 也会按「应用目录优先」解析它们自己的 winmm 导入。
// 只导出 3 个计时函数时，steamclient64.dll 会报「无法定位程序输入点
// waveOutGetDevCapsW」加载失败，游戏随即退出。
//
// 转发方式：每个导出都是一个 8 参数（整数/指针）的转发器，首次调用时才去
// System32\winmm.dll 取真实地址。x64 只有一种调用约定，winmm 的参数全是整数/指针，
// 多传的参数被调方会忽略，所以可以共用同一个签名。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

#include "../platform/game_executable.h"

// 安装/卸载脚本用于校验 x64\winmm.dll 归属的品牌标识（不额外导出，保持 180 个 winmm 转发导出不变）
static const char kGdibProxySignature[] = "GDIB_WINMM_PROXY_V1";

namespace {

using GenericFn = UINT_PTR(WINAPI*)(UINT_PTR, UINT_PTR, UINT_PTR, UINT_PTR, UINT_PTR, UINT_PTR,
                                    UINT_PTR, UINT_PTR);

LONG g_selfState = 0;
std::atomic<HMODULE> g_real{nullptr};
LONG g_realState = 0;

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

// 真 winmm 从 System32 按绝对路径加载（同名 DLL 从不同目录可以共存，实测两个 handle 不同）。
// 注意：转发函数可能在任意线程（含其他 DLL 初始化期间）被首次调用，此处禁止写文件日志。
HMODULE realWinmm() {
    if (HMODULE cached = g_real.load(std::memory_order_acquire)) return cached;
    if (InterlockedCompareExchange(&g_realState, 1, 0) == 0) {
        HMODULE loaded = nullptr;
        wchar_t dir[MAX_PATH] = {};
        const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            std::wstring path(dir, n);
            path += L"\\winmm.dll";
            loaded = LoadLibraryW(path.c_str());
        }
        g_real.store(loaded, std::memory_order_release);
        InterlockedExchange(&g_realState, 2);
        return loaded;
    }
    for (int i = 0; i < 3000; ++i) {
        if (InterlockedCompareExchange(&g_realState, 2, 2) != 1) break;
        Sleep(1);
    }
    return g_real.load(std::memory_order_acquire);
}

GenericFn realProc(const char* name) {
    const HMODULE m = realWinmm();
    return m ? (GenericFn)GetProcAddress(m, name) : nullptr;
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
    return 0;
}

}  // namespace

// 参数名用 a..h，避免与任何头文件里的同名形参打架；原子发布避免多线程首次解析数据竞争
#define FORWARD(name)                                                                              \
    extern "C" __declspec(dllexport) UINT_PTR WINAPI name(UINT_PTR a, UINT_PTR b, UINT_PTR c,      \
                                                          UINT_PTR d, UINT_PTR e, UINT_PTR f,      \
                                                          UINT_PTR g, UINT_PTR h) {                \
        static std::atomic<GenericFn> fn{nullptr};                                                 \
        GenericFn resolved = fn.load(std::memory_order_acquire);                                   \
        if (!resolved) {                                                                           \
            resolved = realProc(#name);                                                            \
            if (resolved) fn.store(resolved, std::memory_order_release);                           \
        }                                                                                          \
        return resolved ? resolved(a, b, c, d, e, f, g, h) : 0;                                    \
    }

#include "winmm_exports.inc"

#undef FORWARD

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        // DllMain 里只起线程：LoadLibrary 放到线程里做，别在加载器锁里干活
        if (InterlockedExchange(&g_selfState, 1) == 0) DisableThreadLibraryCalls(instance);
        HANDLE t = CreateThread(nullptr, 0, loaderThread, (LPVOID)instance, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
