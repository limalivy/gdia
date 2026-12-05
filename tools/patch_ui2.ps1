$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $f -Raw

# 1) 面板固定全屏：去掉标题栏（不能拖动）、不可缩放/移动/折叠
$old1 = @'
    // 默认铺满客户区：IniFilename 为空 → FirstUseEver 等价于"每次运行都全屏"，会话内仍可拖动/缩放
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize, ImGuiCond_FirstUseEver);
    ImGui::Begin("GD 装备助手 (GDIA)", &g_visible,
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
'@
$new1 = @'
    // 固定全屏：不要标题栏（不能拖动）、不可移动/缩放/折叠
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize, ImGuiCond_Always);
    ImGui::Begin("GD 装备助手 (GDIA)", &g_visible,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
'@
if (-not $t.Contains($old1)) { throw "锚点1（全屏）" }
$t = $t.Replace($old1, $new1)

# 2) 中文字符：ANSI 窗口的 WM_CHAR / WM_IME_CHAR 是代码页字节（DBCS 分两条），需先拼字节再转 Unicode
$old2 = @'
void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_ready) return;
    // WM_CHAR 必须自己喂：GD 的窗口是 ANSI 窗口类，ImGui 后端会走
    // `char ch = (char)wParam` 分支把汉字截断成单字节（ASCII 能用、中文变 ?）。
    if (msg == WM_CHAR) {
        if (wp > 0 && wp < 0x10000) ImGui::GetIO().AddInputCharacterUTF16((ImWchar16)wp);
        return;
    }
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
}
'@
$new2 = @'
// 字符输入：GD 是 ANSI 窗口，WM_CHAR / WM_IME_CHAR 的 wParam 是**当前代码页的字节**，
// 中文（DBCS）还会拆成「前导字节 + 尾字节」两条消息。所以要先攒字节再按 ACP 解码成 Unicode，
// 否则汉字会被当成单字节 UTF-16 喂进去 → 乱码。
static std::string g_pendingBytes;

static void feedInputChar(HWND hwnd, unsigned int wp) {
    ImGuiIO& io = ImGui::GetIO();
    if (IsWindowUnicode(hwnd)) {   // Unicode 窗口类：wParam 直接是 UTF-16
        if (wp > 0 && wp < 0x10000) io.AddInputCharacterUTF16((ImWchar16)wp);
        return;
    }
    const char b = (char)wp;
    if (IsDBCSLeadByteEx(CP_ACP, (BYTE)b)) {   // 前导字节，等尾字节
        g_pendingBytes.assign(1, b);
        return;
    }
    std::string bytes;
    if (!g_pendingBytes.empty()) {
        bytes = g_pendingBytes + b;
        g_pendingBytes.clear();
    } else {
        bytes.assign(1, b);
    }
    wchar_t wbuf[8] = {};
    const int n = MultiByteToWideChar(CP_ACP, 0, bytes.data(), (int)bytes.size(), wbuf, 8);
    for (int i = 0; i < n; ++i) io.AddInputCharacterUTF16((ImWchar16)wbuf[i]);
}

void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_ready) return;
    // WM_CHAR 不交给后端：它会按 ANSI 窗口把 wParam 截成单字节（ASCII 正常、中文变 ?）
    if (msg == WM_CHAR || msg == WM_IME_CHAR) {
        feedInputChar(hwnd, (unsigned int)wp);
        return;
    }
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
}
'@
if (-not $t.Contains($old2)) { throw "锚点2（字符输入）" }
$t = $t.Replace($old2, $new2)

Set-Content $f -Value $t -Encoding utf8 -NoNewline
"overlay.cpp 已更新"
if (Test-Path .\build\GDIA.dll) { Move-Item .\build\GDIA.dll .\build\GDIA.old3.dll -Force -ErrorAction SilentlyContinue }
pwsh -NoProfile -File .\build.ps1 2>&1 | Select-Object -First 10