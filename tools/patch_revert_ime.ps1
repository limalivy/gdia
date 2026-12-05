$gd = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\gdia.cpp')
$t = Get-Content $gd -Raw

# 1) 去掉 isImeMessage 专用分支（IME 消息本来就会走"非鼠标消息 → 放行"的路径）
$old1 = @'
        // 输入法消息必须放行：吞掉它们输入法就停摆（组合无法完成）。
        // 我们只在旁边把结果串读出来喂给面板。
        if (g_panelVisible && isImeMessage(msg->message)) {
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            return got;
        }
'@
if (-not $t.Contains($old1)) { throw "锚点1" }
$t = $t.Replace($old1, "")

# 2) 恢复：始终调用 TranslateMessage（跳过它会让普通按键完全不产生 WM_CHAR）
$old2 = @'
            // 输入法开启时不要代翻译：否则拼音按键会被额外转成拉丁字符，混进输入框（偶发乱码）
            if ((msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) &&
                !overlay::imeOpen(msg->hwnd))
                TranslateMessage(msg);
'@
$new2 = @'
            if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) TranslateMessage(msg);
'@
if (-not $t.Contains($old2)) { throw "锚点2" }
$t = $t.Replace($old2, $new2)

# 3) 删掉不再使用的 isImeMessage 与 imeOpen 声明
$old3 = @'

// 输入法相关消息（WM_IME_STARTCOMPOSITION..WM_IME_COMPOSITION 与 0x0281..0x0291 区间）
static bool isImeMessage(UINT m) {
    return (m >= 0x010D && m <= 0x010F) || (m >= 0x0281 && m <= 0x0291);
}
'@
if ($t.Contains($old3)) { $t = $t.Replace($old3, "") }
Set-Content $gd -Value $t -Encoding utf8 -NoNewline
"gdia.cpp 已回退"

# 4) overlay：去掉 WM_IME_COMPOSITION 分支与 imeOpen（回到 08:43 的行为）
$ov = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t2 = Get-Content $ov -Raw
$i = $t2.IndexOf('    // 输入法提交：直接从组合串里取**原生 Unicode**')
$j = $t2.IndexOf('    // WM_CHAR 不交给后端')
if ($i -gt 0 -and $j -gt $i) {
    $t2 = $t2.Substring(0, $i) + $t2.Substring($j)
    "已删除 WM_IME_COMPOSITION 分支"
}
$old4 = @'
// 输入法是否处于打开状态（中文输入时应当跳过我们自己补的 TranslateMessage，
// 否则拼音按键会被额外转成拉丁字符，和提交的汉字混在一起 → 偶发乱码）
bool imeOpen(HWND hwnd) {
    HIMC ctx = ImmGetContext(hwnd);
    if (!ctx) return false;
    const BOOL open = ImmGetOpenStatus(ctx);
    ImmReleaseContext(hwnd, ctx);
    return open != FALSE;
}

'@
if ($t2.Contains($old4)) { $t2 = $t2.Replace($old4, ""); "已删除 imeOpen" }
$t2 = $t2.Replace('        if (g_imeCommitAt && GetTickCount64() - g_imeCommitAt < 200) return;', '')
$t2 = $t2.Replace('static uint64_t g_imeCommitAt = 0;   // 最近一次从组合串提交字符的时间
', '')
Set-Content $ov -Value $t2 -Encoding utf8 -NoNewline
"overlay.cpp 已回退"

# 5) gdia.h 去掉 imeOpen 声明
$h = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\gdia.h')
$t3 = Get-Content $h -Raw
$t3 = $t3.Replace('
// 输入法是否打开（打开时不要自己 TranslateMessage）
bool imeOpen(HWND hwnd);
', '')
Set-Content $h -Value $t3 -Encoding utf8 -NoNewline
"gdia.h 已回退"
if (Test-Path .\build\GDIA.dll) { Move-Item .\build\GDIA.dll .\build\GDIA.old9.dll -Force -ErrorAction SilentlyContinue }
pwsh -NoProfile -File .\build.ps1 2>&1 | Select-Object -First 12