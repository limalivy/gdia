// GDIB.dll 入口：一切初始化都放到独立线程（DllMain 里不能建 D3D 设备）
#include "gdia.h"
#include "platform/game_executable.h"
#include "platform/win_utf8.h"

#include <shellapi.h>

#include <atomic>
#include <string>

namespace {

// 预检/初始化不兼容时通过 Windows 托盘气泡发出非侵入式提醒：
// 不抢焦点、不把全屏游戏切回桌面，短暂停留 8 秒后自动清理图标与隐藏窗口。
void notifyStartupIncompatible(const wchar_t* title, const wchar_t* detail) {
    HWND hwnd = CreateWindowExW(0, L"STATIC", L"GDIBNotify", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return;
    NOTIFYICONDATAW nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = 0x47444942u;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_INFO;
    nid.hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32515));  // IDI_WARNING
    wcsncpy(nid.szTip, L"GDIB 装备盒子", _countof(nid.szTip) - 1);
    wcsncpy(nid.szInfoTitle, title, _countof(nid.szInfoTitle) - 1);
    wcsncpy(nid.szInfo, detail, _countof(nid.szInfo) - 1);
    nid.dwInfoFlags = NIIF_WARNING;
    if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        Sleep(8000);
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }
    DestroyWindow(hwnd);
}

struct AsyncBalloonArgs {
    std::wstring title;
    std::wstring detail;
};

DWORD WINAPI asyncBalloonThread(LPVOID param) {
    auto* args = static_cast<AsyncBalloonArgs*>(param);
    if (args) {
        notifyStartupIncompatible(args->title.c_str(), args->detail.c_str());
        delete args;
    }
    return 0;
}

std::atomic<bool> g_runtimeAlertShown{false};

void notifyRuntimeIncompatibleAsync(const char* titleUtf8, const char* detailUtf8) {
    if (g_runtimeAlertShown.exchange(true, std::memory_order_acq_rel)) return;
    auto* args = new AsyncBalloonArgs{
        gdia::platform::win_utf8::toWide(titleUtf8 ? titleUtf8 : ""),
        gdia::platform::win_utf8::toWide(detailUtf8 ? detailUtf8 : ""),
    };
    HANDLE t = CreateThread(nullptr, 0, asyncBalloonThread, args, 0, nullptr);
    if (t) {
        CloseHandle(t);
    } else {
        delete args;
    }
}

}  // namespace

static DWORD WINAPI worker(LPVOID) {
    if (!gdia::platform::isX64GameProcess()) return 0;
    gdia::setIncompatibleNotifier(notifyRuntimeIncompatibleAsync);
    gdia::logInit();
    gdia::logf("=== GDIB 载入 pid=%lu ===", GetCurrentProcessId());
#ifdef GDIB_OVERLAY_DIAGNOSTICS
    gdia::logf("OVL-D1 呈现和输入诊断版 编译=%s %s 每秒按 Update 汇总，时长单位为毫秒，-1 表示暂无样本", __DATE__, __TIME__);
#endif

    // 同进程防混装保护：禁止 GDIB.dll 与旧版 GDIA.dll 在同一游戏进程内同时运行
    if (GetModuleHandleW(L"GDIA.dll") != nullptr) {
        gdia::logf("FATAL 检测到同进程已载入旧版 GDIA.dll，已中止 GDIB 初始化以防双版本冲突");
        notifyStartupIncompatible(L"GDIB 已停用（检测到旧版冲突）",
                                  L"检测到同进程已载入旧版 GDIA.dll，请先卸载旧版再启动游戏。");
        return 0;
    }

    // 物理代理（x64\d3dcompiler_43.dll）在进程启动阶段由 Direct3D11.dll 静态导入带入，那时游戏还在初始化，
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

    // 预检：必需导出 / 地址属性不通过时立即停用并通知用户，游戏照常可玩。
    const auto initStarted = gdia::PerfClock::now();
    gdia::logPerfMem("worker.begin", 0.0);

    const auto tPreflight = gdia::PerfClock::now();
    if (!gdia::preflight()) {
        gdia::logf("预检未通过：GDIB 本次不启用");
        notifyStartupIncompatible(L"GDIB 暂不兼容当前游戏版本",
                                  L"检测到游戏核心接口变更，已安全停用盒子以保护存档（请更新 GDIB，详情见 %TEMP%\\gdib.log）。");
        return 0;
    }
    gdia::logPerfMem("worker.preflight", gdia::perfMs(gdia::PerfClock::now() - tPreflight));

    const auto tSymbols = gdia::PerfClock::now();
    const bool symbolsOk = gdia::resolveSymbols();
    gdia::logPerfMem("worker.resolveSymbols", gdia::perfMs(gdia::PerfClock::now() - tSymbols));
    if (!symbolsOk) {
        gdia::logf("符号解析失败：停止初始化，不安装钩子与 overlay");
        notifyStartupIncompatible(L"GDIB 符号解析失败",
                                  L"当前游戏版本核心接口不完整，已安全停用盒子以保护存档（详情见 %TEMP%\\gdib.log）。");
        return 0;
    }
    gdia::logf("符号解析完成");

    const auto tHooks = gdia::PerfClock::now();
    const bool hooksOk = gdia::installHooks();
    gdia::logPerfMem("worker.installHooks", gdia::perfMs(gdia::PerfClock::now() - tHooks));
    if (!hooksOk) {
        gdia::logf("钩子安装失败：已撤销本轮钩子，停止初始化且不挂载 overlay");
        notifyStartupIncompatible(L"GDIB 钩子安装失败",
                                  L"未能安全挂载游戏接口，已回滚并停用盒子（详情见 %TEMP%\\gdib.log）。");
        return 0;
    }
    gdia::logf("钩子安装完成");

    const auto tOverlay = gdia::PerfClock::now();
    gdia::overlay::install();
    gdia::logPerfMem("worker.overlayInstall", gdia::perfMs(gdia::PerfClock::now() - tOverlay));
    gdia::logPerfMem("worker.total", gdia::perfMs(gdia::PerfClock::now() - initStarted));
    gdia::logf("等待游戏帧（GameEngine::Update / Present）…");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {

    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        HANDLE t = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
