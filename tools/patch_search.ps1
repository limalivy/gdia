$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $f -Raw

$newA = @'
// 类型过滤的取值：baseRecord 里 items/ 之后的第二段目录（swords1h / melee2h / chest ...）。
// 数据驱动，不维护"路径 → 中文名"的映射表。
static std::string typeKeyOf(const ItemRecord& it) {
    static const char kPrefix[] = "records/items/";
    const std::string& p = it.baseRecord;
    const size_t a = p.find(kPrefix);
    if (a == std::string::npos) return std::string("其他");
    const size_t b = a + sizeof(kPrefix) - 1;
    const size_t s1 = p.find('/', b);
    if (s1 == std::string::npos) return p.substr(b);
    const size_t b2 = s1 + 1;
    const size_t s2 = p.find('/', b2);
    if (s2 == std::string::npos) return p.substr(b2);
    return p.substr(b2, s2 - b2);
}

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

// ---- 搜索状态（对齐 iagd ItemSearchRequest 里我们能支撑的部分）
static char g_search[160] = "";
static char g_statName[80] = "";
static int g_statMin = 0;
static int g_typeFilter = 0;                            // 0=全部，>0 为类型表下标+1
static bool g_rar[5] = {true, true, true, true, true};  // 普通/魔法/稀有/史诗/传奇
static int g_levelMin = 1;
static int g_levelMax = 100;
static int g_sort = 0;  // 0=等级↓ 1=名称 2=最近入库

// 稀有度 → g_rar 下标
static int rarityIndex(const ItemRecord& it) {
    switch (rarityOf(it)) {
        case 3: return 1;
        case 4: return 2;
        case 5: return 3;
        case 6: return 4;
        default: return 0;
    }
}

// 关键词：空格分词，全部命中才算。范围 = 显示名 + 各条记录路径 + 每一行属性文本
static bool textMatchesAll(const ItemRecord& it) {
    if (!g_search[0]) return true;
    std::string hay = it.name;
    hay += '\n';
    hay += it.baseRecord;
    hay += '\n';
    hay += it.prefixRecord;
    hay += '\n';
    hay += it.suffixRecord;
    hay += '\n';
    for (const auto& l : it.lines) {
        hay += l.text;
        hay += '\n';
    }
    for (const char* s = g_search; *s;) {
        while (*s == ' ') ++s;
        if (!*s) break;
        const char* e = s;
        while (*e && *e != ' ') ++e;
        const std::string tok(s, e - s);
        if (!containsCI(hay, tok.c_str())) return false;
        s = e;
    }
    return true;
}

// 属性数值门槛：同一行既要含关键词，数值又要 ≥ g_statMin（g_statMin<=0 时只看关键词）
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

$newB = @'
static void drawPanel() {
    const auto items = snapshot();

    // 默认铺满客户区：IniFilename 为空 → FirstUseEver 等价于"每次运行都全屏"，会话内仍可拖动/缩放
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize, ImGuiCond_FirstUseEver);
    ImGui::Begin("GD 装备助手 (GDIA)", &g_visible,
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    {
        const ImVec2 wp = ImGui::GetWindowPos();
        const ImVec2 ws = ImGui::GetWindowSize();
        g_panelRect.left = (LONG)wp.x;
        g_panelRect.top = (LONG)wp.y;
        g_panelRect.right = (LONG)(wp.x + ws.x);
        g_panelRect.bottom = (LONG)(wp.y + ws.y);
    }

    ImGui::TextColored(ImVec4(0.5f, 1.0f, 0.5f, 1.0f), "库存 %zu 件 · 本次取回 %ld 件 · 待回填 %zu",
                       items.size(), g_returned, pendingInsertCount());
    ImGui::SameLine(0.0f, 20.0f);
    ImGui::TextDisabled("引擎%s · 收货页 = 共享仓库最后一页 · 点「取回」后关面板并打开共享仓库即写入",
                        g_engine ? "就绪" : "等待中");
    ImGui::Separator();

    // ---- 类型表：从库存的记录路径动态收集（无映射表）
    std::vector<std::string> types;
    for (const auto& it : items) {
        std::string k = typeKeyOf(it);
        if (std::find(types.begin(), types.end(), k) == types.end()) types.push_back(k);
    }
    std::sort(types.begin(), types.end());

    // ---- 第 1 行：关键词 + 等级区间 + 排序
    ImGui::SetNextItemWidth(380.0f);
    ImGui::InputTextWithHint("##search", "关键词（空格分词，需全部命中：名称/词缀/属性/路径）", g_search,
                             sizeof(g_search));
    ImGui::SameLine();
    ImGui::TextUnformatted("等级");
    ImGui::SameLine();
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

    // ---- 第 2 行：稀有度 + 类型 + 属性数值
    const char* kRarNames[] = {"普通", "魔法", "稀有", "史诗", "传奇"};
    for (int i = 0; i < 5; ++i) {
        if (i) ImGui::SameLine();
        ImGui::Checkbox(kRarNames[i], &g_rar[i]);
    }
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextUnformatted("类型");
    ImGui::SameLine();
    std::vector<const char*> typeLabels;
    typeLabels.reserve(types.size() + 1);
    typeLabels.push_back("全部");
    for (const auto& s : types) typeLabels.push_back(s.c_str());
    ImGui::SetNextItemWidth(140.0f);
    if (g_typeFilter >= (int)typeLabels.size()) g_typeFilter = 0;
    ImGui::Combo("##type", &g_typeFilter, typeLabels.data(), (int)typeLabels.size());

    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextUnformatted("属性含");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.0f);
    ImGui::InputTextWithHint("##stat", "如 物理伤害", g_statName, sizeof(g_statName));
    ImGui::SameLine();
    ImGui::TextUnformatted("数值 ≥");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    ImGui::InputInt("##statmin", &g_statMin, 10, 100);
    if (g_statMin < 0) g_statMin = 0;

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
    bool allRar = true;
    for (bool b : g_rar)
        if (!b) allRar = false;

    std::vector<const ItemRecord*> view;
    view.reserve(items.size());
    for (const auto& it : items) {
        if ((int)it.level < g_levelMin || (int)it.level > g_levelMax) continue;
        if (!allRar && !g_rar[rarityIndex(it)]) continue;
        if (g_typeFilter > 0 && typeKeyOf(it) != types[(size_t)g_typeFilter - 1]) continue;
        if (!textMatchesAll(it)) continue;
        if (!statMatches(it)) continue;
        view.push_back(&it);
    }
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

    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextDisabled("匹配 %zu / %zu", view.size(), items.size());
    ImGui::Separator();

    const ItemRecord* sel = nullptr;
    for (const auto* it : view)
        if ((int)it->id == g_selected) sel = it;
    if (!sel && !view.empty()) {
        sel = view.front();
        g_selected = (int)sel->id;
    }

    // ---- 左：结果列表
    ImGui::BeginChild("list", ImVec2(420, -34), true);
    if (view.empty()) {
        ImGui::TextDisabled(items.empty() ? "（空）把装备拖进共享仓库最后一页试试" : "（没有匹配的装备）");
    } else {
        for (const auto* it : view) {
            ImGui::PushID((int)it->id);
            const std::string clean = gdStripColorCodes(it->name);
            char label[256];
            snprintf(label, sizeof(label), "Lv%-3u %s", it->level, clean.c_str());
            ImGui::PushStyleColor(ImGuiCol_Text, colorForClass(rarityOf(*it)));
            if (ImGui::Selectable(label, g_selected == (int)it->id)) g_selected = (int)it->id;
            ImGui::PopStyleColor();
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::SameLine();

    // ---- 右：详情
    ImGui::BeginChild("detail", ImVec2(0, -34), true);
    if (!sel) {
        ImGui::TextDisabled("没有可显示的物品。");
        ImGui::TextDisabled("把装备拖进共享仓库最后一页，它就会被收进来。");
    } else {
        auto iconIt = g_icons.find(sel->id);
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
            ImU32 col = ImGui::ColorConvertFloat4ToU32(colorForClass(rarityOf(*sel)));
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(p, q, col, 8.0f);
            dl->AddRect(p, q, IM_COL32(0, 0, 0, 140), 8.0f);
            ImGui::Dummy(ImVec2(56.0f, 56.0f));
            ImGui::SameLine();
        }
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
        if (sel->lines.empty())
            ImGui::TextDisabled("（这件没有文本行：可能是旧版本存的，或捕获时没有角色在场）");
        ImGui::EndGroup();
        ImGui::Separator();
        ImGui::TextDisabled("%s", sel->baseRecord.c_str());
        if (!sel->bitmapName.empty()) ImGui::TextDisabled("图标: %s", sel->bitmapName.c_str());
    }
    ImGui::EndChild();

    if (!g_visible) g_panelWanted = false;   // 用户点了标题栏的 X

    if (ImGui::Button("取回选中物品", ImVec2(160, 0)) && sel) requestInsert(sel->id);
    ImGui::SameLine();
    ImGui::TextDisabled("点列表选择 · 搜索支持名称/词缀/属性/路径 · 稀有度按名称行颜色判定 · F8 显隐面板");
    ImGui::End();
}

'@

$iA = $t.IndexOf('static int typeOf(const ItemRecord& it) {')
$iB = $t.IndexOf('static void drawPanel() {')
$iC = $t.IndexOf('static void drawFrame(IDXGISwapChain* sc) {')
if ($iA -lt 0 -or $iB -le $iA -or $iC -le $iB) { throw "区间定位失败 A=$iA B=$iB C=$iC" }

$out = $t.Substring(0, $iA) + $newA + $newB + $t.Substring($iC)
Set-Content $f -Value $out -Encoding utf8 -NoNewline
"替换完成：$($t.Length) -> $($out.Length) 字符"