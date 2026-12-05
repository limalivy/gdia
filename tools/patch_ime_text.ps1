$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $f -Raw
$t = $t.Replace("`r`n", "`n")

# 找到"候选自绘"到"默认提示"之间的整块，重写成中性文案 + 去掉 Ctrl+V 提示与死分支
$start = $t.IndexOf('    if (g_exclusiveFs && (!g_comp.empty() || !g_cands.empty())) {')
$end = $t.IndexOf('    ImGui::SameLine(0.0f, 24.0f);
    if (ImGui::Button("取回选中物品"')
if ($start -lt 0 -or $end -le $start) { throw "区块定位失败 start=$start end=$end" }

$block = @'
    // 输入法组合/候选（自绘）。文案保持中性：拼音、五笔、仓颉、假名都适用。
    if (g_exclusiveFs && (!g_comp.empty() || !g_cands.empty())) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.08f, 0.08f, 0.12f, 0.95f));
        ImGui::BeginChild("ime", ImVec2(0, 46), true);
        if (!g_comp.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.95f, 0.6f, 1.0f), "输入中：%s", w2u_tsf(g_comp).c_str());
            if (!g_cands.empty()) ImGui::SameLine(0.0f, 16.0f);
        }
        for (size_t i = 0; i < g_cands.size(); ++i) {
            if (i) ImGui::SameLine();
            if ((int)i == g_candSel)
                ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.5f, 1.0f), "%d.%s", (int)i + 1,
                                   w2u_tsf(g_cands[i]).c_str());
            else
                ImGui::Text("%d.%s", (int)i + 1, w2u_tsf(g_cands[i]).c_str());
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    ImGui::TextDisabled("点列表选择 · 搜索支持名称/词缀/属性/路径 · 稀有度按名称行颜色判定 · F8 显隐面板");

'@
$t = $t.Substring(0, $start) + $block + $t.Substring($end)
Set-Content $f -Value $t -Encoding utf8 -NoNewline
"已重写候选区与提示行"
Select-String -Path $f -Pattern 'Ctrl\+V|拼音:|真全屏下输入法' | ForEach-Object { $_.LineNumber.ToString() + ': ' + $_.Line.Trim() }
$out = pwsh -NoProfile -File .\build.ps1 2>&1
$out | Select-String -Pattern 'error' | Select-Object -First 5 | ForEach-Object { $_.Line.Trim() }
$out | Select-Object -Last 2