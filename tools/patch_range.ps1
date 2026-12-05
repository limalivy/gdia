$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $f -Raw
$t = $t.Replace("`r`n", "`n")
$n = 0

# ---------- 1) 状态：上下限 + 新排序编号 ----------
$old1 = @'
static int g_statMin = 0;
'@
$new1 = @'
static const int kStatMinDefault = -999999;   // 下限默认值（不启用数值过滤）
static const int kStatMaxDefault = 999999;    // 上限默认值
static int g_statMin = kStatMinDefault;
static int g_statMax = kStatMaxDefault;
'@
if (-not $t.Contains($old1)) { throw "锚点1" }
$t = $t.Replace($old1, $new1); $n++

$t = $t.Replace('static int g_sort = 0;  // 0=等级降序 1=名称 2=最近入库',
                'static int g_sort = 0;  // 0=等级降序 1=等级升序 2=名称 3=最近入库')

# ---------- 2) 数值解析：支持负号、小数、区间 ----------
$old3 = @'
// 一行文本里的第一个整数（"69-113 物理伤害" → 69）；没有数字返回 -1
static int firstIntIn(const std::string& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') continue;
        int v = 0;
        for (size_t j = i; j < s.size() && s[j] >= '0' && s[j] <= '9'; ++j) {
            v = v * 10 + (s[j] - '0');
            if (v > 100000) return 100000;
        }
        return v;
    }
    return -1;
}
'@
$new3 = @'
// 从一行属性文本里取出"当前数值/数值区间"。
//   "69-113 物理伤害"        → [69, 113]   （区间：下限与上限都要落在筛选范围内）
//   "+134% 流血伤害 [131-151]" → [134, 134]  （中括号是浮动范围提示，不算当前值）
//   "-20% 火焰抗性"          → [-20, -20]   （支持负值：装备可能减属性）
//   "每秒攻击 1.93 次"        → [1.93, 1.93]（支持小数）
// 返回 false 表示这一行没有数字（只有文字）。
static bool parseLineValue(const std::string& s, double& lo, double& hi) {
    // 中括号及其后面的浮动范围提示不参与比较
    const size_t cut = s.find('[');
    const std::string t = (cut == std::string::npos) ? s : s.substr(0, cut);

    size_t i = 0;
    while (i < t.size() && !(t[i] >= '0' && t[i] <= '9')) ++i;
    if (i >= t.size()) return false;

    // 首个数字前若紧跟 '-'，视为负值
    const bool neg = (i > 0 && t[i - 1] == '-');

    size_t j = i;
    while (j < t.size() && ((t[j] >= '0' && t[j] <= '9') || t[j] == '.')) ++j;
    double a = atof(t.c_str() + i);
    if (neg) a = -a;

    // "-数字" 紧跟其后 → 区间（如 69-113）
    if (j < t.size() && t[j] == '-' && j + 1 < t.size() && t[j + 1] >= '0' && t[j + 1] <= '9') {
        size_t m = j + 1;
        while (m < t.size() && ((t[m] >= '0' && t[m] <= '9') || t[m] == '.')) ++m;
        const double b = atof(t.c_str() + j + 1);
        lo = (a < b) ? a : b;
        hi = (a < b) ? b : a;
        return true;
    }
    lo = a;
    hi = a;
    return true;
}
'@
if (-not $t.Contains($old3)) { throw "锚点3（firstIntIn）" }
$t = $t.Replace($old3, $new3); $n++

# ---------- 3) 匹配逻辑：上下限 + 区间必须完整落在范围内 ----------
$old4 = @'
static bool statMatches(const ItemRecord& it) {
    if (!g_statName[0]) return true;
    for (const auto& l : it.lines) {
        const std::string clean = gdStripColorCodes(l.text);
        if (!containsCI(clean, g_statName)) continue;
        if (g_statMin <= 0) return true;
        if (firstIntIn(clean) >= g_statMin) return true;
    }
    return false;
}
'@
$new4 = @'
static bool statMatches(const ItemRecord& it) {
    if (!g_statName[0]) return true;
    // 上下限仍是默认值 → 不做数值过滤，只按关键词
    const bool rangeActive = (g_statMin != kStatMinDefault) || (g_statMax != kStatMaxDefault);

    for (const auto& l : it.lines) {
        const std::string clean = gdStripColorCodes(l.text);
        if (!containsCI(clean, g_statName)) continue;
        if (!rangeActive) return true;

        double lo = 0, hi = 0;
        if (!parseLineValue(clean, lo, hi)) continue;   // 这一行没有数字 → 无法比较，跳过
        // 浮动数值：下限与上限都必须落在 [g_statMin, g_statMax] 内
        if (lo >= (double)g_statMin && hi <= (double)g_statMax) return true;
    }
    return false;
}
'@
if (-not $t.Contains($old4)) { throw "锚点4（statMatches）" }
$t = $t.Replace($old4, $new4); $n++

# ---------- 4) UI：上下限两个输入框 ----------
$old5 = @'
    ImGui::SameLine();
    ImGui::TextUnformatted("数值 ≥");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    ImGui::InputInt("##statmin", &g_statMin, 0, 0);
    if (g_statMin < 0) g_statMin = 0;
'@
$new5 = @'
    ImGui::SameLine();
    ImGui::TextUnformatted("数值");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f);
    ImGui::InputInt("##statmin", &g_statMin, 0, 0);
    ImGui::SameLine();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f);
    ImGui::InputInt("##statmax", &g_statMax, 0, 0);
    if (g_statMin > g_statMax) {   // 填反了就交换，避免筛不出任何东西
        const int tmp = g_statMin;
        g_statMin = g_statMax;
        g_statMax = tmp;
    }
'@
if (-not $t.Contains($old5)) { throw "锚点5（UI 数值输入）" }
$t = $t.Replace($old5, $new5); $n++

# ---------- 5) 清除条件：重置为默认上下限 ----------
$t = $t.Replace(@'
        g_statName[0] = 0;
        g_statMin = 0;
'@, @'
        g_statName[0] = 0;
        g_statMin = kStatMinDefault;
        g_statMax = kStatMaxDefault;
'@); $n++

# ---------- 6) 排序：新增等级升序 ----------
$t = $t.Replace('const char* kSorts[] = {"等级降序", "名称", "最近入库"};',
                'const char* kSorts[] = {"等级降序", "等级升序", "名称", "最近入库"};')
$t = $t.Replace('ImGui::Combo("##sort", &g_sort, kSorts, 3);', 'ImGui::Combo("##sort", &g_sort, kSorts, 4);'); $n++

$old7 = @'
    if (g_sort == 0)
        std::sort(view.begin(), view.end(), [](const ItemRecord* a, const ItemRecord* b) {
            if (a->level != b->level) return a->level > b->level;
            return a->id > b->id;
        });
    else if (g_sort == 1)
        std::sort(view.begin(), view.end(),
                  [](const ItemRecord* a, const ItemRecord* b) { return a->name < b->name; });
    else
        std::sort(view.begin(), view.end(),
                  [](const ItemRecord* a, const ItemRecord* b) { return a->id > b->id; });
'@
$new7 = @'
    if (g_sort == 0)          // 等级降序
        std::sort(view.begin(), view.end(), [](const ItemRecord* a, const ItemRecord* b) {
            if (a->level != b->level) return a->level > b->level;
            return a->id > b->id;
        });
    else if (g_sort == 1)     // 等级升序
        std::sort(view.begin(), view.end(), [](const ItemRecord* a, const ItemRecord* b) {
            if (a->level != b->level) return a->level < b->level;
            return a->id > b->id;
        });
    else if (g_sort == 2)     // 名称
        std::sort(view.begin(), view.end(),
                  [](const ItemRecord* a, const ItemRecord* b) { return a->name < b->name; });
    else                      // 最近入库
        std::sort(view.begin(), view.end(),
                  [](const ItemRecord* a, const ItemRecord* b) { return a->id > b->id; });
'@
if (-not $t.Contains($old7)) { throw "锚点7（排序实现）" }
$t = $t.Replace($old7, $new7); $n++

Set-Content $f -Value $t -Encoding utf8 -NoNewline
"overlay.cpp: $n 处"
if (Get-Process 'Grim Dawn' -ErrorAction SilentlyContinue) {
  Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class GdMsgAY { [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l); }
'@
  $g = Get-Process 'Grim Dawn' | Select-Object -First 1
  [void][GdMsgAY]::PostMessage($g.MainWindowHandle, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
  for ($i=0; $i -lt 20; $i++) { Start-Sleep -Seconds 1; if (-not (Get-Process -Id $g.Id -ErrorAction SilentlyContinue)) { break } }
}
if (Test-Path .\build\GDIA.dll) { Move-Item .\build\GDIA.dll .\build\GDIA.prev-range.dll -Force -ErrorAction SilentlyContinue }
$out = pwsh -NoProfile -File .\build.ps1 2>&1
$out | Select-String -Pattern 'error' | Select-Object -First 6 | ForEach-Object { $_.Line.Trim() }
$out | Select-Object -Last 2