$ov = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $ov -Raw

$old1 = @'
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
'@

$new1 = @'
static std::string g_pendingBytes;
static uint64_t g_pendingAt = 0;

// 系统 ANSI 代码页是否是双字节（936/950/932…）
static bool acpIsDbcs() {
    static int cached = -1;
    if (cached < 0) {
        CPINFO info = {};
        cached = (GetCPInfo(GetACP(), &info) && info.MaxCharSize > 1) ? 1 : 0;
    }
    return cached != 0;
}

// 输入法是否处于打开状态（中文输入时应当跳过我们自己补的 TranslateMessage，
// 否则拼音按键会被额外转成拉丁字符，和提交的汉字混在一起 → 偶发乱码）
bool imeOpen(HWND hwnd) {
    HIMC ctx = ImmGetContext(hwnd);
    if (!ctx) return false;
    const BOOL open = ImmGetOpenStatus(ctx);
    ImmReleaseContext(hwnd, ctx);
    return open != FALSE;
}

static void feedInputChar(HWND hwnd, unsigned int wp) {
    ImGuiIO& io = ImGui::GetIO();
    if (IsWindowUnicode(hwnd)) {   // Unicode 窗口类：wParam 直接是 UTF-16
        if (wp > 0 && wp < 0x10000) io.AddInputCharacterUTF16((ImWchar16)wp);
        return;
    }
    if (wp > 0xFF) {   // 已经是完整码位（部分输入法这样提交）
        io.AddInputCharacterUTF16((ImWchar16)(wp & 0xFFFF));
        return;
    }

    const char b = (char)wp;
    const uint64_t now = GetTickCount64();
    if (acpIsDbcs() && IsDBCSLeadByteEx(GetACP(), (BYTE)b)) {   // 前导字节，等尾字节
        g_pendingBytes.assign(1, b);
        g_pendingAt = now;
        return;
    }
    if (!g_pendingBytes.empty() && now - g_pendingAt > 300) g_pendingBytes.clear();  // 陈旧前导字节

    std::string bytes = g_pendingBytes;
    bytes.push_back(b);
    g_pendingBytes.clear();

    wchar_t wbuf[8] = {};
    int n = MultiByteToWideChar(GetACP(), 0, bytes.data(), (int)bytes.size(), wbuf, 8);
    if (n == 0 && bytes.size() > 1)   // 拼接失败：只解当前字节，别把这个字符也丢掉
        n = MultiByteToWideChar(GetACP(), 0, &b, 1, wbuf, 8);
    for (int i = 0; i < n; ++i) io.AddInputCharacterUTF16((ImWchar16)wbuf[i]);
}
'@
if (-not $t.Contains($old1)) { throw "锚点1（字符输入）" }
$t = $t.Replace($old1, $new1)
Set-Content $ov -Value $t -Encoding utf8 -NoNewline
"overlay.cpp 已更新"

# gdia.cpp：输入法打开时不补 TranslateMessage
$gd = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\gdia.cpp')
$t2 = Get-Content $gd -Raw
$old2 = @'
            if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) TranslateMessage(msg);
'@
$new2 = @'
            // 输入法开启时不要代翻译：否则拼音按键会被额外转成拉丁字符，混进输入框（偶发乱码）
            if ((msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) &&
                !overlay::imeOpen(msg->hwnd))
                TranslateMessage(msg);
'@
if (-not $t2.Contains($old2)) { throw "锚点2（TranslateMessage）" }
$t2 = $t2.Replace($old2, $new2)
Set-Content $gd -Value $t2 -Encoding utf8 -NoNewline
"gdia.cpp 已更新"

# gdia.h：声明
$h = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\gdia.h')
$t3 = Get-Content $h -Raw
$old3 = @'
void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
'@
$new3 = @'
void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
// 输入法是否打开（打开时不要自己 TranslateMessage）
bool imeOpen(HWND hwnd);
'@
if (-not $t3.Contains($old3)) { throw "锚点3（头文件）" }
$t3 = $t3.Replace($old3, $new3)
Set-Content $h -Value $t3 -Encoding utf8 -NoNewline
"gdia.h 已更新"