$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $f -Raw

# 1) 等级输入加宽 + 把「清除条件」和匹配计数移到第 1 行
$old1 = @'
    ImGui::SetNextItemWidth(70.0f);
    ImGui::InputInt("##lmin", &g_levelMin, 1, 10);
    ImGui::SameLine();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70.0f);
    ImGui::InputInt("##lmax", &g_levelMax, 1, 10);
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextUnformatted("排序");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f);
    const char* kSorts[] = {"等级↓", "名称", "最近入库"};
    ImGui::Combo("##sort", &g_sort, kSorts, 3);
'@
$new1 = @'
    ImGui::SetNextItemWidth(80.0f);
    ImGui::InputInt("##lmin", &g_levelMin, 1, 10);
    ImGui::SameLine();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    ImGui::InputInt("##lmax", &g_levelMax, 1, 10);
    ImGui::SameLine(0.0f, 20.0f);
    ImGui::TextUnformatted("排序");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f);
    const char* kSorts[] = {"等级↓", "名称", "最近入库"};
    ImGui::Combo("##sort", &g_sort, kSorts, 3);
    ImGui::SameLine(0.0f, 20.0f);
    if (ImGui::Button("清除条件")) {
        g_search[0] = 0;
        g_statName[0] = 0;
        g_statMin = 0;
        g_typeFilter = 0;
        g_levelMin = 1;
        g_levelMax = 100;
        for (bool& b : g_rar) b = true;
    }
'@
if (-not $t.Contains($old1)) { throw "锚点1" }
$t = $t.Replace($old1, $new1)

# 2) 第 2 行只留稀有度 + 类型；属性数值单独一行
$old2 = @'
    ImGui::Combo("##type", &g_typeFilter, typeLabels.data(), (int)typeLabels.size());

    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextUnformatted("属性含");
'@
$new2 = @'
    ImGui::Combo("##type", &g_typeFilter, typeLabels.data(), (int)typeLabels.size());

    // ---- 第 3 行：属性数值门槛
    ImGui::TextUnformatted("属性含");
'@
if (-not $t.Contains($old2)) { throw "锚点2" }
$t = $t.Replace($old2, $new2)

# 3) 删掉原来挂在第 3 行末尾的清除按钮（已移到第 1 行）
$old3 = @'
    ImGui::SameLine(0.0f, 24.0f);
    if (ImGui::Button("清除条件")) {
        g_search[0] = 0;
        g_statName[0] = 0;
        g_statMin = 0;
        g_typeFilter = 0;
        g_levelMin = 1;
        g_levelMax = 100;
        for (bool& b : g_rar) b = true;
    }

    // ---- 应用过滤
'@
$new3 = @'
    // ---- 应用过滤
'@
if (-not $t.Contains($old3)) { throw "锚点3" }
$t = $t.Replace($old3, $new3)

# 4) 匹配计数接在属性数值那一行末尾
$old4 = @'
    if (g_statMin < 0) g_statMin = 0;

    // ---- 应用过滤
'@
$new4 = @'
    if (g_statMin < 0) g_statMin = 0;

    // ---- 应用过滤
'@
$t = $t.Replace($old4, $new4)

Set-Content $f -Value $t -Encoding utf8 -NoNewline
"布局已调整"
if (Test-Path .\build\GDIA.dll) { Move-Item .\build\GDIA.dll .\build\GDIA.oldU.dll -Force -ErrorAction SilentlyContinue }
pwsh -NoProfile -File .\build.ps1 2>&1 | Select-Object -First 8