$f = (Join-Path (Split-Path -Parent $PSScriptRoot) 'src\overlay.cpp')
$t = Get-Content $f -Raw

$block = @'
// ---------------------------------------------------------------- 字符输入
static volatile long g_exclusiveFs = 0;   // 交换链是否独占全屏（仅用于面板提示）
static std::string g_pendingBytes;
static uint64_t g_pendingAt = 0;

// 系统 ANSI 代码页是否双字节（936/950/932…）
static bool acpIsDbcs() {
    static int cached = -1;
    if (cached < 0) {
        CPINFO info = {};
        cached = (GetCPInfo(GetACP(), &info) && info.MaxCharSize > 1) ? 1 : 0;
    }
    return cached != 0;
}

// 输入法按当前代码页**逐字节**投递（GBK 一个字拆成两条消息），所以要攒够再解码。
// 注意顺序：先看是否在等尾字节，再判断是不是新的前导字节 —— GBK 尾字节范围是 0x40–0xFE，
// IsDBCSLeadByteEx 对尾字节也返回真，顺序反了会把每对字节当成两个前导字节。
static void feedInputChar(HWND hwnd, unsigned int wp) {
    ImGuiIO& io = ImGui::GetIO();
    if (wp > 0xFF) {   // 已经是完整码位
        io.AddInputCharacterUTF16((ImWchar16)(wp & 0xFFFF));
        return;
    }
    // 组合（拼音）阶段的 ASCII 是按键回显，不是提交的文本
    if (imeComposing() && wp >= 0x20 && wp < 0x7F) return;

    const char b = (char)wp;
    const uint64_t now = GetTickCount64();
    if (!g_pendingBytes.empty() && now - g_pendingAt > 300) g_pendingBytes.clear();

    std::string bytes;
    if (!g_pendingBytes.empty()) {
        bytes = g_pendingBytes;
        bytes.push_back(b);
        g_pendingBytes.clear();
    } else if (acpIsDbcs() && IsDBCSLeadByteEx(GetACP(), (BYTE)b)) {
        g_pendingBytes.assign(1, b);
        g_pendingAt = now;
        return;
    } else {
        bytes.assign(1, b);
    }

    wchar_t wbuf[8] = {};
    int n = MultiByteToWideChar(GetACP(), 0, bytes.data(), (int)bytes.size(), wbuf, 8);
    if (n == 0 && bytes.size() > 1) n = MultiByteToWideChar(GetACP(), 0, &b, 1, wbuf, 8);
    for (int i = 0; i < n; ++i) io.AddInputCharacterUTF16((ImWchar16)wbuf[i]);
}

// ---------------------------------------------------------------- 面板
static void drawPanel() {
    const auto items = snapshot();

    // 固定全屏：不要标题栏（不能拖动）、不可移动/缩放/折叠
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize, ImGuiCond_Always);
    ImGui::Begin("GD 装备助手 (GDIA)", &g_visible,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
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

    // 类型表：从库存的记录路径动态收集（无映射表）
    std::vector<std::string> types;
    for (const auto& it : items) {
        std::string k = typeKeyOf(it);
        if (std::find(types.begin(), types.end(), k) == types.end()) types.push_back(k);
    }
    std::sort(types.begin(), types.end());

    // 第 1 行：关键词 + 等级区间 + 排序 + 清除
    ImGui::SetNextItemWidth(380.0f);
    ImGui::InputTextWithHint("##search", "关键词（空格分词，需全部命中：名称/词缀/属性/路径）", g_search,
                             sizeof(g_search));
    ImGui::SameLine();
    ImGui::TextUnformatted("等级");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    ImGui::InputInt("##lmin", &g_levelMin, 0, 0);
    ImGui::SameLine();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    ImGui::InputInt("##lmax", &g_levelMax, 0, 0);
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

    // 第 2 行：稀有度 + 类型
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

    // 第 3 行：属性数值门槛
    ImGui::TextUnformatted("属性含");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.0f);
    ImGui::InputTextWithHint("##stat", "如 物理伤害", g_statName, sizeof(g_statName));
    ImGui::SameLine();
    ImGui::TextUnformatted("数值 ≥");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    ImGui::InputInt("##statmin", &g_statMin, 0, 0);
    if (g_statMin < 0) g_statMin = 0;

    // 应用过滤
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

    // 左：结果列表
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

    // 右：详情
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
            if (gdStripColorCodes(l.text).empty()) {
                ImGui::Spacing();
                continue;
            }
            drawGameText(l.text, colorForClass(l.cls));   // 按 ^X 逐段上色（词缀颜色对齐游戏）
        }
        ImGui::EndGroup();
    }
    ImGui::EndChild();

    if (!g_visible) g_panelWanted = false;

    if (g_exclusiveFs)
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.35f, 1.0f),
                           "真全屏下输入法会被系统顶出全屏；中文请用 Ctrl+V 粘贴（在别处复制好文本）");
    else
        ImGui::TextDisabled("点列表选择 · 搜索支持名称/词缀/属性/路径 · 稀有度按名称行颜色判定 · F8 显隐面板");

    ImGui::SameLine(0.0f, 24.0f);
    if (ImGui::Button("取回选中物品", ImVec2(160, 0)) && sel) requestInsert(sel->id);
    ImGui::End();
}

// ---------------------------------------------------------------- 每帧
static void drawFrame(IDXGISwapChain* sc) {
    if (sc) {
        BOOL fs = FALSE;
        if (SUCCEEDED(sc->GetFullscreenState(&fs, nullptr))) g_exclusiveFs = fs ? 1 : 0;
    }
    if (!g_ready || g_disabled) return;

    // ESC：收起面板（游戏菜单不弹出）
    if (g_requestClosePanel) {
        g_requestClosePanel = 0;
        if (g_panelWanted) {
            g_panelWanted = false;
            logf("ESC → 收起面板（游戏菜单不弹出）");
        }
    }

    // F8：只有进了世界、且共享仓库没打开才允许切换
    {
        static bool f8Held = false;
        const bool down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
        if (down && !f8Held && g_worldAlive) {
            if (g_stashOpen) {
                logf("F8 被忽略：共享仓库打开中（面板保持关闭）");
            } else {
                g_panelWanted = !g_panelWanted;
                logf("F8 → 面板意图=%s", g_panelWanted ? "开" : "关");
            }
        }
        f8Held = down;
    }

    g_visible = g_panelWanted && (g_worldAlive != 0) && (g_stashOpen == 0);
    g_panelVisible = g_visible ? 1 : 0;
    g_wantPause = (g_visible && g_worldAlive) ? 1 : 0;

    loadIconsOnce();
    pumpIcons();

    // 指针是否在面板上 → 决定是否屏蔽游戏鼠标
    if (g_hwnd && g_visible) {
        POINT pt = {};
        if (GetCursorPos(&pt)) {
            ScreenToClient(g_hwnd, &pt);
            const long want = pointInPanel(pt.x, pt.y) ? 1 : 0;
            if (want != g_panelBlockInput) {
                g_panelBlockInput = want;
                logf("指针%s面板 → 游戏鼠标%s", want ? "在" : "离开", want ? "屏蔽" : "恢复");
            }
        }
    } else {
        g_panelBlockInput = 0;
    }

    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();

    DXGI_SWAP_CHAIN_DESC bd = {};
    if (SUCCEEDED(sc->GetDesc(&bd)) && bd.BufferDesc.Width > 0 && bd.BufferDesc.Height > 0) {
        ImGui::GetIO().DisplaySize = ImVec2((float)bd.BufferDesc.Width, (float)bd.BufferDesc.Height);
    }

    ImGui::NewFrame();
    if (g_visible) drawPanel();
    ImGui::Render();

    // 后缓冲身份变化（交换链重建/切分辨率）→ 重建 RTV，否则会花屏
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_ID3D11Texture2D, (void**)&bb)) || !bb) return;
    if (bb != g_bb) {
        if (g_bb) g_bb->Release();
        g_bb = bb;
        bb->AddRef();
        if (g_rtv) {
            g_rtv->Release();
            g_rtv = nullptr;
        }
        g_device->CreateRenderTargetView(bb, nullptr, &g_rtv);
    }
    bb->Release();
    if (!g_rtv) return;

    D3D11_VIEWPORT vp = {};
    vp.Width = (float)bd.BufferDesc.Width;
    vp.Height = (float)bd.BufferDesc.Height;
    vp.MaxDepth = 1.0f;
    g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
    g_context->RSSetViewports(1, &vp);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    const HRESULT dr = g_device->GetDeviceRemovedReason();
    if (dr != S_OK) {
        logf("OVERLAY 设备丢失 0x%08lX → 永久停手", (unsigned long)dr);
        g_disabled = true;
        return;
    }
    if (++g_frame % 600 == 0) logf("OVERLAY 已绘制 %u 帧", g_frame);
}

// ---------------------------------------------------------------- 钩子
static HRESULT WINAPI hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!g_initTried) initGraphics(sc);
    if (g_ready && !g_disabled) drawFrame(sc);
    const HRESULT hr = o_present(sc, sync, flags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        logf("Present 返回 0x%08lX → 永久停手", (unsigned long)hr);
        g_disabled = true;
    }
    return hr;
}

static HRESULT WINAPI hkPresent1(IDXGISwapChain1* sc, UINT sync, const DXGI_PRESENT_PARAMETERS* params) {
    if (!g_initTried) initGraphics(sc);
    if (g_ready && !g_disabled) drawFrame(sc);
    const HRESULT hr = o_present1(sc, sync, params);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        logf("Present1 返回 0x%08lX → 永久停手", (unsigned long)hr);
        g_disabled = true;
    }
    return hr;
}

static HRESULT WINAPI hkResize(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt,
                               UINT flags) {
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
    if (g_bb) {
        g_bb->Release();
        g_bb = nullptr;
    }
    if (g_ready) ImGui_ImplDX11_InvalidateDeviceObjects();
    const HRESULT hr = o_resize(sc, count, w, h, fmt, flags);
    if (g_ready) ImGui_ImplDX11_CreateDeviceObjects();
    return hr;
}

// 改 vtable 槽位（返回原函数）
static void* patchSlot(void** vtbl, UINT index, void* hook, const char* name) {
    void* original = vtbl[index];
    if (original == hook) return original;
    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtbl[index], sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        logf("OVERLAY WARN VirtualProtect(%s) 失败 err=%lu", name, GetLastError());
        return original;
    }
    vtbl[index] = hook;
    DWORD ignored = 0;
    VirtualProtect(&vtbl[index], sizeof(void*), oldProtect, &ignored);
    logf("OVERLAY 已挂钩 vtable[%u] %s（原 %p）", index, name, original);
    return original;
}

'@

$dst = $t.IndexOf('void feedMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {')
if ($dst -lt 0) { throw "插入点未找到" }
$t = $t.Substring(0, $dst) + $block + $t.Substring($dst)
Set-Content $f -Value $t -Encoding utf8 -NoNewline
"已插入重建代码，文件行数: " + (Get-Content $f | Measure-Object -Line).Lines
pwsh -NoProfile -File .\build.ps1 2>&1 | Select-Object -First 12