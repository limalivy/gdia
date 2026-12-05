$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $f -Raw
$changed = 0

# 1) initGraphics：读开关 + 打印线程信息
$old1 = @'
    g_ready = true;
    logf("OVERLAY ready（%s 字体）", g_cjk ? "中文" : "ASCII");
}
'@
$new1 = @'
    g_ready = true;
    g_tsfEnabled = tsf::enabledByFlag();
    DWORD pid = 0;
    const DWORD winThread = g_hwnd ? GetWindowThreadProcessId(g_hwnd, &pid) : 0;
    logf("OVERLAY ready（%s 字体）· 窗口线程=%lu 当前线程=%lu · TSF=%s", g_cjk ? "中文" : "ASCII",
         (unsigned long)winThread, (unsigned long)GetCurrentThreadId(), g_tsfEnabled ? "开" : "关");
}
'@
if (-not $t.Contains($old1)) { throw "锚点1" }
$t = $t.Replace($old1, $new1); $changed++

# 2) drawFrame：面板可见 + 真全屏时启用 TSF，并取回提交文本
$old2 = @'
    loadIconsOnce();
    pumpIcons();
'@
$new2 = @'
    loadIconsOnce();
    pumpIcons();

    // ---- TSF：仅当"真独占全屏 + 面板可见（世界已暂停）+ 用户开启一次性开关"时启用
    if (g_tsfEnabled && g_exclusiveFs && g_visible) {
        if (!g_tsfActive) {
            if (tsf::init(g_hwnd) && tsf::activate()) {
                g_tsfActive = true;
                logf("TSF: 已激活（候选/组合 UI 由面板接管）");
            } else {
                logf("TSF: 激活失败 → 本会话不再尝试，保持原有输入路径");
                g_tsfEnabled = false;
            }
        }
        if (g_tsfActive) {
            const std::wstring done = tsf::takeCommitted();
            if (!done.empty()) {
                ImGuiIO& io = ImGui::GetIO();
                for (wchar_t c : done) io.AddInputCharacterUTF16((ImWchar16)c);
            }
        }
    } else if (g_tsfActive) {
        tsf::deactivate();
        g_tsfActive = false;
        logf("TSF: 已停用");
    }
'@
if (-not $t.Contains($old2)) { throw "锚点2" }
$t = $t.Replace($old2, $new2); $changed++

# 3) 面板底部：TSF 候选条；没有 TSF 时退回原提示
$old3 = @'
    if (g_exclusiveFs)
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.35f, 1.0f),
                           "真全屏下输入法会被系统顶出全屏；中文请用 Ctrl+V 粘贴（在别处复制好文本）");
    else
'@
$new3 = @'
    if (g_exclusiveFs && g_tsfActive && tsf::composing()) {
        const std::vector<std::wstring> cands = tsf::candidates();
        const int selIdx = tsf::selection();
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.08f, 0.08f, 0.12f, 0.95f));
        ImGui::BeginChild("tsf", ImVec2(0, 44), true);
        for (size_t i = 0; i < cands.size(); ++i) {
            if (i) ImGui::SameLine();
            if ((int)i == selIdx)
                ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.5f, 1.0f), "%d.%s", (int)i + 1,
                                   w2u_tsf(cands[i]).c_str());
            else
                ImGui::Text("%d.%s", (int)i + 1, w2u_tsf(cands[i]).c_str());
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    } else if (g_exclusiveFs && g_tsfEnabled)
        ImGui::TextColored(ImVec4(0.6f, 0.9f, 1.0f, 1.0f),
                           "真全屏 + TSF 已开启：打开面板后即可直接输入中文（候选显示在此处）");
    else if (g_exclusiveFs)
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.35f, 1.0f),
                           "真全屏下输入法会被系统顶出全屏；中文请用 Ctrl+V 粘贴（在别处复制好文本）");
    else
'@
if (-not $t.Contains($old3)) { throw "锚点3" }
$t = $t.Replace($old3, $new3); $changed++

# 4) w2u_tsf 工具
$old4 = @'
// ---------------------------------------------------------------- 面板
static void drawPanel() {
'@
$new4 = @'
static std::string w2u_tsf(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string o((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &o[0], n, nullptr, nullptr);
    return o;
}

// ---------------------------------------------------------------- 面板
static void drawPanel() {
'@
if (-not $t.Contains($old4)) { throw "锚点4" }
$t = $t.Replace($old4, $new4); $changed++

Set-Content $f -Value $t -Encoding utf8 -NoNewline
"已应用 $changed 处改动"
pwsh -NoProfile -File .\build.ps1 2>&1 | Select-String -Pattern 'error' | Select-Object -First 8 | ForEach-Object { $_.Line.Trim() }
pwsh -NoProfile -File .\build.ps1 2>&1 | Select-Object -Last 2