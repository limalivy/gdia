$ov = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $ov -Raw

# 1) 头文件：imm.h
if ($t -notmatch '#include <imm\.h>') {
    $t = $t.Replace('#include "gdia.h"', "#include " + [char]34 + "gdia.h" + [char]34 + "`n#include <imm.h>")
}

# 2) IME 组合串提交时间戳 + 探针
$old1 = @'
static std::string g_pendingBytes;
static uint64_t g_pendingAt = 0;
'@
$new1 = @'
static std::string g_pendingBytes;
static uint64_t g_pendingAt = 0;
static uint64_t g_imeCommitAt = 0;   // 最近一次从组合串提交字符的时间
static int g_charProbe = 0;          // 诊断计数（上限内才写日志）

static void logChar(const char* path, unsigned int wp, size_t extra) {
    if (g_charProbe >= 80) return;
    ++g_charProbe;
    logf("字符路径[%s] wp=0x%X 附加=%zu", path, wp, extra);
}
'@
if (-not $t.Contains($old1)) { throw "锚点1" }
$t = $t.Replace($old1, $new1)

# 3) 各分支打点
$t = $t.Replace(@'
    if (IsWindowUnicode(hwnd)) {   // Unicode 窗口类：wParam 直接是 UTF-16
        if (wp > 0 && wp < 0x10000) io.AddInputCharacterUTF16((ImWchar16)wp);
        return;
    }
    if (wp > 0xFF) {   // 已经是完整码位（部分输入法这样提交）
'@, @'
    if (IsWindowUnicode(hwnd)) {   // Unicode 窗口类：wParam 直接是 UTF-16
        logChar("unicode-window", wp, 0);
        if (wp > 0 && wp < 0x10000) io.AddInputCharacterUTF16((ImWchar16)wp);
        return;
    }
    if (wp > 0xFF) {   // 已经是完整码位（部分输入法这样提交）
        logChar("codepoint", wp, 0);
'@)

$t = $t.Replace(@'
    if (acpIsDbcs() && IsDBCSLeadByteEx(GetACP(), (BYTE)b)) {   // 前导字节，等尾字节
        g_pendingBytes.assign(1, b);
        g_pendingAt = now;
        return;
    }
'@, @'
    if (acpIsDbcs() && IsDBCSLeadByteEx(GetACP(), (BYTE)b)) {   // 前导字节，等尾字节
        logChar("dbcs-lead", wp, g_pendingBytes.size());
        g_pendingBytes.assign(1, b);
        g_pendingAt = now;
        return;
    }
'@)

$t = $t.Replace(@'
    for (int i = 0; i < n; ++i) io.AddInputCharacterUTF16((ImWchar16)wbuf[i]);
}
'@, @'
    logChar(g_pendingBytes.empty() ? "byte" : "byte+pend", wp, (size_t)n);
    for (int i = 0; i < n; ++i) io.AddInputCharacterUTF16((ImWchar16)wbuf[i]);
}
'@)

# 4) feedMessage：IME 组合串优先
$old5 = @'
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
$new5 = @'
void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g_ready) return;

    // 输入法提交：直接从组合串里取**原生 Unicode**，不经过 ANSI 代码页，
    // 这是 IME 文本最可靠的来源（字节路径会因前导/尾字节拆包而出错）。
    if (msg == WM_IME_COMPOSITION) {
        if (lp & GCS_RESULTSTR) {
            HIMC ctx = ImmGetContext(hwnd);
            if (ctx) {
                const LONG n = ImmGetCompositionStringW(ctx, GCS_RESULTSTR, nullptr, 0);
                if (n > 0) {
                    std::wstring buf((size_t)n / sizeof(wchar_t), L'\0');
                    ImmGetCompositionStringW(ctx, GCS_RESULTSTR, &buf[0], n);
                    ImGuiIO& io = ImGui::GetIO();
                    for (wchar_t c : buf) io.AddInputCharacterUTF16((ImWchar16)c);
                    g_imeCommitAt = GetTickCount64();
                    if (g_charProbe < 80) {
                        ++g_charProbe;
                        logf("字符路径[ime-result] 长度=%ld", (long)buf.size());
                    }
                }
                ImmReleaseContext(hwnd, ctx);
            }
        }
        return;
    }

    // WM_CHAR 不交给后端：它会按 ANSI 窗口把 wParam 截成单字节（ASCII 正常、中文变 ?）
    if (msg == WM_CHAR || msg == WM_IME_CHAR) {
        // 刚由组合串提交过 → 这批字节是同一批文本，跳过以免重复
        if (g_imeCommitAt && GetTickCount64() - g_imeCommitAt < 80) return;
        feedInputChar(hwnd, (unsigned int)wp);
        return;
    }
    ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
}
'@
if (-not $t.Contains($old5)) { throw "锚点5" }
$t = $t.Replace($old5, $new5)
Set-Content $ov -Value $t -Encoding utf8 -NoNewline
"overlay.cpp 已更新"

# 5) gdia.cpp：队列钩子放行 WM_IME_COMPOSITION
$gd = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\gdia.cpp')
$t2 = Get-Content $gd -Raw
$t2 = $t2.Replace('(msg->message == WM_CHAR || msg->message == WM_IME_CHAR || msg->message == WM_KEYDOWN || msg->message == WM_KEYUP ||',
                  '(msg->message == WM_CHAR || msg->message == WM_IME_CHAR || msg->message == WM_IME_COMPOSITION || msg->message == WM_KEYDOWN || msg->message == WM_KEYUP ||')
Set-Content $gd -Value $t2 -Encoding utf8 -NoNewline
"gdia.cpp 已更新"
if (Test-Path .\build\GDIA.dll) { Move-Item .\build\GDIA.dll .\build\GDIA.old7.dll -Force -ErrorAction SilentlyContinue }
pwsh -NoProfile -File .\build.ps1 2>&1 | Select-Object -First 10