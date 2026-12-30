// 离线集成回归。直接编译业务实现以驱动帧内状态，测试替身和故障注入均不进入正式 DLL。
#include "game/bridge.cpp"
#include "game/hooks.cpp"
#include "ui/panel.cpp"
#include "platform/instance_guard.h"
#include "platform/panel_prefs.h"
#include "ui/dinput_filter.h"
#include "ui/present.cpp"
#include "game/api.h"
#include "game/abi/msvc_abi.h"
#include "imgui_internal.h"
#include <fstream>
#include <future>

using namespace gdia;

void testStorage(const std::string& root);
std::string makeHistory(const ItemRecord& replacement);

void check(bool ok, const char* message) {
    if (ok) return;
    fprintf(stderr, "集成回归失败：%s\n", message);
    std::_Exit(1);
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

    ItemRecord x;
    x.baseRecord = "records/items/test/xa.dbr";
    x.stackSize = 1;
    x.seed = 1;
    check(lib::add(x, "test") && storeCheckpointNow(), "建立初始测试记录");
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
    check(lib::read(1, now) && now.seed == 2, "恢复同库历史后记录同步更新");

    // 验证新版 2 钩子地面拾取：进包前拦截成功时跳过原版 GiveItemToCharacter，并在命令返回后回收对象；
    // 写入失败（例如 Mod 未知）时原样放行进背包且不回收。
    static int s_origGiveCalls = 0;
    static int s_destroyedCalls = 0;
    static void* s_lastDestroyed = nullptr;
    static void* s_fakeOm = &engine;
    o_giveItemToCharacter = [](void*, void*, bool, bool) { ++s_origGiveCalls; };
    o_executePickup = [](void* cmd) { hkGiveItemToCharacter(&engine, cmd, false, true); };
    a.getObjectManager = []() -> void* { return s_fakeOm; };
    a.destroyObjectEx = [](void*, void* obj, const char*, int) {
        ++s_destroyedCalls;
        s_lastDestroyed = obj;
    };
    s_origGiveCalls = 0;
    s_destroyedCalls = 0;
    s_lastDestroyed = nullptr;
    int fakeGroundItem = 42;
    hkExecutePickup(&fakeGroundItem);
    check(s_origGiveCalls == 1 && s_destroyedCalls == 0 && s_lastDestroyed == nullptr,
          "未满足捕获条件时原样放行进包且不回收");

    a.getReplica = [](const void*, Replica* out) {
        auto& rep = *out;
        writeMsvcString(rep.baseRecord, "test.dbr");
        rep.stackSize = 1;
    };
    ItemRecord record;
    check(!readCaptureRecord(&engine, record) && record.baseRecord == "test.dbr", "Mod 未知时拒绝捕获");
    record.stackSize = 4;
    check(!game::ports::verifyReconstructedItem(&engine, record), "拒绝把四件还原成一件");
    record.stackSize = 1;
    check(game::ports::verifyReconstructedItem(&engine, record), "单件重建校验正常");
    check(lib::enqueueInsert(1), "原版装备正常排队");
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
    check(lib::markReturned(1), "交付后在内存中禁用重领");
    g_pendingRemoval = {1, storeVaultId(), g_activeCloudMode, itemContentSignature(now)};
    refreshStoreIssueFromState();
    check(storeIssue() != nullptr && std::string(storeIssue()).find("[E505]") != std::string::npos,
          "内存补交移除期间展示 E505 提示");
    g_stashOpen = 0;
    processInserts();
    check(!lib::contains(1) && !g_pendingRemoval && storeIssue() == nullptr && storeWritable(),
          "关仓后仍能在当前进程内存补交原件移除并自动恢复可写");
    StoreConflictReport compared;
    check(storeBuildHistoryCompare(history, compared) && compared.diff.onlyInBCount == 1 &&
          compared.diff.mergeableCount == 0 && compared.diff.skippedOldCount == 1 &&
          !compared.canMergeUniqueAdds, "仅已取回的旧编号不提供合并按钮");
    std::vector<ItemRecord> unchanged;
    check(!storeApplyHistoryAction(history, StoreConflictAction::MergeUniqueAdds, unchanged) &&
          !lib::contains(1), "零新增合并不发布");

    // 端到端纯内存取回链路与边界回归：点击取回/仓库满/AddItem 拒收均零改档，仅真实转移成功后落盘，重启清空队列
    {
        ItemRecord pItem = y;
        pItem.id = 0;
        pItem.mod.clear();
        pItem.seed = 777;
        check(lib::add(pItem, "test") && storeCheckpointNow(), "纯内存取回测试：写入 1 件并合并主档");
        const uint32_t retId = pItem.id;
        const std::string mainPath = storePath();
        const std::string walFile = walPath();
        const std::string pendingFile = root + "\\return.pending";
        auto readRaw = [](const std::string& p) {
            std::vector<uint8_t> out;
            FILE* f = fopen(p.c_str(), "rb");
            if (!f) return out;
            fseek(f, 0, SEEK_END);
            const long sz = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (sz > 0) {
                out.resize(static_cast<size_t>(sz));
                fread(out.data(), 1, out.size(), f);
            }
            fclose(f);
            return out;
        };
        const auto mainBefore = readRaw(mainPath);
        const auto walBefore = readRaw(walFile);

        // 1) 点击取回：仅改内存队列，GDIB 存档字节零变化、不生成 return.pending
        requestInsert(retId);
        check(lib::pendingContains(retId) && readRaw(mainPath) == mainBefore && readRaw(walFile) == walBefore &&
                  GetFileAttributesA(pendingFile.c_str()) == INVALID_FILE_ATTRIBUTES,
              "点击取回仅写入内存队列，不改动主档/WAL 且不创建 return.pending");

        // 准备假游戏仓库接口以覆盖满仓 / AddItem 拒收 / AddItem 成功
        static int s_createdCnt = 0, s_recycledCnt = 0, s_addItemCalls = 0;
        static bool s_findPosOk = false, s_addItemRet = false;
        static int s_fakeObj = 0;
        static void* s_sacks[2] = {reinterpret_cast<void*>(0x3001), reinterpret_cast<void*>(0x3002)};
        static MsvcVectorView<void*> s_transferVec{s_sacks, s_sacks + 2, s_sacks + 2};
        s_createdCnt = s_recycledCnt = s_addItemCalls = 0;
        s_findPosOk = false;
        s_addItemRet = false;
        const auto savedApiRet = a;
        const auto savedAddItemRet = o_addItem;
        writeMsvcString(mod, "");
        a.getPlayerTransfer = [](void*) -> MsvcVectorView<void*>* { return &s_transferVec; };
        a.createItem = [](const Replica*) -> void* { ++s_createdCnt; return &s_fakeObj; };
        a.destroyObjectEx = [](void*, void*, const char*, int) { ++s_recycledCnt; };
        a.getReplica = [](const void*, Replica* out) {
            writeMsvcString(out->baseRecord, "records/items/test/yb.dbr");
            out->seed = 777;
            out->stackSize = 1;
        };
        a.findNextPosition = [](const void*, const void*, void* rect, bool) -> bool {
            if (!s_findPosOk) return false;
            auto* pos = static_cast<float*>(rect);
            pos[0] = 1.0f; pos[1] = 2.0f; pos[2] = 1.0f; pos[3] = 1.0f;
            return true;
        };
        o_addItem = [](void*, const void*, void*, bool) -> bool {
            ++s_addItemCalls;
            return s_addItemRet;
        };
        g_stashOpen = 1;
        g_worldAlive = 1;
        g_insertRetryAtMs = 0;

        // 2) 共享仓库取货页已满：临时对象立即回收、不调用 AddItem、装备留在队首、主档/WAL 零修改
        processInserts();
        check(s_createdCnt == 1 && s_recycledCnt == 1 && s_addItemCalls == 0 &&
                  lib::pendingContains(retId) && lib::contains(retId) &&
                  readRaw(mainPath) == mainBefore && readRaw(walFile) == walBefore &&
                  GetFileAttributesA(pendingFile.c_str()) == INVALID_FILE_ATTRIBUTES,
              "共享仓库满页时回收临时对象、零修改存档并保留内存队首");

        // 3) 仓库有空位但 AddItem 拒收：临时对象立即回收、主档/WAL 零修改、装备留在队首
        s_findPosOk = true;
        s_addItemRet = false;
        g_insertRetryAtMs = 0;
        processInserts();
        check(s_createdCnt == 2 && s_recycledCnt == 2 && s_addItemCalls == 1 &&
                  lib::pendingContains(retId) && lib::contains(retId) &&
                  readRaw(mainPath) == mainBefore && readRaw(walFile) == walBefore &&
                  GetFileAttributesA(pendingFile.c_str()) == INVALID_FILE_ATTRIBUTES,
              "AddItem 拒收时回收临时对象、零修改存档并保留内存队首");

        // 4) 仓库有空位且 AddItem 真实接收：不回收对象（归游戏所有）、立即从内存与存档移除、零 return.pending
        s_addItemRet = true;
        g_insertRetryAtMs = 0;
        processInserts();
        check(s_createdCnt == 3 && s_recycledCnt == 2 && s_addItemCalls == 2 &&
                  !lib::pendingContains(retId) && !lib::contains(retId) &&
                  GetFileAttributesA(pendingFile.c_str()) == INVALID_FILE_ATTRIBUTES,
              "AddItem 真实转移成功后才修改存档移除装备且不写 return.pending");

        // 5) 进程重启后队列不跨进程延续：重新排队一件后重启，装备安全留在库中且队列为空
        ItemRecord restartItem = y;
        restartItem.id = 0;
        restartItem.mod.clear();
        restartItem.seed = 888;
        check(lib::add(restartItem, "test"), "纯内存取回测试：准备重启校验装备");
        requestInsert(restartItem.id);
        check(lib::pendingContains(restartItem.id), "重启前在内存队列中");
        storeShutdown();
        check(lib::init(prepareStore(root, g_activeCloudMode)).storeOk &&
                  lib::pendingCount() == 0 && lib::contains(restartItem.id) && storeWritable(),
              "进程重启后纯内存取回队列自动清空，装备安全保留在库中且可写");

        a = savedApiRet;
        o_addItem = savedAddItemRet;
    }

    now.id = 0;
    check(lib::add(now, "test"), "建立删除回归记录");
    ItemRecord updated;
    check(lib::updateDisplay(now.id, 50, "test", {}, "changed.tex") &&
          lib::read(now.id, updated) && updated.bitmapName == "changed.tex", "刷新同时更新贴图路径");
    g_refreshMod = "other";
    const auto skipped = g_refreshPerf.skipped;
    check(refreshOne(now.id) && g_refreshPerf.skipped == skipped + 1, "其他来源记录不进入造物流程");

    // R01 + R02 回归：操作中途触发 ABI 只读保护立即停提交、停造物；暂停条件下立清残留 g_pendingItem
    {
        static int r01Created = 0;
        static int r01Recycled = 0;
        r01Created = 0;
        r01Recycled = 0;
        gdia::GetDisplayTextFn badDisplayFn = [](const void*, const void*, MsvcGameTextVector* v, bool) {
            static gdia::GameTextLineW dummy{};
            v->begin = &dummy;
            v->end = nullptr;
        };
        static void* badSlots[] = {reinterpret_cast<void*>(badDisplayFn)};
        static void** badFakeItem = badSlots;
        auto savedApi = a;
        const int savedSlot = game::displayTextSlot();
        a.getModName = [](const void*) -> const void* {
            static MsvcString emptyMod;
            initMsvcString(emptyMod);
            return &emptyMod;
        };
        a.getReplica = [](const void*, Replica* out) {
            writeMsvcString(out->baseRecord, "records/items/test/r01.dbr");
            out->stackSize = 1;
        };
        a.destroyObjectEx = [](void*, void*, const char*, int) { ++r01Recycled; };
        a.createItem = [](const Replica*) -> void* { ++r01Created; return &badFakeItem; };
        game::setDisplayTextSlotForTest(0);
        game::ports::resetAbiGuardsForTest();
        game::ports::setGameTextLineStrideForTest(64, true);
        g_worldAlive = 1;
        const size_t countBefore = lib::count();
        const size_t walBefore = storeWalRecordCount();
        check(!captureItem(&badFakeItem), "R01: 捕获中途触发 ABI 保护必须放弃提交");
        check(game::ports::abiReadOnlyLock() && lib::count() == countBefore &&
              storeWalRecordCount() == walBefore && r01Recycled == 0,
              "R01: 触发保护后 WAL/库存均不变且不回收原物品");

        // R01 刷新：两件待刷新，第 1 件触发保护后不得再为第 2 件 CreateItem
        game::ports::resetAbiGuardsForTest();
        game::ports::setGameTextLineStrideForTest(64, true);
        ItemRecord r1 = now;
        r1.id = 0;
        r1.mod.clear();
        ItemRecord r2 = r1;
        check(lib::add(r1, "A") && lib::add(r2, "A"), "R01: 准备两件待刷新装备");
        g_refreshMod.clear();
        g_refreshIds = {r1.id, r2.id};
        g_refreshIdx = 0;
        g_refreshDone = 0;
        g_refreshFailed = 0;
        g_refreshTotal = 2;
        g_refreshBusy = 1;
        stepRefresh();
        while (g_refreshBusy) stepRefresh();
        check(game::ports::abiReadOnlyLock() && r01Created == 1,
              "R01: 刷新第 1 件触发 ABI 保护后立即停批，禁止继续造物");

        // R02：即使模式切换/关仓/离世同时发生，processInserts 必须在任何提前返回前清理残留临时物品
        game::ports::resetAbiGuardsForTest();
        g_pendingItem = &badFakeItem;
        g_pendingItemId = r1.id;
        g_pendingItemPlayer = &engine;
        g_stashOpen = 0;
        g_worldAlive = 0;
        a.getCloudStorage = [](const void*) { return true; };  // 模式变化使 storeModeUnchanged()==false
        processInserts();
        check(g_pendingItem == nullptr, "R02: 模式变化与离世并存时立即清理未交付临时物品，绝不滞留");

        game::setDisplayTextSlotForTest(savedSlot);
        game::ports::resetAbiGuardsForTest();
        a = savedApi;
        g_worldAlive = 1;
        g_stashOpen = 1;
        g_storeIssue.store(nullptr, std::memory_order_release);
    }
}

static void testSearchFocus(bool compact) {
    using namespace gdia::overlay;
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
        drawToolbar(false, false, 0, 500000);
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
    for (auto* w : ctx.Windows)
        if (w->Active && std::strstr(w->Name, "/toolbar_")) owner = w;
    pressCtrlF();
    check(!io.WantTextInput && !ctx.ActiveId, "移除快捷键后 Ctrl+F 不应激活仓库搜索");
    check(owner != nullptr, "找到仓库筛选入口");
    ImGui::ActivateItemByID(owner->GetID(compact ? "###filters" : "属性"));
    for (int i = 0; i < 4; ++i) frame();
    check(ctx.OpenPopupStack.Size == 1 && ctx.OpenPopupStack.back().Window, "打开属性筛选弹窗");
    auto* popup = ctx.OpenPopupStack.back().Window;
    const auto field = popup->GetID("##stat");
    check(ctx.ActiveId == field && io.WantTextInput, "弹窗首次显示时聚焦属性关键词");
    input::commitImeResult(L"火焰");
    frame();
    const auto* text = ImGui::GetInputTextState(field);
    check(text && text->CurLenW == 2 && text->TextW[0] == L'火' && text->TextW[1] == L'焰',
          "首次打开直接接收输入法提交的中文");
    const auto numeric = popup->GetID("##statmin");
    ImGui::ActivateItemByID(numeric);
    frame();
    frame();
    check(ctx.ActiveId == numeric, "转到数值框后属性搜索框不抢回焦点");
    pressCtrlF();
    check(ctx.ActiveId == numeric, "仓库 Ctrl+F 不抢占弹窗焦点");
    g_statName[0] = '\0';
    g_modalOpen = false;
    input::resetText();
    ImGui::DestroyContext();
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
    g_panelBlockInput = g_panelBlockKeyboard = 1;
    check(FAILED(hkResize(g_swapChain, 1, 640, 240, DXGI_FORMAT_UNKNOWN, 0)) && !g_bb && !g_rtv &&
          !g_panelBlockInput && !g_panelBlockKeyboard && !g_dxObjectsReady,
          "尺寸切换失败仍释放输入、视图和后缓冲");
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

static void testDirectInputFilter() {
    using namespace gdia::overlay::dinput;
    FilterState st;

    // 1) 鼠标状态缓冲：面板屏蔽时清零，放行时保留；面板内按住未松手时关面板仍持续屏蔽直至物理松开（I02）
    uint8_t mouseState[20]{};
    mouseState[8] = 0x78;   // lZ 滚轮
    mouseState[12] = 0x80;  // 左键按下
    st.filterMouseState(sizeof(mouseState), mouseState, false);
    check(mouseState[12] == 0x80 && mouseState[8] == 0x78, "未屏蔽时保留鼠标状态");
    st.filterMouseState(sizeof(mouseState), mouseState, true);
    check(mouseState[12] == 0 && mouseState[8] == 0, "屏蔽时清零 DIMOUSESTATE2 按键与滚轮");
    mouseState[12] = 0x80;
    st.filterMouseState(sizeof(mouseState), mouseState, false);
    check(mouseState[12] == 0, "面板内按住鼠标键未松手就关面板时仍屏蔽");
    mouseState[12] = 0x00;
    st.filterMouseState(sizeof(mouseState), mouseState, false);
    mouseState[12] = 0x80;
    st.filterMouseState(sizeof(mouseState), mouseState, false);
    check(mouseState[12] == 0x80, "物理松手后再次按下恢复放行");

    // 2) 面板内同批 {Down, Up} PEEK 与消费完全一致（I02）
    ObjectData clickPair[2]{};
    clickPair[0].dwOfs = kDimofsButton0; clickPair[0].dwData = 0x80;
    clickPair[1].dwOfs = kDimofsButton0; clickPair[1].dwData = 0x00;
    ObjectData peekCopy[2] = {clickPair[0], clickPair[1]};
    check(st.filterMouseData(peekCopy, 2, true, true) == 0 && st.swallowedMouseButtons == 0,
          "同批按下+抬起 DIGDD_PEEK 返回 0 且不修改内部吞键状态");
    check(st.filterMouseData(clickPair, 2, true, false) == 0 && st.swallowedMouseButtons == 0,
          "同批按下+抬起正式消费与 PEEK 完全一致");

    // 3) 面板内左键按下 + 滚轮全部吞掉；随后移出面板才松手，孤立抬起也一并吞掉
    ObjectData evs[3]{};
    evs[0].dwOfs = kDimofsButton0; evs[0].dwData = 0x80;  // 左键按下
    evs[1].dwOfs = kDimofsZ;       evs[1].dwData = 120;   // 滚轮
    evs[2].dwOfs = kDimofsButton0; evs[2].dwData = 0x00;  // 面板内抬起
    check(st.filterMouseData(evs, 2, true, true) == 0 && st.swallowedMouseButtons == 0,
          "DIGDD_PEEK 不修改内部吞键状态");
    check(st.filterMouseData(evs, 2, true, false) == 0 && st.swallowedMouseButtons == 1,
          "面板内吞掉左键按下与滚轮");
    // 移出面板后收到抬起
    check(st.filterMouseData(&evs[2], 1, false, false) == 0 && st.swallowedMouseButtons == 0,
          "面板内按下的键移出面板松开不补发孤立抬起");

    // 4) 面板外按住左键跑动、拖进面板才松手 → 必须放行抬起，防止人物卡移动
    ObjectData dragUp{};
    dragUp.dwOfs = kDimofsButton0; dragUp.dwData = 0x00;
    check(st.filterMouseData(&dragUp, 1, true, false) == 1,
          "面板外按下拖入面板松手时放行抬起事件");

    // 5) 键盘状态与事件：搜索打字全屏蔽；长按 ESC 关面板后在物理松开前不得穿透（I02）
    st.reset();
    uint8_t kbdState[256]{};
    kbdState[kDikEscape] = 0x80;
    kbdState[0x17] = 0x80;  // 'I' 背包键
    st.filterKeyboardState(sizeof(kbdState), kbdState, true, false);
    check(kbdState[kDikEscape] == 0 && kbdState[0x17] == 0x80, "面板可见但未拦键盘时仅清除 ESC");
    // 关闭面板瞬间物理 ESC 仍按住：必须继续清零
    kbdState[kDikEscape] = 0x80;
    st.filterKeyboardState(sizeof(kbdState), kbdState, false, false);
    check(kbdState[kDikEscape] == 0, "关面板时仍长按 ESC 不得穿透给游戏");
    // 物理松开后再按恢复放行
    kbdState[kDikEscape] = 0x00;
    st.filterKeyboardState(sizeof(kbdState), kbdState, false, false);
    kbdState[kDikEscape] = 0x80;
    st.filterKeyboardState(sizeof(kbdState), kbdState, false, false);
    check(kbdState[kDikEscape] == 0x80, "ESC 物理松开后再按恢复放行");

    kbdState[0x17] = 0x80;
    st.filterKeyboardState(sizeof(kbdState), kbdState, true, true);
    check(kbdState[0x17] == 0, "拦键盘时清零全部扫描码");

    ObjectData kEvs[3]{};
    kEvs[0].dwOfs = 0x17; kEvs[0].dwData = 0x80;  // 面板内按 'I'
    kEvs[1].dwOfs = kDikEscape; kEvs[1].dwData = 0x80;  // ESC 按下
    kEvs[2].dwOfs = 0x1E; kEvs[2].dwData = 0x00;  // 面板打开前按住 'A' 的抬起
    check(st.filterKeyboardData(kEvs, 3, true, true, false) == 1 && kEvs[0].dwOfs == 0x1E,
          "拦键盘时吞掉面板内按键与 ESC，但放行先前按住键的抬起");
}

static void testExclusiveFsImePrefs(const char* workDir) {
    using namespace gdia::overlay::ime;
    // 1) 纯判定条件：仅在 全屏独占 + 进世界 + 面板关闭 + 开关开启 时生效
    check(shouldSuppressInExclusiveFullscreen(true, true, false, true), "独占全屏+进世界+关面板+开关开 应生效");
    check(!shouldSuppressInExclusiveFullscreen(false, true, false, true), "窗口/无边框模式不生效");
    check(!shouldSuppressInExclusiveFullscreen(true, false, false, true), "主菜单/选人界面不生效");
    check(!shouldSuppressInExclusiveFullscreen(true, true, true, true), "盒子面板打开时不生效（需保留中文搜索）");
    check(!shouldSuppressInExclusiveFullscreen(true, true, false, false), "设置开关关闭时不生效");

    // 2) panel.ini 持久化：缺失默认开、写入 0 关、写入 1 开，且不破坏其他节
    const std::string dir = std::string(workDir) + "\\ime_prefs_test";
    CreateDirectoryA(dir.c_str(), nullptr);
    check(gdia::platform::loadExclusiveFsImeSuppressPref(dir), "缺省 panel.ini 默认开启独占全屏防切出");
    check(gdia::platform::saveGroundPickupPref(dir, true), "写入地面拾取设置");
    check(gdia::platform::saveExclusiveFsImeSuppressPref(dir, false), "保存关闭独占全屏防切出");
    check(!gdia::platform::loadExclusiveFsImeSuppressPref(dir), "读取到显式关闭");
    check(gdia::platform::loadGroundPickupPref(dir), "不影响已有地面拾取设置");
    check(gdia::platform::saveExclusiveFsImeSuppressPref(dir, true), "保存重新开启");
    check(gdia::platform::loadExclusiveFsImeSuppressPref(dir), "读取到重新开启");
}

static void writeSyntheticArz(const std::string& path,
                              const std::vector<std::tuple<std::string, std::string, std::string>>& recs) {
    // 合成最小合法 ARZ v3（单字面量块 LZ4），用于离线端到端测试 arz::classificationOf 与过滤钩子
    std::vector<std::string> strings;
    auto intern = [&](const std::string& s) -> uint32_t {
        for (size_t i = 0; i < strings.size(); ++i)
            if (strings[i] == s) return static_cast<uint32_t>(i);
        strings.push_back(s);
        return static_cast<uint32_t>(strings.size() - 1);
    };
    const uint32_t kClassKey = intern("Class");
    const uint32_t kClassifKey = intern("itemClassification");

    auto appendU16 = [](std::vector<uint8_t>& buf, uint16_t v) {
        buf.push_back(static_cast<uint8_t>(v & 0xFF));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    };
    auto appendU32 = [](std::vector<uint8_t>& buf, uint32_t v) {
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
    };

    std::vector<uint8_t> payloadData;
    struct RecMeta { uint32_t nameIdx, off, compSz, uncompSz; };
    std::vector<RecMeta> metas;
    for (const auto& [recName, cls, classif] : recs) {
        const uint32_t nameIdx = intern(recName);
        const uint32_t clsIdx = intern(cls);
        const uint32_t classifIdx = intern(classif);
        std::vector<uint8_t> raw;
        appendU16(raw, 2); appendU16(raw, 1); appendU32(raw, kClassKey); appendU32(raw, clsIdx);
        appendU16(raw, 2); appendU16(raw, 1); appendU32(raw, kClassifKey); appendU32(raw, classifIdx);
        // raw 固定 24 字节，单字面量块 LZ4：token=0xF0, extra=24-15=9, 后接 24 字节字面量
        std::vector<uint8_t> lz4;
        lz4.push_back(0xF0);
        lz4.push_back(static_cast<uint8_t>(raw.size() - 15));
        lz4.insert(lz4.end(), raw.begin(), raw.end());
        metas.push_back({nameIdx, static_cast<uint32_t>(payloadData.size()),
                         static_cast<uint32_t>(lz4.size()), static_cast<uint32_t>(raw.size())});
        payloadData.insert(payloadData.end(), lz4.begin(), lz4.end());
    }

    std::vector<uint8_t> recTable;
    for (const auto& m : metas) {
        appendU32(recTable, m.nameIdx);
        appendU32(recTable, 0);  // typeLen = 0
        appendU32(recTable, m.off);
        appendU32(recTable, m.compSz);
        appendU32(recTable, m.uncompSz);
        appendU32(recTable, 0); appendU32(recTable, 0);  // filetime
    }

    std::vector<uint8_t> strTable;
    appendU32(strTable, static_cast<uint32_t>(strings.size()));
    for (const auto& s : strings) {
        appendU32(strTable, static_cast<uint32_t>(s.size()));
        strTable.insert(strTable.end(), s.begin(), s.end());
    }

    const uint32_t recStart = 24u + static_cast<uint32_t>(payloadData.size());
    const uint32_t strStart = recStart + static_cast<uint32_t>(recTable.size());
    std::vector<uint8_t> file;
    appendU16(file, 2); appendU16(file, 3);
    appendU32(file, recStart);
    appendU32(file, static_cast<uint32_t>(recTable.size()));
    appendU32(file, static_cast<uint32_t>(metas.size()));
    appendU32(file, strStart);
    appendU32(file, static_cast<uint32_t>(strTable.size()));
    file.insert(file.end(), payloadData.begin(), payloadData.end());
    file.insert(file.end(), recTable.begin(), recTable.end());
    file.insert(file.end(), strTable.begin(), strTable.end());

    FILE* f = fopen(path.c_str(), "wb");
    check(f != nullptr, "创建合成 database.arz");
    check(fwrite(file.data(), 1, file.size(), f) == file.size(), "写入合成 database.arz");
    fclose(f);
}

static void testLootFilterPrefsAndHook(const char* workDir) {
    // 1) panel.ini [LootFilter] 持久化、默认值与边界钳制
    const std::string dir = std::string(workDir) + "\\loot_filter_test";
    CreateDirectoryA(dir.c_str(), nullptr);
    const auto def = gdia::platform::loadLootFilterPref(dir);
    check(!def.enabled && def.maxOwnedToShow == 5 && !def.showMonsterInfrequent &&
              def.showEpic && def.showLegendary &&
              def.miAffixMode == loot_filter::AffixMatchMode::BaseAndAffixes &&
              def.forceShowUniqueAffix && def.forceShowAscendant,
          "缺省地面过滤配置符合默认约定");

    loot_filter::Config custom = def;
    custom.enabled = true;
    custom.maxOwnedToShow = 12;
    custom.showMonsterInfrequent = true;
    custom.showEpic = false;
    custom.showLegendary = true;
    custom.miAffixMode = loot_filter::AffixMatchMode::BaseOnly;
    custom.forceShowUniqueAffix = false;
    custom.forceShowAscendant = true;
    check(gdia::platform::saveLootFilterPref(dir, custom), "保存地面过滤配置");
    const auto loaded = gdia::platform::loadLootFilterPref(dir);
    check(loaded.enabled && loaded.maxOwnedToShow == 12 && loaded.showMonsterInfrequent &&
              !loaded.showEpic && loaded.showLegendary &&
              loaded.miAffixMode == loot_filter::AffixMatchMode::BaseOnly &&
              !loaded.forceShowUniqueAffix && loaded.forceShowAscendant,
          "读取地面过滤配置一致");

    // 越界值写盘兜底
    WritePrivateProfileStringW(L"LootFilter", L"MaxOwnedToShow", L"999",
                               platform::pathToWide(platform::panelPrefsPath(dir)).c_str());
    check(gdia::platform::loadLootFilterPref(dir).maxOwnedToShow == loot_filter::kMaxOwnedThreshold,
          "超出上界的阈值应钳制到 100");

    // 2) 端到端 hkPassLootFilter：OR 语义、ignoreMode 保护、L1-Meta 复用与 ABI 只读透传
    const std::string fakeGameDir = dir + "\\game";
    const std::string fakeDbDir = fakeGameDir + "\\database";
    CreateDirectoryA(fakeGameDir.c_str(), nullptr);
    CreateDirectoryA(fakeDbDir.c_str(), nullptr);
    const std::string kMi = "records/items/gearweapons/swords1h/b001_mi.dbr";
    const std::string kLeg = "records/items/gearhead/d001_leg.dbr";
    const std::string kWhite = "records/items/gearweapons/swords1h/a001_white.dbr";
    writeSyntheticArz(fakeDbDir + "\\database.arz", {
        {kMi, "WeaponMelee_Sword", "Rare"},
        {kLeg, "ArmorProtective_Head", "Legendary"},
        {kWhite, "WeaponMelee_Sword", "Common"},
    });
    check(arz::openAll(fakeGameDir, ""), "打开合成 ARZ");
    check(arz::classificationOf(kMi) == "Rare" && arz::classificationOf(kLeg) == "Legendary",
          "ARZ 正确读取 itemClassification");

    struct FakeDrop {
        uint32_t oid;
        std::string base;
        std::string pfx;
        std::string sfx;
        std::string asc1;
    };
    static int s_replicaCalls = 0;
    static int s_origFilterCalls = 0;
    static bool s_origFilterRet = false;
    s_replicaCalls = 0;
    s_origFilterCalls = 0;
    s_origFilterRet = false;

    const auto savedApi = game::api();
    const auto savedOrigPlf = o_passLootFilter;
    auto& a = game::api();
    a.getObjectId = [](const void* obj) -> uint32_t { return obj ? static_cast<const FakeDrop*>(obj)->oid : 0u; };
    a.isSoulbound = [](const void*) -> bool { return false; };
    a.getReplica = [](const void* obj, Replica* out) {
        ++s_replicaCalls;
        const auto* d = static_cast<const FakeDrop*>(obj);
        writeMsvcString(out->baseRecord, d->base);
        writeMsvcString(out->prefixRecord, d->pfx);
        writeMsvcString(out->suffixRecord, d->sfx);
        writeMsvcString(out->ascendant1, d->asc1);
        out->stackSize = 1;
    };
    o_passLootFilter = [](const void*, int) -> bool {
        ++s_origFilterCalls;
        return s_origFilterRet;
    };

    // 仓库放入 1 件 kLeg（当前库已有之前测试数据，但 baseRecord 唯一不冲突）
    g_storeDir = dir;
    g_hardcore = 0;
    g_worldAlive = 1;
    g_storeInitialized = true;
    game::ports::resetAbiGuardsForTest();
    ItemRecord ownedLeg;
    ownedLeg.baseRecord = kLeg;
    ownedLeg.stackSize = 1;
    check(lib::add(ownedLeg, "test"), "向测试库写入 1 件传奇装备");

    loot_filter::Config fcfg;
    fcfg.enabled = true;
    fcfg.maxOwnedToShow = 1;
    fcfg.showMonsterInfrequent = false;
    fcfg.showEpic = false;
    fcfg.showLegendary = true;
    fcfg.forceShowUniqueAffix = false;
    fcfg.forceShowAscendant = true;
    check(setLootFilterConfig(fcfg), "启用地面过滤配置");

    FakeDrop dLeg{5001, kLeg, "", "", ""};
    FakeDrop dWhite{5002, kWhite, "", "", ""};
    FakeDrop dAsc{5003, kLeg, "", "", "records/items/lootaffixes/ascended/a1.dbr"};

    // 仓库已有 1 件且阈值=1：未命中 GDIB，交回游戏内过滤器（原版返回 false → 隐藏，返回 true → 显示）
    s_origFilterRet = false;
    check(!hkPassLootFilter(&dLeg, 0) && s_origFilterCalls == 1 && s_replicaCalls == 1,
          "已满阈值交回原版过滤器（原版隐藏则隐藏）");
    s_origFilterRet = true;
    check(hkPassLootFilter(&dLeg, 0) && s_origFilterCalls == 2 && s_replicaCalls == 1,
          "L1-Decision 命中不重复读 Replica，且交回原版过滤器（原版显示则显示）");

    // 提高阈值到 2：epoch 变更后立刻强制显示（不再调原版，也不重复调 GetItemReplicaInfo，复用 L1-Meta！）
    fcfg.maxOwnedToShow = 2;
    check(setLootFilterConfig(fcfg), "调整阈值到 2");
    s_origFilterRet = false;
    check(hkPassLootFilter(&dLeg, 0) && s_origFilterCalls == 2 && s_replicaCalls == 1,
          "提高阈值后命中 GDIB 强制显示，且复用 L1-Meta 不重读 Replica");

    // ignoreMode != 0（如全隐藏快捷键 3 / Alt 1）：必须透传原版
    check(!hkPassLootFilter(&dLeg, 3) && s_origFilterCalls == 3,
          "ignoreMode=3（全隐藏快捷键）必须直接透传原版");

    // 白装只读一次 Replica，后续永不重读且始终交回原版
    check(!hkPassLootFilter(&dWhite, 0) && s_replicaCalls == 2, "白装首次识别为不命中并交回原版");
    check(!hkPassLootFilter(&dWhite, 0) && s_replicaCalls == 2, "白装后续命中缓存不再读 Replica");

    // 飞升词缀在阈值已满时 OR 强制显示
    fcfg.maxOwnedToShow = 1;
    check(setLootFilterConfig(fcfg), "阈值恢复 1");
    check(hkPassLootFilter(&dAsc, 0), "飞升词缀无视已满阈值 OR 强制显示");

    // 切世界清空 L1-Meta，再读才会重新触发 GetItemReplicaInfo
    onWorldAliveChanged(false);
    g_worldAlive = 1;
    const int beforeReload = s_replicaCalls;
    check(hkPassLootFilter(&dAsc, 0) && s_replicaCalls == beforeReload + 1,
          "切世界后 L1-Meta 应清空并重新解析");

    // 还原全局测试状态
    fcfg.enabled = false;
    setLootFilterConfig(fcfg);
    arz::close();
    o_passLootFilter = savedOrigPlf;
    game::api() = savedApi;
}

static bool equalsIgnoreCaseAscii(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a - 'A' + 'a') : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b - 'A' + 'a') : *b;
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static void* findByteInExecutableRegion(void* codeAddr, unsigned char targetByte) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(codeAddr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return nullptr;
    const auto* base = static_cast<const unsigned char*>(mbi.BaseAddress);
    const size_t limit = mbi.RegionSize < 262144 ? mbi.RegionSize : 262144;
    for (size_t i = 0; i < limit; ++i) {
        if (base[i] == targetByte) return const_cast<unsigned char*>(base + i);
    }
    return nullptr;
}

static void testOverlayChainHook() {
    using namespace gdia::overlay;

    // 1) slotOwner / slotInLinkableModule 边界校验：
    //    - 接受 dxgi.dll 与第三方已加载非自身 DLL 的 MEM_IMAGE 可执行函数
    //    - 拒绝空指针、自身模块、栈/堆数据、MEM_IMAGE 非可执行页、MEM_PRIVATE RWX 页、PAGE_GUARD 页与 0xCC/0x00 首字节
    SlotOwner owner;
    check(!slotOwner(nullptr, owner), "slotOwner 拒绝空指针");
    check(!slotInLinkableModule(nullptr, kIdxPresent, owner), "slotInLinkableModule 拒绝空虚表");
    check(!slotOwner(reinterpret_cast<void*>(&testOverlayChainHook), owner), "slotOwner 拒绝自身模块函数");
    check(!slotOwner(reinterpret_cast<void*>(&hkPresent), owner), "slotOwner 拒绝自身钩子函数");

    int stackVar = 0x12345678;
    check(!slotOwner(&stackVar, owner), "slotOwner 拒绝栈地址");

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    check(user32 != nullptr, "获取 user32.dll 句柄");
    void* userFnW = reinterpret_cast<void*>(GetProcAddress(user32, "GetWindowTextW"));
    void* userFnA = reinterpret_cast<void*>(GetProcAddress(user32, "GetWindowTextA"));
    check(userFnW != nullptr && userFnA != nullptr, "解析第三方系统 DLL 函数");
    check(!slotOwner(reinterpret_cast<void*>(user32), owner), "slotOwner 拒绝 MEM_IMAGE 非可执行 PE 头");
    check(slotOwner(userFnW, owner) && owner.module == user32 &&
              equalsIgnoreCaseAscii(owner.name, "user32.dll"),
          "slotOwner 接受非 dxgi 已加载 DLL 可执行入口并提取模块名");

    if (void* ccAddr = findByteInExecutableRegion(userFnW, 0xCC)) {
        check(!slotOwner(ccAddr, owner), "slotOwner 拒绝 MEM_IMAGE 可执行页内的 0xCC 填充字节");
    }
    if (void* zeroAddr = findByteInExecutableRegion(userFnW, 0x00)) {
        check(!slotOwner(zeroAddr, owner), "slotOwner 拒绝 MEM_IMAGE 可执行页内的 0x00 首字节");
    }

    // 私有 RWX 内存（模拟 JIT / 堆代码页）与 PAGE_GUARD 必须被 MEM_IMAGE / 护卫页校验拒绝
    void* privExec = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    check(privExec != nullptr, "分配私有可执行页");
    static_cast<unsigned char*>(privExec)[0] = 0xC3;  // ret
    check(!slotOwner(privExec, owner), "slotOwner 拒绝非 MEM_IMAGE 的私有可执行页");
    DWORD oldProt = 0;
    check(VirtualProtect(privExec, 4096, PAGE_EXECUTE_READ | PAGE_GUARD, &oldProt) != 0, "设置 PAGE_GUARD");
    check(!slotOwner(privExec, owner), "slotOwner 拒绝 PAGE_GUARD 页");
    VirtualFree(privExec, 0, MEM_RELEASE);

    // 2) patchSlot 原子 CAS + 只读虚表页保护恢复 + 幂等性 + 异常目标拒绝 + 并发竞争不变量
    void** roVtbl = static_cast<void**>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    check(roVtbl != nullptr, "分配模拟只读虚表页");
    roVtbl[kIdxPresent] = userFnW;
    roVtbl[kIdxResize] = reinterpret_cast<void*>(&testOverlayChainHook);  // 自身模块（非法）
    roVtbl[kIdxPresent1] = nullptr;
    check(VirtualProtect(roVtbl, 4096, PAGE_READONLY, &oldProt) != 0, "将模拟虚表设为只读");

    void* origOut = nullptr;
    check(patchSlot(roVtbl, kIdxPresent, reinterpret_cast<void*>(&hkPresent), "Present", &origOut),
          "patchSlot 成功链式挂钩第三方 DLL 槽位");
    check(roVtbl[kIdxPresent] == reinterpret_cast<void*>(&hkPresent) && origOut == userFnW,
          "patchSlot 正确写入钩子并回填原跳板");
    MEMORY_BASIC_INFORMATION vtblMbi{};
    check(VirtualQuery(roVtbl, &vtblMbi, sizeof(vtblMbi)) && (vtblMbi.Protect & 0xFF) == PAGE_READONLY,
          "patchSlot 完成后恢复虚表页 PAGE_READONLY 属性");

    // 幂等性：重复挂钩同一槽位返回 false 且不覆盖原跳板
    check(!patchSlot(roVtbl, kIdxPresent, reinterpret_cast<void*>(&hkPresent), "Present", &origOut),
          "patchSlot 对已挂钩槽位幂等返回 false");
    check(origOut == userFnW && roVtbl[kIdxPresent] == reinterpret_cast<void*>(&hkPresent),
          "重复挂钩保留原有跳板不被自覆盖");

    // 非法目标（自身模块 / 空指针）必须拒绝且不污染 outOriginal
    void* const sentinel = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1234));
    void* badOut = sentinel;
    check(!patchSlot(roVtbl, kIdxResize, reinterpret_cast<void*>(&hkResize), "ResizeBuffers", &badOut),
          "patchSlot 拒绝自身模块目标");
    check(badOut == sentinel && roVtbl[kIdxResize] == reinterpret_cast<void*>(&testOverlayChainHook),
          "patchSlot 拒绝自身模块后原槽位与 outOriginal 均未改动");
    check(!patchSlot(roVtbl, kIdxPresent1, reinterpret_cast<void*>(&hkPresent1), "Present1", &badOut),
          "patchSlot 拒绝空目标");
    check(badOut == sentinel && roVtbl[kIdxPresent1] == nullptr, "patchSlot 拒绝空目标后无副作用");

    // 并发竞争测试：后台线程用 CAS 在两个合法函数间交替改写槽位，验证 patchSlot CAS 不变量
    check(VirtualProtect(roVtbl, 4096, PAGE_READWRITE, &oldProt) != 0, "恢复模拟虚表可写以便并发测试");
    int casSuccess = 0;
    for (int round = 0; round < 40; ++round) {
        roVtbl[kIdxPresent] = userFnW;
        void* roundOrig = sentinel;
        std::atomic<bool> stopFlip{false};
        std::atomic<bool> flipperReady{false};
        auto flipper = std::async(std::launch::async, [&]() {
            flipperReady.store(true, std::memory_order_release);
            bool flip = false;
            while (!stopFlip.load(std::memory_order_relaxed)) {
                void* want = flip ? userFnW : userFnA;
                void* cur = flip ? userFnA : userFnW;
                InterlockedCompareExchangePointer(&roVtbl[kIdxPresent], want, cur);
                flip = !flip;
            }
        });
        while (!flipperReady.load(std::memory_order_acquire)) Sleep(0);
        const bool ok = patchSlot(roVtbl, kIdxPresent, reinterpret_cast<void*>(&hkPresent), "Present",
                                  &roundOrig);
        stopFlip.store(true, std::memory_order_relaxed);
        flipper.get();
        if (ok) {
            ++casSuccess;
            check(roVtbl[kIdxPresent] == reinterpret_cast<void*>(&hkPresent) &&
                      (roundOrig == userFnW || roundOrig == userFnA),
                  "并发 CAS 成功时槽位为钩子且跳板精确等于被替换的合法目标");
        } else {
            check(roVtbl[kIdxPresent] != reinterpret_cast<void*>(&hkPresent) && roundOrig == sentinel,
                  "并发 CAS 超过重试上限时槽位未改写且 outOriginal 完整恢复");
        }
    }
    check(casSuccess > 0, "并发竞争场景下 CAS 至少成功挂钩一次");
    VirtualFree(roVtbl, 0, MEM_RELEASE);

    // 3) 真 WARP IDXGISwapChain / IDXGISwapChain1 槽位归属 + hkPresent ↔ hkPresent1 重入守卫
    const bool savedStoreInit = g_storeInitialized;
    const PresentFn savedPresent = o_present;
    const Present1Fn savedPresent1 = o_present1;
    g_storeInitialized = false;
    g_disabled = false;
    g_ready = false;
    g_dxObjectsReady = false;
    g_swapChain = nullptr;
    g_device = nullptr;
    g_context = nullptr;
    g_bb = nullptr;
    g_rtv = nullptr;
    g_hwnd = nullptr;
    g_origWndProc = nullptr;
    g_visible = false;
    g_frame = 0;

    HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 320, 240,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(window != nullptr, "创建链式重入测试窗口");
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
          nullptr, 0, D3D11_SDK_VERSION, &desc, &g_swapChain, &g_device, nullptr, &g_context)),
          "创建重入测试 WARP 交换链");

    void** realVtbl = *reinterpret_cast<void***>(g_swapChain);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    check(dxgi != nullptr, "dxgi.dll 已加载");
    SlotOwner pOwner, rOwner, p1Owner;
    check(slotInLinkableModule(realVtbl, kIdxPresent, pOwner) && pOwner.module == dxgi &&
              equalsIgnoreCaseAscii(pOwner.name, "dxgi.dll"),
          "WARP 交换链 Present 槽位归属 dxgi.dll");
    check(slotInLinkableModule(realVtbl, kIdxResize, rOwner) && rOwner.module == dxgi,
          "WARP 交换链 ResizeBuffers 槽位归属 dxgi.dll");

    IDXGISwapChain1* sc1 = nullptr;
    check(SUCCEEDED(g_swapChain->QueryInterface(IID_IDXGISwapChain1, reinterpret_cast<void**>(&sc1))) && sc1,
          "获取 WARP IDXGISwapChain1");
    check(*reinterpret_cast<void***>(sc1) == realVtbl &&
              slotInLinkableModule(realVtbl, kIdxPresent1, p1Owner) && p1Owner.module == dxgi,
          "WARP 交换链 Present1 槽位归属 dxgi.dll");

    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    check(ImGui_ImplDX11_Init(g_device, g_context) && ImGui_ImplWin32_Init(window) &&
              ImGui_ImplDX11_CreateDeviceObjects(),
          "初始化重入测试 ImGui 后端");
    g_dxObjectsReady = true;
    check(SUCCEEDED(ensureTarget(g_swapChain)), "建立重入测试后缓冲与视图");
    g_hwnd = window;
    g_origWndProc = DefWindowProcW;
    g_boundHwnd.store(window, std::memory_order_release);
    g_boundWinTid.store(GetCurrentThreadId(), std::memory_order_release);
    g_updateTid = GetCurrentThreadId();
    g_ready = true;

    static int s_origPresentCalls = 0;
    static int s_origPresent1Calls = 0;
    static IDXGISwapChain* s_chainSc = nullptr;
    static IDXGISwapChain1* s_chainSc1 = nullptr;
    static HRESULT s_innerHr = S_OK;
    static HRESULT s_outerHr = S_OK;
    s_chainSc = g_swapChain;
    s_chainSc1 = sc1;

    // 3a) Present1 外层经第三方 COM 包装器重入 Present：只绘制 1 帧，双跳板均正常透传
    s_origPresentCalls = 0;
    s_origPresent1Calls = 0;
    o_present = [](IDXGISwapChain*, UINT, UINT) -> HRESULT {
        ++s_origPresentCalls;
        return s_innerHr;
    };
    o_present1 = [](IDXGISwapChain1*, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS*) -> HRESULT {
        ++s_origPresent1Calls;
        (void)hkPresent(s_chainSc, sync, flags);
        return s_outerHr;
    };
    s_innerHr = S_OK;
    s_outerHr = S_OK;
    check(hkPresent1(sc1, 0, 0, nullptr) == S_OK, "Present1→Present 重入调用返回 S_OK");
    check(s_origPresent1Calls == 1 && s_origPresentCalls == 1 && g_frame == 1 && captureReady() &&
              t_presentState.depth == 0 && !t_presentState.boundHandled &&
              t_presentState.boundDeviceLoss == S_OK,
          "Present1→Present 链式重入只绘制 1 帧且退出后清除嵌套状态");

    // 3b) 内层重入返回普通失败但外层吞掉返回 S_OK：内层不得提前触发 afterPresent 暂停捕获
    s_innerHr = E_FAIL;
    s_outerHr = S_OK;
    check(hkPresent1(sc1, 0, 0, nullptr) == S_OK && g_frame == 2 && captureReady(),
          "内层重入普通失败不干扰外层 S_OK 帧状态");

    // 3c) 外层返回失败：外层 afterPresent 正常暂停捕获并释放嵌套状态
    s_innerHr = S_OK;
    s_outerHr = E_FAIL;
    check(hkPresent1(sc1, 0, 0, nullptr) == E_FAIL && g_frame == 3 && !captureReady() &&
              t_presentState.depth == 0,
          "外层 Present1 失败正常暂停捕获");

    // 3d) Present 外层经包装器重入 Present1：同样只绘制 1 帧并恢复捕获
    s_origPresentCalls = 0;
    s_origPresent1Calls = 0;
    o_present1 = [](IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*) -> HRESULT {
        ++s_origPresent1Calls;
        return S_OK;
    };
    o_present = [](IDXGISwapChain*, UINT sync, UINT flags) -> HRESULT {
        ++s_origPresentCalls;
        return hkPresent1(s_chainSc1, sync, flags, nullptr);
    };
    check(hkPresent(g_swapChain, 0, 0) == S_OK, "Present→Present1 重入调用返回 S_OK");
    check(s_origPresentCalls == 1 && s_origPresent1Calls == 1 && g_frame == 4 && captureReady() &&
              t_presentState.depth == 0,
          "Present→Present1 链式重入只绘制 1 帧并恢复捕获");

    // 3e) 重入结束后常规单次 Present 照常逐帧递增
    o_present = [](IDXGISwapChain*, UINT, UINT) -> HRESULT {
        ++s_origPresentCalls;
        return S_OK;
    };
    check(hkPresent(g_swapChain, 0, 0) == S_OK && g_frame == 5 && captureReady() &&
              t_presentState.depth == 0,
          "重入帧之后常规 Present 正常工作");

    // 3f) P2 回归：辅助链在外层调用已绑定主链（主链必须正常绘制且不掩盖主链失败），以及反向主链调辅助链（辅助链失败不得停用主链）
    HWND auxWin = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 160, 120,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(auxWin != nullptr, "创建辅助交换链测试窗口");
    DXGI_SWAP_CHAIN_DESC auxDesc = desc;
    auxDesc.BufferDesc.Width = 160;
    auxDesc.BufferDesc.Height = 120;
    auxDesc.OutputWindow = auxWin;
    IDXGISwapChain* auxSc = nullptr;
    ID3D11Device* auxDev = nullptr;
    ID3D11DeviceContext* auxCtx = nullptr;
    check(SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
          nullptr, 0, D3D11_SDK_VERSION, &auxDesc, &auxSc, &auxDev, nullptr, &auxCtx)) && auxSc,
          "创建辅助 WARP 交换链");
    static IDXGISwapChain* s_auxSc = nullptr;
    static HRESULT s_auxInnerHr = S_OK;
    s_auxSc = auxSc;

    // 辅助链外层（S_OK）→ 主链内层（S_OK）：主链必须正常绘制 1 帧
    s_origPresentCalls = 0;
    s_auxInnerHr = S_OK;
    o_present = [](IDXGISwapChain* sc, UINT sync, UINT flags) -> HRESULT {
        if (sc == s_auxSc) {
            (void)hkPresent(s_chainSc, sync, flags);
            return S_OK;
        }
        ++s_origPresentCalls;
        return s_auxInnerHr;
    };
    check(hkPresent(auxSc, 0, 0) == S_OK && s_origPresentCalls == 1 && g_frame == 6 && captureReady(),
          "辅助链在外层时已绑定主链仍正常绘制并保持捕获");

    // 辅助链外层（S_OK）→ 主链内层（E_FAIL）：主链失败必须正确暂停捕获
    s_auxInnerHr = E_FAIL;
    check(hkPresent(auxSc, 0, 0) == S_OK && s_origPresentCalls == 2 && g_frame == 7 && !captureReady(),
          "辅助链在外层时主链内层 E_FAIL 仍正确暂停捕获");

    // 恢复主链有效帧
    s_auxInnerHr = S_OK;
    check(hkPresent(g_swapChain, 0, 0) == S_OK && g_frame == 8 && captureReady(),
          "主链常规帧恢复捕获");

    // 反向：主链外层（S_OK）→ 辅助链内层（DXGI_ERROR_DEVICE_REMOVED）：辅助链故障不得停用主链
    o_present = [](IDXGISwapChain* sc, UINT sync, UINT flags) -> HRESULT {
        if (sc == s_chainSc) {
            (void)hkPresent(s_auxSc, sync, flags);
            return S_OK;
        }
        return DXGI_ERROR_DEVICE_REMOVED;
    };
    check(hkPresent(g_swapChain, 0, 0) == S_OK && !g_disabled && g_ready && captureReady() && g_frame == 9,
          "主链嵌套辅助链返回设备丢失时不得停用主链");
    auxSc->Release();
    auxCtx->Release();
    auxDev->Release();
    DestroyWindow(auxWin);

    // 3g) P1 回归：主链内层返回 DEVICE_REMOVED / DEVICE_RESET 即使被外层吞成 S_OK，也必须永久停用覆盖层并释放后缓冲
    o_present = [](IDXGISwapChain*, UINT, UINT) -> HRESULT { return DXGI_ERROR_DEVICE_REMOVED; };
    o_present1 = [](IDXGISwapChain1*, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS*) -> HRESULT {
        (void)hkPresent(s_chainSc, sync, flags);
        return S_OK;  // 模拟第三方包装器吞掉内层设备丢失并返回 S_OK
    };
    check(hkPresent1(sc1, 0, 0, nullptr) == S_OK, "Present1 外层吞掉内层 DEVICE_REMOVED");
    check(g_disabled && !g_ready && !captureReady() && !g_bb && !g_rtv && t_presentState.depth == 0,
          "P1: Present1→Present 内层 DEVICE_REMOVED 不可被外层 S_OK 掩盖，必须停用并释放后缓冲");

    // 反向验证 Present 外层 S_OK + Present1 内层 DEVICE_RESET
    g_disabled = false;
    g_ready = true;
    g_dxObjectsReady = true;
    g_hwnd = window;
    g_origWndProc = DefWindowProcW;
    g_boundHwnd.store(window, std::memory_order_release);
    g_boundWinTid.store(GetCurrentThreadId(), std::memory_order_release);
    check(SUCCEEDED(ensureTarget(g_swapChain)), "重建后缓冲以验证反向嵌套设备重置");
    o_present1 = [](IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*) -> HRESULT {
        return DXGI_ERROR_DEVICE_RESET;
    };
    o_present = [](IDXGISwapChain*, UINT sync, UINT flags) -> HRESULT {
        (void)hkPresent1(s_chainSc1, sync, flags, nullptr);
        return S_OK;
    };
    check(hkPresent(g_swapChain, 0, 0) == S_OK, "Present 外层吞掉内层 DEVICE_RESET");
    check(g_disabled && !g_ready && !captureReady() && !g_bb && !g_rtv && t_presentState.depth == 0,
          "P1: Present→Present1 内层 DEVICE_RESET 不可被外层 S_OK 掩盖，必须停用并释放后缓冲");

    // 清理重入测试渲染资源与全局状态
    releaseTarget();
    ImGui_ImplWin32_Shutdown();
    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext();
    sc1->Release();
    g_swapChain->Release();
    g_context->Release();
    g_device->Release();
    DestroyWindow(window);
    g_swapChain = nullptr;
    g_context = nullptr;
    g_device = nullptr;
    g_hwnd = nullptr;
    g_origWndProc = nullptr;
    g_boundHwnd.store(nullptr, std::memory_order_release);
    g_boundWinTid.store(0, std::memory_order_release);
    g_ready = false;
    g_disabled = false;
    g_dxObjectsReady = false;
    o_present = savedPresent;
    o_present1 = savedPresent1;
    g_storeInitialized = savedStoreInit;
}

static void testProcessInstanceGuard() {
    using namespace gdia::platform;
    const DWORD pid = GetCurrentProcessId();
    const wchar_t* tag = L"REGRESSION_UNIT";

    check(!isProcessInstanceActive(pid, tag), "初始状态下同进程单实例互斥体尚未激活");

    ProcessInstanceGuard first;
    check(first.tryAcquire(pid, tag) == InstanceAcquireResult::Acquired && first.owns(),
          "首个 GDIB 实例应成功取得进程级互斥体所有权");
    check(isProcessInstanceActive(pid, tag), "取得后 isProcessInstanceActive 返回 true");
    check(first.tryAcquire(pid, tag) == InstanceAcquireResult::AlreadyActive && first.owns(),
          "同一守卫重复获取返回 AlreadyActive 且保持原有所有权");

    // 模拟不同路径或非代理注入器在同一进程内二次拉起另一份 GDIB.dll
    ProcessInstanceGuard duplicate;
    check(duplicate.tryAcquire(pid, tag) == InstanceAcquireResult::AlreadyActive && !duplicate.owns(),
          "同进程二次载入必须被互斥体拦截为 AlreadyActive");
    duplicate.release();
    check(isProcessInstanceActive(pid, tag), "释放未获权的重复守卫不得影响主实例锁");

    ProcessInstanceGuard third;
    check(third.tryAcquire(pid, tag) == InstanceAcquireResult::AlreadyActive && !third.owns(),
          "重复守卫释放后第三次载入仍被稳定拦截");

    // 不同 PID 互相隔离（避免影响其他进程）
    const DWORD otherPid = pid + 1u;
    check(!isProcessInstanceActive(otherPid, tag), "不同 PID 的互斥体互不干扰");
    ProcessInstanceGuard otherProc;
    check(otherProc.tryAcquire(otherPid, tag) == InstanceAcquireResult::Acquired && otherProc.owns(),
          "不同 PID 可独立取得各自单实例锁");
    otherProc.release();
    check(!isProcessInstanceActive(otherPid, tag), "释放不同 PID 守卫后即清除");

    // 释放主实例守卫后允许重新获取
    first.release();
    check(!first.owns() && !isProcessInstanceActive(pid, tag), "释放主实例锁后状态复位");

    // 16 线程并发竞态：模拟代理与外部助手同微秒并发拉起，内核严格放行 1 个、拦截 15 个
    constexpr int kThreads = 16;
    const wchar_t* raceTag = L"REGRESSION_RACE";
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> acquiredCount{0};
    std::atomic<int> blockedCount{0};
    ProcessInstanceGuard guards[kThreads];
    std::vector<std::future<void>> futs;
    futs.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
        futs.push_back(std::async(std::launch::async, [&, i]() {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire)) Sleep(0);
            const auto r = guards[i].tryAcquire(pid, raceTag);
            if (r == InstanceAcquireResult::Acquired) {
                acquiredCount.fetch_add(1, std::memory_order_relaxed);
            } else if (r == InstanceAcquireResult::AlreadyActive) {
                blockedCount.fetch_add(1, std::memory_order_relaxed);
            }
        }));
    }
    while (ready.load(std::memory_order_acquire) < kThreads) Sleep(0);
    go.store(true, std::memory_order_release);
    for (auto& f : futs) f.get();
    check(acquiredCount.load() == 1 && blockedCount.load() == kThreads - 1,
          "16 线程并发拉起时严格只允许 1 个实例获权、其余 15 个全部拦截");
    for (int i = 0; i < kThreads; ++i) guards[i].release();
    check(!isProcessInstanceActive(pid, raceTag), "并发竞态用例清理后互斥体已释放");
}

static void testCrucibleModCompatibility(const char* workDir) {
    // 验证生存模式/试炼场（Crucible, GetModName()=="survivalmode"）全链路兼容：
    // 1) queryActiveModName 归一化为空串 ""，同时保留第三方 Mod 名；
    // 2) 竞技场内新入库记为 mod=""；
    // 3) 竞技场与主线之间双向可取回（含原版 mod="" 与历史遗留 mod="survivalmode"），第三方 Mod 仍严格隔离；
    // 4) 刷新缓存对 "" 与历史 "survivalmode" 一视同仁；
    // 5) arz::openAll(dir, "survivalmode") 绝不二次叠顶覆盖本体记录。
    const auto savedApi = game::api();
    const auto savedAddItem = o_addItem;
    const auto savedEngine = g_engine;
    const auto savedWorld = g_worldAlive;
    const auto savedStash = g_stashOpen;
    const auto savedHc = g_hardcore;
    const auto savedStoreDir = g_storeDir;
    const auto savedCloud = g_activeCloudMode;
    const bool savedStoreInit = g_storeInitialized.load();

    static int fakeEngine = 0;
    static MsvcString s_modStr;
    initMsvcString(s_modStr);
    static void* s_sacks[2] = {reinterpret_cast<void*>(0x2001), reinterpret_cast<void*>(0x2002)};
    static MsvcVectorView<void*> s_transferVec{s_sacks, s_sacks + 2, s_sacks + 2};
    static int s_addItemCalls = 0;
    static std::string s_createdBase;
    static uint32_t s_createdSeed = 0;
    static uint32_t s_createdStack = 1;
    static int s_fakeItemObj = 0;

    g_engine = &fakeEngine;
    auto& a = game::api();
    a.engineInstance = &g_engine;
    a.getGameInfo = [](void* e) { return e; };
    a.getMainPlayer = [](const void* e) { return const_cast<void*>(e); };
    a.isHardcore = [](const void*) { return false; };
    a.getCloudStorage = [](const void*) { return false; };
    a.getModName = [](const void*) -> const void* { return &s_modStr; };
    a.getPlayerTransfer = [](void*) -> MsvcVectorView<void*>* { return &s_transferVec; };
    a.findNextPosition = [](const void*, const void*, void* rect, bool) -> bool {
        auto* pos = static_cast<float*>(rect);
        pos[0] = 0.0f; pos[1] = 0.0f; pos[2] = 1.0f; pos[3] = 1.0f;
        return true;
    };
    a.createItem = [](const Replica* rep) -> void* {
        s_createdBase.clear();
        (void)tryReadMsvcString(rep->baseRecord, s_createdBase);
        s_createdSeed = rep->seed;
        s_createdStack = rep->stackSize;
        return &s_fakeItemObj;
    };
    a.getReplica = [](const void*, Replica* out) {
        writeMsvcString(out->baseRecord, s_createdBase);
        out->seed = s_createdSeed;
        out->stackSize = s_createdStack;
    };
    a.isSoulbound = [](const void*) -> bool { return false; };
    a.getObjectManager = []() -> void* { return &fakeEngine; };
    a.destroyObjectEx = [](void*, void*, const char*, int) {};
    o_addItem = [](void*, const void*, void*, bool) -> bool {
        ++s_addItemCalls;
        return true;
    };

    auto setMod = [](const char* v) {
        freeMsvcString(s_modStr);
        writeMsvcString(s_modStr, v);
    };

    // 1) queryActiveModName 归一化
    std::string queried;
    setMod("survivalmode");
    check(game::ports::queryActiveModName(queried) && queried.empty(),
          "生存模式 survivalmode 归一化为空串原版");
    setMod("/SurvivalMode/");
    check(game::ports::queryActiveModName(queried) && queried.empty(),
          "带斜杠与大小写的 SurvivalMode 归一化为空串原版");
    setMod("mods\\survivalmode");
    check(game::ports::queryActiveModName(queried) && queried.empty(),
          "带 mods\\ 前缀的 survivalmode 归一化为空串原版");
    setMod("other_mod");
    check(game::ports::queryActiveModName(queried) && queried == "other_mod",
          "第三方 Mod 名称保持原样");

    // 2) 初始化独立临时库，验证竞技场捕获与主线/竞技场双向取回
    const std::string dir = std::string(workDir) + "\\crucible_mod_test";
    CreateDirectoryA(dir.c_str(), nullptr);
    storeShutdown();
    g_storeDir = dir;
    g_activeCloudMode = GameCloudState::Disabled;
    check(lib::init(prepareStore(dir, g_activeCloudMode)).storeOk, "初始化竞技场回归测试库");
    g_storeInitialized = true;
    g_worldAlive = 1;
    g_stashOpen = 1;
    g_hardcore = 0;
    g_insertRetryAtMs = 0;
    game::ports::resetAbiGuardsForTest();
    game::ports::setGameTextLineStrideForTest(64, true);

    // 竞技场内捕获新装备：r.mod 必须落为空串 ""
    setMod("survivalmode");
    s_createdBase = "records/items/test/crucible_drop.dbr";
    s_createdSeed = 100;
    s_createdStack = 1;
    ItemRecord captured;
    check(readCaptureRecord(&s_fakeItemObj, captured) && captured.mod.empty(),
          "竞技场新入库装备 mod 应归一为空串原版");

    ItemRecord vanillaRec;
    vanillaRec.baseRecord = "records/items/test/vanilla_sword.dbr";
    vanillaRec.stackSize = 1;
    vanillaRec.seed = 101;
    vanillaRec.mod = "";
    check(lib::add(vanillaRec, "test"), "写入原版装备");

    ItemRecord legacyCrucibleRec = vanillaRec;
    legacyCrucibleRec.id = 0;
    legacyCrucibleRec.seed = 102;
    legacyCrucibleRec.mod = "survivalmode";
    check(lib::add(legacyCrucibleRec, "test"), "写入历史遗留 mod=survivalmode 装备");

    ItemRecord customModRec = vanillaRec;
    customModRec.id = 0;
    customModRec.seed = 103;
    customModRec.mod = "other_mod";
    check(lib::add(customModRec, "test"), "写入第三方 Mod 装备");

    // 2a) 当前在竞技场（survivalmode）：原版装备与历史 survivalmode 装备均可正常取回，第三方 Mod 仍被隔离
    s_addItemCalls = 0;
    setMod("survivalmode");
    check(lib::enqueueInsert(vanillaRec.id), "竞技场排队取回原版装备");
    processInserts();
    check(s_addItemCalls == 1 && !lib::contains(vanillaRec.id) && !lib::pendingContains(vanillaRec.id),
          "竞技场内可正常取回原版装备");

    check(lib::enqueueInsert(legacyCrucibleRec.id), "竞技场排队取回历史 survivalmode 装备");
    processInserts();
    check(s_addItemCalls == 2 && !lib::contains(legacyCrucibleRec.id) &&
              !lib::pendingContains(legacyCrucibleRec.id),
          "竞技场内可正常取回历史 survivalmode 装备");

    check(lib::enqueueInsert(customModRec.id), "竞技场排队第三方 Mod 装备");
    processInserts();
    check(s_addItemCalls == 2 && lib::contains(customModRec.id) && !lib::pendingContains(customModRec.id),
          "竞技场内仍严格拦截第三方 Mod 装备取回并保留原记录");

    // 2b) 切回主线（""）：历史 mod="survivalmode" 装备同样可正常取回
    ItemRecord legacyCrucibleRec2 = vanillaRec;
    legacyCrucibleRec2.id = 0;
    legacyCrucibleRec2.seed = 104;
    legacyCrucibleRec2.mod = "survivalmode";
    check(lib::add(legacyCrucibleRec2, "test"), "写入第二件历史 survivalmode 装备");
    setMod("");
    check(lib::enqueueInsert(legacyCrucibleRec2.id), "主线排队取回历史 survivalmode 装备");
    processInserts();
    check(s_addItemCalls == 3 && !lib::contains(legacyCrucibleRec2.id),
          "主线内可正常取回历史 survivalmode 装备");

    // 3) 刷新缓存：挂有效展示文本回调，断言 refreshOne 返回 true 且库存读回新文本，同时第三方 Mod 仍被跳过
    ItemRecord refreshLegacy = vanillaRec;
    refreshLegacy.id = 0;
    refreshLegacy.seed = 105;
    refreshLegacy.mod = "survivalmode";
    check(lib::add(refreshLegacy, "test"), "写入待刷新历史 survivalmode 装备");
    gdia::GetDisplayTextFn mockDisplayFn = [](const void*, const void*, MsvcGameTextVector* vec, bool) {
        freeGameTextVector(*vec, 64);
        auto* row = static_cast<GameTextLineW*>(msvcAllocate(sizeof(GameTextLineW)));
        memset(row, 0, sizeof(GameTextLineW));
        row->textClass = 3;
        constexpr wchar_t kName[] = L"Legacy";
        memcpy(row->text.buf, kName, sizeof(kName));
        row->text.size = 6;
        row->text.cap = 7;
        vec->begin = row;
        vec->end = row + 1;
        vec->capEnd = row + 1;
    };
    static void* s_refreshVtbl[1] = {};
    s_refreshVtbl[0] = reinterpret_cast<void*>(mockDisplayFn);
    static void** s_refreshFakeItem = s_refreshVtbl;
    const auto savedCreateItem = a.createItem;
    const int savedDisplaySlot = game::displayTextSlot();
    a.createItem = [](const Replica* rep) -> void* {
        s_createdBase.clear();
        (void)tryReadMsvcString(rep->baseRecord, s_createdBase);
        s_createdSeed = rep->seed;
        s_createdStack = rep->stackSize;
        return &s_refreshFakeItem;
    };
    game::setDisplayTextSlotForTest(0);
    g_refreshMod.clear();
    const auto skippedBefore = g_refreshPerf.skipped;
    check(refreshOne(customModRec.id) && g_refreshPerf.skipped == skippedBefore + 1,
          "原版刷新缓存跳过第三方 Mod 装备");
    const auto createdBefore = g_refreshPerf.created;
    const auto skippedMid = g_refreshPerf.skipped;
    check(refreshOne(refreshLegacy.id) && g_refreshPerf.created == createdBefore + 1 &&
              g_refreshPerf.skipped == skippedMid,
          "原版刷新缓存成功刷新历史 survivalmode 装备并返回 true");
    ItemRecord refreshedBack;
    check(lib::read(refreshLegacy.id, refreshedBack, true) && refreshedBack.lines.size() == 1 &&
              refreshedBack.lines[0].text == "Legacy",
          "刷新后从库存读回历史 survivalmode 装备的新展示文本");
    freeGameTextVector(g_refreshTextVec, 64);
    game::setDisplayTextSlotForTest(savedDisplaySlot);
    a.createItem = savedCreateItem;

    // 3b) P3 回归：批量跨 Mod 拒绝遵循单帧预算（8 件/帧）且超长中文 Mod 名截断保持严格合法 UTF-8
    std::string longCnMod = "x";
    for (int i = 0; i < 80; ++i) longCnMod += "\xE6\xB5\x8B";  // 1 + 240 = 241 B 合法 UTF-8
    const std::string shortened = shortenUtf8ModLabel(longCnMod);
    check(shortened.size() < longCnMod.size() && shortened.size() > 6 &&
              shortened.substr(shortened.size() - 3) == "...",
          "超长中文 Mod 名按字符截断并附加省略号");
    check(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, shortened.data(),
                              static_cast<int>(shortened.size()), nullptr, 0) > 0,
          "超长中文 Mod 名截断结果必须保持严格合法 UTF-8");

    setMod("");
    std::vector<uint32_t> batchIds;
    for (int i = 0; i < 12; ++i) {
        ItemRecord m = vanillaRec;
        m.id = 0;
        m.seed = static_cast<uint32_t>(200 + i);
        m.mod = (i == 0) ? longCnMod : ("test_mod_" + std::to_string(i));
        check(lib::add(m, "test") && lib::enqueueInsert(m.id), "准备批量跨 Mod 拒绝测试件");
        batchIds.push_back(m.id);
    }
    processInserts();
    check(lib::pendingCount() == 4, "批量跨 Mod 拒绝遵循单帧上限 8 件，避免单帧阻塞");
    processInserts();
    check(lib::pendingCount() == 0, "第二帧排空剩余 4 件跨 Mod 拒绝件");
    for (uint32_t bid : batchIds) {
        check(lib::contains(bid), "被拒绝的批量跨 Mod 装备全部安全保留在库存中");
    }

    // 4) arz::openAll(dir, "survivalmode") 优先级防倒置：本体/资料片记录不得被 mods\survivalmode 二次覆盖
    const std::string fakeGame = dir + "\\fake_gd";
    const std::string fakeBaseDb = fakeGame + "\\database";
    const std::string fakeModsDir = fakeGame + "\\mods";
    const std::string fakeSurvDir = fakeModsDir + "\\survivalmode";
    const std::string fakeSurvDb = fakeSurvDir + "\\database";
    CreateDirectoryA(fakeGame.c_str(), nullptr);
    CreateDirectoryA(fakeBaseDb.c_str(), nullptr);
    CreateDirectoryA(fakeModsDir.c_str(), nullptr);
    CreateDirectoryA(fakeSurvDir.c_str(), nullptr);
    CreateDirectoryA(fakeSurvDb.c_str(), nullptr);
    const std::string kSharedRec = "records/items/gearhead/shared_test.dbr";
    writeSyntheticArz(fakeSurvDb + "\\survivalmode.arz", {{kSharedRec, "OldCrucibleClass", "Rare"}});
    writeSyntheticArz(fakeBaseDb + "\\database.arz", {{kSharedRec, "ArmorProtective_Head", "Legendary"}});
    check(arz::openAll(fakeGame, "survivalmode"), "带 survivalmode 参数打开合成 ARZ");
    check(arz::activeMod().empty(), "arz::openAll 将 survivalmode 归一为空串 activeMod");
    check(arz::classOf(kSharedRec) == "ArmorProtective_Head" &&
              arz::classificationOf(kSharedRec) == "Legendary",
          "mods\\survivalmode 垫底加载且不被二次叠顶覆盖本体/资料片记录");
    arz::close();
    freeMsvcString(s_modStr);

    // 还原全局测试状态
    storeShutdown();
    g_storeDir = savedStoreDir;
    g_activeCloudMode = savedCloud;
    g_storeInitialized = savedStoreInit;
    g_worldAlive = savedWorld;
    g_stashOpen = savedStash;
    g_hardcore = savedHc;
    g_engine = savedEngine;
    o_addItem = savedAddItem;
    game::api() = savedApi;
}

static void testPresentWatchdogFailOpen() {
    using namespace gdia::overlay;

    // 1) 纯状态机：正常游玩（15~60 FPS）绝不误触发
    PresentWatchdog wd;
    uint64_t t = 1000;
    wd.onValidMainThreadPresent(t);
    for (int i = 0; i < 120; ++i) {
        t += 66;  // ~15 FPS
        check(wd.onGameUpdate(t, true, true, true) == PresentWatchdog::Action::None,
              "正常低帧率（15 FPS）每帧均有 Present，不得误触发停摆");
        wd.onValidMainThreadPresent(t);
        check(wd.allowInputBlocking(t, true) && !wd.isStalled(), "正常帧期间租约保持有效");
    }

    // 2) 切后台暂停世界 10 分钟再切回前台：后台不累计失联，切回首点不穿透面板，首帧 Present 立刻续期
    const uint64_t beforeBg = t;
    for (int i = 0; i < 500; ++i) {
        t += 1200;  // 累计 10 分钟后台
        check(wd.onGameUpdate(t, true, false, true) == PresentWatchdog::Action::None,
              "切后台期间即使 Update 推进且无 Present 也不得误触发");
    }
    check(!wd.isStalled() && (t - beforeBg) >= 600000, "长后台后未误判停摆");
    t += 50;
    check(wd.allowInputBlocking(t, true), "Alt-Tab 切回前台首点享有 2 秒宽限，不穿透面板");
    t += 50;
    wd.onValidMainThreadPresent(t);
    check(!wd.isStalled() && wd.allowInputBlocking(t + 16, true),
          "切回前台收到首帧 Present 后立即恢复正常心跳");

    // 3) 读图/切场景长卡顿 10 秒（Update 推进不足 30 帧）：绝不误触发
    const uint64_t loadBase = t;
    for (int i = 0; i < 10; ++i) {
        t = loadBase + 10000 + static_cast<uint64_t>(i) * 100;
        check(wd.onGameUpdate(t, true, true, true) == PresentWatchdog::Action::None,
              "读图长卡顿（前台 Update 不足 30 帧）不得误触发");
    }
    wd.onValidMainThreadPresent(t + 16);

    // 4) 前台 Present 彻底不再回调（Update 正常推进 >= 30 帧且 >= 2000 ms）：静默释放输入拦截，并在 Present 恢复后自愈
    const uint64_t stallBase = t + 16;
    PresentWatchdog::Action fired = PresentWatchdog::Action::None;
    for (uint32_t i = 1; i <= kPresentStallUpdateFrames; ++i) {
        t = stallBase + static_cast<uint64_t>(i) * 70;  // 30 * 70ms = 2100ms
        fired = wd.onGameUpdate(t, true, true, true);
        if (i < kPresentStallUpdateFrames) {
            check(fired == PresentWatchdog::Action::None, "未满 30 帧且 2 秒前不提前触发");
        }
    }
    check(fired == PresentWatchdog::Action::ReleaseStalled && wd.isStalled() && !wd.allowInputBlocking(t, true),
          "前台满足 >=30 帧与 >=2000ms 无 Present 时触发静默释放并立即 Fail-Open");
    check(wd.onGameUpdate(t + 16, true, true, false) == PresentWatchdog::Action::None,
          "清理完毕后无残留拦截时不再重复触发");
    wd.onValidMainThreadPresent(t + 500);
    check(!wd.isStalled() && wd.allowInputBlocking(t + 516, true),
          "后续 Present 恢复回调后自动解除停摆态");

    // 5) 被动租约兜底：即使 Update 也停跑，前台持续操作满 2000 ms 无 Present 自动 Fail-Open
    const uint64_t passiveBase = t + 516;
    check(wd.allowInputBlocking(passiveBase + 3000, true), "超时后首次前台输入开启 2000ms 宽限");
    check(wd.allowInputBlocking(passiveBase + 4500, true), "宽限期内（1500ms）仍正常拦截");
    check(!wd.allowInputBlocking(passiveBase + 5000, true) && wd.isStalled(),
          "前台持续 2000ms 仍无 Present 时被动租约自动 Fail-Open 放行");

    // 6) 端到端集成：异线程调用主链 hkPresent 立即释放 hkPeekMessageA ESC 拦截 + 主线程 tickPresentWatchdog 清理全部状态
    const auto savedPresent = o_present;
    const auto savedPeek = o_peekMessageA;
    const bool savedReady = g_ready;
    const bool savedDisabled = g_disabled;
    const bool savedVisible = g_visible;
    const HWND savedHwnd = g_hwnd;
    const HWND savedBoundHwnd = g_boundHwnd.load(std::memory_order_acquire);
    const DWORD savedBoundTid = g_boundWinTid.load(std::memory_order_acquire);
    const LONG savedUpdateTid = g_updateTid;
    IDXGISwapChain* const savedSwap = g_swapChain;
    IDXGISwapChain* const savedBoundSwap = g_boundSwapChain.load(std::memory_order_acquire);

    HWND fakeWin = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 64, 64,
                                   nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(fakeWin != nullptr, "创建看门狗集成测试窗口");
    auto* fakeMainSc = reinterpret_cast<IDXGISwapChain*>(static_cast<uintptr_t>(0x400010));
    auto* fakeAuxSc = reinterpret_cast<IDXGISwapChain*>(static_cast<uintptr_t>(0x400020));

    g_presentWatchdog.reset();
    g_presentWatchdog.onValidMainThreadPresent(GetTickCount64());
    g_ready = true;
    g_disabled = false;
    g_visible = true;
    g_sessionState = {true, true};
    g_panelVisible = 1;
    g_panelBlockInput = 1;
    g_panelBlockKeyboard = 1;
    g_captureReady.store(true, std::memory_order_release);
    g_hwnd = fakeWin;
    g_boundHwnd.store(fakeWin, std::memory_order_release);
    g_boundWinTid.store(GetCurrentThreadId(), std::memory_order_release);
    g_updateTid = static_cast<LONG>(GetCurrentThreadId());
    g_swapChain = fakeMainSc;
    g_boundSwapChain.store(fakeMainSc, std::memory_order_release);
    o_present = [](IDXGISwapChain*, UINT, UINT) -> HRESULT { return S_OK; };

    // 6a) 异线程调用辅助链：绝不误触发主链切线程释放
    auto auxFut = std::async(std::launch::async, [&]() { return hkPresent(fakeAuxSc, 0, 0); });
    check(auxFut.get() == S_OK && !isPresentStalled() && isPresentAliveForInput(),
          "异线程调用辅助交换链不得误判主链切线程");

    // 6b) 异线程调用已绑定主链：0 延迟置位失联，hkPeekMessageA 立即放行 ESC 给游戏
    auto mainFut = std::async(std::launch::async, [&]() { return hkPresent(fakeMainSc, 0, 0); });
    check(mainFut.get() == S_OK && isPresentStalled() && !isPresentAliveForInput(),
          "异线程调用已绑定主交换链立即触发切线程失联且输入租约 Fail-Open");

    static HWND s_escHwnd = nullptr;
    static int s_peekFeeds = 0;
    s_escHwnd = fakeWin;
    s_peekFeeds = 0;
    o_peekMessageA = [](LPMSG msg, HWND, UINT, UINT, UINT) -> BOOL {
        if (s_peekFeeds++ == 0 && msg) {
            memset(msg, 0, sizeof(*msg));
            msg->hwnd = s_escHwnd;
            msg->message = WM_KEYDOWN;
            msg->wParam = VK_ESCAPE;
            return TRUE;
        }
        return FALSE;
    };
    MSG outMsg{};
    check(hkPeekMessageA(&outMsg, fakeWin, 0, 0, PM_REMOVE) == TRUE && outMsg.wParam == VK_ESCAPE,
          "Present 切线程失联后，hkPeekMessageA 必须立即放行 ESC 给游戏而不吞掉");

    // 6c) 主线程 tickPresentWatchdog 静默清理全部面板与输入状态
    tickPresentWatchdog();
    check(!g_visible && g_panelVisible == 0 && g_panelBlockInput == 0 && g_panelBlockKeyboard == 0 &&
              !g_sessionState.wanted && !g_sessionState.visible && !captureReady(),
          "主线程看门狗收到切线程信号后静默清空面板可见性、会话意图、输入门控与捕获开关");

    // 还原全局状态
    DestroyWindow(fakeWin);
    g_presentWatchdog.reset();
    o_present = savedPresent;
    o_peekMessageA = savedPeek;
    g_ready = savedReady;
    g_disabled = savedDisabled;
    g_visible = savedVisible;
    g_sessionState = {};
    g_hwnd = savedHwnd;
    g_boundHwnd.store(savedBoundHwnd, std::memory_order_release);
    g_boundWinTid.store(savedBoundTid, std::memory_order_release);
    g_updateTid = savedUpdateTid;
    g_swapChain = savedSwap;
    g_boundSwapChain.store(savedBoundSwap, std::memory_order_release);
}

static void testFreshUserAndDescRepair(const char* workDir) {
    // 1) 全新用户（0 件装备的空目录）：启动后应直接具备合法空 schema=2 索引，查询返回 ok=true、无任何报错
    const std::string dir = std::string(workDir) + "\\fresh_user_desc_test";
    CreateDirectoryA(dir.c_str(), nullptr);
    storeShutdown();
    const std::string savedDir = g_storeDir;
    const GameCloudState savedCloud = g_activeCloudMode;
    const bool savedInit = g_storeInitialized.load();
    g_storeDir = dir;
    g_activeCloudMode = GameCloudState::Disabled;
    const auto initRes = lib::init(prepareStore(dir, g_activeCloudMode));
    g_storeInitialized = true;
    check(initRes.storeOk && initRes.loaded == 0, "全新用户空库初始化成功");

    DescQueryParams q;
    q.hardcore = false;
    DescQueryIdsResult qr;
    check(descQueryIds(q, qr) && qr.ok && qr.error == DescQueryError::None && qr.modeCount == 0 && qr.ids.empty(),
          "全新用户首次打开面板查询返回 ok 且 0 项，绝不误报索引损坏");

    // 写入 2 件测试装备
    ItemRecord a;
    a.baseRecord = "records/items/gearweapons/swords1h/fresh_a.dbr";
    a.name = "测试单手剑A";
    a.stackSize = 1;
    a.seed = 11;
    a.level = 50;
    ItemRecord b = a;
    b.baseRecord = "records/items/gearhead/fresh_b.dbr";
    b.name = "测试头盔B";
    b.seed = 22;
    b.level = 75;
    check(lib::add(a, "test") && lib::add(b, "test"), "向新库写入 2 件装备");
    check(descQueryIds(q, qr) && qr.ok && qr.modeCount == 2 && qr.ids.size() == 2,
          "写入 2 件装备后索引可正常查询");

    // 2) 真实损坏：items.desc.db 被覆写为垃圾字节 → 精确报 CorruptOrBad，且 keepUnrefreshed=true 也能优雅降级重建成功
    const std::string descFile = descPath();
    check(!descFile.empty(), "取得 items.desc.db 路径");
    descCloseQueryConn();
    {
        FILE* f = fopen(descFile.c_str(), "wb");
        check(f != nullptr, "覆写损坏的 items.desc.db");
        const char junk[] = "CORRUPT_GARBAGE_NOT_A_SQLITE_DATABASE_HEADER_1234567890";
        fwrite(junk, 1, sizeof(junk), f);
        fclose(f);
    }
    check(!descQueryIds(q, qr) && !qr.ok && qr.error == DescQueryError::CorruptOrBad,
          "真实损坏的 items.desc.db 精确识别为 CorruptOrBad");
    const auto snap = lib::snapshot(nullptr);
    check(descRebuild(*snap, "", true), "旧缓存已损坏时 keepUnrefreshed=true 仍能优雅降级重建成功");
    check(descQueryIds(q, qr) && qr.ok && qr.modeCount == 2 && qr.ids.size() == 2,
          "降级重建后立刻恢复 2 件完整检索");

    // 3) 真实缺失：删除 items.desc.db → 精确报 Missing，点击 requestRepairDescIndex() 一键恢复
    descCloseQueryConn();
    check(DeleteFileW(platform::pathToWide(descFile).c_str()) != 0, "模拟删除 items.desc.db");
    check(!descQueryIds(q, qr) && !qr.ok && qr.error == DescQueryError::Missing,
          "缺失的 items.desc.db 精确识别为 Missing");
    requestRepairDescIndex();
    for (int i = 0; i < 400; ++i) {
        processDescRepair();
        if (descRepairStatus() != DescRepairStatus::Running) break;
        Sleep(5);
    }
    check(descRepairStatus() == DescRepairStatus::Succeeded,
          "requestRepairDescIndex 成功从内存主档重建缺失的 items.desc.db");
    check(descQueryIds(q, qr) && qr.ok && qr.modeCount == 2 && qr.ids.size() == 2,
          "一键重建后查询立刻恢复全部 2 件装备");

    // 4) 真实独占锁定：外部程序独占锁死 items.desc.db → 精确识别为 BusyOrLocked，重建返回 Failed 而不崩溃；解锁后立即恢复
    descCloseQueryConn();
    HANDLE lockH = CreateFileW(platform::pathToWide(descFile).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(lockH != INVALID_HANDLE_VALUE, "模拟外部程序独占锁定 items.desc.db");
    check(!descQueryIds(q, qr) && !qr.ok && qr.error == DescQueryError::BusyOrLocked,
          "独占锁定的 items.desc.db 精确识别为 BusyOrLocked");
    requestRepairDescIndex();
    for (int i = 0; i < 400; ++i) {
        processDescRepair();
        if (descRepairStatus() != DescRepairStatus::Running) break;
        Sleep(5);
    }
    check(descRepairStatus() == DescRepairStatus::Failed, "文件被外部独占锁定时重建明确反馈 Failed");
    CloseHandle(lockH);
    requestRepairDescIndex();
    for (int i = 0; i < 400; ++i) {
        processDescRepair();
        if (descRepairStatus() != DescRepairStatus::Running) break;
        Sleep(5);
    }
    check(descRepairStatus() == DescRepairStatus::Succeeded &&
              descQueryIds(q, qr) && qr.ok && qr.modeCount == 2 && qr.ids.size() == 2,
          "解除外部锁定后再次点击重建检索索引成功恢复");

    storeShutdown();
    g_storeDir = savedDir;
    g_activeCloudMode = savedCloud;
    g_storeInitialized = savedInit;
}

static void testUxPromptsAndStateRegressions(const char* workDir) {
    const std::string dir = std::string(workDir) + "\\ux_prompts_state_test";
    CreateDirectoryA(dir.c_str(), nullptr);
    storeShutdown();

    const std::string savedDir = g_storeDir;
    const GameCloudState savedCloud = g_activeCloudMode;
    const bool savedInit = g_storeInitialized.load();
    const auto savedApi = game::api();
    const LONG savedWorld = g_worldAlive;
    const std::string savedStampCur = g_dataStampCurrent;
    const std::string savedStampSaved = g_dataStampSaved;
    const LONG savedDataChanged = g_dataChanged;

    static int fakeEngine = 0;
    static MsvcString s_modStr;
    initMsvcString(s_modStr);
    auto setWorldMod = [](const std::string& m) {
        writeMsvcString(s_modStr, m);
        updateCachedWorldMod();
    };
    g_engine = &fakeEngine;
    auto& a = game::api();
    a.getGameInfo = [](void* e) { return e; };
    a.getMainPlayer = [](const void* e) { return const_cast<void*>(e); };
    a.getModName = [](const void*) -> const void* { return &s_modStr; };
    a.getCloudStorage = [](const void*) { return false; };
    a.isHardcore = [](const void*) { return false; };

    g_storeDir = dir;
    g_activeCloudMode = GameCloudState::Disabled;
    g_worldAlive = 1;
    setWorldMod("");
    const auto initRes = lib::init(prepareStore(dir, g_activeCloudMode));
    g_storeInitialized = true;
    check(initRes.storeOk && initRes.loaded == 0, "UX1: 空库初始化成功");

    // 1) 新用户 0 件装备与首次入库：不误报 dataChanged；只有跨 Mod 装备时 dataChanged=false 且 canRefreshCache=false
    g_dataStampCurrent = "stamp_v1";
    g_dataStampSaved.clear();
    g_dataChanged = 0;
    {
        const bool hasCurMod = lib::count() > 0 && lib::hasItemsInMod(activeWorldMod());
        g_dataChanged = (hasCurMod && g_dataStampCurrent != g_dataStampSaved) ? 1 : 0;
    }
    check(!dataChanged() && !canRefreshCache(), "UX1: 空库新用户绝不触发缓存更新提示且禁用刷新按钮");

    ItemRecord modOnly;
    modOnly.baseRecord = "records/items/test/ux_mod_only.dbr";
    modOnly.name = "Mod装备";
    modOnly.mod = "grim_mod_x";
    modOnly.stackSize = 1;
    modOnly.seed = 10;
    check(lib::add(modOnly, "old_stamp"), "UX1: 添加仅属于第三方 Mod 的装备");
    check(!lib::hasItemsInMod("") && lib::hasItemsInMod("grim_mod_x") && !canRefreshCache(),
          "UX1: 原版世界下库内仅有跨 Mod 装备时 canRefreshCache 为 false");
    check(overlay::isCrossModItem(modOnly), "UX1: 面板精准识别第三方 Mod 装备为跨 Mod");
    ItemRecord crucibleItem = modOnly;
    crucibleItem.mod = "survivalmode";
    check(!overlay::isCrossModItem(crucibleItem), "UX1: 生存模式（survivalmode）归属原版，不误标为跨 Mod");

    // 2) 首次空库捕获同步 g_dataStampSaved，且 queuedIds vs nonAvailableIds 区分 + cancelPendingInserts
    storeShutdown();
    const std::string dir2 = std::string(workDir) + "\\ux_queue_state_test";
    CreateDirectoryA(dir2.c_str(), nullptr);
    g_storeDir = dir2;
    check(lib::init(prepareStore(dir2, g_activeCloudMode)).storeOk, "UX2: 初始化空库");
    g_dataStampCurrent = "stamp_fresh_1";
    g_dataStampSaved.clear();
    g_dataChanged = 0;
    ItemRecord first;
    first.baseRecord = "records/items/test/ux_first.dbr";
    first.name = "首件装备";
    first.stackSize = 1;
    first.seed = 1;
    first.lines = {{7, "首件装备"}, {0, "+50% 火焰伤害"}};
    check(saveCapturedRecord(first, "测试"), "UX2: 首件入库");
    check(!dataChanged() && g_dataStampSaved == "stamp_fresh_1", "UX2: 首件入库后自动对齐数据指纹，不弹缓存更新提示");

    ItemRecord second = first;
    second.id = 0;
    second.seed = 2;
    second.name = "第二件装备";
    second.lines = {{6, "第二件装备"}, {0, "+40% 冰冷伤害"}};
    check(lib::add(second, "stamp_fresh_1"), "UX2: 添加第二件装备");

    check(lib::enqueueInsert(first.id) && lib::markReturned(second.id), "UX2: 1号排队待入仓、2号标记已取回");
    const auto qIds = lib::queuedIds();
    const auto naIds = lib::nonAvailableIds();
    check(qIds.size() == 1 && qIds[0] == first.id && naIds.size() == 2,
          "UX2: queuedIds 与 nonAvailableIds 精确区分[待入仓]与[已取回]");
    cancelPendingInserts();
    ItemRecord checkFirst, checkSecond;
    check(pendingInsertCount() == 0 && lib::read(first.id, checkFirst) &&
              checkFirst.returnState == ReturnState::Available &&
              lib::read(second.id, checkSecond) && checkSecond.returnState == ReturnState::Returned,
          "UX2: 取消排队仅恢复 Queued 装备，绝不影响已取回装备");

    // 3) processDescRepair() 默认保留健康属性与指纹
    requestRepairDescIndex();
    for (int i = 0; i < 400; ++i) {
        processDescRepair();
        if (descRepairStatus() != DescRepairStatus::Running) break;
        Sleep(5);
    }
    std::vector<TextLine> repairedLines;
    check(descRepairStatus() == DescRepairStatus::Succeeded &&
              descLoadLines(first.id, repairedLines) && repairedLines.size() == 2 && !dataChanged(),
          "UX3: processDescRepair 保留完整属性行并保持 dataChanged=false");

    // 4) 精确 ABI 错误码（E108）透传至 abiLockCode 与 storeIssue
    {
        gdia::GetDisplayTextFn badDisplayFn = [](const void*, const void*, MsvcGameTextVector* v, bool) {
            static gdia::GameTextLineW dummy{};
            v->begin = &dummy;
            v->end = nullptr;
        };
        static void* badSlots[] = {reinterpret_cast<void*>(badDisplayFn)};
        static void** badItem = badSlots;
        const int savedSlot = game::displayTextSlot();
        game::setDisplayTextSlotForTest(0);
        game::ports::resetAbiGuardsForTest();
        game::ports::setGameTextLineStrideForTest(64, true);
        ItemRecord dummyRec;
        const auto st = game::ports::fillDisplayText(&fakeEngine, &badItem, dummyRec);
        const char* issue = storeIssue();
        check(st == game::ports::DisplayTextStatus::LayoutMismatch &&
                  game::ports::abiReadOnlyLock() &&
                  std::string(game::ports::abiLockCode()) == "E108" &&
                  issue != nullptr && std::string(issue).find("[E108]") != std::string::npos,
              "UX4: ABI 布局异常精确记录 E108 并透传到面板 storeIssue");
        game::setDisplayTextSlotForTest(savedSlot);
        game::ports::resetAbiGuardsForTest();
    }

    // 5) 历史对比弹窗打开期间触发 onPanelHidden() 自动调用 clearHistoryCompare()，避免冲突状态卡死
    {
        {
            std::lock_guard<std::mutex> lk(g_unifiedMu);
            g_unifiedUiState = {};
            g_unifiedUiState.report.active = true;
            g_unifiedUiState.activeHistoryId = "hist_mock_1";
            g_restoreReportRequested = false;
        }
        overlay::g_conflictPopupWasOpen = true;
        overlay::onPanelHidden();
        {
            std::lock_guard<std::mutex> lk(g_unifiedMu);
            check(!overlay::g_conflictPopupWasOpen && g_unifiedUiState.activeHistoryId.empty() &&
                      g_restoreReportRequested,
                  "UX5: 历史对比弹窗期间关闭面板自动还原底层冲突状态");
            g_restoreReportRequested = false;
        }
    }

    // 6) Fix #3：启动自愈 g_repairPending 挂起时显示 [E224]，processStoreCheckpoint() 合并成功后自动清零 storeIssue
    {
        const std::string rpDir = dir + "\\ux6-repair-pending";
        storeShutdown();
        CreateDirectoryA(rpDir.c_str(), nullptr);
        g_storeDir = rpDir;
        g_activeCloudMode = GameCloudState::Disabled;
        g_storeInitialized.store(false, std::memory_order_release);
        prepareStore(rpDir, GameCloudState::Disabled);
        lib::init(rpDir);
        ItemRecord rpItem;
        rpItem.baseRecord = "records/items/test/ux6_rp.dbr";
        rpItem.name = "自愈测试剑";
        rpItem.stackSize = 1;
        rpItem.seed = 606;
        check(lib::add(rpItem, ""), "UX6: 写入首件装备生成本地 WAL");
        const std::string mainFile = storePath();
        const std::string walFile = walPath();
        storeShutdown();

        // 破坏 WAL 文件头 CRC，并在打开库期间用共享读写句柄阻止替换主档，触发 g_repairPending
        {
            std::ifstream in(walFile, std::ios::binary);
            std::vector<char> buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();
            check(buf.size() > 64, "UX6: WAL 非空");
            buf[12] ^= 1;
            std::ofstream out(walFile, std::ios::binary | std::ios::trunc);
            out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
        }
        HANDLE mainBlocker = CreateFileA(mainFile.c_str(), GENERIC_READ,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(mainBlocker != INVALID_HANDLE_VALUE, "UX6: 占用主档阻止启动立即自愈");
        prepareStore(rpDir, GameCloudState::Disabled);
        lib::init(rpDir);
        g_storeInitialized.store(true, std::memory_order_release);
        refreshStoreIssueFromState();
        check(!storeWritable() && storeNeedsCheckpoint() && storeIssue() != nullptr &&
                  std::string(storeIssue()).find("[E224]") != std::string::npos,
              "UX6: 启动自愈未落盘时精准显示 [E224] 并锁定写入");
        CloseHandle(mainBlocker);

        g_stashOpen = 0;
        processStoreCheckpoint();
        check(storeWritable() && storeIssue() == nullptr,
              "UX6: processStoreCheckpoint 后台自愈成功后立刻清除 [E224] 并恢复可写");

        // 7) 删除前置条件不满足精确返回 [E512]
        g_deleteGeneration = lib::generation() + 99;
        g_deleteRequest.store(1);
        processDelete();
        check(deleteStatus() == DeleteStatus::Failed && deleteFailMessage() != nullptr &&
                  std::string(deleteFailMessage()).find("[E512]") != std::string::npos,
              "UX7: 删除前置状态变更精确返回 [E512]");
        clearDeleteFailed();
        check(deleteFailMessage() == nullptr, "UX7: clearDeleteFailed 清除失败文案");
    }

    // 8) 编译期 Git Commit ID 已注入（非空且非占位 unknown）
    {
        const std::string commit = gdia::kBuildGitCommit;
        check(!commit.empty() && commit != "unknown" && commit.size() >= 7,
              "UX8: 编译期 kBuildGitCommit 已注入有效 Git 短哈希");
    }

    freeMsvcString(s_modStr);
    storeShutdown();
    g_storeDir = savedDir;
    g_activeCloudMode = savedCloud;
    g_storeInitialized = savedInit;
    game::api() = savedApi;
    g_worldAlive = savedWorld;
    g_dataStampCurrent = savedStampCur;
    g_dataStampSaved = savedStampSaved;
    g_dataChanged = savedDataChanged;
}

int main(int argc, char** argv) {
    check(argc == 2, "必须提供空的临时测试目录");
    testStorage(argv[1]);
    testRecovery(argv[1]);
    testSearchFocus(false);
    testSearchFocus(true);
    testReopenSearchFocus();
    testGridTooltip();
    testDelete();
    testGraphics();
    testOverlayChainHook();
    testProcessInstanceGuard();
    testDirectInputFilter();
    testExclusiveFsImePrefs(argv[1]);
    testLootFilterPrefsAndHook(argv[1]);
    testCrucibleModCompatibility(argv[1]);
    testPresentWatchdogFailOpen();
    testFreshUserAndDescRepair(argv[1]);
    testUxPromptsAndStateRegressions(argv[1]);
    storeShutdown();
    puts("存档、取回、拾取恢复、ImGui 删除和 WARP 渲染回归通过");
    return 0;
}
