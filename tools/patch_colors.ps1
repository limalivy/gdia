$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $f -Raw

# 1) 字体：中文常用 2500 字不够（幽/缚/· 都缺，被画成 ?），换成完整 CJK
$old1 = @'
        g_cjk = io.Fonts->AddFontFromFileTTF(msyh, 20.0f, nullptr,
                                             io.Fonts->GetGlyphRangesChineseSimplifiedCommon()) != nullptr;
'@
$new1 = @'
        // 常用 2500 字不够：幽/缚/· 等会缺字形被画成 '?'，用完整 CJK 范围
        g_cjk = io.Fonts->AddFontFromFileTTF(msyh, 20.0f, nullptr,
                                             io.Fonts->GetGlyphRangesChineseFull()) != nullptr;
'@
if (-not $t.Contains($old1)) { throw "锚点1（字体）" }
$t = $t.Replace($old1, $new1)

# 2) 颜色码 → 颜色（大小写=明暗），以及逐段渲染
$old2 = @'
static int g_selected = -1;   // 当前选中的物品 id
'@
$new2 = @'
static int g_selected = -1;   // 当前选中的物品 id

// GD 的文本内嵌 ^X 颜色码（^y 魔法词缀、^g 稀有词缀、^E 物理伤害、^H 随机范围…）。
// 大写比小写更亮；^n / ^- 是复位（^- 恢复上一段颜色）。
static ImVec4 colorForCode(char c, const ImVec4& base) {
    const bool bright = (c >= 'A' && c <= 'Z');
    const char k = bright ? (char)(c - 'A' + 'a') : c;
    ImVec4 v = base;
    switch (k) {
        case 'w': v = ImVec4(0.92f, 0.92f, 0.92f, 1.0f); break;  // 白
        case 'y': v = ImVec4(0.90f, 0.80f, 0.28f, 1.0f); break;  // 黄：魔法词缀
        case 'g': v = ImVec4(0.35f, 0.85f, 0.35f, 1.0f); break;  // 绿：稀有词缀
        case 'c': v = ImVec4(0.40f, 0.85f, 1.00f, 1.0f); break;  // 青：闪电
        case 'b': v = ImVec4(0.40f, 0.55f, 1.00f, 1.0f); break;  // 蓝
        case 'r': v = ImVec4(0.90f, 0.30f, 0.30f, 1.0f); break;  // 红
        case 'o': v = ImVec4(0.95f, 0.65f, 0.20f, 1.0f); break;  // 橙
        case 'e': v = ImVec4(0.88f, 0.62f, 0.38f, 1.0f); break;  // 物理伤害（土黄）
        case 'p': v = ImVec4(0.75f, 0.50f, 0.95f, 1.0f); break;  // 紫
        case 'm': v = ImVec4(0.90f, 0.35f, 0.55f, 1.0f); break;  // 品红：流血
        case 't': v = ImVec4(0.55f, 0.45f, 0.85f, 1.0f); break;  // 虚化
        case 'f': v = ImVec4(0.80f, 0.30f, 0.40f, 1.0f); break;  // 活力
        case 'l': v = ImVec4(0.60f, 0.80f, 1.00f, 1.0f); break;  // 浅蓝
        case 's': v = ImVec4(0.70f, 0.70f, 0.70f, 1.0f); break;  // 银：每秒攻击
        case 'h': v = ImVec4(0.55f, 0.55f, 0.55f, 1.0f); break;  // 灰：随机范围
        case 'z': v = ImVec4(0.80f, 0.80f, 0.55f, 1.0f); break;
        case 'n': return base;                                   // 复位
        default: return base;
    }
    if (bright) {
        v.x = ImMin(1.0f, v.x * 1.18f + 0.06f);
        v.y = ImMin(1.0f, v.y * 1.18f + 0.06f);
        v.z = ImMin(1.0f, v.z * 1.18f + 0.06f);
    }
    return v;
}

// 逐段渲染带 ^X 颜色码的文本；没有颜色码时保持 TextWrapped 的换行行为
static void drawGameText(const std::string& raw, const ImVec4& base) {
    if (raw.find('^') == std::string::npos) {
        ImGui::PushStyleColor(ImGuiCol_Text, base);
        ImGui::TextWrapped("%s", raw.c_str());
        ImGui::PopStyleColor();
        return;
    }

    std::vector<ImVec4> stack;
    ImVec4 cur = base;
    size_t i = 0;
    bool first = true;
    while (i < raw.size()) {
        if (raw[i] == '^' && i + 1 < raw.size()) {
            const char code = raw[i + 1];
            if (code == '-') {
                if (!stack.empty()) {
                    cur = stack.back();
                    stack.pop_back();
                }
            } else {
                stack.push_back(cur);
                cur = colorForCode(code, base);
            }
            i += 2;
            continue;
        }
        size_t j = i;
        while (j < raw.size() && raw[j] != '^') ++j;
        if (j > i) {
            ImGui::PushStyleColor(ImGuiCol_Text, cur);
            if (first)
                ImGui::TextUnformatted(raw.c_str() + i, raw.c_str() + j);
            else {
                ImGui::SameLine(0.0f, 0.0f);
                ImGui::TextUnformatted(raw.c_str() + i, raw.c_str() + j);
            }
            ImGui::PopStyleColor();
            first = false;
        }
        i = j;
    }
    if (first) ImGui::TextUnformatted("");
}
'@
if (-not $t.Contains($old2)) { throw "锚点2（颜色函数）" }
$t = $t.Replace($old2, $new2)

# 3) 详情区：改为逐段上色（原来整段剥码 + 单一稀有度色）
$old3 = @'
        ImGui::BeginGroup();
        for (const auto& l : sel->lines) {
            const std::string clean = gdStripColorCodes(l.text);
            if (clean.empty()) {
                ImGui::Spacing();
                continue;
            }
            ImGui::PushStyleColor(ImGuiCol_Text, colorForClass(l.cls));
            ImGui::TextWrapped("%s", clean.c_str());
            ImGui::PopStyleColor();
        }
'@
$new3 = @'
        ImGui::BeginGroup();
        for (const auto& l : sel->lines) {
            if (gdStripColorCodes(l.text).empty()) {
                ImGui::Spacing();
                continue;
            }
            drawGameText(l.text, colorForClass(l.cls));   // 按 ^X 逐段上色（词缀颜色对齐游戏）
        }
'@
if (-not $t.Contains($old3)) { throw "锚点3（详情渲染）" }
$t = $t.Replace($old3, $new3)

Set-Content $f -Value $t -Encoding utf8 -NoNewline
"overlay.cpp 已更新"
if (Test-Path .\build\GDIA.dll) { Move-Item .\build\GDIA.dll .\build\GDIA.old1.dll -Force -ErrorAction SilentlyContinue }
pwsh -NoProfile -File .\build.ps1 2>&1 | Select-Object -First 10