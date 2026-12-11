// GDIB.dll 入口：一切初始化都放到独立线程（DllMain 里不能建 D3D 设备）
#include "gdia.h"

#include <cwchar>
#include <string>

namespace {

bool isHostGrimDawnProcess() {
    wchar_t exe[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    if (n == 0 || n >= MAX_PATH * 2) return false;
    const std::wstring path(exe, n);
    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring base = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
    return lstrcmpiW(base.c_str(), L"Grim Dawn.exe") == 0;
}

// 与 GDSuperFilter.dll 共享同一进程内具名互斥锁，串行化 MinHook 全线程冻结与 DXGI 交换链安装，
// 防止双工具在启动满 15 秒时并发调用 MH_EnableHook 导致线程互挂死锁。
struct ScopedHookInitMutex {
    HANDLE handle = nullptr;
    bool locked = false;

    ScopedHookInitMutex() {
        wchar_t name[96] = {};
        std::swprintf(name, sizeof(name) / sizeof(name[0]), L"Local\\GD_Tool_HookInit_%lu", GetCurrentProcessId());
        handle = CreateMutexW(nullptr, FALSE, name);
        if (handle) {
            const DWORD rc = WaitForSingleObject(handle, 15000);
            locked = (rc == WAIT_OBJECT_0 || rc == WAIT_ABANDONED);
        }
    }
    ~ScopedHookInitMutex() {
        if (handle) {
            if (locked) ReleaseMutex(handle);
            CloseHandle(handle);
        }
    }
};

}  // namespace

static DWORD WINAPI worker(LPVOID) {
    gdia::logInit();
    gdia::logf("=== GDIB 载入 pid=%lu ===", GetCurrentProcessId());

    // 同进程防混装保护：禁止 GDIB.dll 与旧版 GDIA.dll 在同一游戏进程内同时运行
    if (GetModuleHandleW(L"GDIA.dll") != nullptr) {
        gdia::logf("FATAL 检测到同进程已载入旧版 GDIA.dll，已中止 GDIB 初始化以防双版本冲突");
        return 0;
    }

    // 物理代理（x64\winmm.dll）在进程启动的瞬间就把我们带进来了，那时游戏还在初始化，
    // Steam overlay 也正在往进程里注入。这个阶段建 D3D 假设备、改 swapchain vtable 会和它抢，
    // 实测会让游戏在首帧前后崩掉。
    // 所以：等进程启动满 15 秒再初始化，效果等价于"手动注入到已经跑起来的游戏"。
    // 手动注入时进程早已启动，这段直接跳过。
    {
        FILETIME create = {}, ex = {}, k = {}, u = {};
        ULARGE_INTEGER created = {};
        if (GetProcessTimes(GetCurrentProcess(), &create, &ex, &k, &u)) {
            created.LowPart = create.dwLowDateTime;
            created.HighPart = create.dwHighDateTime;
        }
        if (created.QuadPart) {
            FILETIME nowFt = {};
            GetSystemTimeAsFileTime(&nowFt);
            ULARGE_INTEGER now = {};
            now.LowPart = nowFt.dwLowDateTime;
            now.HighPart = nowFt.dwHighDateTime;
            const ULONGLONG upMs = (now.QuadPart - created.QuadPart) / 10000;
            if (upMs < 15000) {
                gdia::logf("早期注入：进程启动 %llu ms，等到 15 秒再初始化",
                           (unsigned long long)upMs);
                Sleep((DWORD)(15000 - upMs));
                gdia::logf("早期注入：稳定期结束，开始初始化");
            }
        } else {
            // 取不到启动时间也不能赌：红线是“进程启动满 15 秒”，宁可多等
            gdia::logf("WARN 取不到进程启动时间，按早期注入等待 15 秒");
            Sleep(15000);
        }
    }

    // 预检：游戏版本指纹 / 必需符号 / 地址对不上就什么都不做
    // （不装钩子、不建 overlay），游戏照常可玩。
    const auto initStarted = gdia::PerfClock::now();
    gdia::logPerfMem("worker.begin", 0.0);

    const auto tPreflight = gdia::PerfClock::now();
    if (!gdia::preflight()) {
        gdia::logf("预检未通过：GDIB 本次不启用");
        return 0;
    }
    gdia::logPerfMem("worker.preflight", gdia::perfMs(gdia::PerfClock::now() - tPreflight));

    const auto tSymbols = gdia::PerfClock::now();
    const bool symbolsOk = gdia::resolveSymbols();
    gdia::logPerfMem("worker.resolveSymbols", gdia::perfMs(gdia::PerfClock::now() - tSymbols));
    if (!symbolsOk) {
        gdia::logf("符号解析失败：停止初始化，不安装钩子与 overlay");
        return 0;
    }
    gdia::logf("符号解析完成");

    {
        ScopedHookInitMutex hookGuard;
        const auto tHooks = gdia::PerfClock::now();
        const bool hooksOk = gdia::installHooks();
        gdia::logPerfMem("worker.installHooks", gdia::perfMs(gdia::PerfClock::now() - tHooks));
        if (!hooksOk) {
            gdia::logf("钩子安装失败：已撤销本轮钩子，停止初始化且不挂载 overlay");
            return 0;
        }
        gdia::logf("钩子安装完成");

        const auto tOverlay = gdia::PerfClock::now();
        gdia::overlay::install();
        gdia::logPerfMem("worker.overlayInstall", gdia::perfMs(gdia::PerfClock::now() - tOverlay));
    }
    gdia::logPerfMem("worker.total", gdia::perfMs(gdia::PerfClock::now() - initStarted));
    gdia::logf("等待游戏帧（GameEngine::Update / Present）…");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {

    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        // 仅当宿主进程为 Grim Dawn.exe 时才启动游戏注入线程；
        // 外部桌面工具（如 GDSuperFilterApp）离线 LoadLibrary 探测 gdsf_export_provider 时零副作用。
        if (isHostGrimDawnProcess()) {
            HANDLE t = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
            if (t) CloseHandle(t);
        }
    }
    return TRUE;
}
