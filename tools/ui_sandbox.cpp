// 独立 UI 沙盒工具（build/gdib_ui_sandbox.exe）：
// 无需启动恐怖黎明即可交互调试 GDIB 全部面板视图、告警横幅、弹窗、IME 候选栏与 Toast。
// 用法：
//   gdib_ui_sandbox.exe                    # 内存 FakePanelHost + 右上角场景切换调试面板
//   gdib_ui_sandbox.exe --copy-save <dir>  # 将指定存档目录只读复制到 %TEMP% 隔离副本后再打开（绝不修改源目录）
//   gdib_ui_sandbox.exe --copy-local       # 将 %LOCALAPPDATA%\GDIB 只读复制到 %TEMP% 隔离副本后再打开（绝不修改真实存档）

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include "platform/win_fonts.h"
#include "platform/win_utf8.h"
#include "ui/panel.h"
#include "ui/panel_style.h"
#include "ui/toast.h"

#include "fake_panel_host.h"
#include "local_vault_panel_host.h"
#include "save_copy_guard.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

using namespace gdia;
using namespace gdia::overlay;
using namespace gdia::tools;

ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
IDXGISwapChain* g_sc = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
UINT g_pendingW = 0;
UINT g_pendingH = 0;

void createRtv() {
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(g_sc->GetBuffer(0, IID_ID3D11Texture2D, reinterpret_cast<void**>(&bb))) && bb) {
        g_dev->CreateRenderTargetView(bb, nullptr, &g_rtv);
        bb->Release();
    }
}

void cleanupRtv() {
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
}

LRESULT WINAPI sandboxWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    switch (msg) {
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) {
            g_pendingW = static_cast<UINT>(LOWORD(lp));
            g_pendingH = static_cast<UINT>(HIWORD(lp));
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

void applyFakeScene(FakePanelHost& host, int sceneIdx) {
    host.injectedQueryError = DescQueryError::None;
    auto& s = host.mutableSnapshot();
    s.world.hardcore = false;
    s.world.gameDataLoaded = true;
    s.vault.maxItems = 500000;
    s.vault.descIndexFailedCount = 0;
    s.vault.storeSwitchNotice.clear();
    s.vault.storeUi = {};
    s.vault.storeUi.status.writable = true;
    s.vault.storeUi.status.modeLabel = "本地模拟库";
    s.refresh = {};
    s.refresh.canRefreshCache = true;
    s.deletion = {};
    s.ime = {};
    s.ime.inputMode = 3;

    switch (sceneIdx) {
    case 0:  // 空库新用户
        host.clearItems(true);
        s.refresh.canRefreshCache = false;
        break;
    case 1:  // 200 件标准测试库
        host.seedStandardDataset(200);
        break;
    case 2:  // 专家模式 HC
        host.seedStandardDataset(30);
        s.world.hardcore = true;
        break;
    case 3:  // [E301] 半同步只读 + 二次确认恢复
        host.seedStandardDataset(30);
        s.vault.storeUi.status.writable = false;
        s.vault.storeUi.issueText = "检测到存档未同步完整，已暂时切换只读 [E301]";
        s.vault.storeUi.status.primaryAction = StoreRecoveryAction::RetryReload;
        s.vault.storeUi.status.primaryLabel = "重试加载";
        s.vault.storeUi.status.secondaryAction = StoreRecoveryAction::ForceContinueOldBase;
        s.vault.storeUi.status.secondaryLabel = "放弃未同步改动，以当前旧存档继续";
        s.vault.storeUi.status.secondaryConfirmText = "确认以当前旧存档继续并放弃未同步改动吗？";
        break;
    case 4:  // [E401] 索引被外部占用
        host.seedStandardDataset(30);
        host.injectedQueryError = DescQueryError::BusyOrLocked;
        host.bumpVersion();
        break;
    case 5:  // 刷新缓存 45%
        host.seedStandardDataset(30);
        s.refresh.busy = true;
        s.refresh.done = 45;
        s.refresh.total = 100;
        break;
    case 6:  // 恰好满库 [W108] + 活跃中文 IME 候选栏
        host.seedStandardDataset(22);
        s.vault.maxItems = host.rawSnapshot().vault.totalCount;
        s.ime.composition = "huoyan";
        s.ime.candidates = {"火焰", "火眼", "火炎", "火药"};
        s.ime.selectedCandidate = 0;
        break;
    default:
        host.seedStandardDataset(60);
        break;
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string copySource;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--copy-local") {
            const std::string local = platform::win_utf8::readEnvUtf8(L"LOCALAPPDATA");
            if (local.empty()) {
                std::fprintf(stderr, "无法读取 LOCALAPPDATA\n");
                return 1;
            }
            copySource = local + "\\GDIB";
        } else if (arg == "--copy-save" && i + 1 < argc) {
            copySource = argv[++i];
        }
    }

    std::string tempSandboxDir;
    std::unique_ptr<LocalVaultPanelHost> copyHost;
    std::unique_ptr<FakePanelHost> fakeHost;

    if (!copySource.empty()) {
        std::vector<std::string> copied;
        std::string err;
        if (!copySaveToNewTempSandbox(copySource, "gdib-ui-sandbox", tempSandboxDir, &copied, &err)) {
            std::fprintf(stderr, "安全复制存档失败：%s\n", err.c_str());
            return 1;
        }
        if (copied.empty() && !snapshotDirBytes(copySource).empty()) {
            std::fprintf(stderr, "提示：源目录未发现已知 GDIB 存档文件（vault_*.{gsv,wal} / items.{gsv,wal}），将按空副本打开\n");
        } else {
            std::printf("已只读复制 %zu 个文件至隔离临时副本：%s（绝不修改源目录）\n",
                        copied.size(), tempSandboxDir.c_str());
        }
        copyHost = std::make_unique<LocalVaultPanelHost>(tempSandboxDir, /*useVirtualClock=*/false, "sandbox");
        if (!copyHost->opened()) {
            std::fprintf(stderr, "打开临时存档副本失败\n");
            copyHost.reset();
            removeTempSandboxDir(tempSandboxDir);
            return 1;
        }
    } else {
        fakeHost = std::make_unique<FakePanelHost>();
        fakeHost->applyMutationsInline = true;
        applyFakeScene(*fakeHost, 1);
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = sandboxWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GDIB_UI_SANDBOX";
    RegisterClassExW(&wc);

    const std::wstring title = copyHost
                                   ? L"GDIB 独立 UI 沙盒（只读副本模式 - 绝不改动真实存档）"
                                   : L"GDIB 独立 UI 沙盒（模拟场景模式）";
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, title.c_str(), WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, 1440, 860,
                                nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        copyHost.reset();
        if (!tempSandboxDir.empty()) removeTempSandboxDir(tempSandboxDir);
        return 1;
    }

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                               nullptr, 0, D3D11_SDK_VERSION, &sd, &g_sc, &g_dev, nullptr, &g_ctx);
    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                           nullptr, 0, D3D11_SDK_VERSION, &sd, &g_sc, &g_dev, nullptr, &g_ctx);
    }
    if (FAILED(hr)) {
        DestroyWindow(hwnd);
        copyHost.reset();
        if (!tempSandboxDir.empty()) removeTempSandboxDir(tempSandboxDir);
        return 1;
    }
    createRtv();
    ShowWindow(hwnd, SW_SHOWDEFAULT);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    {
        auto allocFn = [](size_t sz) -> void* { return IM_ALLOC(sz); };
        auto freeFn = [](void* ptr) { IM_FREE(ptr); };
        const auto fontDirs = platform::systemFontDirs();
        const auto cjkCandidates = platform::findFontCandidates(
            fontDirs, platform::kCjkFontFileNames,
            sizeof(platform::kCjkFontFileNames) / sizeof(platform::kCjkFontFileNames[0]));
        for (const auto& fontPath : cjkCandidates) {
            size_t fontBytes = 0;
            void* fontBuf = platform::readFontFileBuffer(fontPath, fontBytes, allocFn, freeFn);
            if (!fontBuf) continue;
            ImFontConfig cfg;
            cfg.FontDataOwnedByAtlas = true;
            if (io.Fonts->AddFontFromMemoryTTF(fontBuf, static_cast<int>(fontBytes), 22.0f, &cfg,
                                               io.Fonts->GetGlyphRangesChineseFull()) != nullptr) {
                break;
            }
        }
    }
    panelStyle::apply();
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_dev, g_ctx);

    {
        // 大副本走可优雅回收的异步查询线程（不阻塞界面帧）；退出作用域先停线程再释放宿主与临时目录
        PanelViewState state(copyHost ? QueryExecMode::AsyncWorkerJoinable : QueryExecMode::SyncInline);
        int currentScene = 1;
        bool panelOpen = true;
        bool running = true;
        while (running) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                if (msg.message == WM_QUIT) running = false;
            }
            if (!running) break;

            if (g_pendingW != 0 && g_pendingH != 0) {
                cleanupRtv();
                g_sc->ResizeBuffers(0, g_pendingW, g_pendingH, DXGI_FORMAT_UNKNOWN, 0);
                g_pendingW = g_pendingH = 0;
                createRtv();
            }

            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();

            if (fakeHost) {
                fakeHost->setNowMs(GetTickCount64());
                fakeHost->clearCommands();
            }
            if (copyHost) copyHost->closeRequested = false;

            IPanelHost& activeHost =
                copyHost ? static_cast<IPanelHost&>(*copyHost) : static_cast<IPanelHost&>(*fakeHost);
            if (panelOpen) {
                drawPanel(activeHost, state);
                const bool hostClosed = copyHost ? copyHost->closeRequested
                                                 : fakeHost->hasCommand(HostCommandKind::RequestClosePanel);
                if (hostClosed) {
                    panelOpen = false;
                    onPanelHidden(state);
                }
            }

            // 右上角浮动调试条：快速切换场景、模式与重新打开面板
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 320.0f, 52.0f), ImGuiCond_FirstUseEver);
            if (ImGui::Begin("沙盒调试器", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                if (!panelOpen) {
                    if (ImGui::Button("重新打开盒子")) panelOpen = true;
                    ImGui::Separator();
                }
                if (fakeHost) {
                    const char* scenes[] = {"空库新用户", "200件测试库", "专家模式 HC", "[E301] 半同步只读",
                                            "[E401] 索引被占用", "刷新缓存 45%", "满库 [W108] + 中文 IME"};
                    for (int i = 0; i < 7; ++i) {
                        if (ImGui::RadioButton(scenes[i], currentScene == i)) {
                            currentScene = i;
                            panelOpen = true;
                            applyFakeScene(*fakeHost, i);
                        }
                    }
                    if (ImGui::Button("演示告警 Toast")) {
                        toast::showWarnAt("模拟告警 [W107]", "这是独立沙盒触发的悬浮提示", 4000, GetTickCount64());
                    }
                } else if (copyHost) {
                    ImGui::TextWrapped("当前挂载临时副本（绝不改动原档）：\n%s", tempSandboxDir.c_str());
                    ImGui::Checkbox("切换至专家模式 (HC)", &copyHost->hardcore);
                    ImGui::TextDisabled("注：刷新缓存/恢复按钮在独立沙盒中为只读演示，不连接游戏进程");
                }
            }
            ImGui::End();
            toast::drawIfDueAt(0, GetTickCount64());

            ImGui::Render();
            const float clearColor[4] = {0.06f, 0.07f, 0.08f, 1.0f};
            g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
            g_ctx->ClearRenderTargetView(g_rtv, clearColor);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            g_sc->Present(1, 0);
        }
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    cleanupRtv();
    g_sc->Release();
    g_ctx->Release();
    g_dev->Release();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);

    copyHost.reset();
    if (!tempSandboxDir.empty()) removeTempSandboxDir(tempSandboxDir);
    return 0;
}
