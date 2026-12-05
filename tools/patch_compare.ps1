$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $f -Raw
$t = $t.Replace("`r`n", "`n")
$n = 0

# ---------- 1) 固定状态 ----------
$old0 = @'
static int g_selected = -1;   // 当前选中的物品 id
'@
$new0 = @'
static int g_selected = -1;   // 当前选中的物品 id（未固定那一栏显示它）
static int g_pinned = -1;     // 被固定（对比参照）的物品 id；<=0 表示没有固定
static int g_pinnedSide = -1; // 固定件所在栏：0=左 1=右
'@
if (-not $t.Contains($old0)) { throw "锚点0" }
$t = $t.Replace($old0, $new0); $n++

# ---------- 2) 单栏渲染函数（栏头：固定 / 取回） ----------
$pane = @'
// 一栏装备详情：栏头两个按钮（固定 / 取回）+ 图标 + 逐行文本
static void drawDetailPane(const ItemRecord* it, int side) {
    if (!it) {
        ImGui::TextDisabled("（没有可显示的物品）");
        ImGui::TextDisabled("把装备拖进共享仓库最后一页，它就会被收进来。");
        return;
    }

    const bool isPinned = (g_pinned == (int)it->id);
    if (isPinned) {
        if (ImGui::Button("取消固定", ImVec2(96, 0))) {
            g_pinned = -1;
            g_pinnedSide = -1;
            g_selected = (int)it->id;   // 取消后这件继续显示
        }
    } else {
        if (ImGui::Button("固定", ImVec2(96, 0))) {
            g_pinned = (int)it->id;
            g_pinnedSide = side;
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("取回", ImVec2(96, 0))) requestInsert(it->id);
    ImGui::SameLine();
    if (isPinned) ImGui::TextDisabled("已固定（对比参照）");
    ImGui::Separator();

    auto iconIt = g_icons.find(it->id);
    if (iconIt != g_icons.end() && iconIt->second.srv) {
        const float maxW = 72.0f, maxH = 96.0f;
        const float w = (float)iconIt->second.w;
        const float h = (float)iconIt->second.h;
        float scale = 1.0f;
        if (w > 0 && h > 0) scale = std::min(maxW / w, maxH / h);
        ImGui::Image((ImTextureID)(intptr_t)iconIt->second.srv, ImVec2(w * scale, h * scale));
        ImGui::SameLine();
    } else {
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImVec2 q(p.x + 56.0f, p.y + 56.0f);
        ImU32 col = ImGui::ColorConvertFloat4ToU32(colorForClass(rarityOf(*it)));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, q, col, 8.0f);
        dl->AddRect(p, q, IM_COL32(0, 0, 0, 140), 8.0f);
        ImGui::Dummy(ImVec2(56.0f, 56.0f));
        ImGui::SameLine();
    }
    ImGui::BeginGroup();
    for (const auto& l : it->lines) {
        if (gdStripColorCodes(l.text).empty()) {
            ImGui::Spacing();
            continue;
        }
        drawGameText(l.text, colorForClass(l.cls));   // 按 ^X 逐段上色
    }
    ImGui::EndGroup();
}

'@
$anchor = @'
static void drawPanel() {
'@
if (-not $t.Contains($anchor)) { throw "锚点1（drawPanel）" }
$t = $t.Replace($anchor, $pane + $anchor); $n++

# ---------- 3) 列表 + 详情布局整体替换 ----------
$start = $t.IndexOf('    // 左：结果列表')
$endAnchor = @'
    if (ImGui::Button("取回选中物品", ImVec2(160, 0)) && sel) requestInsert(sel->id);
'@
$end = $t.IndexOf($endAnchor)
if ($start -lt 0 -or $end -le $start) { throw "区块定位失败" }
$end += $endAnchor.Length

$newBlock = @'
    // ---- 固定件：从**全部库存**里找（即使被当前搜索过滤掉，对比参照也要保留在栏里）
    const ItemRecord* pinned = nullptr;
    if (g_pinned > 0) {
        for (const auto& it : items)
            if ((int)it.id == g_pinned) pinned = &it;
        if (!pinned) {   // 已被取回/删除 → 清掉固定状态
            g_pinned = -1;
            g_pinnedSide = -1;
        }
    }
    if (pinned && g_pinnedSide < 0) g_pinnedSide = 0;

    // 左：结果列表
    ImGui::BeginChild("list", ImVec2(420, -34), true);
    if (view.empty()) {
        ImGui::TextDisabled(items.empty() ? "（空）把装备拖进共享仓库最后一页试试" : "（没有匹配的装备）");
    } else {
        for (const auto* it : view) {
            ImGui::PushID((int)it->id);
            const std::string clean = gdStripColorCodes(it->name);
            char label[300];
            snprintf(label, sizeof(label), "Lv%-3u %s%s", it->level, clean.c_str(),
                     (g_pinned == (int)it->id) ? "  [已固定]" : "");
            ImGui::PushStyleColor(ImGuiCol_Text, colorForClass(rarityOf(*it)));
            if (ImGui::Selectable(label, g_selected == (int)it->id)) {
                // 点中的是固定件 → 忽略（不会取消固定、也不切换另一栏）
                if (g_pinned != (int)it->id) g_selected = (int)it->id;
            }
            ImGui::PopStyleColor();
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::SameLine();

    // 右：详情（有固定件时左右各 50%）
    if (pinned) {
        const float half =
            (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        const ItemRecord* leftIt = (g_pinnedSide == 0) ? pinned : sel;
        const ItemRecord* rightIt = (g_pinnedSide == 0) ? sel : pinned;
        ImGui::BeginChild("detailL", ImVec2(half, -34), true);
        drawDetailPane(leftIt, 0);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("detailR", ImVec2(0, -34), true);
        drawDetailPane(rightIt, 1);
        ImGui::EndChild();
    } else {
        ImGui::BeginChild("detail", ImVec2(0, -34), true);
        drawDetailPane(sel, 0);
        ImGui::EndChild();
    }
'@
$t = $t.Substring(0, $start) + $newBlock + $t.Substring($end)
$n++

# ---------- 4) 底部提示补一句固定用法 ----------
$t = $t.Replace('ImGui::TextDisabled("点列表选择 · 搜索支持名称/词缀/属性/路径 · 稀有度按名称行颜色判定 · F8 显隐面板");',
'ImGui::TextDisabled("点列表选择 · 详情栏「固定」后可左右对比 · 取回在栏头 · F8 显隐面板");')
$n++

Set-Content $f -Value $t -Encoding utf8 -NoNewline
"overlay.cpp: $n 处"
if (Get-Process 'Grim Dawn' -ErrorAction SilentlyContinue) {
  Add-Type -TypeDefinition @'
using System; using System.Runtime.InteropServices;
public static class GdMsgAU { [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr h, uint m, IntPtr w, IntPtr l); }
'@
  $g = Get-Process 'Grim Dawn' | Select-Object -First 1
  [void][GdMsgAU]::PostMessage($g.MainWindowHandle, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
  for ($i=0; $i -lt 20; $i++) { Start-Sleep -Seconds 1; if (-not (Get-Process -Id $g.Id -ErrorAction SilentlyContinue)) { break } }
}
if (Test-Path .\build\GDIA.dll) { Move-Item .\build\GDIA.dll .\build\GDIA.prev-cmp.dll -Force -ErrorAction SilentlyContinue }
$out = pwsh -NoProfile -File .\build.ps1 2>&1
$out | Select-String -Pattern 'error' | Select-Object -First 8 | ForEach-Object { $_.Line.Trim() }
$out | Select-Object -Last 2