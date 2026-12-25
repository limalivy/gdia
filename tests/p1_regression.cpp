// 离线集成回归。直接编译业务实现以驱动帧内状态，测试替身和故障注入均不进入正式 DLL。
#include "game/bridge.cpp"
#include "game/hooks.cpp"
#include "ui/panel.cpp"
#include "ui/present.cpp"
#include "game/api.h"
#include "game/abi/msvc_abi.h"
#include "imgui_internal.h"
#include <future>

using namespace gdia;

void testStorage(const std::string& root);
std::string makeHistory(const ItemRecord& replacement);

void check(bool ok, const char* message) {
    if (ok) return;
    fprintf(stderr, "集成回归失败：%s\n", message);
    std::_Exit(1);
}

static void testTransferSacks() {
    auto& a = game::api();
    const auto saved = a;
    a.getPlayerTransfer = [](void* engine) { return static_cast<MsvcVectorView<void*>*>(engine); };
    a.findNextPosition = [](const void*, const void*, void*, bool checkReserved) { return !checkReserved; };
    int pages[3] = {}, item = 0;
    void* sacks[] = {&pages[0], &pages[1], &pages[2]};
    MsvcVectorView<void*> transfer{sacks, sacks + 3, sacks + 3};
    float rect[4] = {};
    size_t page = 0, count = 0;
    check(game::ports::intakeSack(&transfer) == sacks[2], "共享仓库末页入库");
    check(game::ports::findReturnPosition(&transfer, &item, rect, &page, &count) == sacks[1] &&
          page == 2 && count == 3, "取回只查倒数第二页，按原版跳过预约矩形");
    transfer.end = sacks + 1;
    check(game::ports::returnTargetSack(&transfer, &page, &count) == sacks[0] &&
          page == 1 && count == 1, "单页仓库取回");
    transfer.capEnd = sacks;
    check(!game::ports::intakeSack(&transfer) && !game::ports::returnTargetSack(&transfer),
          "拒绝读取越过容量的游戏页向量");
    a = saved;
}

static void testRecovery(const std::string& root) {
    static int engine;
    g_engine = &engine;
    auto& a = game::api();
    a.engineInstance = &g_engine;
    a.getGameInfo = [](void* e) { return e; };
    a.getMainPlayer = [](const void* e) { return const_cast<void*>(e); };
    a.isHardcore = [](const void*) { return false; };
    a.getCloudStorage = [](const void*) { return false; };
    g_storeDir = root;
    g_activeCloudMode = GameCloudState::Disabled;
    check(lib::init(prepareStore(root, g_activeCloudMode)).storeOk, "初始化拾取测试库");
    g_storeInitialized = true;
    g_worldAlive = g_stashOpen = 1;
    g_dataStampCurrent = "test";
    filter_svc::init(root);

    ItemRecord x;
    x.baseRecord = "records/items/test/xa.dbr";
    x.stackSize = 1;
    x.seed = 1;
    x.cloudId = "pickup:{00000000-0000-0000-0000-000000000001}";
    check(storeStagePickup(x) && lib::add(x, "test") && storeCheckpointNow(), "建立未结案拾取");
    // S05 模拟云端主档缺失时未初始化拾取状态，随后从同库镜像恢复。
    resetPickupRecoveryMemory();
    requestHistoryApply(makeHistory(x), StoreConflictAction::AdoptB);
    processStoreConflictResolution();
    check(groundPickupState() == PickupState::Review && groundPickupRecordLocked(1),
          "S05 裁决后从磁盘恢复待核对锁");
    requestInsert(1);
    requestDelete(1);
    check(lib::pendingCount() == 0 && !g_deleteRequest.load(), "S05 核对前禁止取回和删除");
    check(groundPickupRecordLocked(1), "历史恢复前锁定装备 X");
    ItemRecord y;
    y.baseRecord = "records/items/test/yb.dbr";
    y.stackSize = 1;
    y.seed = 2;
    auto history = makeHistory(y);
    requestHistoryCompare(history);
    processStoreConflictResolution();
    check(g_unifiedUiState.activeHistoryId == history, "成功对比历史");
    requestHistoryCompare("missing");
    check(g_unifiedUiState.pending && g_unifiedUiState.activeHistoryId.empty(), "新请求立即清空旧裁决");
    processStoreConflictResolution();
    check(g_unifiedUiState.failed && g_unifiedUiState.activeHistoryId.empty(), "对比失败不展示旧历史");
    clearHistoryCompare();
    processStoreConflictResolution();
    requestHistoryApply(history, StoreConflictAction::AdoptB);
    processStoreConflictResolution();
    ItemRecord now;
    check(lib::read(1, now) && now.seed == 2 && !groundPickupRecordLocked(1), "恢复同库历史后解绑旧编号");
    requestGroundPickupResolution(false);
    processGroundPickupRecovery();
    check(groundPickupState() == PickupState::Ready && lib::read(1, now) && now.seed == 2,
          "撤销 X 时保留同号 Y");
    check(storeStagePickup(x) && lib::add(x, "test") && x.id != 1, "重新入库 X 并分配新编号");
    loadPickupRecovery();
    check(groundPickupRecordLocked(x.id), "按拾取凭据锁定新编号");
    g_pickupStoredId.store(1); // 模拟快照替换与裁决之间的过期编号
    requestGroundPickupResolution(false);
    processGroundPickupRecovery();
    check(!lib::contains(x.id) && lib::contains(1) && groundPickupState() == PickupState::Ready,
          "结案前重新核对，仅删除真正的 X");

    a.getReplica = [](const void*, Replica* rep) {
        writeMsvcString(rep->baseRecord, "test.dbr");
        rep->stackSize = 1;
        rep->gameAffixRerolls = 2;
        rep->gameSeedRerolls = 5;
        rep->enchantmentLevel = 3;
        rep->enchantmentSeed = 41;
    };
    ItemRecord record;
    check(!readCaptureRecord(&engine, record) && record.baseRecord == "test.dbr", "Mod 未知时拒绝捕获");
    check(record.seedRerolls == 2 && record.affixRerolls == 5 &&
          record.enchantmentLevel == 3 && record.enchantmentSeed == 41, "读取原生副本时保留旧档的重掷与附魔字段映射");
    ScopedReplica rebuilt;
    check(tryBuildItemReplica(record, rebuilt.rep) && rebuilt.rep.gameAffixRerolls == 2 &&
          rebuilt.rep.gameSeedRerolls == 5, "取回时两种重掷计数原位往返");
    std::swap(record.seedRerolls, record.affixRerolls);
    check(!game::ports::verifyReconstructedItem(&engine, record), "重掷计数互换时拒绝交付");
    std::swap(record.seedRerolls, record.affixRerolls);
    record.stackSize = 4;
    check(!game::ports::verifyReconstructedItem(&engine, record), "拒绝把四件还原成一件");
    record.stackSize = 1;
    check(game::ports::verifyReconstructedItem(&engine, record), "单件重建校验正常");
    check(lib::enqueueInsert(1), "原版装备正常排队");
    DescQueryParams located;
    located.baseRecord = y.baseRecord;
    std::vector<uint32_t> candidates{1};
    overlay::restrictCodexMatches(candidates, located);
    check(candidates.empty(), "图鉴定位排除排队件");
    processInserts();
    check(lib::pendingContains(1) && g_insertRetryAtMs && !g_pendingItem, "Mod 未知时保留队首并退避");
    static MsvcString mod;
    initMsvcString(mod);
    a.getModName = [](const void*) -> const void* { return &mod; };
    std::string name;
    check(game::ports::queryActiveModName(name) && name.empty(), "明确的原版空串");
    writeMsvcString(mod, "other");
    g_insertRetryAtMs = 0;
    processInserts();
    check(!lib::pendingContains(1) && lib::contains(1), "跨 Mod 取消取回并保留原件");
    check(lib::enqueueInsert(1), "未交付队首恢复可取回");
    lib::pendingPop();
    check(storeBeginReturn(1) && lib::markReturned(1), "交付后在内存中禁用重领");
    g_pendingRemoval = {1, storeVaultId(), g_activeCloudMode, itemContentSignature(now)};
    g_stashOpen = 0;
    processInserts();
    check(!lib::contains(1) && !g_pendingRemoval && !storeInterruptedReturn() && storeWritable(),
          "关仓后仍能补交原件移除并清理凭据");
    StoreConflictReport compared;
    check(storeBuildHistoryCompare(history, compared) && compared.diff.onlyInBCount == 1 &&
          compared.diff.mergeableCount == 0 && compared.diff.skippedOldCount == 1 &&
          !compared.canMergeUniqueAdds, "仅已取回的旧编号不提供合并按钮");
    std::vector<ItemRecord> unchanged;
    check(!storeApplyHistoryAction(history, StoreConflictAction::MergeUniqueAdds, unchanged) &&
          !lib::contains(1), "零新增合并不发布");

    ItemRecord held = y;
    check(lib::add(held, "test") && storeBeginReturn(held.id), "S06 准备未决取回");
    storeShutdown();
    check(lib::init(prepareStore(root, g_activeCloudMode)).storeOk, "S06 重开本地库");
    syncUnifiedConflictState();
    HANDLE hold = CreateFileA((root + "\\return.pending").c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    check(hold != INVALID_HANDLE_VALUE, "S06 暂时占用凭据");
    requestUnifiedConflictAction(StoreConflictAction::ResolvePendingRemove);
    processStoreConflictResolution();
    CloseHandle(hold);
    check(!lib::contains(held.id) && g_unifiedUiState.report.pendingReturn.cleanupOnly && storeIssue(),
          "S06 清理失败时立即同步列表，界面只提供清理重试");
    requestUnifiedConflictAction(StoreConflictAction::ResolvePendingRemove);
    processStoreConflictResolution();
    check(!g_unifiedUiState.report.active && !storeIssue() && storeWritable(), "S06 重试后恢复正常操作");

    codex::setRuntimeLanguage("English", "text_en");
    const auto vanilla = codex::runtimeCatalogStamp("");
    check(vanilla != codex::runtimeCatalogStamp("other"), "描述指纹区分来源");
    codex::setRuntimeLanguage("Chinese", "text_zh");
    check(vanilla != codex::runtimeCatalogStamp(""), "切换已有语言也使描述指纹失效");
    now.id = 0;
    check(lib::add(now, "test"), "建立删除回归记录");
    ItemRecord updated;
    check(lib::updateDisplay(now.id, 50, "test", {}, "changed.tex") &&
          lib::read(now.id, updated) && updated.bitmapName == "changed.tex", "刷新同时更新贴图路径");
    g_refreshMod = "other";
    const auto skipped = g_refreshPerf.skipped;
    check(refreshOne(now.id) && g_refreshPerf.skipped == skipped + 1, "其他来源记录不进入造物流程");
}

static void testFilter() {
    auto job = std::async(std::launch::async, [] {
        overlay::FilterLinkRequest req;
        req.baseRecord = "records/items/test/missing.dbr";
        req.autoAddAffixes = true;
        req.prefixRecord = "records/test/pre.dbr";
        req.suffixRecord = "records/test/post.dbr";
        req.ascendantRecord = "records/test/asc1.dbr";
        req.ascendantRecord2 = "records/test/asc2.dbr";
        overlay::openFilterWithItem(req);
        overlay::openFilterWithItem(req);
        auto cfg = filter_svc::configSnapshot();
        auto* profile = cfg.activeProfile();
        check(profile && profile->precisionRules.size() == 1 &&
              profile->precisionRules.front().conditions.size() == 4, "未知词缀保留四条条件，重复带入去重");
        filter_svc::updateConfig([](auto& c) {
            c.activeProfile()->precisionRules.front().targetBaseRecords.push_back("records/test/different.dbr");
        });
        overlay::openFilterWithItem(req);
        check(filter_svc::configSnapshot().activeProfile()->precisionRules.size() == 1, "复用选中本件的多档规则");
        filter_svc::updateConfig([](auto& c) {
            c.activeProfile()->precisionRules.front().targetBaseRecords = {"records/test/different.dbr"};
        });
        overlay::openFilterWithItem(req);
        check(filter_svc::configSnapshot().activeProfile()->precisionRules.size() == 2, "同主记录不同目标独立建规则");
        filter_svc::updateConfig([](auto& c) { c.activeProfile()->precisionRules.back().enabled = false; });
        overlay::openFilterWithItem(req);
        check(filter_svc::configSnapshot().activeProfile()->precisionRules.size() == 3, "不复用停用规则");
    });
    check(job.wait_for(std::chrono::seconds(10)) == std::future_status::ready, "带入未知词缀超时");
    job.get();
}

static void testGeneralRuleEditor() {
    using namespace gdia::filter;
    using namespace gdia::overlay;
    filter_svc::updateConfigMemory([](FilterConfig& cfg) {
        auto& profile = *cfg.activeProfile();
        profile.precisionRules.clear();
        profile.generalRules = {GeneralRule{}};
    });
    std::string savedDir;
    savedDir.swap(g_storeDir);  // 离线绘制不启动图鉴后台扫描。
    auto& ctx = *ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = io.LogFilename = nullptr;
    io.DisplaySize = {1400, 1100};
    io.Fonts->Build();
    g_activePage = PanelPage::Filter;
    auto frame = [&] {
        bool visible = true;
        ImGui::NewFrame();
        drawPanel(&visible);
        ImGui::Render();
    };
    frame();
    ImGuiWindow* editor = nullptr;
    for (auto* window : ctx.Windows) {
        if (window->Active && std::strstr(window->Name, "/##genBody_")) {
            editor = window;
            break;
        }
    }
    check(editor != nullptr, "通用规则编辑器可见");
    ImGui::ActivateItemByID(editor->GetID("+ 词缀属性"));
    frame();
    const auto cfg = filter_svc::configSnapshot();
    const auto& conditions = cfg.activeProfile()->generalRules.front().conditions;
    check(conditions.size() == 1 && conditions[0].kind == PrecisionCondition::Kind::AffixStat &&
          conditions[0].affixSlot == AffixSlot::Any && conditions[0].statId == "oa",
          "通用规则添加词缀属性使用精准规则的默认值");
    auto* root = editor->RootWindow;
    for (const char* tab : {"图鉴", "仓库"}) {
        g_activePage = PanelPage::Filter;
        check(filter_svc::updateConfigMemory([&](FilterConfig& c) {
            c.activeProfile()->generalRules.front().name = tab;
        }), "准备切页前的待保存编辑");
        ImGui::ActivateItemByID(root->GetID(tab));
        frame();
        check(g_activePage != PanelPage::Filter && !filter_svc::persistenceStatus().dirtyPending,
              "UI-12 离开过滤页时立即写盘");
        filter_svc::init(savedDir);
        const auto reread = filter_svc::configSnapshot();
        check(!reread.activeProfile()->generalRules.empty() && reread.activeProfile()->generalRules.front().name == tab,
              "UI-12 切页后读取实际文件确认保存");
    }
    ImGui::DestroyContext();
    savedDir.swap(g_storeDir);
}

static void testSearchFocus(bool codexPage, bool compact) {
    using namespace gdia::overlay;
    std::string savedDir;
    savedDir.swap(g_storeDir);  // 禁止离线用例启动图鉴扫描。
    auto& ctx = *ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.DisplaySize = {compact ? 490.0f : 1600.0f, 950.0f};
    io.Fonts->Build();
    auto frame = [&] {
        g_modalOpen = false;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("search");
        if (codexPage) drawCodexPanel(0, false, 1, g_modalOpen, g_fullscreen);
        else drawToolbar(false, false, 0, 500000);
        ImGui::End();
        ImGui::Render();
    };
    frame();
    auto* owner = ImGui::FindWindowByName("search");
    auto pressCtrlF = [&] {
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiKey_F, true);
        frame();
        io.AddKeyEvent(ImGuiKey_F, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        frame();
        frame();
    };
    if (!codexPage) {
        for (auto* w : ctx.Windows)
            if (w->Active && std::strstr(w->Name, "/toolbar_")) owner = w;
        pressCtrlF();
        check(!io.WantTextInput && !ctx.ActiveId, "移除快捷键后 Ctrl+F 不应激活仓库搜索");
    }
    check(owner != nullptr, "找到仓库或图鉴筛选入口");
    ImGui::ActivateItemByID(owner->GetID(codexPage ? "筛选" : compact ? "###filters" : "属性"));
    for (int i = 0; i < 4; ++i) frame();
    check(ctx.OpenPopupStack.Size == 1 && ctx.OpenPopupStack.back().Window, "打开属性筛选弹窗");
    auto* popup = ctx.OpenPopupStack.back().Window;
    const auto field = popup->GetID(codexPage ? "属性" : "##stat");
    check(ctx.ActiveId == field && io.WantTextInput, "弹窗首次显示时聚焦属性关键词");
    input::commitImeResult(L"火焰");
    frame();
    const auto* text = ImGui::GetInputTextState(field);
    check(text && text->CurLenW == 2 && text->TextW[0] == L'火' && text->TextW[1] == L'焰',
          "首次打开直接接收输入法提交的中文");
    const auto numeric = popup->GetID(codexPage ? "##属性下限" : "##statmin");
    ImGui::ActivateItemByID(numeric);
    frame();
    frame();
    check(ctx.ActiveId == numeric, "转到数值框后属性搜索框不抢回焦点");
    if (!codexPage) {
        pressCtrlF();
        check(ctx.ActiveId == numeric, "仓库 Ctrl+F 不抢占弹窗焦点");
        g_statName[0] = '\0';
    }
    g_modalOpen = false;
    input::resetText();
    ImGui::DestroyContext();
    savedDir.swap(g_storeDir);
}

// 实机顺序：第一次 ESC 退出编辑，第二次 ESC 关面板，松键只到游戏，F8 重开后再点击。
static void testReopenSearchFocus() {
    using namespace gdia::overlay;
    auto& ctx = *ImGui::CreateContext();
    auto& io = ctx.IO;
    io.IniFilename = io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.DisplaySize = {640, 480};
    io.Fonts->Build();
    char text[64]{};
    ImVec2 center;
    auto frame = [&](bool visible = true) {
        const bool owned = escapeHasOwner();
        ImGui::NewFrame();
        if (visible) {
            ImGui::Begin("仓库搜索测试");
            ImGui::InputText("##search", text, sizeof(text));
            center = ctx.LastItemData.NavRect.GetCenter();
            ImGui::End();
            finishEscape(false, owned, popupOpen());
        }
        ImGui::Render();
    };
    auto click = [&] {
        frame();
        frame();
        io.AddMousePosEvent(center.x, center.y);
        frame();
        io.AddMouseButtonEvent(0, true);
        frame();
        io.AddMouseButtonEvent(0, false);
        for (int i = 0; i < 10; ++i) frame();
        check(ctx.ActiveId && io.WantTextInput, "点击搜索框后持续保持编辑焦点");
    };
    click();
    io.AddKeyEvent(ImGuiKey_Escape, true);
    inputGate().requestEscape();
    frame();
    check(!ctx.ActiveId && !inputGate().consumeClosePanel(), "第一次 ESC 只退出编辑");
    io.AddKeyEvent(ImGuiKey_Escape, false);
    frame();
    io.AddKeyEvent(ImGuiKey_Escape, true);
    inputGate().requestEscape();
    frame();
    check(inputGate().consumeClosePanel() && ImGui::IsKeyDown(ImGuiKey_Escape), "关面板时 ESC 尚未松开");
    input::resetPanel(nullptr, "收起");
    for (int i = 0; i < 120; ++i) frame(false);
    check(!ImGui::IsKeyDown(ImGuiKey_Escape), "隐藏期间不再连发 ESC");
    input::resetPanel(nullptr, "打开");
    click();
    input::commitImeResult(L"火焰");
    frame();
    check(std::string(text) == "火焰", "重开后搜索框可以接收中文提交");

    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddMousePosEvent(5, 6);
    io.AddInputCharacter('x');
    io.AddFocusEvent(false);
    g_visible = true;
    suspendPanel("测试异常挂起");
    check(ctx.InputEventsQueue.Size == 2 && ctx.InputEventsQueue[0].Type == ImGuiInputEventType_MousePos &&
          ctx.InputEventsQueue[1].Type == ImGuiInputEventType_Focus, "挂起清除积压按键和字符，保留鼠标与窗口焦点事件");
    ImGui::DestroyContext();
}

static void testGridTooltip() {
    ImGuiContext& ctx = *ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = io.LogFilename = nullptr;
    io.DisplaySize = {1200, 780};
    io.Fonts->Build();
    io.AddMousePosEvent(50, 50);
    auto hover = [&](const char* name) {
        DescQueryRow row;
        row.name = name;
        // 首帧建立悬停窗口，随后让 ImGui 完成提示框的测量与自动缩放。
        for (int i = 0; i < 3; ++i) {
            ImGui::NewFrame();
            ImGui::SetNextWindowPos({0, 0});
            ImGui::SetNextWindowSize({150, 150});
            ImGui::Begin("grid", nullptr, ImGuiWindowFlags_NoTitleBar);
            overlay::drawGridTile({}, row, false, {76, 76});
            ImGui::End();
            ImGui::Render();
        }
        for (auto* window : ctx.Windows) {
            if (window->Active && !window->Hidden && (window->Flags & ImGuiWindowFlags_Tooltip))
                return window->ContentSize;
        }
        check(false, "悬停仓库装备应显示提示");
        return ImVec2{};
    };
    for (const char* name : {"测试装备长剑", "^R测试^Y装备^-长剑"}) {
        const ImVec2 size = hover(name);
        const ImVec2 expected = ImGui::CalcTextSize("测试装备长剑");
        check(size.x >= expected.x && size.y == expected.y, "普通和彩色装备名应完整横排在一行");
    }
    io.DisplaySize.x = 208;
    for (const char* name : {"测试装备长剑测试装备长剑测试装备长剑测试装备长剑测试装备长剑",
                             "^R测试装备长剑测试装备长剑^Y测试装备长剑测试装备长剑测试装备长剑"}) {
        const auto wrapped = hover(name);
        check(wrapped.x > io.DisplaySize.x / 2 && wrapped.x + 2 * ctx.Style.WindowPadding.x <= io.DisplaySize.x &&
              wrapped.y > ImGui::GetTextLineHeight(), "窄屏长装备名应按可见宽度换行");
    }
    ImGui::DestroyContext();
}

static void testDelete() {
    using namespace gdia::overlay;
    ImGuiContext& ctx = *ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = io.LogFilename = nullptr;
    io.DisplaySize = {1200, 780};
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    unsigned char* pixels;
    int w, h;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    ItemRecord sel;
    sel.id = lib::ids().front();
    sel.name = "test";
    syncPanelIdentity(0);
    DescQueryIdsResult results;
    results.ids = {1, 2, 3};
    panel::GroupedRows groups;
    size_t matched = 0;
    check(collectMatches(results, {}, false, 0, groups, matched) && matched == 3 && groups.ids.size() == 3,
          "移动普通列表后保留匹配数量");
    DescQueryParams located;
    located.baseRecord = "test";
    located.ownershipMod = "other";
    std::vector<uint32_t> ids{sel.id};
    restrictCodexMatches(ids, located);
    check(ids.empty(), "图鉴定位排除其他来源");
    g_typeFilter = "B";
    for (auto types : {std::vector<std::string>{"A","B"}, std::vector<std::string>{"A"}}) {
        g_types = types;
        ImGui::NewFrame();
        ImGui::Begin("types");
        drawTypeFilter(140);
        ImGui::End();
        ImGui::Render();
        check(g_typeFilter == (types.size() == 2 ? "B" : ""), "列表重排保持选择，类型消失才重置");
    }
    g_grid = g_appliedGrouped = true;
    g_groups.members[sel.id] = {1,2,3,4,5,6,7,8,9,10,11,12,13};
    auto frame = [&] {
        ImGui::NewFrame();
        ImGui::Begin("test");
        g_modalOpen = false;
        handleDeleteShortcut(&sel, false);
        drawDeleteConfirmation(false);
        ImGui::End();
        ImGui::Render();
    };
    frame();
    io.AddKeyEvent(ImGuiKey_Delete, true);
    frame();
    check(!g_confirmDelete, "跨页同款组禁止删除代表件");
    io.AddKeyEvent(ImGuiKey_Delete, false);
    frame();
    g_groups.members.clear();
    io.AddKeyEvent(ImGuiKey_Delete, true);
    frame();
    io.AddKeyEvent(ImGuiKey_Delete, false);
    for (int i = 0; i < 5; ++i) frame();
    check(g_confirmDelete == sel.id && ctx.OpenPopupStack.Size == 1, "单件 Delete 正常开启弹窗");
    ImGuiWindow* popup = ctx.OpenPopupStack.back().Window;
    check(popup && ctx.NavId == popup->GetID("取消"), "删除确认默认聚焦取消");
    // ImGui 初次打开时可能隐藏键盘导航，实际用左右键移回取消按钮。
    auto move = [&](ImGuiKey key) {
        io.AddKeyEvent(key, true);
        frame();
        io.AddKeyEvent(key, false);
        frame();
    };
    move(ImGuiKey_LeftArrow);
    move(ImGuiKey_RightArrow);
    check(ctx.NavId == popup->GetID("取消") && !ctx.NavDisableHighlight, "方向键聚焦取消");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    frame();
    check(!g_confirmDelete && !g_deleteRequest.load(), "取消时 Enter 不请求删除");
    io.AddKeyEvent(ImGuiKey_Enter, false);
    frame();
    g_confirmDelete = sel.id;
    for (int i = 0; i < 5; ++i) frame();
    popup = ctx.OpenPopupStack.back().Window;
    move(ImGuiKey_LeftArrow);
    check(ctx.NavId == popup->GetID("确认删除"), "方向键聚焦确认");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    frame();
    check(g_deleteRequest.load() == sel.id, "明确聚焦确认按钮后仍可提交删除");
    g_pinned = g_selected = sel.id;
    const auto generation = lib::generation();
    std::string stamp;
    sel.seed = 999;
    lib::replaceAll({sel}, stamp);
    processDelete();
    syncPanelIdentity(0);
    check(generation != lib::generation() && !g_selected && !g_pinned && lib::contains(sel.id),
          "同模式换库解除固定和选中，旧请求不能删除同号新件");
    io.AddKeyEvent(ImGuiKey_Enter, false);
    frame();
    for (int i = 0; i < 3; ++i) {
        ImGui::NewFrame();
        ImGui::Begin("test");
        if (i == 0) ImGui::OpenPopup("dropdown");
        if (ImGui::BeginPopup("dropdown")) { ImGui::TextUnformatted("item"); ImGui::EndPopup(); }
        ImGui::End();
        ImGui::Render();
    }
    io.AddKeyEvent(ImGuiKey_Escape, true);
    inputGate().requestEscape();
    const bool owned = escapeHasOwner();
    frame();
    finishEscape(false, owned, popupOpen());
    check(owned && !popupOpen() && !inputGate().consumeClosePanel(), "Esc 只关闭下拉菜单");
    inputGate().requestEscape();
    finishEscape(false, false, false);
    check(inputGate().consumeClosePanel(), "无弹窗时关闭主面板");
    ImGui::DestroyContext();
}

static void testPause() {
    static bool paused = true;
    static int resumes = 0, audio = 0;
    auto& a = game::api();
    a.isGameTimePaused = [] { return paused; };
    a.pauseGameTime = [] { paused = true; };
    o_unpauseGameTime = a.unpauseGameTime = [] { paused = false; ++resumes; };
    g_soundManager = g_engine;
    a.soundPause = [](void*) {};
    o_soundUnPause = [](void*) { ++audio; };
    g_wantPause = 1;
    updatePauseStateAt(0);
    updatePauseStateAt(601);
    g_wantPause = 0;
    updatePauseStateAt(700);
    updatePauseStateAt(1301);
    check(paused && !resumes && !audio, "不解除外部暂停");
    g_wantPause = 1;
    updatePauseStateAt(1400);
    updatePauseStateAt(2001);
    hkUnpauseGameTime();
    hkSoundUnPause(g_engine);
    check(!paused && resumes == 1 && audio == 1, "外部唯一一次恢复正常放行");
    updatePauseStateAt(2010);
    hkUnpauseGameTime();
    hkSoundUnPause(g_engine);
    check(paused && resumes == 1 && audio == 1, "自行暂停后保持暂停");
    g_wantPause = 0;
    updatePauseStateAt(2100);
    updatePauseStateAt(2701);
    check(!paused && resumes == 2 && audio == 2, "关面板释放一次");
    g_wantPause = 1;
    updatePauseStateAt(2800);
    g_wantPause = 0;
    updatePauseStateAt(2900);
    updatePauseStateAt(3501);
    check(!paused && resumes == 2, "快速开关无额外恢复");
}

// 使用 Windows 自带的 WARP 软件设备和不可见的测试窗口。无游戏、无钩子、无需独显。
static void testGraphics() {
    using namespace gdia::overlay;
    check(!captureReady() && !canObserveGroundPickup(), "无覆盖层时不捕获");
    HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 320, 240,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(window != nullptr, "创建隐藏测试窗口");
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = 320;
    desc.BufferDesc.Height = 240;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 1;
    desc.OutputWindow = window;
    desc.Windowed = TRUE;
    check(SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
          nullptr, 0, D3D11_SDK_VERSION, &desc, &g_swapChain, &g_device, nullptr, &g_context)), "创建 WARP 交换链");
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    check(ImGui_ImplDX11_Init(g_device, g_context) && ImGui_ImplDX11_CreateDeviceObjects(), "初始化 ImGui 渲染资源");
    g_dxObjectsReady = true;
    check(SUCCEEDED(ensureTarget(g_swapChain)), "建立后缓冲与视图");
    bool heldKey = false;
    check(!f8Pressed(heldKey, true, false) && !f8Pressed(heldKey, true, true) &&
          !f8Pressed(heldKey, false, true) && f8Pressed(heldKey, true, true), "后台按键需重按");
    check(!sameUiThread(1, 2, 1) && !sameUiThread(2, 2, 1) && sameUiThread(1, 1, 1), "线程一致才允许接管");
    g_ready = true;
    g_boundHwnd = window;
    g_boundWinTid = GetCurrentThreadId();
    g_updateTid = GetCurrentThreadId();
    inputGate().markImeStart();
    feedMessage(window, WM_KEYDOWN, VK_ESCAPE, 0);
    check(!imeComposing() && !inputGate().consumeEscape(), "Esc 只取消输入法组合");
    inputGate().markImeStart();
    ime::reset(nullptr);
    check(!imeComposing(), "关闭后清除组合状态");
    auto& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(320, 240);
    io.ConfigInputTrickleEventQueue = false;
    input::commitImeResult(L"中");
    feedMessage(window, WM_IME_CHAR, L'中', 0);
    feedMessage(window, WM_CHAR, L'中', 0);
    feedMessage(window, WM_CHAR, L'x', 0);
    ImGui::NewFrame();
    check(io.InputQueueCharacters.Size == 2 && io.InputQueueCharacters[0] == L'中' &&
          io.InputQueueCharacters[1] == L'x', "提交结果只上屏一次，快速切换英文保留首字母");
    ImGui::GetBackgroundDrawList()->AddRectFilled({1, 1}, {30, 30}, IM_COL32_WHITE);
    ImGui::Render();
    D3D11_VIEWPORT views[2] = {{1,2,60,70,0,1},{80,90,100,110,0,1}};
    g_context->RSSetViewports(2, views);
    D3D11_TEXTURE2D_DESC td{};
    g_bb->GetDesc(&td);
    td.MiscFlags = 0;
    ID3D11Texture2D* texture = nullptr;
    ID3D11RenderTargetView* targets[2] = {g_rtv, nullptr};
    check(SUCCEEDED(g_device->CreateTexture2D(&td, nullptr, &texture)) &&
          SUCCEEDED(g_device->CreateRenderTargetView(texture, nullptr, &targets[1])), "第二绘制目标");
    g_context->OMSetRenderTargets(2, targets, nullptr);
    renderOverlayDrawData(ImGui::GetDrawData());
    D3D11_VIEWPORT actual[2]{};
    UINT count = 2;
    g_context->RSGetViewports(&count, actual);
    ID3D11RenderTargetView* returned[2]{};
    g_context->OMGetRenderTargets(2, returned, nullptr);
    check(count == 2 && !memcmp(actual, views, sizeof(views)) &&
          returned[0] == targets[0] && returned[1] == targets[1], "双视口和多绘制目标完整恢复");
    for (auto* t : returned) t->Release();
    g_context->OMSetRenderTargets(0, nullptr, nullptr);
    targets[1]->Release();
    texture->Release();
    afterPresent(true, S_OK, "test");
    check(!captureReady(), "缺少输入入口时不捕获");
    g_origWndProc = DefWindowProcW;
    afterPresent(true, S_OK, "test");
    check(captureReady(), "完整首帧允许捕获");
    afterPresent(false, E_FAIL, "test");
    check(captureReady(), "辅助链不干扰主链");
    afterPresent(true, E_FAIL, "test");
    check(!captureReady(), "呈现失败时停止捕获");
    o_present = [](IDXGISwapChain*, UINT, UINT) { return S_OK; };
    check(hkPresent(g_swapChain, 0, DXGI_PRESENT_TEST) == S_OK && !captureReady(), "探测帧不开放捕获");
    o_resize = [](IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags) {
        return sc->ResizeBuffers(n, w, h, f, flags);
    };
    ID3D11Texture2D* held = g_bb;
    held->AddRef();  // 模拟外部仍持有引用，强制 ResizeBuffers 失败
    g_wantPause = g_panelBlockInput = g_panelBlockKeyboard = 1;
    check(FAILED(hkResize(g_swapChain, 1, 640, 240, DXGI_FORMAT_UNKNOWN, 0)) && !g_bb && !g_rtv &&
          !g_wantPause && !g_panelBlockInput && !g_panelBlockKeyboard && !g_dxObjectsReady,
          "尺寸切换失败仍释放暂停、输入、视图和后缓冲");
    held->Release();
    for (UINT w : {640u, 320u}) {
        check(SUCCEEDED(hkResize(g_swapChain, 1, w, 240, DXGI_FORMAT_UNKNOWN, 0)) &&
              !g_bb && !g_rtv && !captureReady(), "连续切换尺寸，未持有旧缓冲引用");
        check(SUCCEEDED(ensureTarget(g_swapChain)) && SUCCEEDED(ensureTarget(g_swapChain)), "重建后可复用视图");
        check(!g_dxObjectsReady && ImGui_ImplDX11_CreateDeviceObjects(), "有效后缓冲就绪后重建渲染资源");
        g_dxObjectsReady = true;
    }
    afterPresent(true, S_OK, "test");
    check(captureReady(), "下一有效帧恢复捕获");
    afterPresent(true, DXGI_ERROR_DEVICE_REMOVED, "test");
    check(!captureReady() && !g_ready && !g_bb && !g_rtv, "设备移除时停用并清理");
    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext();
    g_swapChain->Release();
    g_context->Release();
    g_device->Release();
    DestroyWindow(window);
}

int main(int argc, char** argv) {
    check(argc == 2, "必须提供空的临时测试目录");
    testTransferSacks();
    testStorage(argv[1]);
    testRecovery(argv[1]);
    testFilter();
    testGeneralRuleEditor();
    testSearchFocus(false, false);
    testSearchFocus(false, true);
    testSearchFocus(true, false);
    testReopenSearchFocus();
    testGridTooltip();
    testDelete();
    testPause();
    testGraphics();
    storeShutdown();
    puts("存档、取回、拾取恢复、过滤、ImGui 删除和 WARP 渲染回归通过");
    return 0;
}
