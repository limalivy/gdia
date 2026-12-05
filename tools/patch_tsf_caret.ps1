$n = 0

# ---------------- 1) tsf.cpp：插入点用真实坐标，不再用屏幕外 ----------------
$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\tsf.cpp')
$t = Get-Content $f -Raw
$t = $t.Replace("`r`n", "`n")

$t = $t.Replace('ITfDocumentMgr* g_prevFocus = nullptr;   // AssociateFocus 记录的原焦点',
@'
ITfDocumentMgr* g_prevFocus = nullptr;   // AssociateFocus 记录的原焦点
// 输入法用来定位候选/组合窗口的插入点矩形。必须是**有效坐标**：
// 返回屏幕外坐标（-30000）会让输入法判定插入点无效而放弃组合（实测 0 次 SetText）。
static RECT g_caret = {8, 60, 12, 80};
'@); $n++

$old = @'
    STDMETHODIMP GetTextExt(TsViewCookie, LONG, LONG, RECT* rc, BOOL* clipped) override {
        if (!rc) return E_INVALIDARG;
        // 故意给一个屏幕外的矩形：即使输入法要定位，也不会出现在屏幕上
        rc->left = -30000;
        rc->top = -30000;
        rc->right = -29990;
        rc->bottom = -29990;
        if (clipped) *clipped = FALSE;
        return S_OK;
    }
    STDMETHODIMP GetScreenExt(TsViewCookie, RECT* rc) override {
        if (!rc) return E_INVALIDARG;
        rc->left = -30000;
        rc->top = -30000;
        rc->right = -29990;
        rc->bottom = -29990;
        return S_OK;
    }
'@
$new = @'
    STDMETHODIMP GetTextExt(TsViewCookie, LONG, LONG, RECT* rc, BOOL* clipped) override {
        if (!rc) return E_INVALIDARG;
        // 用面板里的搜索框位置（由 overlay 每帧更新）：给输入法一个有效的插入点，
        // 否则它会认为无法插入而根本不开始组合。
        *rc = g_caret;
        if (clipped) *clipped = FALSE;
        return S_OK;
    }
    STDMETHODIMP GetScreenExt(TsViewCookie, RECT* rc) override {
        if (!rc) return E_INVALIDARG;
        if (g_hwnd) {
            GetClientRect(g_hwnd, rc);
        } else {
            rc->left = 0;
            rc->top = 0;
            rc->right = 1920;
            rc->bottom = 1080;
        }
        return S_OK;
    }
'@
if (-not $t.Contains($old)) { throw "锚点1（GetTextExt）" }
$t = $t.Replace($old, $new); $n++

# 暴露设置插入点
$t = $t.Replace(@'
bool ready() { return g_inited; }
'@, @'
bool ready() { return g_inited; }

void setCaretRect(int x, int y) {
    g_caret.left = x;
    g_caret.top = y;
    g_caret.right = x + 2;
    g_caret.bottom = y + 20;
}
'@); $n++
Set-Content $f -Value $t -Encoding utf8 -NoNewline
"tsf.cpp: $n 处"

# ---------------- 2) tsf.h ----------------
$h = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\tsf.h')
$th = Get-Content $h -Raw
$th = $th.Replace("`r`n", "`n")
$th = $th.Replace('bool ready();', "bool ready();`n`n// 更新输入法插入点（客户区坐标），用于候选/组合定位`nvoid setCaretRect(int x, int y);")
Set-Content $h -Value $th -Encoding utf8 -NoNewline
"tsf.h 已更新"

# ---------------- 3) gdia.cpp：把 WM_IME_CHAR 加进分支条件（修死代码） ----------------
$g = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\gdia.cpp')
$tg = Get-Content $g -Raw
$tg = $tg.Replace("`r`n", "`n")
$old3 = @'
        if (g_panelVisible &&
            (msg->message == WM_CHAR || msg->message == WM_KEYDOWN || msg->message == WM_KEYUP ||
             msg->message == WM_SYSKEYDOWN || msg->message == WM_SYSKEYUP)) {
'@
$new3 = @'
        if (g_panelVisible &&
            (msg->message == WM_CHAR || msg->message == WM_IME_CHAR /*0x0286*/ ||
             msg->message == WM_KEYDOWN || msg->message == WM_KEYUP || msg->message == WM_SYSKEYDOWN ||
             msg->message == WM_SYSKEYUP)) {
'@
if (-not $tg.Contains($old3)) { throw "锚点3（hook 分支）" }
$tg = $tg.Replace($old3, $new3); $n++
Set-Content $g -Value $tg -Encoding utf8 -NoNewline
"gdia.cpp 已更新（WM_IME_CHAR 兜底生效）"

# ---------------- 4) overlay：每帧把搜索框位置告诉 TSF ----------------
$o = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$to = Get-Content $o -Raw
$to = $to.Replace("`r`n", "`n")
$old4 = @'
        if (g_tsfActive) {
            // 组合结束（EndUIElement）时 TSF 会把最终文本放到 g_committed，这里喂给 ImGui
'@
$new4 = @'
        if (g_tsfActive) {
            // 告诉输入法插入点在哪（搜索框位置），否则它会放弃组合
            tsf::setCaretRect(16, 40);
            // 组合结束（EndUIElement）时 TSF 会把最终文本放到 g_committed，这里喂给 ImGui
'@
if (-not $to.Contains($old4)) { throw "锚点4（overlay caret）" }
$to = $to.Replace($old4, $new4); $n++
Set-Content $o -Value $to -Encoding utf8 -NoNewline
"overlay.cpp 已更新（每帧更新插入点）"
"合计 $n 处"