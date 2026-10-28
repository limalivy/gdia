// GDIA.dll 入口：一切初始化都放到独立线程（DllMain 里不能建 D3D 设备）
#include "gdia.h"
#include "tsf.h"

static DWORD WINAPI worker(LPVOID) {
    gdia::logInit();
    gdia::logf("=== GDIA 载入 pid=%lu ===", GetCurrentProcessId());

    gdia::initStore();

    if (gdia::resolveSymbols())
        gdia::logf("符号解析完成");
    else
        gdia::logf("符号解析失败：功能不可用");

    if (gdia::installHooks())
        gdia::logf("钩子安装完成");
    else
        gdia::logf("钩子安装失败");

    gdia::overlay::install();
    gdia::logf("等待游戏帧（GameEngine::Update / Present）…");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH) {
        gdia::tsf::clearArmedMarker();   // 干净退出 → 下次仍可启用 TSF
        return TRUE;
    }
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        HANDLE t = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
