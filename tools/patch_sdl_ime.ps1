$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $f -Raw
$t = $t.Replace("`r`n", "`n")
$n = 0

# ---------- 1) IMM32 UI-less 状态 + 读取 ----------
$impl = @'
// ---------------------------------------------------------------- IMM32 自绘输入法 UI
// 照 SDL3 的成熟做法（src/video/windows/SDL_windowskeyboard.c）：
//   * WM_IME_SETCONTEXT 里清掉 ISC_SHOWUI* 标志 → 系统不弹组合/候选窗口（正规通道，无跨进程窗口操作）
//   * WM_IME_STARTCOMPOSITION 仍要 trap，Windows 清标志后也可能弹组合对话框
//   * WM_IME_COMPOSITION 里自己读 GCS_COMPSTR / GCS_RESULTSTR
//   * 候选用 ImmGetCandidateListW 自取，画在面板里
static std::wstring g_comp;                 // 组合串（拼音）
static std::vector<std::wstring> g_cands;   // 候选词
static int g_candSel = 0;

static std::wstring imeStr(HIMC ctx, DWORD what) {
    const LONG n = ::ImmGetCompositionStringW(ctx, what, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring s((size_t)n / sizeof(wchar_t), L'\0');
    ::ImmGetCompositionStringW(ctx, what, &s[0], n);
    return s;
}

static void imeReadCandidates(HWND hwnd) {
    g_cands.clear();
    HIMC ctx = ::ImmGetContext(hwnd);
    if (!ctx) return;
    const DWORD bytes = ::ImmGetCandidateListW(ctx, 0, nullptr, 0);
    if (bytes > 0) {
        std::vector<char> buf(bytes, 0);
        LPCANDIDATELIST list = (LPCANDIDATELIST)buf.data();
        if (::ImmGetCandidateListW(ctx, 0, list, bytes) > 0) {
            g_candSel = (int)list->dwSelection;
            for (DWORD i = 0; i < list->dwCount && i < 9; ++i) {
                if (list->dwOffset[i] >= bytes) break;
                g_cands.push_back(std::wstring((const wchar_t*)(buf.data() + list->dwOffset[i])));
            }
        }
    }
    ::ImmReleaseContext(hwnd, ctx);
}

'@

$anchor = @'
static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
'@
$newAnchor = $impl + $anchor
if (-not $t.Contains($anchor)) { throw "锚点1（wndProc）" }
$t = $t.Replace($anchor, $newAnchor); $n++

# ---------- 2) wndProc 里接管 IME 消息 ----------
$old2 = @'
static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_ready && g_visible) {
        ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
        ImGuiIO& io = ImGui::GetIO();
'@
$new2 = @'
static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_ready && g_visible) {
        // ---- 自绘输入法 UI：告诉系统不要弹出组合/候选窗口（SDL3 同款做法）
        if (msg == WM_IME_SETCONTEXT) {
            const LPARAM masked =
                lp & ~(LPARAM)(ISC_SHOWUICOMPOSITIONWINDOW | ISC_SHOWUIALLCANDIDATEWINDOW);
            return CallWindowProcW(g_origWndProc, hwnd, msg, wp, masked);
        }
        if (msg == WM_IME_STARTCOMPOSITION) {
            g_comp.clear();
            g_cands.clear();
            return 1;   // 拦住：Windows 清标志后仍可能弹组合对话框
        }
        if (msg == WM_IME_COMPOSITION) {
            HIMC ctx = ::ImmGetContext(hwnd);
            if (ctx) {
                if (lp & GCS_RESULTSTR) {
                    const std::wstring done = imeStr(ctx, GCS_RESULTSTR);
                    if (!done.empty()) {
                        ImGuiIO& ioo = ImGui::GetIO();
                        for (wchar_t c : done) ioo.AddInputCharacterUTF16((ImWchar16)c);
                    }
                    g_comp.clear();
                    g_cands.clear();
                }
                if (lp & GCS_COMPSTR) g_comp = imeStr(ctx, GCS_COMPSTR);
                ::ImmReleaseContext(hwnd, ctx);
            }
            return 1;
        }
        if (msg == WM_IME_ENDCOMPOSITION) {
            g_comp.clear();
            g_cands.clear();
            return 1;
        }
        if (msg == WM_IME_NOTIFY) {
            imeReadCandidates(hwnd);
            return 1;
        }

        ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
        ImGuiIO& io = ImGui::GetIO();
'@
if (-not $t.Contains($old2)) { throw "锚点2（wndProc 头部）" }
$t = $t.Replace($old2, $new2); $n++

# ---------- 3) 停用 TSF 激活（保留代码以便回看） ----------
$old3 = @'
    if (g_tsfEnabled && g_exclusiveFs && g_visible) {
'@
$new3 = @'
    // TSF 路线已验证不可行（输入法不通过 ITextStoreACP 工作），改为 IMM32 自绘方案，
    // 这里显式禁用，保留代码备查。
    if (false && g_tsfEnabled && g_exclusiveFs && g_visible) {
'@
if (-not $t.Contains($old3)) { throw "锚点3（TSF 激活）" }
$t = $t.Replace($old3, $new3); $n++

# ---------- 4) 面板底部画拼音 + 候选（用 IMM32 的数据） ----------
$old4 = @'
    if (g_exclusiveFs && g_tsfActive && (tsf::composing() || !tsf::compositionText().empty())) {
'@
$new4 = @'
    if (g_exclusiveFs && (!g_comp.empty() || !g_cands.empty())) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.08f, 0.08f, 0.12f, 0.95f));
        ImGui::BeginChild("ime", ImVec2(0, 46), true);
        if (!g_comp.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.95f, 0.6f, 1.0f), "拼音: %s", w2u_tsf(g_comp).c_str());
            if (!g_cands.empty()) ImGui::SameLine(0.0f, 16.0f);
        }
        for (size_t i = 0; i < g_cands.size(); ++i) {
            if (i) ImGui::SameLine();
            if ((int)i == g_candSel)
                ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.5f, 1.0f), "%d.%s", (int)i + 1,
                                   w2u_tsf(g_cands[i]).c_str());
            else
                ImGui::Text("%d.%s", (int)i + 1, w2u_tsf(g_cands[i]).c_str());
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    } else if (false && g_exclusiveFs && g_tsfActive &&
               (tsf::composing() || !tsf::compositionText().empty())) {
'@
if (-not $t.Contains($old4)) { throw "锚点4（候选 UI）" }
$t = $t.Replace($old4, $new4); $n++

Set-Content $f -Value $t -Encoding utf8 -NoNewline
"overlay.cpp: $n 处"
$out = pwsh -NoProfile -File .\build.ps1 2>&1
$out | Select-String -Pattern 'error' | Select-Object -First 6 | ForEach-Object { $_.Line.Trim() }
$out | Select-Object -Last 2