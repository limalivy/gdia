// GDIB.dll 入口：一切初始化都放到独立线程（DllMain 里不能建 D3D 设备）
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "gdia.h"
#include "app/frame.h"
#include "core/notify.h"
#include "core/store_messages.h"
#include "platform/log.h"
#include "ui/present.h"
#include "game/hooks.h"
#include "game/ports/abi_guard.h"
#include "app/live_panel_host.h"
#include "game/symbols.h"
#include "game/vault_session.h"
#include "game/world_resources.h"
#include "platform/game_executable.h"
#include "platform/instance_guard.h"
#include "platform/win_utf8.h"

#include <shellapi.h>

#include <atomic>
#include <cstdio>
#include <cstring>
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
std::atomic<bool> g_dllAttachHandled{false};
gdia::platform::ProcessInstanceGuard g_processInstanceGuard;

struct DuplicateNoticeArgs {
    HMODULE module = nullptr;
    gdia::platform::InstanceAcquireResult reason = gdia::platform::InstanceAcquireResult::AlreadyActive;
};

DuplicateNoticeArgs g_duplicateNoticeArgs{};

// 重复实例严禁调用 gdia::logInit()，仅以纯追加模式记录单条拦截告警，便于排障且零破坏。
void appendLogLineNoTruncate(const wchar_t* fileName, const char* line) {
    if (!fileName || !line || !line[0]) return;
    wchar_t dir[MAX_PATH] = {};
    const DWORD n = GetTempPathW(MAX_PATH, dir);
    if (n == 0 || n >= MAX_PATH) return;
    std::wstring path(dir, n);
    path += fileName;
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(h, line, static_cast<DWORD>(std::strlen(line)), &written, nullptr);
    WriteFile(h, "\r\n", 2, &written, nullptr);
    CloseHandle(h);
}

// 单独作用域完成字符串格式化与写盘，确保全部局部 C++ 对象在 FreeLibraryAndExitThread 前正常析构。
void writeDuplicateNoticeFiles(HMODULE module, gdia::platform::InstanceAcquireResult reason) {
    wchar_t modPath[MAX_PATH * 2] = {};
    const DWORD n = module ? GetModuleFileNameW(module, modPath, MAX_PATH * 2) : 0;
    const std::string utf8Path =
        (n > 0 && n < MAX_PATH * 2) ? gdia::platform::win_utf8::toUtf8(std::wstring_view(modPath, n)) : "?";
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char line[1024] = {};
    const char* why = reason == gdia::platform::InstanceAcquireResult::AlreadyActive
                          ? "同进程已有 GDIB 实例运行，已拦截二次重入"
                          : "进程单实例互斥体创建失败，已中止初始化";
    std::snprintf(line, sizeof(line),
                  "[%02d:%02d:%02d.%03d] [main_tid=0 tid=%lu] WARN %s（pid=%lu module=%p path=%s）",
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentThreadId(), why,
                  GetCurrentProcessId(), static_cast<void*>(module), utf8Path.c_str());
    appendLogLineNoTruncate(L"gdib.log", line);
    appendLogLineNoTruncate(L"gdib_proxy.log", line);
}

DWORD WINAPI duplicateNoticeThread(LPVOID param) {
    const auto* args = static_cast<const DuplicateNoticeArgs*>(param);
    if (!args || !args->module) return 0;
    const HMODULE pinnedMod = args->module;
    writeDuplicateNoticeFiles(pinnedMod, args->reason);
    FreeLibraryAndExitThread(pinnedMod, 0);
}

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

void onAbiFailure(const char* code) {
    const auto detail = gdia::messages::protectionText(code);
    gdia::overlay::showAlertToast("装备盒子已切换只读保护", detail.c_str(), 10000);
    notifyRuntimeIncompatibleAsync("装备盒子已切换只读保护", detail.c_str());
}
}  // namespace

static DWORD WINAPI worker(LPVOID) {
    if (!gdia::platform::isX64GameProcess() || !g_processInstanceGuard.owns()) return 0;
    gdia::game::ports::setAbiAlert(onAbiFailure);
    gdia::logInit();
    gdia::logf("=== GDIB 载入 pid=%lu commit=%s mode=%s ===", GetCurrentProcessId(), gdia::kBuildGitCommit,
               gdia::kBuildMode);

    // 同进程防混装保护：禁止 GDIB.dll 与旧版 GDIA.dll 在同一游戏进程内同时运行
    if (GetModuleHandleW(L"GDIA.dll") != nullptr) {
        gdia::logf("FATAL 检测到同进程已载入旧版 GDIA.dll，已中止 GDIB 初始化以防双版本冲突 [E101]");
        notifyStartupIncompatible(L"装备盒子已停用（旧版冲突）[E101]",
                                  L"检测到同时安装了旧版盒子（GDIA），请先卸载旧版再启动游戏。");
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
            const ULONGLONG upMs =
                (now.QuadPart >= created.QuadPart) ? ((now.QuadPart - created.QuadPart) / 10000) : 0;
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
#if GDIB_DEBUG_TRACE
    const auto initStarted = gdia::PerfClock::now();
    GDIB_PERF_MEM("worker.begin", 0.0);
    const auto tPreflight = gdia::PerfClock::now();
#endif
    if (!gdia::game::preflight()) {
        gdia::logf("预检未通过：GDIB 本次不启用 [E102]");
        notifyStartupIncompatible(L"装备盒子暂不支持当前游戏版本 [E102]",
                                  L"游戏可能已更新，盒子已安全停用（不影响正常游戏与已有装备），请更新盒子。");
        return 0;
    }
#if GDIB_DEBUG_TRACE
    GDIB_PERF_MEM("worker.preflight", gdia::perfMs(gdia::PerfClock::now() - tPreflight));
    const auto tSymbols = gdia::PerfClock::now();
#endif
    const bool symbolsOk = gdia::game::resolveSymbols();
#if GDIB_DEBUG_TRACE
    GDIB_PERF_MEM("worker.resolveSymbols", gdia::perfMs(gdia::PerfClock::now() - tSymbols));
#endif
    if (!symbolsOk) {
        gdia::logf("符号解析失败：停止初始化，不安装钩子与 overlay [E103]");
        notifyStartupIncompatible(L"装备盒子暂不支持当前游戏版本 [E103]",
                                  L"当前游戏版本暂未适配，盒子已安全停用（不影响正常游戏与已有装备），请更新盒子。");
        return 0;
    }
    gdia::logf("符号解析完成");

#if GDIB_DEBUG_TRACE
    const auto tHooks = gdia::PerfClock::now();
#endif
    gdia::setGameFrameCallback(&gdia::app::onGameFrame);
    const bool hooksOk = gdia::installHooks();
#if GDIB_DEBUG_TRACE
    GDIB_PERF_MEM("worker.installHooks", gdia::perfMs(gdia::PerfClock::now() - tHooks));
#endif
    if (!hooksOk) {
        gdia::logf("钩子安装失败：已撤销本轮钩子，停止初始化且不挂载 overlay [E104]");
        notifyStartupIncompatible(L"装备盒子启动受阻 [E104]",
                                  L"可能被安全软件拦截或与其他插件冲突，盒子已安全停用，游戏可正常游玩。");
        return 0;
    }
    gdia::logf("钩子安装完成");

#if GDIB_DEBUG_TRACE
    const auto tOverlay = gdia::PerfClock::now();
#endif
    const char* overlayFailCode = nullptr;
    const char* overlayFailReason = nullptr;
    gdia::overlay::setPanelHost(&gdia::app::livePanelHost());
    gdia::overlay::setIconPump(&gdia::world_resources::pumpIconsForDevice);
    const bool overlayOk = gdia::overlay::install(&overlayFailCode, &overlayFailReason);
#if GDIB_DEBUG_TRACE
    GDIB_PERF_MEM("worker.overlayInstall", gdia::perfMs(gdia::PerfClock::now() - tOverlay));
    GDIB_PERF_MEM("worker.total", gdia::perfMs(gdia::PerfClock::now() - initStarted));
#endif
    if (!overlayOk) {
        gdia::uninstallHooks();
        gdia::vault::shutdown();
        gdia::world_resources::shutdown();
        const std::string titleUtf8 =
            std::string("装备盒子界面启动受阻 [") + (overlayFailCode ? overlayFailCode : "E114") + "]";
        const std::wstring titleW = gdia::platform::win_utf8::toWide(titleUtf8);
        const std::wstring detailW = gdia::platform::win_utf8::toWide(
            overlayFailReason ? overlayFailReason : "画面挂载受阻，盒子界面已安全停用（不影响正常游戏）。");
        notifyStartupIncompatible(titleW.c_str(), detailW.c_str());
        return 0;
    }
    gdia::logf("等待游戏帧（GameEngine::Update / Present）…");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        if (!gdia::platform::isX64GameProcess()) return TRUE;
        if (g_dllAttachHandled.exchange(true, std::memory_order_acq_rel)) return TRUE;

        // 进程级单实例防重入保护（按 PID 命名内核互斥体）：
        // 无论由 d3dcompiler_43.dll、外部助手还是其他注入器以相同或不同路径多次拉起 GDIB.dll，
        // 仅允许首个取得互斥体的实例进入初始化，其余实例零钩子、零截断日志、静默退场。
        const auto acquired = g_processInstanceGuard.tryAcquire();
        if (acquired != gdia::platform::InstanceAcquireResult::Acquired) {
            // 先挂起创建通知线程再递增模块引用：
            // - 线程创建失败时完全不递增引用计数（零引用泄漏）；
            // - 拿不到独立模块引用时不唤醒线程并清理未运行线程（零卸载竞态）。
            HANDLE t = CreateThread(nullptr, 0, duplicateNoticeThread, &g_duplicateNoticeArgs,
                                    CREATE_SUSPENDED, nullptr);
            if (t) {
                HMODULE pinned = nullptr;
                const bool isPinned =
                    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                                       reinterpret_cast<LPCWSTR>(instance), &pinned) != FALSE &&
                    pinned != nullptr;
                if (isPinned) {
                    g_duplicateNoticeArgs = DuplicateNoticeArgs{pinned, acquired};
                    if (ResumeThread(t) == static_cast<DWORD>(-1)) {
                        // 极罕见唤醒失败：不泄漏挂起句柄
                        TerminateThread(t, 0);
                    }
                } else {
                    TerminateThread(t, 0);
                }
                CloseHandle(t);
            }
            return TRUE;
        }

        HANDLE t = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
        if (!t) {
            // 首次初始化工作线程创建失败：释放单实例锁与附加标记，并返回 FALSE 告知加载方失败以便卸载重试。
            g_processInstanceGuard.release();
            g_dllAttachHandled.store(false, std::memory_order_release);
            return FALSE;
        }
        CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
        g_processInstanceGuard.release();
    }
    return TRUE;
}
