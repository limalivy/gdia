$n = 0
$ov = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $ov -Raw
$t = $t.Replace("`r`n", "`n")

# ---- 1) 移除 include ----
$t = $t.Replace("#include " + [char]34 + "tsf.h" + [char]34 + "`n", ""); $n++

# ---- 2) 移除 TSF 状态变量 ----
$t = $t.Replace(@'
static bool g_tsfEnabled = false;   // TSF 接管是否启用（由一次性开关决定）
static bool g_tsfActive = false;
'@, ""); $n++

# ---- 3) 初始化里的开关读取与日志 ----
$t = $t.Replace(@'
    g_tsfEnabled = tsf::enabledByFlag();
    DWORD pid = 0;
    const DWORD winThread = g_hwnd ? GetWindowThreadProcessId(g_hwnd, &pid) : 0;
    logf("OVERLAY ready（%s 字体）· 窗口线程=%lu 当前线程=%lu · TSF=%s", g_cjk ? "中文" : "ASCII",
         (unsigned long)winThread, (unsigned long)GetCurrentThreadId(), g_tsfEnabled ? "开" : "关");
'@, @'
    DWORD pid = 0;
    const DWORD winThread = g_hwnd ? GetWindowThreadProcessId(g_hwnd, &pid) : 0;
    logf("OVERLAY ready（%s 字体）· 窗口线程=%lu 当前线程=%lu", g_cjk ? "中文" : "ASCII",
         (unsigned long)winThread, (unsigned long)GetCurrentThreadId());
'@); $n++

# ---- 4) w2u_tsf → w2u ----
$t = $t.Replace('static std::string w2u_tsf(const std::wstring& w) {', 'static std::string w2u(const std::wstring& w) {')
$t = $t.Replace('w2u_tsf(', 'w2u('); $n++

# ---- 5) 面板里的输入法状态显示：改用本地实现 ----
$t = $t.Replace(@'
    if (g_exclusiveFs && g_tsfActive) {
        const int st = tsf::imeState();
'@, @'
    if (g_exclusiveFs) {
        const int st = imeStateLocal();
'@); $n++

# ---- 6) 删除 drawFrame 里整段 TSF 启用逻辑 ----
$start = $t.IndexOf('    // ---- TSF：仅当"真独占全屏 + 面板可见（世界已暂停）+ 用户开启一次性开关"时启用')
if ($start -lt 0) { throw "未找到 TSF 块" }
$endMarker = @'
    // 指针是否在面板上 → 决定是否屏蔽游戏鼠标
'@
$end = $t.IndexOf($endMarker, $start)
if ($end -le $start) { throw "未找到 TSF 块结尾" }
$t = $t.Substring(0, $start) + $t.Substring($end); $n++

# ---- 7) 删除 tsfActive 导出 ----
$t = $t.Replace("bool tsfActive() { return g_tsfActive; }`n`n", ""); $n++

# ---- 8) 补上本地 imeStateLocal（原本在 tsf.cpp 里，只用到 IMM32） ----
$anchor = @'
static void imeReadCandidates(HWND hwnd) {
'@
$helper = @'
// 输入法状态：0=未知 1=关闭 2=英文 3=中文（纯 IMM32 查询）
static int imeStateLocal() {
    if (!g_hwnd) return 0;
    HIMC ctx = ::ImmGetContext(g_hwnd);
    if (!ctx) return 0;
    const BOOL open = ::ImmGetOpenStatus(ctx);
    DWORD conv = 0, sent = 0;
    ::ImmGetConversionStatus(ctx, &conv, &sent);
    ::ImmReleaseContext(g_hwnd, ctx);
    if (!open) return 1;
    if (conv & IME_CMODE_NATIVE) return 3;
    return 2;
}

'@
if (-not $t.Contains($anchor)) { throw "锚点（imeReadCandidates）" }
$t = $t.Replace($anchor, $helper + $anchor); $n++

Set-Content $ov -Value $t -Encoding utf8 -NoNewline
"overlay.cpp: $n 处"

# ---- 9) gdia.cpp：移除 TSF 按键放行分支与输入追踪 ----
$gd = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\gdia.cpp')
$tg = Get-Content $gd -Raw
$tg = $tg.Replace("`r`n", "`n")
$k = 0
$tg = $tg.Replace(@'
        // TSF 接管时：按键必须**放行**——输入法是通过消息循环拿按键来组合的，
        // 吞掉会导致 TSF 能建立编辑会话却永远收不到击键（实测 33 次 RequestLock、0 次 SetText）。
        if (g_panelVisible && overlay::tsfActive() &&
            (msg->message == WM_KEYDOWN || msg->message == WM_KEYUP || msg->message == WM_SYSKEYDOWN ||
             msg->message == WM_SYSKEYUP)) {
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);  // ImGui 处理退格等
            return got;                                                             // 放行给输入法
        }
'@, ""); $k++

# 输入追踪（TSF 诊断期加的，已无用）
$s = $tg.IndexOf('        // 【诊断】面板可见时记录所有字符/输入法消息')
if ($s -gt 0) {
    $e = $tg.IndexOf('        if (!g_panelBlockInput || !(remove & PM_REMOVE)) return got;', $s)
    if ($e -gt $s) { $tg = $tg.Substring(0, $s) + $tg.Substring($e); $k++ }
}
Set-Content $gd -Value $tg -Encoding utf8 -NoNewline
"gdia.cpp: $k 处"

# ---- 10) gdia.h：移除 tsfActive 声明 ----
$h = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\gdia.h')
$th = Get-Content $h -Raw
$th = $th.Replace("bool tsfActive();   // TSF 是否已接管（接管时按键必须放行给输入法）`n", "")
Set-Content $h -Value $th -Encoding utf8 -NoNewline
"gdia.h 已更新"

# ---- 11) dllmain：去掉 tsf.h 与 detach 逻辑 ----
$dm = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\dllmain.cpp')
$td = Get-Content $dm -Raw
$td = $td.Replace("#include " + [char]34 + "tsf.h" + [char]34 + "`n", "")
$td = $td.Replace(@'
    if (reason == DLL_PROCESS_DETACH) {
        gdia::tsf::clearArmedMarker();   // 干净退出 → 下次仍可启用 TSF
        return TRUE;
    }
'@, "")
Set-Content $dm -Value $td -Encoding utf8 -NoNewline
"dllmain.cpp 已更新"

# ---- 12) build.ps1 移除 tsf.cpp ----
$b = (Join-Path (Split-Path -Parent $PSScriptRoot) 'build.ps1')
$tb = Get-Content $b -Raw
$tb = $tb.Replace("    (Join-Path `$root 'src\tsf.cpp'),`n", "")
Set-Content $b -Value $tb -Encoding utf8 -NoNewline
"build.ps1 已更新"

# ---- 13) 删除源文件 ----
Remove-Item (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\tsf.cpp'),(Join-Path (Split-Path -Parent $PSScriptRoot) 'src\tsf.h') -Force -ErrorAction SilentlyContinue
"已删除 tsf.cpp / tsf.h"