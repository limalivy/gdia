$n = 0

# ---------- 1) tsf.cpp：持久开关 + 崩溃保险 + ITfSource 修正 ----------
$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\tsf.cpp')
$t = Get-Content $f -Raw
$t = $t.Replace("`r`n", "`n")

$old = @'
bool enabledByFlag() {
    wchar_t path[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (!n) return false;
    wcscat_s(path, MAX_PATH, L"\\GDIA\\tsf_on.txt");
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return false;
    // 一次性：读完即删，卡死也不会在下次启动复现
    DeleteFileW(path);
    logf("TSF: 检测到一次性开关，已删除 %ls", path);
    return true;
}
'@
$new = @'
static bool makeFlagPath(wchar_t* path, const wchar_t* name) {
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (!n) return false;
    wcscat_s(path, MAX_PATH, L"\\GDIA\\");
    wcscat_s(path, MAX_PATH, name);
    return true;
}

// 持久开关 + 崩溃保险：
//   tsf_on.txt 存在 → 启用；同时写 tsf_armed.txt 标记"本次已启用"。
//   正常退出（DLL 卸载）时删除标记；若上次是强制重启/崩溃，标记仍在 →
//   本次自动禁用一次（并把标记清掉），避免卡死后开机再进同一个坑。
bool enabledByFlag() {
    wchar_t on[MAX_PATH] = {}, armed[MAX_PATH] = {};
    if (!makeFlagPath(on, L"tsf_on.txt") || !makeFlagPath(armed, L"tsf_armed.txt")) return false;
    if (GetFileAttributesW(on) == INVALID_FILE_ATTRIBUTES) return false;

    if (GetFileAttributesW(armed) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileW(armed);
        logf("TSF: 上次未正常退出（检测到 armed 标记）→ 本次禁用 TSF");
        return false;
    }
    HANDLE h = CreateFileW(armed, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    logf("TSF: 开关存在，本次启用（已写 armed 标记）");
    return true;
}

// DLL 正常卸载时调用：删掉 armed 标记，表示这次是干净退出
void clearArmedMarker() {
    wchar_t armed[MAX_PATH] = {};
    if (!makeFlagPath(armed, L"tsf_armed.txt")) return;
    DeleteFileW(armed);
}
'@
if (-not $t.Contains($old)) { throw "锚点1（开关）" }
$t = $t.Replace($old, $new); $n++

# ITfSource 应当从 ITfUIElementMgr 上取（文档规定的订阅对象）
$old2 = @'
        ITfSource* src = nullptr;
        if (SUCCEEDED(g_tm->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
'@
$new2 = @'
        ITfSource* src = nullptr;
        // 规范做法：UI 元素 sink 由 ITfUIElementMgr 上的 ITfSource 订阅
        if (SUCCEEDED(g_uiMgr->QueryInterface(IID_ITfSource, (void**)&src)) && src) {
'@
if (-not $t.Contains($old2)) { throw "锚点2（ITfSource）" }
$t = $t.Replace($old2, $new2); $n++

# BeginUIElement 打点更详细：记录元素类型/描述，便于判断是不是候选列表
$old3 = @'
    STDMETHODIMP BeginUIElement(DWORD id, BOOL* show) override {
        if (show) *show = FALSE;   // ★ 关键：告诉输入法"候选 UI 我自己画"
        logf("TSF: BeginUIElement id=%lu → 抑制系统候选窗口", (unsigned long)id);
        ReadCandidates(id);
        return S_OK;
    }
'@
$new3 = @'
    STDMETHODIMP BeginUIElement(DWORD id, BOOL* show) override {
        if (show) *show = FALSE;   // ★ 告诉输入法"候选 UI 我自己画"
        logf("TSF: BeginUIElement id=%lu → 已请求抑制系统候选窗口", (unsigned long)id);
        if (g_uiMgr) {
            ITfUIElement* el = nullptr;
            if (SUCCEEDED(g_uiMgr->GetUIElement(id, &el)) && el) {
                BSTR desc = nullptr;
                if (SUCCEEDED(el->GetDescription(&desc)) && desc) {
                    logf("TSF: 元素描述=%ls type=%lu", desc, (unsigned long)el->GetType());
                    SysFreeString(desc);
                } else {
                    logf("TSF: 元素无描述 type=%lu", (unsigned long)el->GetType());
                }
                el->Release();
            }
        }
        ReadCandidates(id);
        return S_OK;
    }
'@
if (-not $t.Contains($old3)) { throw "锚点3（BeginUIElement）" }
$t = $t.Replace($old3, $new3); $n++
Set-Content $f -Value $t -Encoding utf8 -NoNewline
"tsf.cpp: $n 处"

# ---------- 2) tsf.h 声明 clearArmedMarker ----------
$h = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\tsf.h')
$th = Get-Content $h -Raw
$th = $th.Replace("`r`n", "`n")
$th = $th.Replace(@'
// 一次性开关文件路径（%LOCALAPPDATA%\GDIA\tsf_on.txt）。存在则启用并删除该文件。
bool enabledByFlag();
'@, @'
// 持久开关（%LOCALAPPDATA%\GDIA\tsf_on.txt）。存在则启用；
// 同时用 tsf_armed.txt 做"上次是否干净退出"的判定，崩溃后自动禁用一次。
bool enabledByFlag();

// DLL 正常卸载时调用，清除 armed 标记
void clearArmedMarker();
'@)
Set-Content $h -Value $th -Encoding utf8 -NoNewline
"tsf.h 已更新"

# ---------- 3) dllmain：卸载时清标记 ----------
$d = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\dllmain.cpp')
$td = Get-Content $d -Raw
$td = $td.Replace("`r`n", "`n")
$td = $td.Replace('#include "gdia.h"', "#include " + [char]34 + "gdia.h" + [char]34 + "`n#include " + [char]34 + "tsf.h" + [char]34)
$td = $td.Replace(@'
    if (reason == DLL_PROCESS_ATTACH) {
'@, @'
    if (reason == DLL_PROCESS_DETACH) {
        gdia::tsf::clearArmedMarker();   // 干净退出 → 下次仍可启用 TSF
        return TRUE;
    }
    if (reason == DLL_PROCESS_ATTACH) {
'@)
Set-Content $d -Value $td -Encoding utf8 -NoNewline
"dllmain.cpp 已更新"