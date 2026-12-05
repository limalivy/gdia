$ov = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $ov -Raw

# 1) 撤掉强制无边框
$old0 = @'
// 独占全屏下，输入法候选框是系统顶层窗口，DWM 无法在独占表面上合成 → 游戏被顶出独占、黑屏。
// 处理：一旦发现交换链处于独占全屏，就切成"无边框全屏"（窗口仍是全屏大小，但由 DWM 合成），
// 这样候选框能正常显示，画面也不黑。
static void ensureBorderless(IDXGISwapChain* sc) {
    static int checks = 0;
    if (checks > 2000) return;
    ++checks;

    BOOL fs = FALSE;
    if (FAILED(sc->GetFullscreenState(&fs, nullptr))) return;
    if (!fs) return;

    const HRESULT hr = sc->SetFullscreenState(FALSE, nullptr);
    logf("检测到独占全屏 → 切换为无边框全屏（hr=0x%08X）", (unsigned)hr);
}

static void drawFrame(IDXGISwapChain* sc) {
    ensureBorderless(sc);
'@
$new0 = @'
static void drawFrame(IDXGISwapChain* sc) {
'@
if ($t.Contains($old0)) { $t = $t.Replace($old0, $new0); "已撤销无边框改动" }

# 2) 在 feedMessage 之前插入 IME 自绘实现
$anchor = @'
void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_ready) return;
'@
$newAnchor = @'
// ---- 输入法自绘：独占全屏下系统候选框会被顶出/黑屏，所以把系统 UI 挪到屏幕外，
//      由面板自己画拼音与候选词。
struct ImeUi {
    bool active = false;
    std::wstring comp;
    std::vector<std::wstring> cands;
    int sel = 0;
};
static ImeUi g_ime;

static std::string w2u(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string o((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &o[0], n, nullptr, nullptr);
    return o;
}

static std::wstring imeReadString(HIMC ctx, DWORD what) {
    const LONG n = ImmGetCompositionStringW(ctx, what, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring s((size_t)n / sizeof(wchar_t), L'\0');
    ImmGetCompositionStringW(ctx, what, &s[0], n);
    return s;
}

// 把系统组合窗口/候选框挪到屏幕外（否则真全屏下会被强行切出 → 黑屏）
static void imeParkSystemUi(HWND hwnd) {
    HIMC ctx = ImmGetContext(hwnd);
    if (!ctx) return;
    COMPOSITIONFORM cf = {};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos.x = -30000;
    cf.ptCurrentPos.y = -30000;
    ImmSetCompositionWindow(ctx, &cf);
    CANDIDATEFORM cd = {};
    cd.dwIndex = 0;
    cd.dwStyle = CFS_CANDIDATEPOS;
    cd.ptCurrentPos = cf.ptCurrentPos;
    ImmSetCandidateWindow(ctx, &cd);
    ImmReleaseContext(hwnd, ctx);
}

static void imeUpdate(HWND hwnd, UINT msg, LPARAM lp) {
    if (msg == WM_IME_STARTCOMPOSITION) {
        g_ime.active = true;
        g_ime.comp.clear();
        g_ime.cands.clear();
        g_ime.sel = 0;
        imeParkSystemUi(hwnd);
        return;
    }
    if (msg == WM_IME_ENDCOMPOSITION) {
        g_ime.active = false;
        g_ime.comp.clear();
        g_ime.cands.clear();
        return;
    }
    if (msg != WM_IME_COMPOSITION) return;

    HIMC ctx = ImmGetContext(hwnd);
    if (!ctx) return;
    if (lp & GCS_RESULTSTR) {   // 提交：直接拿 Unicode
        const std::wstring s = imeReadString(ctx, GCS_RESULTSTR);
        ImGuiIO& io = ImGui::GetIO();
        for (wchar_t c : s) io.AddInputCharacterUTF16((ImWchar16)c);
        g_ime.comp.clear();
        g_ime.cands.clear();
    }
    if (lp & GCS_COMPSTR) {
        g_ime.comp = imeReadString(ctx, GCS_COMPSTR);
        g_ime.active = true;
        imeParkSystemUi(hwnd);
    }
    if (lp & GCS_CANDIDATELIST) {
        const LONG n = ImmGetCompositionStringW(ctx, GCS_CANDIDATELIST, nullptr, 0);
        if (n > (LONG)(7 * sizeof(DWORD))) {
            std::string buf((size_t)n, '\0');
            ImmGetCompositionStringW(ctx, GCS_CANDIDATELIST, &buf[0], n);
            const DWORD* d = (const DWORD*)buf.data();
            const DWORD count = d[2];
            g_ime.sel = (int)d[3];
            g_ime.cands.clear();
            for (DWORD i = 0; i < count && i < 30; ++i) {
                const DWORD off = d[6 + i];
                if (off < 7 * sizeof(DWORD) || off >= (DWORD)buf.size()) break;
                const wchar_t* p = (const wchar_t*)(buf.data() + off);
                g_ime.cands.push_back(std::wstring(p));
            }
        }
    }
    ImmReleaseContext(hwnd, ctx);
}

void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_ready) return;
    if (msg == WM_IME_STARTCOMPOSITION || msg == WM_IME_ENDCOMPOSITION || msg == WM_IME_COMPOSITION) {
        imeUpdate(hwnd, msg, lp);
        return;
    }
'@
if (-not $t.Contains($anchor)) { throw "锚点2" }
$t = $t.Replace($anchor, $newAnchor)

# 3) 面板底部画候选列表
$old4 = @'
    if (ImGui::Button("取回选中物品", ImVec2(160, 0)) && sel) requestInsert(sel->id);
'@
$new4 = @'
    if (g_ime.active && (!g_ime.comp.empty() || !g_ime.cands.empty())) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.10f, 0.10f, 0.14f, 0.95f));
        ImGui::BeginChild("ime", ImVec2(0, 66), true);
        if (!g_ime.comp.empty())
            ImGui::TextColored(ImVec4(1.0f, 0.95f, 0.6f, 1.0f), "拼音: %s", w2u(g_ime.comp).c_str());
        for (size_t i = 0; i < g_ime.cands.size(); ++i) {
            if (i) ImGui::SameLine();
            if ((int)i == g_ime.sel)
                ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.5f, 1.0f), "%d.%s", (int)i + 1,
                                   w2u(g_ime.cands[i]).c_str());
            else
                ImGui::Text("%d.%s", (int)i + 1, w2u(g_ime.cands[i]).c_str());
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    if (ImGui::Button("取回选中物品", ImVec2(160, 0)) && sel) requestInsert(sel->id);
'@
if (-not $t.Contains($old4)) { throw "锚点4" }
$t = $t.Replace($old4, $new4)

Set-Content $ov -Value $t -Encoding utf8 -NoNewline
"overlay.cpp 已更新"
if (Test-Path .\build\GDIA.dll) { Move-Item .\build\GDIA.dll .\build\GDIA.prev3.dll -Force -ErrorAction SilentlyContinue }
pwsh -NoProfile -File .\build.ps1 2>&1 | Select-Object -First 12