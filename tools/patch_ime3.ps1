$gd = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\gdia.cpp')
$t = Get-Content $gd -Raw

# 1) IME 消息：喂给 overlay 之后**放行**（不能吞，否则输入法无法完成组合）
$old1 = @'
        if (g_panelVisible &&
            (msg->message == WM_CHAR || msg->message == WM_IME_CHAR || msg->message == WM_IME_COMPOSITION || msg->message == WM_KEYDOWN || msg->message == WM_KEYUP ||
             msg->message == WM_SYSKEYDOWN || msg->message == WM_SYSKEYUP)) {
'@
$new1 = @'
        // 输入法消息必须放行：吞掉它们输入法就停摆（组合无法完成）。
        // 我们只在旁边把结果串读出来喂给面板。
        if (g_panelVisible && isImeMessage(msg->message)) {
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            return got;
        }
        if (g_panelVisible &&
            (msg->message == WM_CHAR || msg->message == WM_KEYDOWN || msg->message == WM_KEYUP ||
             msg->message == WM_SYSKEYDOWN || msg->message == WM_SYSKEYUP)) {
'@
if (-not $t.Contains($old1)) { throw "锚点1" }
$t = $t.Replace($old1, $new1)

# 2) isImeMessage 辅助
$old2 = @'
static bool isMouseMessage(UINT m) { return m >= WM_MOUSEFIRST && m <= WM_MOUSELAST; }
'@
$new2 = @'
static bool isMouseMessage(UINT m) { return m >= WM_MOUSEFIRST && m <= WM_MOUSELAST; }

// 输入法相关消息（WM_IME_STARTCOMPOSITION..WM_IME_COMPOSITION 与 0x0281..0x0291 区间）
static bool isImeMessage(UINT m) {
    return (m >= 0x010D && m <= 0x010F) || (m >= 0x0281 && m <= 0x0291);
}
'@
if (-not $t.Contains($old2)) { throw "锚点2" }
$t = $t.Replace($old2, $new2)
Set-Content $gd -Value $t -Encoding utf8 -NoNewline
"gdia.cpp 已更新"

# 3) overlay：WM_IME_COMPOSITION 只读结果串，不再返回（保持放行）；抑制窗口放宽到 200ms
$ov = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t2 = Get-Content $ov -Raw
$t2 = $t2.Replace('if (g_imeCommitAt && GetTickCount64() - g_imeCommitAt < 80) return;',
                  'if (g_imeCommitAt && GetTickCount64() - g_imeCommitAt < 200) return;')
Set-Content $ov -Value $t2 -Encoding utf8 -NoNewline
"overlay.cpp 已更新"
if (Test-Path .\build\GDIA.dll) { Move-Item .\build\GDIA.dll .\build\GDIA.old8.dll -Force -ErrorAction SilentlyContinue }
pwsh -NoProfile -File .\build.ps1 2>&1 | Select-Object -First 10