#include "gdia.h"
#include "core/query_port.h"
// 业务通过公开接口驱动。只有游戏钩子与渲染的内部状态测试仍直接编译实现。
#include "core/store_messages.h"
#include "app/frame.h"
#include "game/world_resources.h"
#include "game/vault_session.h"
#include "game/desc_refresh.h"
#include "game/loot_filter_service.h"
#include "game/ports/abi_guard.h"
#include "core/library.h"
#include "core/store_port.h"
#include "platform/store_control.h"
#include "platform/arz.h"
#include "platform/arc.h"
#include "platform/paths.h"
#include "platform/win_utf8.h"
#include <tuple>
#include "game/item_transfer.h"
#include "game/ports/item_port.h"
#include "game/ports/stash_port.h"
#include "game/hooks.cpp"
#include "app/live_panel_host.h"
#include "platform/instance_guard.h"
#include "platform/user_prefs.h"
#include "platform/store_internal.h"
#include "ui/dinput_filter.h"
#include "ui/panel.h"
#include "ui/panel_filters.h"
#include "ui/panel_widgets.h"
#include "ui/present.cpp"
#include "game/api.h"
#include "game/abi/msvc_abi.h"
#include "imgui_internal.h"
#include <sqlite3.h>
#include <fstream>
#include <future>
#include <set>

using namespace gdia;

static void processInserts() {
    static uint64_t now = 10000;
    item_transfer::processInserts(desc_refresh::maintenanceBusy(), now += 1000);
}
static void processDelete() { vault::processDelete(desc_refresh::maintenanceBusy()); }
static void processStoreRecovery() { vault::processStoreRecovery(desc_refresh::maintenanceBusy()); }
static void pollDataStamp() {
    static uint64_t now = 0;
    vault::pollDataStamp(desc_refresh::maintenanceBusy(), now += 2100);
}
static void processDescRepair() { desc_refresh::processDescRepair(); }
static void stepRefresh() { desc_refresh::stepRefresh(); }

static std::string activeWorldMod() { return world_resources::activeMod(); }
static void requestInsert(uint32_t id) { item_transfer::requestInsert(id); }
static void cancelPendingInserts() { item_transfer::cancelPendingInserts(); }
static size_t pendingInsertCount() { return lib::pendingCount(); }
static StoreRecoveryUiState storeRecoveryUiState() { return vault::storeRecoveryUiState(); }
static void requestStoreRecovery(StoreRecoveryAction act) { vault::requestStoreRecovery(act); }
static std::string storeSwitchNotice() { return vault::storeSwitchNotice(); }
static void dismissStoreSwitchNotice() { vault::dismissStoreSwitchNotice(); }
static DeleteStatus deleteStatus() { return vault::deleteStatus(); }
static const char* deleteFailMessage() { return vault::deleteFailMessage(); }
static bool dataChanged() { return vault::dataChanged(); }
static bool canRefreshCache() { return desc_refresh::canRefresh(); }
static DescRepairStatus descRepairStatus() { return desc_refresh::repairStatus(); }
static void requestRepairDescIndex() { desc_refresh::requestRepair(); }
static bool setLootFilterConfig(const loot_filter::Config& cfg) { return loot_filter_service::setConfig(cfg); }

static void openTestVault(const std::string& dir, GameCloudState cloudState = GameCloudState::Disabled) {
    vault::setVaultChangedHandler(desc_refresh::onVaultChanged);
    platform::user_prefs::init(dir);
    vault::openVault(dir, cloudState, activeWorldMod());
}

// 统一 RAII 测试夹具：按模块清零收口状态结构体，杜绝跨用例状态泄漏
struct ScopedTestEnv {
    ScopedTestEnv() { resetAll(); }
    ~ScopedTestEnv() { resetAll(); }

    static void resetAll() {
        storeShutdown();
        app::resetFrameLoopForTest();
        runtime::resetForTest();
        vault::resetForTest();
        item_transfer::resetForTest();
        desc_refresh::resetForTest();
        loot_filter_service::resetForTest();
        world_resources::resetForTest();
        platform::user_prefs::resetForTest();
        game::ports::resetAbiGuardsForTest();
        overlay::g_ov.resetForTest();
        overlay::ime::resetForTest();
        overlay::input::resetForTest();
        overlay::toast::resetForTest();
        overlay::inputGate().resetAll();
        overlay::defaultPanelState().resetAll();
    }
};

void testStorage(const std::string& root);

void check(bool ok, const char* message) {
    if (ok) return;
    fprintf(stderr, "集成回归失败：%s\n", message);
    std::_Exit(1);
}

static void writeSyntheticArz(const std::string& path,
                              const std::vector<std::tuple<std::string, std::string, std::string>>& recs);

static void prepareRefresh(const std::string& dir) {
    auto& a = game::api();
    a.isTransferOpen = [](const void*) { return true; };
    a.isSoulbound = [](const void*) { return false; };
    a.addItem = [](void*, const void*, void*, bool) { return false; };
    a.addItemDrop = [](void*, void*, bool, bool) { return false; };
    a.update = [](void*, int) {};
    if (!a.getPlayerTransfer) a.getPlayerTransfer = [](void*) -> MsvcVectorView<void*>* { return nullptr; };
    if (!a.findNextPosition) a.findNextPosition = [](const void*, const void*, void*, bool) { return false; };
    check(world_resources::refreshActiveMod(), "模拟角色 Mod 可读取");
    arz::close();
    check(!canRefreshCache(), "ARZ 未加载时禁止刷新");
    const std::string db = dir + "\\database";
    CreateDirectoryA(db.c_str(), nullptr);
    writeSyntheticArz(db + "\\database.arz", {{"records/items/test/r01.dbr", "ArmorProtective_Head", "Rare"}});
    check(arz::openAll(dir) && canRefreshCache(), "合成游戏数据已就绪，允许刷新");
}

static void finishRepair() {
    for (int i = 0; i < 5000 && descRepairStatus() == DescRepairStatus::Running; ++i) {
        processDescRepair();
        Sleep(1);
    }
    check(descRepairStatus() != DescRepairStatus::Running, "索引修复按时结束");
}

static void testRecovery(const std::string& root) {
    static int engine;
    static void* engineSlot = &engine;
    runtime::setGameEngine(&engine);
    auto& a = game::api();
    a.engineInstance = &engineSlot;
    a.getGameInfo = [](void* e) { return e; };
    a.getMainPlayer = [](const void* e) { return const_cast<void*>(e); };
    a.isHardcore = [](const void*) { return false; };
    a.getCloudStorage = [](const void*) { return false; };
    openTestVault(root, GameCloudState::Disabled);
    check(storeWritable() && runtime::storeInitialized(), "初始化拾取测试库");
    runtime::setWorldAlive(true);
    runtime::setStashOpen(true);

    ItemRecord x;
    x.baseRecord = "records/items/test/xa.dbr";
    x.stackSize = 1;
    x.seed = 2;
    check(lib::add(x, "test") && store_detail::storeCheckpointNowForTest(), "建立初始测试记录");
    ItemRecord y;
    y.baseRecord = "records/items/test/yb.dbr";
    y.stackSize = 1;
    y.seed = 2;
    ItemRecord now;
    check(lib::read(1, now) && now.seed == 2, "初始记录读写正常");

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
    check(game::ports::readItemReplica(&engine, record) && record.baseRecord == "test.dbr", "副本读取正常");
    record.stackSize = 4;
    check(!game::ports::verifyReconstructedItem(&engine, record), "拒绝把四件还原成一件");
    record.stackSize = 1;
    check(game::ports::verifyReconstructedItem(&engine, record), "单件重建校验正常");
    static MsvcString mod;
    initMsvcString(mod);
    a.getModName = [](const void*) -> const void* { return &mod; };
    const auto savedGetGameInfo = a.getGameInfo;
    a.getGameInfo = [](void*) -> void* { return nullptr; };
    check(lib::enqueueInsert(1), "原版装备正常排队");
    processInserts();
    check(lib::pendingContains(1), "Mod 瞬态未知（GameInfo 未就绪）时保留队首");
    a.getGameInfo = savedGetGameInfo;
    std::string name;
    check(game::ports::queryActiveModName(name) && name.empty(), "明确的原版空串");
    writeMsvcString(mod, "other");
    processInserts();
    check(!lib::pendingContains(1) && lib::contains(1), "跨 Mod 取消取回并保留原件");
    check(lib::enqueueInsert(1) && vault::commitWithdraw(1, storeVaultId(), vault::itemContentSignature(now)),
          "交付成功后通过会话移除记录");
    check(!lib::contains(1) && !vault::hasPendingRemoval() && !lib::pendingCount(), "队列与库存同步移除");

    // 端到端纯内存取回链路与边界回归：点击取回/仓库满/AddItem 拒收均零改档，仅真实转移成功后落盘，重启清空队列
    {
        ItemRecord pItem = y;
        pItem.id = 0;
        pItem.mod.clear();
        pItem.seed = 777;
        check(lib::add(pItem, "test") && store_detail::storeCheckpointNowForTest(), "纯内存取回测试：写入 1 件并切代");
        const uint32_t retId = pItem.id;
        const std::string pendingFile = root + "\\return.pending";
        const char* kSixSlots[6] = {"vault_1.gsv", "vault_1a.wal", "vault_1b.wal",
                                    "vault_2.gsv", "vault_2a.wal", "vault_2b.wal"};
        auto snapshotSixSlots = [&]() {
            std::vector<std::vector<uint8_t>> snap(6);
            for (int i = 0; i < 6; ++i) {
                const std::string p = root + "\\" + kSixSlots[i];
                FILE* f = fopen(p.c_str(), "rb");
                if (!f) continue;
                fseek(f, 0, SEEK_END);
                const long sz = ftell(f);
                fseek(f, 0, SEEK_SET);
                if (sz > 0) {
                    snap[i].resize(static_cast<size_t>(sz));
                    fread(snap[i].data(), 1, snap[i].size(), f);
                }
                fclose(f);
            }
            return snap;
        };
        const auto slotsBefore = snapshotSixSlots();

        // 1) 点击取回：仅改内存队列，GDIB 全部 6 槽字节零变化、不生成 return.pending
        requestInsert(retId);
        check(lib::pendingContains(retId) && snapshotSixSlots() == slotsBefore &&
                  GetFileAttributesA(pendingFile.c_str()) == INVALID_FILE_ATTRIBUTES,
              "点击取回仅写入内存队列，不改动 6 槽存档且不创建 return.pending");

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
        const auto savedAddItemRet = game::ports::bindOriginalAddItem([](void*, const void*, void*, bool) -> bool {
            ++s_addItemCalls;
            return s_addItemRet;
        });
        runtime::setStashOpen(true);
        runtime::setWorldAlive(true);

        // 2) 共享仓库取货页已满：临时对象立即回收、不调用 AddItem、装备留在队首、6 槽零修改
        processInserts();
        check(s_createdCnt == 1 && s_recycledCnt == 1 && s_addItemCalls == 0 &&
                  lib::pendingContains(retId) && lib::contains(retId) &&
                  snapshotSixSlots() == slotsBefore &&
                  GetFileAttributesA(pendingFile.c_str()) == INVALID_FILE_ATTRIBUTES,
              "共享仓库满页时回收临时对象、零修改存档并保留内存队首");

        // 3) 仓库有空位但 AddItem 拒收：临时对象立即回收、6 槽零修改、装备留在队首
        s_findPosOk = true;
        s_addItemRet = false;
        processInserts();
        check(s_createdCnt == 2 && s_recycledCnt == 2 && s_addItemCalls == 1 &&
                  lib::pendingContains(retId) && lib::contains(retId) &&
                  snapshotSixSlots() == slotsBefore &&
                  GetFileAttributesA(pendingFile.c_str()) == INVALID_FILE_ATTRIBUTES,
              "AddItem 拒收时回收临时对象、零修改存档并保留内存队首");

        // 4) 仓库有空位且 AddItem 真实接收：不回收对象（归游戏所有）、立即从内存与存档移除、零 return.pending
        s_addItemRet = true;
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
        openTestVault(root);
        check(storeWritable() && lib::pendingCount() == 0 && lib::contains(restartItem.id),
              "进程重启后纯内存取回队列自动清空，装备安全保留在库中且可写");

        a = savedApiRet;
        game::ports::bindOriginalAddItem(savedAddItemRet);
    }

    now.id = 0;
    check(lib::add(now, "test"), "建立删除回归记录");
    ItemRecord updated;
    check(lib::updateDisplay(now.id, 50, "test", {}, "changed.tex") &&
          lib::read(now.id, updated) && updated.bitmapName == "changed.tex", "刷新同时更新贴图路径");

    // 刷新过程中触发只读后停止本批，下次取回遇满页时当帧交还临时物品。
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
        game::ports::setGameTextLineStride(64);
        runtime::setWorldAlive(true);
        // R01 刷新：两件待刷新，第 1 件触发保护后不得再为第 2 件 CreateItem
        game::ports::resetAbiGuardsForTest();
        game::ports::setGameTextLineStride(64);
        ItemRecord r1 = now;
        r1.id = 0;
        r1.mod.clear();
        ItemRecord r2 = r1;
        check(lib::add(r1, "A") && lib::add(r2, "A"), "R01: 准备两件待刷新装备");
        prepareRefresh(root);
        desc_refresh::requestRefresh();
        check(desc_refresh::maintenanceBusy(), "排队的刷新也会阻止切库");
        desc_refresh::requestRepair();
        check(descRepairStatus() != DescRepairStatus::Running, "已排队的刷新优先于修复");
        desc_refresh::startRefresh();
        check(desc_refresh::busy(), "通过公开接口启动批量刷新");
        stepRefresh();
        check(!runtime::refreshBusy() && !app::livePanelHost().snapshot().refresh.failMessage.empty(), "中止后保留本库失败提示");
        arz::close();
        check(!game::ports::abiReadOnlyLock() && game::ports::displayTextLayoutMismatch() && r01Created == 1,
              "F1+R01: 刷新第 1 件触发 DisplayText 异常后立即停批不再造物，且仅局部降级不锁全局只读");

        // R02：取回满仓失败时当帧 ManagedItem 立即归还 ObjectManager 回收，绝不跨帧/跨世界滞留 Item*
        game::ports::resetAbiGuardsForTest();
        r01Created = 0;
        r01Recycled = 0;
        a.getCloudStorage = [](const void*) { return false; };
        a.getPlayerTransfer = [](void* e) -> MsvcVectorView<void*>* {
            static void* sacks[2] = {reinterpret_cast<void*>(0x1001), reinterpret_cast<void*>(0x1002)};
            static MsvcVectorView<void*> vec{sacks, sacks + 2, sacks + 2};
            (void)e;
            return &vec;
        };
        a.findNextPosition = [](const void*, const void*, void*, bool) { return false; };  // 模拟倒数第二页已满
        ItemRecord r2Copy;
        check(lib::read(r2.id, r2Copy), "R02: 读取待取回装备");
        a.getReplica = [](const void*, Replica* out) {
            writeMsvcString(out->baseRecord, "records/items/test/xa.dbr");
            out->stackSize = 1;
            out->seed = 2;
        };
        check(lib::enqueueInsert(r2.id), "R02: 排队取回");
        runtime::setStashOpen(true);
        runtime::setWorldAlive(true);
        processInserts();
        check(r01Created == 1 && r01Recycled == 1 && lib::pendingContains(r2.id),
              "R02: 满仓时当帧立即交还 ObjectManager 回收临时物品且保留队首");
        lib::cancelAllQueued();

        game::setDisplayTextSlotForTest(savedSlot);
        game::ports::resetAbiGuardsForTest();
        a = savedApi;
        runtime::setWorldAlive(true);
        runtime::setStashOpen(true);
        vault::processCloudModeSync(false);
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
    PanelViewState state(QueryExecMode::SyncInline);
    auto& host = app::livePanelHost();
    PanelHostSnapshot snap = host.snapshot();
    snap.world.hardcore = false;
    snap.refresh.busy = false;
    snap.vault.totalCount = 0;
    snap.vault.maxItems = 500000;
    auto frame = [&] {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("search");
        panel_detail::drawToolbar(host, snap, state, false);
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
    runtime::setPanelVisible(true);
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
            overlay::drawGridTile(app::livePanelHost(), {}, row, false, {76, 76});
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
    auto& host = app::livePanelHost();
    PanelViewState state(QueryExecMode::SyncInline);
    ItemRecord sel;
    sel.id = lib::ids().front();
    sel.name = "test";
    panel_detail::syncPanelIdentity(host, host.snapshot(), state);
    DescQueryIdsResult results;
    results.ids = {1, 2, 3};
    panel::GroupedRows groups;
    size_t matched = 0;
    check(collectMatches(host, results, {}, 0, groups, matched) && matched == 3 && groups.ids.size() == 3,
          "移动普通列表后保留匹配数量");
    state.typeFilter = "B";
    for (auto types : {std::vector<std::string>{"A", "B"}, std::vector<std::string>{"A"}}) {
        state.query.mutableTypesForTest() = types;
        ImGui::NewFrame();
        ImGui::Begin("types");
        panel_detail::drawTypeFilter(state, 140);
        ImGui::End();
        ImGui::Render();
        check(state.typeFilter == (types.size() == 2 ? "B" : ""), "列表重排保持选择，类型消失才重置");
    }
    state.grid = true;
    state.query.setAppliedGroupedForTest(true);
    state.query.mutableGroupsForTest().members[sel.id] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
    uint64_t virtualNow = 1000;
    auto frame = [&] {
        ImGui::NewFrame();
        ImGui::Begin("test");
        const bool inGroup = state.grid && (!state.query.appliedGrouped() ||
                                            state.query.groups().members.count(sel.id) > 0);
        handleDeleteShortcut(state.popups, &sel, false, inGroup, virtualNow);
        drawDeleteConfirmation(host, state.popups, false);
        ImGui::End();
        ImGui::Render();
        virtualNow += 16;
    };
    frame();
    io.AddKeyEvent(ImGuiKey_Delete, true);
    frame();
    check(!state.popups.confirmDelete, "跨页同款组禁止删除代表件");
    io.AddKeyEvent(ImGuiKey_Delete, false);
    frame();
    state.query.mutableGroupsForTest().members.clear();
    io.AddKeyEvent(ImGuiKey_Delete, true);
    frame();
    io.AddKeyEvent(ImGuiKey_Delete, false);
    for (int i = 0; i < 5; ++i) frame();
    check(state.popups.confirmDelete == sel.id && ctx.OpenPopupStack.Size == 1, "单件 Delete 正常开启弹窗");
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
    check(!state.popups.confirmDelete && deleteStatus() != DeleteStatus::Pending, "取消时 Enter 不请求删除");
    io.AddKeyEvent(ImGuiKey_Enter, false);
    frame();
    state.popups.confirmDelete = sel.id;
    for (int i = 0; i < 5; ++i) frame();
    popup = ctx.OpenPopupStack.back().Window;
    move(ImGuiKey_LeftArrow);
    check(ctx.NavId == popup->GetID("确认删除"), "方向键聚焦确认");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    frame();
    check(vault::isDeletePendingFor(sel.id), "明确聚焦确认按钮后仍可提交删除");
    state.pinned = state.selected = sel.id;
    const auto generation = lib::generation();
    std::string stamp;
    sel.seed = 999;
    lib::replaceAll({sel}, stamp);
    processDelete();
    panel_detail::syncPanelIdentity(host, host.snapshot(), state);
    check(generation != lib::generation() && !state.selected && !state.pinned && lib::contains(sel.id),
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
    check(!runtime::captureReady() && !item_transfer::canObserveGroundPickup(), "无覆盖层时不捕获");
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
          nullptr, 0, D3D11_SDK_VERSION, &desc, &g_ov.swapChain, &g_ov.device, nullptr, &g_ov.context)), "创建 WARP 交换链");
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    check(ImGui_ImplDX11_Init(g_ov.device, g_ov.context) && ImGui_ImplDX11_CreateDeviceObjects(), "初始化 ImGui 渲染资源");
    g_ov.dxObjectsReady = true;
    check(SUCCEEDED(ensureTarget(g_ov.swapChain)), "建立后缓冲与视图");
    bool heldKey = false;
    check(!f8Pressed(heldKey, true, false) && !f8Pressed(heldKey, true, true) &&
          !f8Pressed(heldKey, false, true) && f8Pressed(heldKey, true, true), "后台按键需重按");
    check(!sameUiThread(1, 2, 1) && !sameUiThread(2, 2, 1) && sameUiThread(1, 1, 1), "线程一致才允许接管");
    runtime::setOverlayReady(true);
    g_ov.boundHwnd = window;
    g_ov.boundWinTid = GetCurrentThreadId();
    runtime::setMainThreadId(GetCurrentThreadId());
    runtime::setPanelVisible(true);
    runtime::setPanelBlockMouse(false);
    runtime::setPanelBlockKeyboard(false);
    check(!inputPolicy(true).keyboard && !inputPolicy(true).mouse, "空闲面板允许游戏输入");
    inputGate().markImeStart();
    check(inputPolicy(true).keyboard && !inputPolicy(true).mouse, "中文组合期间仅拦截键盘");
    check(!inputPolicy(false).keyboard && !inputPolicy(false).visible, "呈现失联时立即释放中文组合拦截");
    feedMessage(window, WM_KEYDOWN, VK_ESCAPE, 0);
    auto underCursor = inputPolicy(true);
    underCursor.includeMouseHit(true);
    check(underCursor.keyboard && underCursor.mouse, "刚移入面板时同时拦截鼠标与键盘");
    runtime::setPanelBlockMouse(true);
    check(inputPolicy(true).mouse && inputPolicy(true).keyboard, "面板捕获鼠标时按键不会穿透");
    runtime::setPanelVisible(false);
    check(!inputPolicy(true).mouse && !inputPolicy(true).keyboard, "面板收起时不受上一帧状态影响");
    runtime::setPanelBlockMouse(false);
    check(!inputGate().imeComposing() && !inputGate().consumeEscape(), "Esc 只取消输入法组合");
    inputGate().markImeStart();
    ime::reset(nullptr);
    check(!inputGate().imeComposing(), "关闭后清除组合状态");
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
    g_ov.context->RSSetViewports(2, views);
    D3D11_TEXTURE2D_DESC td{};
    g_ov.bb->GetDesc(&td);
    td.MiscFlags = 0;
    ID3D11Texture2D* texture = nullptr;
    ID3D11RenderTargetView* targets[2] = {g_ov.rtv, nullptr};
    check(SUCCEEDED(g_ov.device->CreateTexture2D(&td, nullptr, &texture)) &&
          SUCCEEDED(g_ov.device->CreateRenderTargetView(texture, nullptr, &targets[1])), "第二绘制目标");
    g_ov.context->OMSetRenderTargets(2, targets, nullptr);
    renderOverlayDrawData(ImGui::GetDrawData());
    D3D11_VIEWPORT actual[2]{};
    UINT count = 2;
    g_ov.context->RSGetViewports(&count, actual);
    ID3D11RenderTargetView* returned[2]{};
    g_ov.context->OMGetRenderTargets(2, returned, nullptr);
    check(count == 2 && !memcmp(actual, views, sizeof(views)) &&
          returned[0] == targets[0] && returned[1] == targets[1], "双视口和多绘制目标完整恢复");
    for (auto* t : returned) t->Release();
    g_ov.context->OMSetRenderTargets(0, nullptr, nullptr);
    targets[1]->Release();
    texture->Release();
    // F2：捕获门控 captureReady 与渲染层解耦，运行期 Present 失败、探测帧、ResizeBuffers 或设备丢失绝不关闭捕获
    runtime::setCaptureReady(true);
    afterPresent(true, S_OK, "test");
    check(runtime::captureReady(), "无输入入口时不改变捕获就绪态");
    g_ov.origWndProc = DefWindowProcW;
    afterPresent(true, S_OK, "test");
    check(runtime::captureReady(), "完整首帧保持捕获就绪");
    afterPresent(false, E_FAIL, "test");
    check(runtime::captureReady(), "辅助链不干扰主链");
    afterPresent(true, E_FAIL, "test");
    check(runtime::captureReady(), "F2: 呈现失败不关闭 P0 捕获");
    g_ov.o_present = [](IDXGISwapChain*, UINT, UINT) { return S_OK; };
    check(hkPresent(g_ov.swapChain, 0, DXGI_PRESENT_TEST) == S_OK && runtime::captureReady(), "探测帧不关闭捕获");
    g_ov.o_resize = [](IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags) {
        return sc->ResizeBuffers(n, w, h, f, flags);
    };
    ID3D11Texture2D* held = g_ov.bb;
    held->AddRef();  // 模拟外部仍持有引用，强制 ResizeBuffers 失败
    runtime::setPanelBlockMouse(true);
    runtime::setPanelBlockKeyboard(true);
    check(FAILED(hkResize(g_ov.swapChain, 1, 640, 240, DXGI_FORMAT_UNKNOWN, 0)) && !g_ov.bb && !g_ov.rtv &&
          !runtime::panelBlockMouse() && !runtime::panelBlockKeyboard() && !g_ov.dxObjectsReady,
          "尺寸切换失败仍释放输入、视图和后缓冲");
    held->Release();
    for (UINT w : {640u, 320u}) {
        check(SUCCEEDED(hkResize(g_ov.swapChain, 1, w, 240, DXGI_FORMAT_UNKNOWN, 0)) &&
              !g_ov.bb && !g_ov.rtv && runtime::captureReady(), "连续切换尺寸释放旧缓冲引用且不中断 P0 捕获");
        check(SUCCEEDED(ensureTarget(g_ov.swapChain)) && SUCCEEDED(ensureTarget(g_ov.swapChain)), "重建后可复用视图");
        check(!g_ov.dxObjectsReady && ImGui_ImplDX11_CreateDeviceObjects(), "有效后缓冲就绪后重建渲染资源");
        g_ov.dxObjectsReady = true;
    }
    afterPresent(true, S_OK, "test");
    check(runtime::captureReady(), "下一有效帧继续保持捕获");

    // P1 回归：真实 WARP 绑定主链异线程 ResizeBuffers 必须先释放 bb/rtv 使 DXGI 缩放成功，
    // 下一主线程帧可重建有效后缓冲，且异线程缩放辅助链不干扰主链目标。
    {
        g_ov.boundSwapChain.store(g_ov.swapChain, std::memory_order_release);
        g_ov.watchdog.onValidMainThreadPresent(GetTickCount64());
        check(g_ov.bb != nullptr && g_ov.rtv != nullptr, "异线程缩放前已持有真实后缓冲与 RTV");
        std::atomic<bool> resizeDone{false};
        auto fut = std::async(std::launch::async, [&]() {
            const HRESULT r = hkResize(g_ov.swapChain, 1, 640, 240, DXGI_FORMAT_UNKNOWN, 0);
            resizeDone.store(true, std::memory_order_release);
            return r;
        });
        while (!resizeDone.load(std::memory_order_acquire)) {
            MSG msg{};
            while (PeekMessageW(&msg, window, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(1);
        }
        check(SUCCEEDED(fut.get()) && !g_ov.bb && !g_ov.rtv && runtime::captureReady() && isPresentStalled(),
              "真实 WARP 绑定主链异线程 ResizeBuffers 必须释放后缓冲、返回 S_OK 且不关闭 P0 捕获");
        check(SUCCEEDED(ensureTarget(g_ov.swapChain)) && g_ov.bb != nullptr && g_ov.rtv != nullptr,
              "异线程缩放完成后主线程下一有效帧可重建后缓冲与 RTV");
        g_ov.watchdog.onValidMainThreadPresent(GetTickCount64());

        // 真实辅助 WARP 交换链异线程缩放不得影响主链目标或误报失联
        HWND auxWin = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 160, 120,
                                      nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        check(auxWin != nullptr, "创建辅助 WARP 缩放窗口");
        DXGI_SWAP_CHAIN_DESC auxDesc = desc;
        auxDesc.BufferDesc.Width = 160;
        auxDesc.BufferDesc.Height = 120;
        auxDesc.OutputWindow = auxWin;
        IDXGISwapChain* auxSc = nullptr;
        ID3D11Device* auxDev = nullptr;
        ID3D11DeviceContext* auxCtx = nullptr;
        check(SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
              nullptr, 0, D3D11_SDK_VERSION, &auxDesc, &auxSc, &auxDev, nullptr, &auxCtx)) && auxSc,
              "创建辅助 WARP 缩放交换链");
        std::atomic<bool> auxDone{false};
        auto auxFut = std::async(std::launch::async, [&]() {
            const HRESULT r = hkResize(auxSc, 1, 200, 120, DXGI_FORMAT_UNKNOWN, 0);
            auxDone.store(true, std::memory_order_release);
            return r;
        });
        while (!auxDone.load(std::memory_order_acquire)) {
            MSG msg{};
            while (PeekMessageW(&msg, auxWin, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(1);
        }
        check(SUCCEEDED(auxFut.get()) && g_ov.bb != nullptr && g_ov.rtv != nullptr && !isPresentStalled(),
              "真实辅助 WARP 交换链异线程缩放不得释放主链目标或触发主链失联");
        auxSc->Release();
        auxCtx->Release();
        auxDev->Release();
        DestroyWindow(auxWin);
    }

    // P2 回归（08）：异线程已绑定主链 Present / Present1 / ResizeBuffers 返回设备丢失时，
    // 必须原子锁存并由主线程 tickPresentWatchdog 永久停用覆盖层；辅助链设备丢失绝不干扰主链。
    {
        auto resetReadyForOffThreadLoss = [&]() {
            g_ov.disabled = false;
            g_ov.pendingDeviceLossHr.store(S_OK, std::memory_order_release);
            g_ov.pendingDeviceLossWhat.store(nullptr, std::memory_order_release);
            runtime::setOverlayReady(true);
            g_ov.boundSwapChain.store(g_ov.swapChain, std::memory_order_release);
            g_ov.watchdog.onValidMainThreadPresent(GetTickCount64());
            check(SUCCEEDED(ensureTarget(g_ov.swapChain)), "重建主链后缓冲用于异线程设备丢失测试");
        };

        auto* fakeAux = reinterpret_cast<IDXGISwapChain*>(static_cast<uintptr_t>(0x12345670u));
        auto* fakeAux1 = reinterpret_cast<IDXGISwapChain1*>(static_cast<uintptr_t>(0x12345670u));
        auto* boundSc1 = reinterpret_cast<IDXGISwapChain1*>(g_ov.swapChain);

        // 1) 辅助链异线程 Present / Present1 / ResizeBuffers 返回设备丢失不得停用主链
        resetReadyForOffThreadLoss();
        g_ov.o_present = [](IDXGISwapChain*, UINT, UINT) -> HRESULT { return DXGI_ERROR_DEVICE_REMOVED; };
        g_ov.o_present1 = [](IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*) -> HRESULT {
            return DXGI_ERROR_DEVICE_RESET;
        };
        g_ov.o_resize = [](IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT) -> HRESULT {
            return DXGI_ERROR_DEVICE_REMOVED;
        };
        auto auxLoss = std::async(std::launch::async, [&]() {
            (void)hkPresent(fakeAux, 0, 0);
            (void)hkPresent1(fakeAux1, 0, 0, nullptr);
            (void)hkResize(fakeAux, 1, 320, 240, DXGI_FORMAT_UNKNOWN, 0);
        });
        auxLoss.wait();
        tickPresentWatchdog();
        check(!g_ov.disabled && runtime::overlayReady(),
              "异线程辅助链返回设备丢失绝不影响已绑定主链");

        // 2) 已绑定主链异线程 Present 返回 DXGI_ERROR_DEVICE_REMOVED → 主线程消费并永久停用
        resetReadyForOffThreadLoss();
        auto pLoss = std::async(std::launch::async, [&]() { return hkPresent(g_ov.swapChain, 0, 0); });
        check(pLoss.get() == DXGI_ERROR_DEVICE_REMOVED && !g_ov.disabled,
              "异线程主链 Present 返回设备丢失时不跨线程碰 ImGui/D3D");
        tickPresentWatchdog();
        check(g_ov.disabled && !runtime::overlayReady() && !g_ov.bb && !g_ov.rtv,
              "主线程 tickPresentWatchdog 消费异线程 Present 设备丢失并永久停用覆盖层");

        // 3) 已绑定主链异线程 Present1 返回 DXGI_ERROR_DEVICE_RESET → 主线程消费并永久停用
        resetReadyForOffThreadLoss();
        auto p1Loss = std::async(std::launch::async, [&]() {
            return hkPresent1(boundSc1, 0, 0, nullptr);
        });
        check(p1Loss.get() == DXGI_ERROR_DEVICE_RESET && !g_ov.disabled,
              "异线程主链 Present1 返回设备重置时锁存错误");
        tickPresentWatchdog();
        check(g_ov.disabled && !runtime::overlayReady(),
              "主线程消费异线程 Present1 设备重置并永久停用覆盖层");

        // 4) 已绑定主链异线程 ResizeBuffers 返回 DXGI_ERROR_DEVICE_RESET → 主线程消费并永久停用
        resetReadyForOffThreadLoss();
        g_ov.o_resize = [](IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT) -> HRESULT {
            return DXGI_ERROR_DEVICE_RESET;
        };
        auto rLoss = std::async(std::launch::async, [&]() {
            return hkResize(g_ov.swapChain, 1, 640, 240, DXGI_FORMAT_UNKNOWN, 0);
        });
        check(rLoss.get() == DXGI_ERROR_DEVICE_RESET && !g_ov.disabled && !g_ov.bb && !g_ov.rtv,
              "异线程主链 ResizeBuffers 释放后缓冲并锁存设备重置错误");
        tickPresentWatchdog();
        check(g_ov.disabled && !runtime::overlayReady(),
              "主线程消费异线程 ResizeBuffers 设备重置并永久停用覆盖层");

        // 恢复正常状态供后续 afterPresent 设备移除断言执行
        resetReadyForOffThreadLoss();
    }

    afterPresent(true, DXGI_ERROR_DEVICE_REMOVED, "test");
    check(runtime::captureReady() && !runtime::overlayReady() && !g_ov.bb && !g_ov.rtv,
          "F2: 设备移除时停用覆盖层并清理显存，但不中断 P0 捕获");
    runtime::setCaptureReady(false);
    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext();
    g_ov.swapChain->Release();
    g_ov.context->Release();
    g_ov.device->Release();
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

    // 2) panel.ini 持久化：缺失默认开、写入 0 关、写入 1 开，且与布局/拾取互不破坏（全量 UTF-16 W 版）
    const std::string dir = std::string(workDir) + "\\ime_prefs_test_中文目录";
    platform::win_utf8::ensureDirUtf8(dir);
    check(gdia::platform::user_prefs::loadExclusiveFsImeSuppress(dir), "缺省 panel.ini 默认开启独占全屏防切出");
    check(gdia::platform::user_prefs::saveGroundPickup(dir, true), "写入地面拾取设置");
    check(gdia::platform::user_prefs::saveExclusiveFsImeSuppress(dir, false), "保存关闭独占全屏防切出");
    check(!gdia::platform::user_prefs::loadExclusiveFsImeSuppress(dir), "读取到显式关闭");
    check(gdia::platform::user_prefs::loadGroundPickup(dir), "不影响已有地面拾取设置");
    check(gdia::platform::user_prefs::saveExclusiveFsImeSuppress(dir, true), "保存重新开启");
    check(gdia::platform::user_prefs::loadExclusiveFsImeSuppress(dir), "读取到重新开启");

    // 3) 面板布局 UTF-16 路径读写 + 旧版 9 字段自动升级标记
    PanelLayoutPrefs lay;
    lay.fullscreen = false;
    lay.grid = true;
    lay.sort = 3;
    lay.split = 420;
    lay.winX = 80;
    lay.winY = 60;
    lay.winW = 1280;
    lay.winH = 720;
    check(gdia::platform::user_prefs::savePanelLayout(dir, lay), "中文目录下保存面板布局");
    bool needUpg = true;
    const PanelLayoutPrefs loadedLay = gdia::platform::user_prefs::loadPanelLayout(dir, &needUpg);
    check(loadedLay == lay && !needUpg, "中文目录下读取 v2 面板布局完全一致且无需升级");
    WritePrivateProfileStringW(L"Panel", L"Layout", L"0 1 2 350 99 10 20 1100 680",
                               platform::pathToWide(gdia::platform::user_prefs::prefsFilePath(dir)).c_str());
    const PanelLayoutPrefs legacyLay = gdia::platform::user_prefs::loadPanelLayout(dir, &needUpg);
    check(needUpg && !legacyLay.fullscreen && legacyLay.grid && legacyLay.sort == 2 &&
              legacyLay.split == 350 && legacyLay.winX == 10 && legacyLay.winY == 20 &&
              legacyLay.winW == 1100 && legacyLay.winH == 680,
          "旧版 9 字段布局正确迁移坐标并标记需升级");
    gdia::platform::user_prefs::init(dir);
    auto options = platform::user_prefs::interaction();
    check(platform::user_prefs::initialized() && options.groundPickup && options.exclusiveFsImeSuppress &&
              platform::user_prefs::layoutNeedsUpgrade(), "一次加载面板布局、交互开关与过滤设置");
    options.groundPickup = false;
    check(app::livePanelHost().setInteraction(options), "实机宿主按组保存交互设置");
    platform::user_prefs::init(dir);
    const auto saved = platform::user_prefs::interaction();
    check(!saved.groundPickup && saved.exclusiveFsImeSuppress && platform::user_prefs::layoutNeedsUpgrade(),
          "重读设置时，修改拾取不影响输入法和布局");
    gdia::platform::user_prefs::resetForTest();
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
    const auto def = gdia::platform::user_prefs::loadLootFilter(dir);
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
    check(gdia::platform::user_prefs::saveLootFilter(dir, custom), "保存地面过滤配置");
    const auto loaded = gdia::platform::user_prefs::loadLootFilter(dir);
    check(loaded.enabled && loaded.maxOwnedToShow == 12 && loaded.showMonsterInfrequent &&
              !loaded.showEpic && loaded.showLegendary &&
              loaded.miAffixMode == loot_filter::AffixMatchMode::BaseOnly &&
              !loaded.forceShowUniqueAffix && loaded.forceShowAscendant,
          "读取地面过滤配置一致");

    // 越界值写盘兜底
    WritePrivateProfileStringW(L"LootFilter", L"MaxOwnedToShow", L"999",
                               platform::pathToWide(gdia::platform::user_prefs::prefsFilePath(dir)).c_str());
    check(gdia::platform::user_prefs::loadLootFilter(dir).maxOwnedToShow == loot_filter::kMaxOwnedThreshold,
          "超出上界的阈值应钳制到 100");

    // 2) 端到端 hkPassLootFilter：OR 语义、ignoreMode 保护、L1-Meta 复用与 ABI 只读透传
    platform::user_prefs::init(dir);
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
    storeShutdown();
    openTestVault(dir);
    check(app::livePanelHost().snapshot().refresh.failMessage.empty(), "换库后清除上一库的刷新失败提示");
    runtime::setHardcore(false);
    runtime::setWorldAlive(true);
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
    loot_filter_service::onWorldAliveChanged(false);
    runtime::setWorldAlive(true);
    const int beforeReload = s_replicaCalls;
    check(hkPassLootFilter(&dAsc, 0) && s_replicaCalls == beforeReload + 1,
          "切世界后 L1-Meta 应清空并重新解析");

    // world_resources::resourceEpoch() 递增自动失效过滤缓存（零外部硬编码清缓存）
    const int beforeEpochBump = s_replicaCalls;
    world_resources::resetForTest();
    check(hkPassLootFilter(&dAsc, 0) && s_replicaCalls == beforeEpochBump + 1,
          "资源代次 resourceEpoch 递增后地面过滤缓存应自动失效并重读 Replica");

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
    const PresentFn savedPresent = g_ov.o_present;
    const Present1Fn savedPresent1 = g_ov.o_present1;
    vault::resetForTest();
    g_ov.resetForTest();
    runtime::setOverlayReady(false);
    runtime::setPanelVisible(false);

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
          nullptr, 0, D3D11_SDK_VERSION, &desc, &g_ov.swapChain, &g_ov.device, nullptr, &g_ov.context)),
          "创建重入测试 WARP 交换链");

    void** realVtbl = *reinterpret_cast<void***>(g_ov.swapChain);
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    check(dxgi != nullptr, "dxgi.dll 已加载");
    SlotOwner pOwner, rOwner, p1Owner;
    check(slotInLinkableModule(realVtbl, kIdxPresent, pOwner) && pOwner.module == dxgi &&
              equalsIgnoreCaseAscii(pOwner.name, "dxgi.dll"),
          "WARP 交换链 Present 槽位归属 dxgi.dll");
    check(slotInLinkableModule(realVtbl, kIdxResize, rOwner) && rOwner.module == dxgi,
          "WARP 交换链 ResizeBuffers 槽位归属 dxgi.dll");

    IDXGISwapChain1* sc1 = nullptr;
    check(SUCCEEDED(g_ov.swapChain->QueryInterface(IID_IDXGISwapChain1, reinterpret_cast<void**>(&sc1))) && sc1,
          "获取 WARP IDXGISwapChain1");
    check(*reinterpret_cast<void***>(sc1) == realVtbl &&
              slotInLinkableModule(realVtbl, kIdxPresent1, p1Owner) && p1Owner.module == dxgi,
          "WARP 交换链 Present1 槽位归属 dxgi.dll");

    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    check(ImGui_ImplDX11_Init(g_ov.device, g_ov.context) && ImGui_ImplWin32_Init(window) &&
              ImGui_ImplDX11_CreateDeviceObjects(),
          "初始化重入测试 ImGui 后端");
    g_ov.dxObjectsReady = true;
    check(SUCCEEDED(ensureTarget(g_ov.swapChain)), "建立重入测试后缓冲与视图");
    g_ov.hwnd = window;
    g_ov.origWndProc = DefWindowProcW;
    g_ov.boundHwnd.store(window, std::memory_order_release);
    g_ov.boundWinTid.store(GetCurrentThreadId(), std::memory_order_release);
    runtime::setMainThreadId(GetCurrentThreadId());
    runtime::setOverlayReady(true);
    runtime::setCaptureReady(true);

    static int s_origPresentCalls = 0;
    static int s_origPresent1Calls = 0;
    static IDXGISwapChain* s_chainSc = nullptr;
    static IDXGISwapChain1* s_chainSc1 = nullptr;
    static HRESULT s_innerHr = S_OK;
    static HRESULT s_outerHr = S_OK;
    s_chainSc = g_ov.swapChain;
    s_chainSc1 = sc1;

    // 3a) Present1 外层经第三方 COM 包装器重入 Present：只绘制 1 帧，双跳板均正常透传
    s_origPresentCalls = 0;
    s_origPresent1Calls = 0;
    g_ov.o_present = [](IDXGISwapChain*, UINT, UINT) -> HRESULT {
        ++s_origPresentCalls;
        return s_innerHr;
    };
    g_ov.o_present1 = [](IDXGISwapChain1*, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS*) -> HRESULT {
        ++s_origPresent1Calls;
        (void)hkPresent(s_chainSc, sync, flags);
        return s_outerHr;
    };
    s_innerHr = S_OK;
    s_outerHr = S_OK;
    check(hkPresent1(sc1, 0, 0, nullptr) == S_OK, "Present1→Present 重入调用返回 S_OK");
    check(s_origPresent1Calls == 1 && s_origPresentCalls == 1 && g_ov.frame == 1 && runtime::captureReady() &&
              t_presentState.depth == 0 && !t_presentState.boundHandled &&
              t_presentState.boundDeviceLoss == S_OK,
          "Present1→Present 链式重入只绘制 1 帧且退出后清除嵌套状态");

    // 3b) 内层重入返回普通失败但外层吞掉返回 S_OK：内层不得提前触发 afterPresent 暂停捕获
    s_innerHr = E_FAIL;
    s_outerHr = S_OK;
    check(hkPresent1(sc1, 0, 0, nullptr) == S_OK && g_ov.frame == 2 && runtime::captureReady(),
          "内层重入普通失败不干扰外层 S_OK 帧状态");

    // 3c) 外层返回失败：外层 afterPresent 正常释放嵌套状态且不中断 P0 捕获
    s_innerHr = S_OK;
    s_outerHr = E_FAIL;
    check(hkPresent1(sc1, 0, 0, nullptr) == E_FAIL && g_ov.frame == 3 && runtime::captureReady() &&
              t_presentState.depth == 0,
          "F2: 外层 Present1 失败正常清理嵌套状态且不关闭 P0 捕获");

    // 3d) Present 外层经包装器重入 Present1：同样只绘制 1 帧并恢复捕获
    s_origPresentCalls = 0;
    s_origPresent1Calls = 0;
    g_ov.o_present1 = [](IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*) -> HRESULT {
        ++s_origPresent1Calls;
        return S_OK;
    };
    g_ov.o_present = [](IDXGISwapChain*, UINT sync, UINT flags) -> HRESULT {
        ++s_origPresentCalls;
        return hkPresent1(s_chainSc1, sync, flags, nullptr);
    };
    check(hkPresent(g_ov.swapChain, 0, 0) == S_OK, "Present→Present1 重入调用返回 S_OK");
    check(s_origPresentCalls == 1 && s_origPresent1Calls == 1 && g_ov.frame == 4 && runtime::captureReady() &&
              t_presentState.depth == 0,
          "Present→Present1 链式重入只绘制 1 帧并恢复捕获");

    // 3e) 重入结束后常规单次 Present 照常逐帧递增
    g_ov.o_present = [](IDXGISwapChain*, UINT, UINT) -> HRESULT {
        ++s_origPresentCalls;
        return S_OK;
    };
    check(hkPresent(g_ov.swapChain, 0, 0) == S_OK && g_ov.frame == 5 && runtime::captureReady() &&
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
    g_ov.o_present = [](IDXGISwapChain* sc, UINT sync, UINT flags) -> HRESULT {
        if (sc == s_auxSc) {
            (void)hkPresent(s_chainSc, sync, flags);
            return S_OK;
        }
        ++s_origPresentCalls;
        return s_auxInnerHr;
    };
    check(hkPresent(auxSc, 0, 0) == S_OK && s_origPresentCalls == 1 && g_ov.frame == 6 && runtime::captureReady(),
          "辅助链在外层时已绑定主链仍正常绘制并保持捕获");

    // 辅助链外层（S_OK）→ 主链内层（E_FAIL）：不关闭 P0 捕获
    s_auxInnerHr = E_FAIL;
    check(hkPresent(auxSc, 0, 0) == S_OK && s_origPresentCalls == 2 && g_ov.frame == 7 && runtime::captureReady(),
          "F2: 辅助链在外层时主链内层 E_FAIL 仍不关闭 P0 捕获");

    // 恢复主链有效帧
    s_auxInnerHr = S_OK;
    check(hkPresent(g_ov.swapChain, 0, 0) == S_OK && g_ov.frame == 8 && runtime::captureReady(),
          "主链常规帧恢复捕获");

    // 反向：主链外层（S_OK）→ 辅助链内层（DXGI_ERROR_DEVICE_REMOVED）：辅助链故障不得停用主链
    g_ov.o_present = [](IDXGISwapChain* sc, UINT sync, UINT flags) -> HRESULT {
        if (sc == s_chainSc) {
            (void)hkPresent(s_auxSc, sync, flags);
            return S_OK;
        }
        return DXGI_ERROR_DEVICE_REMOVED;
    };
    check(hkPresent(g_ov.swapChain, 0, 0) == S_OK && !g_ov.disabled && runtime::overlayReady() && runtime::captureReady() && g_ov.frame == 9,
          "主链嵌套辅助链返回设备丢失时不得停用主链");
    auxSc->Release();
    auxCtx->Release();
    auxDev->Release();
    DestroyWindow(auxWin);

    // 3g) P1 回归：主链内层返回 DEVICE_REMOVED / DEVICE_RESET 即使被外层吞成 S_OK，也必须永久停用覆盖层并释放后缓冲
    g_ov.o_present = [](IDXGISwapChain*, UINT, UINT) -> HRESULT { return DXGI_ERROR_DEVICE_REMOVED; };
    g_ov.o_present1 = [](IDXGISwapChain1*, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS*) -> HRESULT {
        (void)hkPresent(s_chainSc, sync, flags);
        return S_OK;  // 模拟第三方包装器吞掉内层设备丢失并返回 S_OK
    };
    check(hkPresent1(sc1, 0, 0, nullptr) == S_OK, "Present1 外层吞掉内层 DEVICE_REMOVED");
    check(g_ov.disabled && !runtime::overlayReady() && runtime::captureReady() && !g_ov.bb && !g_ov.rtv && t_presentState.depth == 0,
          "P1+F2: Present1→Present 内层 DEVICE_REMOVED 不可被外层 S_OK 掩盖，停用覆盖层并释放后缓冲且不关闭 P0 捕获");

    // 反向验证 Present 外层 S_OK + Present1 内层 DEVICE_RESET
    g_ov.disabled = false;
    runtime::setOverlayReady(true);
    g_ov.dxObjectsReady = true;
    g_ov.hwnd = window;
    g_ov.origWndProc = DefWindowProcW;
    g_ov.boundHwnd.store(window, std::memory_order_release);
    g_ov.boundWinTid.store(GetCurrentThreadId(), std::memory_order_release);
    check(SUCCEEDED(ensureTarget(g_ov.swapChain)), "重建后缓冲以验证反向嵌套设备重置");
    g_ov.o_present1 = [](IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*) -> HRESULT {
        return DXGI_ERROR_DEVICE_RESET;
    };
    g_ov.o_present = [](IDXGISwapChain*, UINT sync, UINT flags) -> HRESULT {
        (void)hkPresent1(s_chainSc1, sync, flags, nullptr);
        return S_OK;
    };
    check(hkPresent(g_ov.swapChain, 0, 0) == S_OK, "Present 外层吞掉内层 DEVICE_RESET");
    check(g_ov.disabled && !runtime::overlayReady() && runtime::captureReady() && !g_ov.bb && !g_ov.rtv && t_presentState.depth == 0,
          "P1+F2: Present→Present1 内层 DEVICE_RESET 不可被外层 S_OK 掩盖，停用覆盖层并释放后缓冲且不关闭 P0 捕获");
    runtime::setCaptureReady(false);

    // 清理重入测试渲染资源与全局状态
    releaseTarget();
    ImGui_ImplWin32_Shutdown();
    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext();
    sc1->Release();
    g_ov.swapChain->Release();
    g_ov.context->Release();
    g_ov.device->Release();
    DestroyWindow(window);
    g_ov.resetForTest();
    runtime::setOverlayReady(false);
    g_ov.o_present = savedPresent;
    g_ov.o_present1 = savedPresent1;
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
    const auto savedEngine = runtime::gameEngine();
    const bool savedWorld = runtime::worldAlive();
    const bool savedStash = runtime::stashOpen();
    const bool savedHc = runtime::hardcore();

    static int fakeEngine = 0;
    static void* fakeEngineSlot = &fakeEngine;
    static MsvcString s_modStr;
    initMsvcString(s_modStr);
    static void* s_sacks[2] = {reinterpret_cast<void*>(0x2001), reinterpret_cast<void*>(0x2002)};
    static MsvcVectorView<void*> s_transferVec{s_sacks, s_sacks + 2, s_sacks + 2};
    static int s_addItemCalls = 0;
    static std::string s_createdBase;
    static uint32_t s_createdSeed = 0;
    static uint32_t s_createdStack = 1;
    static int s_fakeItemObj = 0;

    runtime::setGameEngine(&fakeEngine);
    auto& a = game::api();
    a.engineInstance = &fakeEngineSlot;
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
    const auto savedAddItem = game::ports::bindOriginalAddItem([](void*, const void*, void*, bool) -> bool {
        ++s_addItemCalls;
        return true;
    });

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
    openTestVault(dir, GameCloudState::Disabled);
    check(storeWritable(), "初始化竞技场回归测试库");
    runtime::setWorldAlive(true);
    runtime::setStashOpen(true);
    runtime::setHardcore(false);
    game::ports::resetAbiGuardsForTest();
    game::ports::setGameTextLineStride(64);

    setMod("survivalmode");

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

    // 3) 从公开接口刷新整库，对照当前来源和第三方 Mod 的刷新结果。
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
    prepareRefresh(dir);
    requestRepairDescIndex();
    desc_refresh::requestRefresh();
    desc_refresh::startRefresh();
    check(desc_refresh::maintenanceBusy() && !desc_refresh::busy(), "修复排队期间不接受并发刷新请求");
    finishRepair();
    // 角色在世界内：修复完成后自动联动刷新，无需用户二次手动点击「刷新缓存」
    desc_refresh::startRefresh();
    check(desc_refresh::total() == 1 && desc_refresh::busy(), "原版修复后自动联动刷新且只选择同来源装备");
    for (int wait = 0; wait < 5000 && desc_refresh::busy(); ++wait) {
        stepRefresh();
        Sleep(1);
    }
    std::vector<TextLine> refreshedLines;
    check(!desc_refresh::busy() && app::livePanelHost().snapshot().refresh.failMessage.empty() && desc_refresh::done() == 1 &&
              descLoadLines(refreshLegacy.id, refreshedLines) && refreshedLines.size() == 1 &&
              refreshedLines.front().text == "Legacy",
          "通过实际缓存读回历史 survivalmode 装备的新展示文本");
    arz::close();
    game::setDisplayTextSlotForTest(savedDisplaySlot);
    a.createItem = savedCreateItem;

    // 3b) P3 回归：批量跨 Mod 拒绝遵循单帧预算（8 件/帧）且超长中文 Mod 名截断保持严格合法 UTF-8
    std::string longCnMod = "x";
    for (int i = 0; i < 80; ++i) longCnMod += "\xE6\xB5\x8B";  // 1 + 240 = 241 B 合法 UTF-8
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
    const auto roots = platform::resourceRoots(fakeGame, normalizeModName("survivalmode"));
    check(std::count(roots.begin(), roots.end(), fakeGame + "\\mods\\survivalmode") == 1,
          "试炼场只在底层出现一次");
    check(arz::classOf(kSharedRec) == "ArmorProtective_Head" &&
              arz::classificationOf(kSharedRec) == "Legendary",
          "mods\\survivalmode 垫底加载且不被二次叠顶覆盖本体/资料片记录");
    const auto heldClass = arz::classOf(kSharedRec);
    std::atomic<bool> matched{true};
    auto readResource = [&] {
        for (int i = 0; i < 150; ++i) {
            if (arz::classOf(kSharedRec) != "ArmorProtective_Head" ||
                arz::classificationOf(kSharedRec) != "Legendary") matched.store(false);
            (void)arz::bitmapOf(kSharedRec);
        }
    };
    std::thread reader(readResource);
    for (int i = 0; i < 5; ++i) check(arz::openAll(fakeGame, ""), "读资源时替换数据库");
    reader.join();

    // 5) 纯外观/汉化 Mod（无 database/ 或空 database/）应正常继承本体 ARZ；存在损坏 .arz 时仍必须拒绝
    {
        const std::string pureModDir = fakeModsDir + "\\pure_ui_mod";
        const std::string emptyDbModDir = fakeModsDir + "\\empty_db_mod";
        const std::string badModDir = fakeModsDir + "\\bad_arz_mod";
        CreateDirectoryA(pureModDir.c_str(), nullptr);
        CreateDirectoryA(emptyDbModDir.c_str(), nullptr);
        CreateDirectoryA((emptyDbModDir + "\\database").c_str(), nullptr);
        CreateDirectoryA(badModDir.c_str(), nullptr);
        CreateDirectoryA((badModDir + "\\database").c_str(), nullptr);
        {
            std::ofstream bad(badModDir + "\\database\\broken.arz", std::ios::binary | std::ios::trunc);
            bad.write("NOT_AN_ARZ", 10);
        }
        check(arz::openAll(fakeGame, "pure_ui_mod") && arz::classOf(kSharedRec) == "ArmorProtective_Head",
              "纯外观/汉化 Mod（无 database/）应正常继承本体与 DLC 的 ARZ 数据库");
        check(arz::openAll(fakeGame, "empty_db_mod") && arz::classOf(kSharedRec) == "ArmorProtective_Head",
              "空 database/ 目录的纯资源 Mod 应正常继承本体与 DLC 的 ARZ 数据库");
        check(arz::openAll(fakeGame, "bad_arz_mod") && arz::classOf(kSharedRec) == "ArmorProtective_Head",
              "F3: 次级 Mod 目录下存在损坏 .arz 时跳过损坏文件并保留本体与 DLC 有效数据库");
        // 本体 database.arz 损坏时仍必须拒绝加载
        const std::string brokenBaseGame = dir + "\\broken_base_gd";
        CreateDirectoryA(brokenBaseGame.c_str(), nullptr);
        CreateDirectoryA((brokenBaseGame + "\\database").c_str(), nullptr);
        {
            std::ofstream bad(brokenBaseGame + "\\database\\database.arz", std::ios::binary | std::ios::trunc);
            bad.write("NOT_AN_ARZ", 10);
        }
        check(!arz::openAll(brokenBaseGame, ""),
              "F3: 本体核心 database.arz 损坏时仍拒绝加载");
    }

    arz::close();
    check(matched.load() && heldClass == "ArmorProtective_Head", "并发读取与关闭后保留字段副本");
    freeMsvcString(s_modStr);

    // 还原全局测试状态
    storeShutdown();
    vault::resetForTest();
    runtime::setWorldAlive(savedWorld);
    runtime::setStashOpen(savedStash);
    runtime::setHardcore(savedHc);
    runtime::setGameEngine(savedEngine);
    game::ports::bindOriginalAddItem(savedAddItem);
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
    const auto savedPresent = g_ov.o_present;
    const auto savedResize = g_ov.o_resize;
    const bool savedReady = runtime::overlayReady();
    const bool savedDisabled = g_ov.disabled;
    const bool savedVisible = runtime::panelVisible();
    const HWND savedHwnd = g_ov.hwnd;
    const HWND savedBoundHwnd = g_ov.boundHwnd.load(std::memory_order_acquire);
    const DWORD savedBoundTid = g_ov.boundWinTid.load(std::memory_order_acquire);
    const uint32_t savedUpdateTid = runtime::mainThreadId();
    IDXGISwapChain* const savedSwap = g_ov.swapChain;
    IDXGISwapChain* const savedBoundSwap = g_ov.boundSwapChain.load(std::memory_order_acquire);

    HWND fakeWin = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 64, 64,
                                   nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(fakeWin != nullptr, "创建看门狗集成测试窗口");
    auto* fakeMainSc = reinterpret_cast<IDXGISwapChain*>(static_cast<uintptr_t>(0x400010));
    auto* fakeAuxSc = reinterpret_cast<IDXGISwapChain*>(static_cast<uintptr_t>(0x400020));

    g_ov.watchdog.reset();
    g_ov.watchdog.onValidMainThreadPresent(GetTickCount64());
    runtime::setOverlayReady(true);
    g_ov.disabled = false;
    runtime::setPanelVisible(true);
    g_ov.sessionState = {true, true};
    runtime::setPanelBlockMouse(true);
    runtime::setPanelBlockKeyboard(true);
    runtime::setCaptureReady(true);
    g_ov.hwnd = fakeWin;
    g_ov.boundHwnd.store(fakeWin, std::memory_order_release);
    g_ov.boundWinTid.store(GetCurrentThreadId(), std::memory_order_release);
    runtime::setMainThreadId(GetCurrentThreadId());
    g_ov.swapChain = fakeMainSc;
    g_ov.boundSwapChain.store(fakeMainSc, std::memory_order_release);
    g_ov.o_present = [](IDXGISwapChain*, UINT, UINT) -> HRESULT { return S_OK; };
    g_ov.o_resize = [](IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT) -> HRESULT { return S_OK; };

    // 6a) 异线程调用辅助链：绝不误触发主链切线程释放
    auto auxFut = std::async(std::launch::async, [&]() { return hkPresent(fakeAuxSc, 0, 0); });
    check(auxFut.get() == S_OK && !isPresentStalled() && isPresentAliveForInput(),
          "异线程调用辅助交换链不得误判主链切线程");

    // 6a-2) 异线程调用主链 hkResize：同样立刻置位切线程失联，且绝不在异线程碰 UI 状态
    auto resizeOffFut = std::async(std::launch::async, [&]() {
        return hkResize(fakeMainSc, 1, 640, 480, DXGI_FORMAT_UNKNOWN, 0);
    });
    check(resizeOffFut.get() == S_OK && isPresentStalled() && runtime::panelVisible(),
          "异线程调用主链 hkResize 仅上报失联信号，绝不在异线程修改面板状态");
    g_ov.watchdog.onValidMainThreadPresent(GetTickCount64());

    // 6b) 异线程调用已绑定主链：0 延迟置位失联，hkPeekMessageA 立即放行 ESC 给游戏
    auto mainFut = std::async(std::launch::async, [&]() { return hkPresent(fakeMainSc, 0, 0); });
    check(mainFut.get() == S_OK && isPresentStalled() && !isPresentAliveForInput(),
          "异线程调用已绑定主交换链立即触发切线程失联且输入租约 Fail-Open");

    static HWND s_escHwnd = nullptr;
    static int s_peekFeeds = 0;
    s_escHwnd = fakeWin;
    s_peekFeeds = 0;
    auto readEscape = [](LPMSG msg, HWND, UINT, UINT, UINT) -> BOOL {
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
    check(input::readMessage(readEscape, &outMsg, fakeWin, 0, 0, PM_REMOVE) == TRUE && outMsg.wParam == VK_ESCAPE,
          "Present 切线程失联后，hkPeekMessageA 必须立即放行 ESC 给游戏而不吞掉");

    // 6c) 主线程 tickPresentWatchdog 静默清理全部面板与输入状态，但 F2 保持 P0 捕获开启
    tickPresentWatchdog();
    check(!runtime::panelVisible() && !runtime::panelBlockMouse() && !runtime::panelBlockKeyboard() &&
              !g_ov.sessionState.wanted && !g_ov.sessionState.visible && runtime::captureReady(),
          "F2: 主线程看门狗收到切线程信号后静默清空面板可见性、会话意图与输入门控，且不关闭 P0 捕获");

    // 还原全局状态
    DestroyWindow(fakeWin);
    g_ov.watchdog.reset();
    g_ov.o_present = savedPresent;
    g_ov.o_resize = savedResize;
    runtime::setOverlayReady(savedReady);
    g_ov.disabled = savedDisabled;
    runtime::setPanelVisible(savedVisible);
    g_ov.sessionState = {};
    g_ov.hwnd = savedHwnd;
    g_ov.boundHwnd.store(savedBoundHwnd, std::memory_order_release);
    g_ov.boundWinTid.store(savedBoundTid, std::memory_order_release);
    runtime::setMainThreadId(savedUpdateTid);
    g_ov.swapChain = savedSwap;
    g_ov.boundSwapChain.store(savedBoundSwap, std::memory_order_release);
}

static void testFreshUserAndDescRepair(const char* workDir) {
    // 1) 全新用户（0 件装备的空目录）：启动后应直接具备合法空 schema=2 索引，查询返回 ok=true、无任何报错
    const std::string dir = std::string(workDir) + "\\fresh_user_desc_test";
    CreateDirectoryA(dir.c_str(), nullptr);
    storeShutdown();
    openTestVault(dir, GameCloudState::Disabled);
    check(storeWritable() && lib::count() == 0, "全新用户空库初始化成功");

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

    // 5) P2 回归：删除装备时 items.desc.db 被外部占用 → 本体成功删除，同时累加 descIndexFailedCount 触发 E405，
    //    解除占用并一键修复后立即归零且 SQL 仅返回剩余 1 件，绝不滞留已删 ID。
    descCloseQueryConn();
    HANDLE lockDel = CreateFileW(platform::pathToWide(descFile).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    check(lockDel != INVALID_HANDLE_VALUE, "独占锁定 items.desc.db 以模拟删除时索引写失败");
    check(lib::descIndexFailedCount() == 0, "删除前索引未同步计数为 0");
    check(lib::remove(b.id) && lib::count() == 1 && !lib::contains(b.id) && lib::descIndexFailedCount() == 1,
          "描述库被占用时本体删除成功且精准累加 descIndexFailedCount 触发 E405");
    CloseHandle(lockDel);
    check(descQueryIds(q, qr) && qr.ok && qr.ids.size() == 2,
          "修复前旧 SQL 索引暂留已删除记录（等待 E405 修复）");
    requestRepairDescIndex();
    for (int i = 0; i < 400; ++i) {
        processDescRepair();
        if (descRepairStatus() != DescRepairStatus::Running) break;
        Sleep(5);
    }
    check(descRepairStatus() == DescRepairStatus::Succeeded && lib::descIndexFailedCount() == 0 &&
              descQueryIds(q, qr) && qr.ok && qr.modeCount == 1 && qr.ids.size() == 1 && qr.ids[0] == a.id,
          "解除占用并一键修复检索索引后清零 E405 计数且 SQL 精确返回剩余 1 件");

    // 6) P2 回归：O(1) countByMode 与缓存 hasItemsInMod 在增/删/切模式/换库后保持精确一致
    {
        size_t nNorm = 99, nHard = 99;
        lib::countByMode(nNorm, nHard);
        check(nNorm == 1 && nHard == 0 && lib::hasItemsInMod("") && !lib::hasItemsInMod("mod_z"),
              "O(1) countByMode 与 hasItemsInMod 初始准确");
        ItemRecord hcMod = a;
        hcMod.id = 0;
        hcMod.seed = 99;
        hcMod.hardcore = true;
        hcMod.mod = "mod_z";
        check(lib::add(hcMod, "test"), "写入 1 件专家跨 Mod 装备");
        lib::countByMode(nNorm, nHard);
        check(nNorm == 1 && nHard == 1 && lib::hasItemsInMod("mod_z"),
              "新增专家跨 Mod 装备后 O(1) 计数与 Mod 缓存即时刷新");
        check(lib::remove(hcMod.id), "删除专家跨 Mod 装备");
        lib::countByMode(nNorm, nHard);
        check(nNorm == 1 && nHard == 0 && !lib::hasItemsInMod("mod_z"),
              "删除后 O(1) 计数与 Mod 缓存即时归位");
    }

    storeShutdown();
    vault::resetForTest();
}

static void testUxPromptsAndStateRegressions(const char* workDir) {
    const std::string dir = std::string(workDir) + "\\ux_prompts_state_test";
    CreateDirectoryA(dir.c_str(), nullptr);
    storeShutdown();

    const auto savedApi = game::api();
    const bool savedWorld = runtime::worldAlive();
    const auto savedEngine = runtime::gameEngine();

    static int fakeEngine = 0;
    static MsvcString s_modStr;
    initMsvcString(s_modStr);
    auto setWorldMod = [](const std::string& m) {
        writeMsvcString(s_modStr, m);
        world_resources::refreshActiveMod();
    };
    runtime::setGameEngine(&fakeEngine);
    auto& a = game::api();
    a.getGameInfo = [](void* e) { return e; };
    a.getMainPlayer = [](const void* e) { return const_cast<void*>(e); };
    a.getModName = [](const void*) -> const void* { return &s_modStr; };
    a.getCloudStorage = [](const void*) { return false; };
    a.isHardcore = [](const void*) { return false; };

    runtime::setWorldAlive(true);
    setWorldMod("");
    openTestVault(dir, GameCloudState::Disabled);
    check(storeWritable() && lib::count() == 0, "UX1: 空库初始化成功");

    // 1) 新用户 0 件装备与首次入库：不误报 dataChanged；只有跨 Mod 装备时 dataChanged=false 且 canRefreshCache=false
    pollDataStamp();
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
    const overlay::PanelWorldView worldView = app::livePanelHost().snapshot().world;
    check(overlay::isCrossModItem(modOnly, worldView), "UX1: 面板精准识别第三方 Mod 装备为跨 Mod");
    ItemRecord crucibleItem = modOnly;
    crucibleItem.mod = "survivalmode";
    check(!overlay::isCrossModItem(crucibleItem, worldView), "UX1: 生存模式（survivalmode）归属原版，不误标为跨 Mod");

    // 2) 首次空库捕获同步 g_dataStampSaved，且 queuedIds vs nonAvailableIds 区分 + cancelPendingInserts
    storeShutdown();
    const std::string dir2 = std::string(workDir) + "\\ux_queue_state_test";
    CreateDirectoryA(dir2.c_str(), nullptr);
    openTestVault(dir2, GameCloudState::Disabled);
    check(storeWritable(), "UX2: 初始化空库");
    a.getCloudStorage = nullptr;
    check(!vault::canDeposit(&fakeEngine, false), "云设置未知时暂停入库");
    vault::processCloudModeSync(false);
    requestStoreRecovery(StoreRecoveryAction::RetryReload);
    processStoreRecovery();
    check(storeRecoveryUiState().issueText.find("E203") != std::string::npos &&
          storeRecoveryUiState().failReason.find("E203") != std::string::npos &&
          vault::storeModeLabel().find("暂停") != std::string::npos, "E203 不被 W106 覆盖，模式标明暂停");
    a.getCloudStorage = [](const void*) { return true; };
    vault::processCloudModeSync(false);
    check(storeRecoveryUiState().issueText.find("W106") != std::string::npos, "明确读到开关改变后提示 W106");
    a.getCloudStorage = [](const void*) { return false; };
    vault::processCloudModeSync(false);
    check(storeRecoveryUiState().issueText.empty(), "云设置恢复后解除暂停");
    const auto firstStamp = world_resources::computeCurrentDataStamp();
    ItemRecord first;
    first.baseRecord = "records/items/test/ux_first.dbr";
    first.name = "首件装备";
    first.stackSize = 1;
    first.seed = 1;
    first.lines = {{7, "首件装备"}, {0, "+50% 火焰伤害"}};
    check(vault::depositItem(runtime::gameEngine(), desc_refresh::busy(), first, "测试"), "UX2: 首件入库");
    pollDataStamp();
    check(!dataChanged() && !firstStamp.empty(), "UX2: 首件入库后自动对齐数据指纹，不弹缓存更新提示");

    ItemRecord second = first;
    second.id = 0;
    second.seed = 2;
    second.name = "第二件装备";
    second.lines = {{6, "第二件装备"}, {0, "+40% 冰冷伤害"}};
    check(lib::add(second, firstStamp), "UX2: 添加第二件装备");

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

    // 3) F5: processDescRepair() 始终走 forceFresh=true 零复用重写干净骨架，彻底清除旧库潜在逻辑脏数据
    requestRepairDescIndex();
    for (int i = 0; i < 400; ++i) {
        processDescRepair();
        if (descRepairStatus() != DescRepairStatus::Running) break;
        Sleep(5);
    }
    std::vector<TextLine> repairedLines;
    DescQueryIdsResult repairedQr;
    check(descRepairStatus() == DescRepairStatus::Succeeded &&
              descLoadLines(first.id, repairedLines) && repairedLines.size() == 2 && dataChanged() &&
              descQueryIds({}, repairedQr) && repairedQr.ok && repairedQr.ids.size() == 2,
          "UX3/F5: processDescRepair 零复用重建干净索引并标记指纹待确认");

    // 4) F1: DisplayText 异常（E108）仅局部降级透传至 displayTextDegradeCode 不锁全局只读；
    //    核心结构异常（E106）仍精确锁存全局只读并透传至 abiLockCode 与 storeIssue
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
        game::ports::setGameTextLineStride(64);
        ItemRecord dummyRec;
        const auto st = game::ports::fillDisplayText(&fakeEngine, &badItem, dummyRec);
        const auto uiAfterDt = storeRecoveryUiState();
        check(st == game::ports::DisplayTextStatus::LayoutMismatch &&
                  !game::ports::abiReadOnlyLock() &&
                  game::ports::displayTextLayoutMismatch() &&
                  game::ports::displayTextDegradeCode() != nullptr &&
                  std::string(game::ports::displayTextDegradeCode()) == "E108" &&
                  app::livePanelHost().snapshot().refresh.displayTextDegradeCode == "E108" &&
                  uiAfterDt.issueText.empty(),
              "UX4/F1: E108 展示文本布局异常仅局部降级透传到面板，不锁全局只读");

        // 核心结构异常 E106 仍锁存全局只读并透传到面板和恢复失败原因，且清空无效恢复按钮
        game::ports::latchAbiFailure(game::ports::AbiFailure::Replica, "E106");
        const auto uiAbi = storeRecoveryUiState();
        check(game::ports::abiReadOnlyLock() &&
                  std::string(game::ports::abiLockCode()) == "E106" &&
                  uiAbi.issueText.find("[E106]") != std::string::npos &&
                  uiAbi.status.primaryAction == StoreRecoveryAction::None &&
                  uiAbi.status.secondaryAction == StoreRecoveryAction::None,
              "UX4: 核心 ABI 异常精确记录 E106 并实时透传到面板 UI 状态副本且隐藏无效恢复按钮");
        requestStoreRecovery(StoreRecoveryAction::RetryReload);
        processStoreRecovery();
        check(storeRecoveryUiState().failReason.find("E106") != std::string::npos &&
              vault::storeModeLabel().find("只读") != std::string::npos, "恢复透传真实核心 ABI 错误码并显示只读");
        game::setDisplayTextSlotForTest(savedSlot);
        game::ports::resetAbiGuardsForTest();
        check(storeRecoveryUiState().issueText.empty(), "UX4: 解除 ABI 锁定后正常状态 issueText 为空允许操作");
    }

    // 5) 面板确认存档操作弹窗打开期间触发 onPanelHidden() 自动清空待确认动作，避免残留误触
    {
        overlay::PanelViewState hiddenState(overlay::QueryExecMode::SyncInline);
        hiddenState.popups.confirmRecoveryAction = StoreRecoveryAction::ResetEmptyVault;
        hiddenState.popups.confirmRecoveryTitle = "重置为空仓库并继续";
        hiddenState.popups.confirmRecoveryText = "测试确认文案";
        overlay::onPanelHidden(hiddenState);
        check(hiddenState.popups.confirmRecoveryAction == StoreRecoveryAction::None &&
                  hiddenState.popups.confirmRecoveryTitle.empty() &&
                  hiddenState.popups.confirmRecoveryText.empty(),
              "UX5: 面板隐藏时自动清空存档操作二次确认态");
    }

    // 6) v3 统一恢复链路回归：双 GSV 同损触发 [E308]，面板请求 ResetEmptyVault 后经 processStoreRecovery 一键恢复可写且重启干净
    {
        const std::string rpDir = dir + "\\ux6-v3-recovery";
        storeShutdown();
        CreateDirectoryA(rpDir.c_str(), nullptr);
        openTestVault(rpDir, GameCloudState::Disabled);
        check(storeWritable(), "UX6: 打开测试库");

        ItemRecord rpItem;
        rpItem.baseRecord = "records/items/test/ux6_rp.dbr";
        rpItem.name = "恢复测试剑";
        rpItem.stackSize = 1;
        rpItem.seed = 606;
        check(lib::add(rpItem, "") && store_detail::storeCheckpointNowForTest(), "UX6: 存入 1 件并切代生成双 GSV");
        storeShutdown();

        // 破坏双 GSV（非空库且无空基线 WAL），模拟极端双毁触发 [E308]
        for (const char* f : {"vault_1.gsv", "vault_2.gsv"}) {
            std::ofstream out(rpDir + "\\" + f, std::ios::binary | std::ios::trunc);
            out << "CORRUPT_GSV_HEADER";
        }
        for (const char* w : {"vault_1a.wal", "vault_1b.wal", "vault_2a.wal", "vault_2b.wal"}) {
            DeleteFileA((rpDir + "\\" + w).c_str());
        }

        openTestVault(rpDir, GameCloudState::Disabled);
        const auto stBefore = storeRecoveryUiState();
        check(!storeWritable() && stBefore.issueText.find("[E308]") != std::string::npos &&
                  stBefore.status.primaryAction == StoreRecoveryAction::RetryReload &&
                  stBefore.status.secondaryAction == StoreRecoveryAction::ResetEmptyVault,
              "UX6: 双 GSV 全损精准暴露 [E308] 与 RetryReload / ResetEmptyVault 恢复动作");

        requestStoreRecovery(StoreRecoveryAction::ResetEmptyVault);
        processStoreRecovery();
        check(storeWritable() && storeRecoveryUiState().issueText.empty() && lib::count() == 0,
              "UX6: ResetEmptyVault 经 processStoreRecovery 一键落盘干净空库并立刻恢复可写");

        // 重启后无需再存入即可干净加载，绝不反复弹 [E308]
        storeShutdown();
        openTestVault(rpDir, GameCloudState::Disabled);
        check(storeWritable() && storeRecoveryUiState().issueText.empty() && lib::count() == 0,
              "UX6: ResetEmptyVault 后直接重启仍干净可写，不循环报错");

        // 7) 删除前置条件不满足精确返回 [E512]
        ItemRecord delItem = rpItem;
        delItem.id = 0;
        check(lib::add(delItem, ""), "UX7: 存入待删测试件");
        vault::requestDelete(delItem.id);
        check(vault::isDeletePendingFor(delItem.id), "正常状态申请删除");
        a.isHardcore = [](const void*) { return true; };
        processDelete();
        check(deleteStatus() == DeleteStatus::Failed && deleteFailMessage() != nullptr &&
                  std::string(deleteFailMessage()).find("[E512]") != std::string::npos,
              "UX7: 删除前置状态变更精确返回 [E512]");
        a.isHardcore = [](const void*) { return false; };
        storeShutdown();
        openTestVault(rpDir);
        check(deleteFailMessage() == nullptr && deleteStatus() == DeleteStatus::Ready,
              "UX7: 重新载入后自动清除删除失败，不沿用旧提示");
    }

    // 8) 桥接层恢复完整回归：E207 锁占用 -> RetryReload 转入 E301 情形 B（立即展示只读旧库 1 件且不报恢复正常）
    //    -> ForceContinueOldBase 恢复可写 -> 验证 g_dataStampSaved 已同步（pollDataStamp 不误报 dataChanged）
    {
        const std::string brDir = dir + "\\ux8-bridge-recovery-e301";
        storeShutdown();
        CreateDirectoryA(brDir.c_str(), nullptr);
        openTestVault(brDir, GameCloudState::Disabled);
        check(storeWritable(), "UX8-R: 初始化测试库");

        ItemRecord baseItem;
        baseItem.baseRecord = "records/items/test/ux8_base.dbr";
        baseItem.name = "旧基线神盾";
        baseItem.stackSize = 1;
        baseItem.seed = 808;
        baseItem.lines = {{7, "旧基线神盾"}, {0, "+100 防御"}};
        const std::string expectedStamp = world_resources::computeCurrentDataStamp();
        check(!expectedStamp.empty() && lib::add(baseItem, expectedStamp), "UX8-R: 写入 1 件并记录描述指纹");
        const uint64_t vid = storeVaultId();
        storeShutdown();

        // 注入不可重建的跨代 WAL（vault_2a.wal gen=5），同时先锁死 library.lock 模拟启动遇 E207（面板 0 件）
        {
            const auto futureWal =
                store_detail::makeEmptyWalV2Bytes(vid, 5, store_detail::generateRandom64(), 0x55667788ULL, 99, 100);
            std::ofstream wf(brDir + "\\vault_2a.wal", std::ios::binary | std::ios::trunc);
            wf.write(reinterpret_cast<const char*>(futureWal.data()), static_cast<std::streamsize>(futureWal.size()));
        }
        HANDLE lockH = CreateFileW(platform::pathToWide(brDir + "\\library.lock").c_str(),
                                   GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                   OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(lockH != INVALID_HANDLE_VALUE, "UX8-R: 占用 library.lock 触发启动 E207");

        openTestVault(brDir, GameCloudState::Disabled);
        dismissStoreSwitchNotice();
        check(!storeWritable() && lib::count() == 0 &&
                  storeRecoveryUiState().status.primaryAction == StoreRecoveryAction::RetryReload,
              "UX8-R: 锁占用启动处于 E207 且列表为空");

        // 释放锁并点击 RetryReload：应进入 E301 情形 B，面板立即发布 1 件旧库快照，保持只读且不弹“恢复正常”
        CloseHandle(lockH);
        requestStoreRecovery(StoreRecoveryAction::RetryReload);
        processStoreRecovery();
        const auto stE301 = storeRecoveryUiState();
        check(!storeWritable() && lib::count() == 1 &&
                  stE301.status.secondaryAction == StoreRecoveryAction::ForceContinueOldBase &&
                  stE301.status.blockReason.find("[E301]") != std::string::npos &&
                  storeSwitchNotice().empty(),
              "UX8-R: RetryReload 转入 E301 情形 B 时立即把 1 件旧库发布到面板并保持只读");

        // 确认以旧存档继续：恢复可写、保留 1 件，且 g_dataStampSaved 已同步为描述库指纹
        requestStoreRecovery(StoreRecoveryAction::ForceContinueOldBase);
        processStoreRecovery();
        check(storeWritable() && lib::count() == 1 && !storeSwitchNotice().empty(),
              "UX8-R: ForceContinueOldBase 成功恢复可写");
        check(!dataChanged(),
              "UX8-R: 恢复成功后 g_dataStampSaved 同步更新，不误报缓存过期");
        // 验证跨越两次 2 秒轮询周期也不会因旧指纹误报缓存过期
        pollDataStamp();
        pollDataStamp();
        check(!dataChanged(), "UX8-R: 跨越两个轮询周期仍保持 dataChanged=false");
    }

    // 9) 会话收敛专项回归：
    //    UX10 同库恢复失败保留原列表与代次；切到被锁目标库清空旧列表且不碰目标目录描述库
    //    UX11 过期重置确认前好档到位 → 取消覆盖且只发布一次
    //    UX12 后台索引修复运行期间推迟恢复与切库，防止旧库指纹写串到新库
    //    UX13 查询线程放锁后重连并按最新筛选条件完成查询，不丢重连标记
    //    UX14 真实交付后移除写盘失败停批、关仓补删与跨库防误删
    {
        // UX10a：同库恢复返回 Failed 时保留原列表与代次
        const std::string u10a = dir + "\\ux10-same-fail";
        storeShutdown();
        CreateDirectoryA(u10a.c_str(), nullptr);
        openTestVault(u10a, GameCloudState::Disabled);
        ItemRecord keep;
        keep.baseRecord = "records/items/test/ux10_keep.dbr";
        keep.name = "保留旧件";
        keep.stackSize = 1;
        keep.seed = 1001;
        check(lib::add(keep, "stamp10"), "UX10a: 写入 1 件");
        const uint64_t vid10 = storeVaultId();
        storeShutdown();
        // 写入跨代 WAL 进入 E301 情形 B（1 件旧库只读）
        {
            const auto fw = store_detail::makeEmptyWalV2Bytes(vid10, 6, store_detail::generateRandom64(), 0x1234ULL, 9, 10);
            std::ofstream wf(u10a + "\\vault_2a.wal", std::ios::binary | std::ios::trunc);
            wf.write(reinterpret_cast<const char*>(fw.data()), static_cast<std::streamsize>(fw.size()));
        }
        openTestVault(u10a, GameCloudState::Disabled);
        const uint64_t genBeforeFail = lib::generation();
        check(!storeWritable() && lib::count() == 1 &&
                  storeRecoveryUiState().status.primaryAction == StoreRecoveryAction::RetryReload,
              "UX10a: 进入 E301 情形 B（1 件）");
        // 锁住 vault_1.gsv 触发同库 RetryReload 返回 Failed（IoError），验证保留原有 1 件和代次
        HANDLE lockV1 = CreateFileW(platform::pathToWide(u10a + "\\vault_1.gsv").c_str(),
                                    GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(lockV1 != INVALID_HANDLE_VALUE, "UX10a: 独占锁定 vault_1.gsv");
        requestStoreRecovery(StoreRecoveryAction::RetryReload);
        processStoreRecovery();
        const auto stAfterFail = storeRecoveryUiState();
        check(stAfterFail.failed && !stAfterFail.pending && lib::count() == 1 &&
                  lib::generation() == genBeforeFail,
              "UX10a: 同库恢复返回 Failed 时完整保留原 1 件列表与库存代次");
        CloseHandle(lockV1);

        // UX10b：切到被锁目标库 → 清空旧列表显示空列表，且不创建目标目录 items.desc.db
        const std::string u10b = dir + "\\ux10-locked-target";
        CreateDirectoryA(u10b.c_str(), nullptr);
        HANDLE lockTarget = CreateFileW(platform::pathToWide(u10b + "\\library.lock").c_str(),
                                        GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(lockTarget != INVALID_HANDLE_VALUE, "UX10b: 锁定目标库 library.lock");
        storeShutdown();
        openTestVault(u10b, GameCloudState::Disabled);
        check(lib::count() == 0 && !storeWritable() &&
                  storeRecoveryUiState().issueText.find("[E207]") != std::string::npos &&
                  GetFileAttributesW(platform::pathToWide(u10b + "\\items.desc.db").c_str()) == INVALID_FILE_ATTRIBUTES,
              "UX10b: 切到被锁目标库清空上一库列表、报 [E207] 且绝不无锁创建目标目录 items.desc.db");
        CloseHandle(lockTarget);

        // UX11：过期重置确认前好档到达 → 取消覆盖，只发布一次并提示已取消覆盖
        const std::string u11Good = dir + "\\ux11-good";
        const std::string u11Work = dir + "\\ux11-work";
        CreateDirectoryA(u11Good.c_str(), nullptr);
        CreateDirectoryA(u11Work.c_str(), nullptr);
        storeShutdown();
        openTestVault(u11Good, GameCloudState::Disabled);
        ItemRecord g11 = keep;
        g11.id = 0;
        g11.seed = 1111;
        check(lib::add(g11, "s11"), "UX11: 准备完好 1 件存档");
        storeShutdown();
        // 先让 u11Work 进 E308
        {
            std::ofstream out(u11Work + "\\vault_1.gsv", std::ios::binary | std::ios::trunc);
            out << "BAD";
        }
        openTestVault(u11Work, GameCloudState::Disabled);
        check(storeRecoveryUiState().status.secondaryAction == StoreRecoveryAction::ResetEmptyVault,
              "UX11: 进入 E308");
        const uint64_t genBeforeCancel = lib::generation();
        // 确认前把好档 6 槽拷入 u11Work
        for (const char* k : {"vault_1.gsv", "vault_2.gsv", "vault_1a.wal", "vault_1b.wal", "vault_2a.wal", "vault_2b.wal"}) {
            CopyFileW(platform::pathToWide(u11Good + "\\" + k).c_str(),
                      platform::pathToWide(u11Work + "\\" + k).c_str(), FALSE);
        }
        dismissStoreSwitchNotice();
        requestStoreRecovery(StoreRecoveryAction::ResetEmptyVault);
        processStoreRecovery();
        check(storeWritable() && lib::count() == 1 && lib::generation() == genBeforeCancel + 1 &&
                  storeSwitchNotice().find("已取消覆盖") != std::string::npos,
              "UX11: 确认前好档到位时取消覆盖、只发布一次、保留 1 件并给出取消覆盖提示");

        // UX12：后台索引修复运行期间推迟恢复与切库，结束后下一帧正常执行且不丢恢复点击
        const std::string u12 = dir + "\\ux12-repair-defer";
        CreateDirectoryA(u12.c_str(), nullptr);
        storeShutdown();
        {
            std::ofstream out(u12 + "\\vault_1.gsv", std::ios::binary | std::ios::trunc);
            out << "BAD";
        }
        openTestVault(u12, GameCloudState::Disabled);
        check(storeRecoveryUiState().status.secondaryAction == StoreRecoveryAction::ResetEmptyVault, "UX12: E308 就绪");
        requestRepairDescIndex();
        requestStoreRecovery(StoreRecoveryAction::ResetEmptyVault);
        processStoreRecovery();
        check(!storeWritable() && storeRecoveryUiState().pending,
              "UX12: 索引修复运行中时保留恢复请求不提前执行，避免旧库修复结果写串到新库");
        finishRepair();
        processStoreRecovery();
        check(storeWritable() && !storeRecoveryUiState().pending && lib::count() == 0,
              "UX12: 索引修复结束后下一帧自动执行已排队的恢复请求");

        // UX13：查询线程在释放锁后执行 descCloseQueryConn，连点重连并改筛选不丢重连标记
        {
            ItemRecord qItem = keep;
            qItem.id = 0;
            qItem.seed = 1313;
            qItem.name = "重连测试神剑";
            qItem.lines = {{7, "重连测试神剑"}};
            check(lib::add(qItem, "s13"), "UX13: 准备可查装备");
            overlay::PanelQueryStore asyncQuery(overlay::QueryExecMode::AsyncWorkerJoinable);
            auto& liveHost = app::livePanelHost();
            const uint64_t beforeResets = asyncQuery.workerResetCount();
            asyncQuery.requestReconnect(liveHost);
            DescQueryParams p1, p2;
            p1.hardcore = false;
            p1.search = "不存在的词";
            p2.hardcore = false;
            p2.search = "重连测试";
            const uint64_t verNow = lib::version();
            (void)asyncQuery.submitForTest(liveHost, p1, verNow, false);
            const uint64_t seq2 = asyncQuery.submitForTest(liveHost, p2, verNow, false);
            bool doneOk = false;
            size_t matchedLatest = 0;
            const bool doneLatest = asyncQuery.waitForSeqForTest(seq2, 2000, &doneOk, &matchedLatest);
            const uint64_t afterResets = asyncQuery.workerResetCount();
            check(doneLatest && doneOk && afterResets > beforeResets && matchedLatest == 1,
                  "UX13: 查询线程放锁后重连并按最新筛选条件命中 1 件，不丢失重连标记");

            ItemRecord variant = qItem;
            variant.id = 0;
            variant.seed++;
            check(lib::add(variant, "s13"), "添加同款不同随机属性的装备");
            const auto version = lib::version();
            overlay::PanelQueryStore syncQuery(overlay::QueryExecMode::SyncInline);
            p2.sort = 4;
            p2.restrictToSnapshot = true;
            for (bool grouped : {false, true}) {
                p2.grouped = grouped;
                for (auto* q : {&syncQuery, &asyncQuery}) {
                    const auto seq = q->submitForTest(liveHost, p2, version, true);
                    bool ok = false;
                    check(q->waitForSeqForTest(seq, 2000, &ok) && ok, "同步和后台查询均完成");
                    uint32_t selected = variant.id;
                    bool visible = false;
                    q->pollCompleted(liveHost, 0, version, true, selected, visible);
                    check(visible && q->appliedGrouped() == grouped && q->matchedCount() == 2 &&
                          q->matchedIds().size() == (grouped ? 1u : 2u), "同款合并只改变显示行数");
                }
                check(syncQuery.matchedIds() == asyncQuery.matchedIds() &&
                      syncQuery.groups().members == asyncQuery.groups().members &&
                      syncQuery.types() == asyncQuery.types(), "同步与后台的装备顺序、分组和类型完全一致");
            }
        }

        // UX14：真实交付后移除写盘失败立即停批、关仓补删、且跨库不误删同号装备
        {
            const std::string u14 = dir + "\\ux14-withdraw-fail";
            CreateDirectoryA(u14.c_str(), nullptr);
            storeShutdown();
            openTestVault(u14, GameCloudState::Disabled);
            ItemRecord w1 = keep;
            w1.id = 0; w1.seed = 1401;
            ItemRecord w2 = keep;
            w2.id = 0; w2.seed = 1402;
            check(lib::add(w1, "s14") && lib::add(w2, "s14"), "UX14: 存入两件待取回装备");
            // 锁死对槽 vault_1a.wal（w2 写入了 vault_1b.wal，下一次 remove 要写 vault_1a.wal）
            HANDLE lockNextWal = CreateFileW(platform::pathToWide(u14 + "\\vault_1a.wal").c_str(),
                                             GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            check(lockNextWal != INVALID_HANDLE_VALUE, "UX14: 锁定下一次移除目标槽 vault_1a.wal");
            uint64_t vid14 = 0;
            check(vault::checkWithdraw(runtime::gameEngine(), w1.id, &vid14) == vault::WithdrawCheck::Ready, "UX14: 交付前预检通过");
            check(!vault::commitWithdraw(w1.id, vid14, vault::itemContentSignature(w1)) &&
                      vault::hasPendingRemoval() &&
                      storeRecoveryUiState().issueText.find("[E505]") != std::string::npos,
                  "UX14: 交付后移除写盘失败返回 false、登记 E505 补删待办");
            // 第二件必须立即暂停，绝不放行交付
            check(vault::checkWithdraw(runtime::gameEngine(), w2.id) == vault::WithdrawCheck::Pause,
                  "UX14: 存在待补删时第二件预检返回 Pause 立即停批");
            // 解锁并在关仓状态下补删成功
            CloseHandle(lockNextWal);
            runtime::setStashOpen(false);
            check(!vault::retryPendingRemoval(runtime::gameEngine(), false, GetTickCount64() + 5000) && !vault::hasPendingRemoval() &&
                      !lib::contains(w1.id) && lib::contains(w2.id) && storeRecoveryUiState().issueText.empty(),
                  "UX14: 解锁后补删自动完成并清除 E505，不影响第二件");
            // 同号异库防误删：把待补删登记为另一个 vaultId，补删必须安全取消而不删除当前库装备
            HANDLE lockSecond = CreateFileW(platform::pathToWide(u14 + "\\vault_1b.wal").c_str(),
                                             GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            check(lockSecond != INVALID_HANDLE_VALUE &&
                  !vault::commitWithdraw(w2.id, vid14 + 9999ULL, vault::itemContentSignature(w2)),
                  "UX14: 为不同库编号的交付模拟移除失败");
            CloseHandle(lockSecond);
            check(!vault::retryPendingRemoval(runtime::gameEngine(), false, GetTickCount64() + 5000) &&
                  !vault::hasPendingRemoval() && lib::contains(w2.id),
                  "UX14: 同号异库绝不误删当前库装备");
        }
    }

    // 10) 编译期 Git Commit ID 已注入（非空且非占位 unknown）
    {
        const std::string commit = gdia::kBuildGitCommit;
        check(!commit.empty() && commit != "unknown" && commit.size() >= 7,
              "UX9: 编译期 kBuildGitCommit 已注入有效 Git 短哈希");
    }

    // 11) 审计回归 01/04/06/13/14：
    //     - 01: 后台属性扫描期间并发增删不触发内部 SQLite 锁竞争，0 E405 且 SQL ID 集合与本体完全一致；
    //     - 04: 异步修复完成与主线程轮询之间发生新删除失败，旧修复绝不误清 E405 并自动重跑收敛；
    //     - 06: 仅缺失 item_stats 行时 descFill 自动从 item_detail 补算且保留指纹，属性检索零漏件；
    //     - 13: 同 Mod 首次打开 ARC 失败不锁死 activeMod，文件到位后可正常恢复打开；
    //     - 14: E202 提示不再误导用户「返回主菜单重试」。
    {
        // ---- 01：后台属性扫描与并发增删零冲突
        const std::string a01Dir = dir + "\\audit01-concurrent-rw";
        storeShutdown();
        CreateDirectoryA(a01Dir.c_str(), nullptr);
        openTestVault(a01Dir, GameCloudState::Disabled);
        check(storeWritable(), "A01: 打开并发读写测试库");
        {
            std::vector<ItemRecord> bulk;
            bulk.reserve(4000);
            for (uint32_t i = 1; i <= 4000; ++i) {
                ItemRecord r;
                r.id = i;
                r.baseRecord = "records/items/gearweapons/swords1h/a01_" + std::to_string(i) + ".dbr";
                r.name = "并发扫描剑 #" + std::to_string(i);
                r.level = 50 + (i % 45);
                r.seed = 5000 + i;
                r.stackSize = 1;
                r.lines.reserve(24);
                r.lines.push_back({7, r.name});
                for (int k = 0; k < 23; ++k) r.lines.push_back({0, "+15% 火焰伤害"});
                bulk.push_back(std::move(r));
            }
            std::string stampA01;
            ItemList listForRebuild;
            listForRebuild.reserve(bulk.size());
            for (const auto& r : bulk) listForRebuild.push_back(std::make_shared<const ItemRecord>(r));
            check(descRebuild(listForRebuild, "a01_stamp"), "A01: 建立 4000 件×24 行索引库");
            for (auto& r : bulk) {
                r.id = 0;
                check(storeAppend(r) != 0, "A01: 写入主档初始样本");
            }
            storeShutdown();
            openTestVault(a01Dir, GameCloudState::Disabled);
            check(lib::count() == 4000, "A01: 重开 4000 件库就绪");
        }
        std::atomic<bool> scanStop{false};
        std::atomic<int> scanLoops{0};
        std::thread scanner([&]() {
            DescQueryParams qp;
            qp.statName = "绝对不存在的属性名_A01";
            while (!scanStop.load(std::memory_order_acquire)) {
                DescQueryIdsResult qr;
                (void)descQueryIds(qp, qr);
                scanLoops.fetch_add(1, std::memory_order_relaxed);
            }
        });
        // 等待后台扫描至少进入工作状态，然后并发执行 3 轮新增 + 删除
        Sleep(15);
        std::vector<uint32_t> addedIds;
        std::vector<uint32_t> deletedIds;
        for (int round = 0; round < 3; ++round) {
            ItemRecord n;
            n.baseRecord = "records/items/gearweapons/swords1h/a01_new_" + std::to_string(round) + ".dbr";
            n.name = "新并发剑" + std::to_string(round);
            n.level = 94;
            n.seed = static_cast<uint32_t>(99000 + round);
            n.stackSize = 1;
            n.lines = {{7, n.name}, {0, "+88% 冰冷伤害"}};
            check(lib::add(n, "a01_stamp"), "A01: 扫描期间新增装备成功");
            addedIds.push_back(n.id);
            const uint32_t delId = static_cast<uint32_t>(10 + round);
            check(lib::remove(delId), "A01: 扫描期间删除装备成功");
            deletedIds.push_back(delId);
            Sleep(10);
        }
        scanStop.store(true, std::memory_order_release);
        scanner.join();
        check(scanLoops.load() >= 1 && lib::descIndexFailedCount() == 0,
              "A01: 盒子内部后台搜索期间增删装备零 E405 错误");
        {
            DescQueryParams qAll;
            DescQueryIdsResult rAll;
            check(descQueryIds(qAll, rAll) && rAll.ok && rAll.ids.size() == lib::count(),
                  "A01: 并发读写后无条件查询成功且总数相等");
            const std::set<uint32_t> sqlSet(rAll.ids.begin(), rAll.ids.end());
            const auto memIds = lib::ids();
            const std::set<uint32_t> memSet(memIds.begin(), memIds.end());
            check(sqlSet == memSet, "A01: SQL 返回 ID 集合与库存本体 ID 集合逐项完全一致");
            for (uint32_t id : addedIds) check(sqlSet.count(id) == 1, "A01: 新增 ID 全部在 SQL 中可见");
            for (uint32_t id : deletedIds) check(sqlSet.count(id) == 0, "A01: 已删 ID 全部从 SQL 移除");
        }

        // ---- 04：旧修复在主线程消费结果前出现新 E405 时绝不误清，自动重跑收敛
        const std::string a04Dir = dir + "\\audit04-stale-repair";
        storeShutdown();
        CreateDirectoryA(a04Dir.c_str(), nullptr);
        openTestVault(a04Dir, GameCloudState::Disabled);
        ItemRecord r4a, r4b;
        r4a.baseRecord = "records/items/test/a04_a.dbr"; r4a.name = "A04甲"; r4a.seed = 401; r4a.stackSize = 1;
        r4a.lines = {{7, "A04甲"}, {0, "+10% 火焰伤害"}};
        r4b.baseRecord = "records/items/test/a04_b.dbr"; r4b.name = "A04乙"; r4b.seed = 402; r4b.stackSize = 1;
        r4b.lines = {{7, "A04乙"}, {0, "+20% 火焰伤害"}};
        check(lib::add(r4a, "s04") && lib::add(r4b, "s04"), "A04: 准备 2 件装备");
        requestRepairDescIndex();
        processDescRepair();  // 启动后台异步修复，暂不轮询
        Sleep(250);           // 等待后台线程完成临时库替换，但主线程尚未消费结果
        descCloseQueryConn();
        const std::string a04Desc = descPath();
        HANDLE lock04 = CreateFileW(platform::pathToWide(a04Desc).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(lock04 != INVALID_HANDLE_VALUE, "A04: 在主线程消费修复结果前独占锁住描述库");
        check(lib::remove(r4b.id) && lib::count() == 1 && lib::descIndexFailedCount() == 1,
              "A04: 删除第二件触发更新的 E405");
        CloseHandle(lock04);
        // 第一次轮询消费旧修复结果：必须识别出 mutationEpoch 已变，不清除 E405 并触发自动重跑
        processDescRepair();
        check(lib::descIndexFailedCount() == 1 && descRepairStatus() == DescRepairStatus::Running,
              "A04: 旧修复完成结果绝不误清更晚产生的 E405，并自动排队重跑");
        for (int i = 0; i < 400; ++i) {
            processDescRepair();
            if (descRepairStatus() != DescRepairStatus::Running) break;
            Sleep(5);
        }
        {
            DescQueryParams q04;
            DescQueryIdsResult r04;
            check(descRepairStatus() == DescRepairStatus::Succeeded && lib::descIndexFailedCount() == 0 &&
                      descQueryIds(q04, r04) && r04.ok && r04.ids == std::vector<uint32_t>{r4a.id},
                  "A04: 自动重跑完成后 E405 归零且 SQL 仅包含剩余 1 件");
        }

        // ---- 06：缺失 item_stats 单行时 descFill 从 item_detail 补算且保留指纹，属性检索零漏件
        const std::string a06Dir = dir + "\\audit06-missing-stats";
        storeShutdown();
        CreateDirectoryA(a06Dir.c_str(), nullptr);
        openTestVault(a06Dir, GameCloudState::Disabled);
        ItemRecord r6a, r6b;
        r6a.baseRecord = "records/items/test/a06_a.dbr"; r6a.name = "A06火一"; r6a.seed = 601; r6a.stackSize = 1;
        r6a.lines = {{7, "A06火一"}, {0, "+21% Fire"}};
        r6b.baseRecord = "records/items/test/a06_b.dbr"; r6b.name = "A06火二"; r6b.seed = 602; r6b.stackSize = 1;
        r6b.lines = {{7, "A06火二"}, {0, "+21% Fire"}};
        check(lib::add(r6a, "s06") && lib::add(r6b, "s06"), "A06: 准备 2 件含 +21% Fire 装备");
        const std::string a06Desc = descPath();
        storeShutdown();
        {
            sqlite3* rawDb = nullptr;
            check(sqlite3_open_v2(platform::win_utf8::pathToUtf8(a06Desc).c_str(), &rawDb, SQLITE_OPEN_READWRITE,
                                  nullptr) == SQLITE_OK &&
                      sqlite3_exec(rawDb, "DELETE FROM item_stats WHERE id=1", nullptr, nullptr, nullptr) == SQLITE_OK,
                  "A06: 人工移除 item_stats 中 id=1 的一行");
            if (rawDb) sqlite3_close(rawDb);
        }
        openTestVault(a06Dir, GameCloudState::Disabled);
        {
            DescQueryParams qFire;
            qFire.statName = "Fire";
            DescQueryIdsResult rFire;
            std::string stamp;
            std::vector<ItemRecord> reloaded{r6a, r6b};
            check(descQueryIds(qFire, rFire) && rFire.ok && rFire.ids.size() == 2 &&
                      descFill(reloaded, stamp) && stamp == "s06",
                  "A06: descFill 检测到缺失 item_stats 行并从 item_detail 补算，保留指纹且属性检索命中全部 2 件");
        }
        // 再次删除 id=1 的 item_stats 行后走 descRebuild(keepUnrefreshed=true)，也必须保留其健康详情并重建 stats
        descCloseQueryConn();
        {
            sqlite3* rawDb = nullptr;
            check(sqlite3_open_v2(platform::win_utf8::pathToUtf8(a06Desc).c_str(), &rawDb, SQLITE_OPEN_READWRITE,
                                  nullptr) == SQLITE_OK &&
                      sqlite3_exec(rawDb, "DELETE FROM item_stats WHERE id=1", nullptr, nullptr, nullptr) == SQLITE_OK,
                  "A06: 再次移除 id=1 的 item_stats 以测 descRebuild 保留路径");
            if (rawDb) sqlite3_close(rawDb);
        }
        {
            const auto snap6 = lib::snapshot(nullptr);
            DescRebuildInfo rbInfo;
            DescQueryParams qFire;
            qFire.statName = "Fire";
            DescQueryIdsResult rFire;
            check(descRebuild(*snap6, "", true, &rbInfo) && rbInfo.allDetailsPresent &&
                      descQueryIds(qFire, rFire) && rFire.ok && rFire.ids.size() == 2,
                  "A06: descRebuild(keepUnrefreshed=true) 在缺 item_stats 行时仍复用健康 item_detail 并再生属性索引");
        }

        // ---- 13：同 Mod 首次打开 ARC 失败不保留旧资源，资源到位后可恢复打开
        {
            const std::string a13Root = dir + "\\audit13-arc-recover";
            CreateDirectoryA(a13Root.c_str(), nullptr);
            check(!arc::openAll(a13Root, "mymod") && !arc::isOpen(),
                  "A13: 同 Mod 首次打开 ARC 失败时不保留旧资源");
            const std::string modRes = a13Root + "\\mods\\mymod\\resources";
            CreateDirectoryA((a13Root + "\\mods").c_str(), nullptr);
            CreateDirectoryA((a13Root + "\\mods\\mymod").c_str(), nullptr);
            CreateDirectoryA(modRes.c_str(), nullptr);
            uint8_t emptyArc[28] = {'A', 'R', 'C', 0, 3, 0, 0, 0};  // ARC v3, numFiles=0
            {
                std::ofstream f(modRes + "\\Items.arc", std::ios::binary | std::ios::trunc);
                f.write(reinterpret_cast<const char*>(emptyArc), sizeof(emptyArc));
            }
            check(arc::openAll(a13Root, "mymod") && arc::isOpen(),
                  "A13: 同 Mod 资源恢复后再次打开 ARC 成功");
        }

        // ---- 14：E202 不再给出无效的「返回主菜单重试」指引
        {
            const std::string a14Dir = dir + "\\audit14-e202";
            storeShutdown();
            CreateDirectoryA(a14Dir.c_str(), nullptr);
            openTestVault(a14Dir, GameCloudState::Unknown);
            const auto st14 = storeRecoveryUiState();
            check(!storeWritable() && st14.issueText.find("[E202]") != std::string::npos &&
                      st14.issueText.find("返回主菜单重试") == std::string::npos &&
                      st14.issueText.find("重启游戏") != std::string::npos,
                  "A14: E202 保持只读保护并提示重启或更新盒子，不再提示无效的返回主菜单重试");
        }
    }

    freeMsvcString(s_modStr);
    storeShutdown();
    vault::resetForTest();
    game::api() = savedApi;
    runtime::setWorldAlive(savedWorld);
    runtime::setGameEngine(savedEngine);
}

static void testCacheMessages() {
    using Reason = DescRebuildFailReason;
    const struct { Reason reason; const char* refresh; const char* repair; } cases[] = {
        {Reason::OpenTempFailed, "[E413]", "[E409]"},
        {Reason::WriteFailed,    "[E414]", "[E410]"},
        {Reason::StaleRejected,  "[E415]", "[E411]"},
        {Reason::ReplaceFailed,  "[E407]", "[E404]"},
    };
    for (const auto& c : cases) {
        check(messages::refreshText({c.reason, 1, 2}).find(c.refresh) != std::string::npos,
              "写盘失败提示优先于部分装备生成失败");
        check(std::string(messages::repairText(c.reason)).find(c.repair) != std::string::npos,
              "修复失败按当前操作显示提示编号");
    }
    check(messages::refreshText({}).empty() && !*messages::repairText(Reason::None),
          "操作成功无需显示失败提示");
    check(messages::refreshText({Reason::None, 1, 2}).find("[E406]") != std::string::npos &&
          messages::refreshText({Reason::None, 2, 2}).find("[E408]") != std::string::npos,
          "部分和全部装备无法读取属性时分别提示");
    check(messages::refreshText({Reason::SourceChanged}).find("[E417]") != std::string::npos,
          "刷新期间切换资源时明确提示");
    desc_refresh::requestRepair();
    desc_refresh::processDescRepair();
    check(desc_refresh::repairStatus() == DescRepairStatus::Failed &&
          desc_refresh::repairFailure() == Reason::NotReady &&
          app::livePanelHost().snapshot().refresh.repairFailMessage.find("[E412]") != std::string::npos,
          "开库前修复失败，界面说明尚未完成初始化");
    desc_refresh::clearRepairFailed();
    check(desc_refresh::repairStatus() == DescRepairStatus::Idle &&
          desc_refresh::repairFailure() == Reason::None &&
          app::livePanelHost().snapshot().refresh.repairFailMessage.empty(),
          "点击知道了可清除索引修复失败提示");
    desc_refresh::requestRepair();
    desc_refresh::processDescRepair();
    desc_refresh::onVaultChanged();
    check(desc_refresh::repairStatus() == DescRepairStatus::Idle &&
          app::livePanelHost().snapshot().refresh.repairFailMessage.empty(),
          "更换装备库后清除上一库的修复提示");
}

static void testTransmuteIconFallbackAndFrameLoop(const std::string& root) {
    // 1) 幻化记录无贴图回退到底材时，绝不把 A 底材贴图写进 g_baseKeyCache[transmuteRecord] 污染 B 装备
    {
        const std::string iconGame = root + "\\icon_transmute_game";
        CreateDirectoryA(iconGame.c_str(), nullptr);
        CreateDirectoryA((iconGame + "\\database").c_str(), nullptr);
        CreateDirectoryA((iconGame + "\\resources").c_str(), nullptr);

        // 写最小合法 ARZ（3 条记录：transmute 无 bitmap、baseA 有 bitmapA、baseB 有 bitmapB）
        std::vector<std::string> strings;
        auto intern = [&](const std::string& s) -> uint32_t {
            for (size_t i = 0; i < strings.size(); ++i)
                if (strings[i] == s) return static_cast<uint32_t>(i);
            strings.push_back(s);
            return static_cast<uint32_t>(strings.size() - 1);
        };
        auto appendU16 = [](std::vector<uint8_t>& buf, uint16_t v) {
            buf.push_back(static_cast<uint8_t>(v & 0xFF));
            buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
        };
        auto appendU32 = [](std::vector<uint8_t>& buf, uint32_t v) {
            for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
        };
        const uint32_t kClassKey = intern("Class");
        const uint32_t kBitmapKey = intern("bitmap");
        struct RecDef { const char* rec; const char* bmp; };
        const RecDef defs[] = {
            {"records/items/transmute/missing_bmp.dbr", ""},
            {"records/items/gearweapons/swords1h/base_a.dbr", "items/gearweapons/swords1h/icon_a.tex"},
            {"records/items/gearweapons/axes1h/base_b.dbr", "items/gearweapons/axes1h/icon_b.tex"},
        };
        std::vector<uint8_t> payloadData;
        struct RecMeta { uint32_t nameIdx, off, compSz, uncompSz; };
        std::vector<RecMeta> metas;
        for (const auto& d : defs) {
            const uint32_t nameIdx = intern(d.rec);
            const uint32_t clsIdx = intern("WeaponMelee_Sword");
            std::vector<uint8_t> raw;
            appendU16(raw, 2); appendU16(raw, 1); appendU32(raw, kClassKey); appendU32(raw, clsIdx);
            if (d.bmp[0] != '\0') {
                const uint32_t bmpIdx = intern(d.bmp);
                appendU16(raw, 2); appendU16(raw, 1); appendU32(raw, kBitmapKey); appendU32(raw, bmpIdx);
            }
            std::vector<uint8_t> lz4;
            if (raw.size() < 15) {
                lz4.push_back(static_cast<uint8_t>(raw.size() << 4));
            } else {
                lz4.push_back(0xF0);
                lz4.push_back(static_cast<uint8_t>(raw.size() - 15));
            }
            lz4.insert(lz4.end(), raw.begin(), raw.end());
            metas.push_back({nameIdx, static_cast<uint32_t>(payloadData.size()),
                             static_cast<uint32_t>(lz4.size()), static_cast<uint32_t>(raw.size())});
            payloadData.insert(payloadData.end(), lz4.begin(), lz4.end());
        }
        std::vector<uint8_t> recTable;
        for (const auto& m : metas) {
            appendU32(recTable, m.nameIdx);
            appendU32(recTable, 0);
            appendU32(recTable, m.off);
            appendU32(recTable, m.compSz);
            appendU32(recTable, m.uncompSz);
            appendU32(recTable, 0);
            appendU32(recTable, 0);
        }
        std::vector<uint8_t> strTable;
        appendU32(strTable, static_cast<uint32_t>(strings.size()));
        for (const auto& s : strings) {
            appendU32(strTable, static_cast<uint32_t>(s.size()));
            strTable.insert(strTable.end(), s.begin(), s.end());
        }
        const uint32_t recStart = 24 + static_cast<uint32_t>(payloadData.size());
        const uint32_t strStart = recStart + static_cast<uint32_t>(recTable.size());
        std::vector<uint8_t> hdr;
        appendU16(hdr, 2); appendU16(hdr, 3);
        appendU32(hdr, recStart); appendU32(hdr, static_cast<uint32_t>(recTable.size()));
        appendU32(hdr, static_cast<uint32_t>(metas.size()));
        appendU32(hdr, strStart); appendU32(hdr, static_cast<uint32_t>(strTable.size()));
        std::ofstream f(iconGame + "\\database\\database.arz", std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
        f.write(reinterpret_cast<const char*>(payloadData.data()), static_cast<std::streamsize>(payloadData.size()));
        f.write(reinterpret_cast<const char*>(recTable.data()), static_cast<std::streamsize>(recTable.size()));
        f.write(reinterpret_cast<const char*>(strTable.data()), static_cast<std::streamsize>(strTable.size()));
        f.close();

        // 写最小合法 ARC 以激活 icons 路径缓存（g_baseKeyCache 只在 arc::isOpen() 时写入）
        uint8_t emptyArc[28] = {'A', 'R', 'C', 0, 3, 0, 0, 0};
        {
            std::ofstream af(iconGame + "\\resources\\Items.arc", std::ios::binary | std::ios::trunc);
            af.write(reinterpret_cast<const char*>(emptyArc), sizeof(emptyArc));
        }

        icons::shutdown();
        check(arz::openAll(iconGame, "") && arc::openAll(iconGame, ""), "打开图标幻化测试 ARZ/ARC");
        ItemRecord itemA;
        itemA.baseRecord = "records/items/gearweapons/swords1h/base_a.dbr";
        itemA.transmuteRecord = "records/items/transmute/missing_bmp.dbr";
        ItemRecord itemB;
        itemB.baseRecord = "records/items/gearweapons/axes1h/base_b.dbr";
        itemB.transmuteRecord = "records/items/transmute/missing_bmp.dbr";

        const std::string keyA = icons::resolvePrimaryKeyForTest(itemA);
        const std::string keyB = icons::resolvePrimaryKeyForTest(itemB);
        check(keyA == "items/gearweapons/swords1h/icon_a.tex" &&
                  keyB == "items/gearweapons/axes1h/icon_b.tex",
              "无贴图幻化回退底材时绝不污染 transmuteRecord 缓存键，A/B 各自解析到自身底材贴图");
        icons::shutdown();
        arz::close();
    }

    // 2) app::onGameFrame 离线驱动：30 帧进世界防抖 + 缺 ObjectManager 自检 skipped 仅尝试一次而不每帧重跑
    {
        ScopedTestEnv env;
        const auto savedApi = game::api();
        static int s_playerTok = 1;
        static int s_engineTok = 2;
        static int s_getMainCalls = 0;
        static int s_createCalls = 0;
        s_getMainCalls = 0;
        s_createCalls = 0;

        const std::string frameDir = root + "\\frame_loop_test";
        CreateDirectoryA(frameDir.c_str(), nullptr);
        CreateDirectoryA((frameDir + "\\database").c_str(), nullptr);
        writeSyntheticArz(frameDir + "\\database\\database.arz",
                          {{"records/items/gearhead/f01.dbr", "ArmorProtective_Head", "Epic"}});
        check(arz::openAll(frameDir, ""), "frame 测试打开合成 ARZ");

        auto& a = game::api();
        a = {};
        a.getMainPlayer = [](const void*) -> void* {
            ++s_getMainCalls;
            return &s_playerTok;
        };
        a.isHardcore = [](const void*) { return false; };
        a.isTransferOpen = [](const void*) { return false; };
        a.getCloudStorage = [](const void*) { return false; };
        a.getReplica = [](const void*, Replica*) {};
        a.isSoulbound = [](const void*) { return false; };
        a.createItem = [](const Replica*) -> void* {
            ++s_createCalls;
            return nullptr;
        };
        // 故意置空 ObjectManager，使进世界自检返回 skipped
        a.getObjectManager = nullptr;
        a.destroyObjectEx = nullptr;

        runtime::setGameEngine(&s_engineTok);
        runtime::setMainThreadId(GetCurrentThreadId());
        runtime::setStoreInitialized(true);

        for (int i = 0; i < 29; ++i) app::onGameFrame(&s_engineTok);
        check(!runtime::worldAlive(), "frame: 进世界前 29 帧仍处于防抖期");
        app::onGameFrame(&s_engineTok);
        check(runtime::worldAlive(), "frame: 连续满 30 帧后 worldAlive 置真");

        // 再连续跑 50 帧，自检因 skipped 只尝试一次、不重复造物也不锁只读
        for (int i = 0; i < 50; ++i) app::onGameFrame(&s_engineTok);
        check(!game::ports::abiReadOnlyLock() && s_createCalls == 0 && s_getMainCalls > 30,
              "frame: 缺 ObjectManager 自检 skipped 后后续帧不锁只读、零重复造物");

        arz::close();
        game::api() = savedApi;
    }
}

static void testPriorityIsolationAndCacheRebuild(const std::string& root) {
    // 1) F3: Engine.dll 可选 Mod 查询符号缺失时，queryActiveModName 降级视作原版（""）而非永久阻塞存取
    {
        ScopedTestEnv env;
        const auto savedApi = game::api();
        game::api() = {};
        std::string mod = "stale";
        check(game::ports::queryActiveModName(mod) && mod.empty(),
              "F3: GetModName 等可选符号缺失时降级按原版（空串）处理，不阻塞存取");
        game::api() = savedApi;
    }

    // 2) F5: 刷新缓存部分失败（1/2 件失败）时仍写入数据指纹清除 [W109] 死循环，同时保留一次 [E406] 提示；
    //    且「强制重建索引」始终执行 forceFresh=true 彻底清除逻辑脏 SQLite 行并触发资源重载
    {
        ScopedTestEnv env;
        const auto savedApi = game::api();
        static int s_eng = 1;
        static int s_player = 2;
        static void* s_engSlot = &s_eng;
        static MsvcString s_emptyMod;
        initMsvcString(s_emptyMod);
        static int s_refreshCreateIdx = 0;
        s_refreshCreateIdx = 0;

        const std::string pDir = root + "\\f5_priority_cache";
        CreateDirectoryA(pDir.c_str(), nullptr);
        CreateDirectoryA((pDir + "\\database").c_str(), nullptr);
        writeSyntheticArz(pDir + "\\database\\database.arz",
                          {{"records/items/test/f5_a.dbr", "ArmorProtective_Head", "Legendary"},
                           {"records/items/test/f5_b.dbr", "ArmorProtective_Head", "Legendary"}});

        gdia::GetDisplayTextFn okDisplayFn = [](const void*, const void*, MsvcGameTextVector* vec, bool) {
            freeGameTextVector(*vec, 64);
            auto* row = static_cast<GameTextLineW*>(msvcAllocate(sizeof(GameTextLineW)));
            memset(row, 0, sizeof(GameTextLineW));
            row->textClass = 7;
            constexpr wchar_t kName[] = L"Clean";
            memcpy(row->text.buf, kName, sizeof(kName));
            row->text.size = 5;
            row->text.cap = 7;
            vec->begin = row;
            vec->end = row + 1;
            vec->capEnd = row + 1;
        };
        static void* s_okVt[1] = {};
        s_okVt[0] = reinterpret_cast<void*>(okDisplayFn);
        static void** s_okItem = s_okVt;

        auto& a = game::api();
        a = {};
        a.engineInstance = &s_engSlot;
        a.getGameInfo = [](void* e) { return e; };
        a.getMainPlayer = [](const void*) -> void* { return &s_player; };
        a.isHardcore = [](const void*) { return false; };
        a.getCloudStorage = [](const void*) { return false; };
        a.isTransferOpen = [](const void*) { return true; };
        a.isSoulbound = [](const void*) { return false; };
        a.addItem = [](void*, const void*, void*, bool) { return false; };
        a.addItemDrop = [](void*, void*, bool, bool) { return false; };
        a.update = [](void*, int) {};
        a.getPlayerTransfer = [](void*) -> MsvcVectorView<void*>* { return nullptr; };
        a.findNextPosition = [](const void*, const void*, void*, bool) { return false; };
        a.getReplica = [](const void*, Replica*) {};
        a.getModName = [](const void*) -> const void* { return &s_emptyMod; };
        a.getObjectManager = []() -> void* { return &s_eng; };
        a.destroyObjectEx = [](void*, void*, const char*, int) {};
        a.createItem = [](const Replica*) -> void* {
            ++s_refreshCreateIdx;
            // 第 1 件成功，第 2 件模拟已删除 Mod 装备返回 nullptr
            return (s_refreshCreateIdx == 1) ? static_cast<void*>(&s_okItem) : nullptr;
        };
        game::setDisplayTextSlotForTest(0);
        game::ports::setGameTextLineStride(64);
        runtime::setGameEngine(&s_eng);
        runtime::setWorldAlive(true);
        openTestVault(pDir, GameCloudState::Disabled);
        check(arz::openAll(pDir, "") && world_resources::refreshActiveMod(), "F5: 合成游戏数据就绪");

        ItemRecord it1, it2;
        it1.baseRecord = "records/items/test/f5_a.dbr";
        it1.stackSize = 1;
        it1.seed = 11;
        it2.baseRecord = "records/items/test/f5_b.dbr";
        it2.stackSize = 1;
        it2.seed = 22;
        check(lib::add(it1, "old_stamp") && lib::add(it2, "old_stamp"), "F5: 写入 2 件装备");
        vault::setDataStampsAfterDescRebuild(world_resources::computeCurrentDataStamp(), "old_stamp", true, true);
        check(vault::dataChanged() && !vault::cacheDetailsMissing(),
              "F5: 刷新前处于真实 [W109] 数据过期状态（非空指纹不匹配，而非缺详情）");

        desc_refresh::requestRefresh();
        desc_refresh::startRefresh();
        check(desc_refresh::busy(), "F5: 批量刷新正常启动");
        for (int i = 0; i < 5000 && desc_refresh::busy(); ++i) {
            desc_refresh::stepRefresh();
            Sleep(1);
        }
        check(!desc_refresh::busy() && !vault::dataChanged() &&
                  app::livePanelHost().snapshot().refresh.failMessage.find("[E406]") != std::string::npos,
              "F5: 部分装备刷新失败（1/2）时仍更新指纹消除 [W109] 死循环，并保留一次 [E406] 提示");

        // 逻辑污染 SQLite 后调用「强制重建索引」：必须以 forceFresh=true 清空脏名称并递增 resourceEpoch
        descCloseQueryConn();
        const std::string dbPath = descPath();
        {
            sqlite3* raw = nullptr;
            check(sqlite3_open_v2(platform::win_utf8::pathToUtf8(dbPath).c_str(), &raw, SQLITE_OPEN_READWRITE,
                                  nullptr) == SQLITE_OK &&
                      sqlite3_exec(raw, "UPDATE item_desc SET name='DIRTY_SQL_F5', search_text='dirty_sql_f5'",
                                   nullptr, nullptr, nullptr) == SQLITE_OK,
                  "F5: 写入逻辑脏 SQLite 记录");
            if (raw) sqlite3_close(raw);
        }
        for (const char* suf : {"-wal", "-shm", "-journal"}) {
            std::ofstream sf(dbPath + suf, std::ios::binary | std::ios::trunc);
            sf << "BAD_SIDECAR";
        }
        const uint64_t epochBefore = world_resources::resourceEpoch();
        desc_refresh::requestRepair();
        finishRepair();
        check(descRepairStatus() == DescRepairStatus::Succeeded &&
                  world_resources::resourceEpoch() > epochBefore,
              "F5: 强制重建索引成功且触发资源与图标缓存重载（epoch 递增）");
        for (const char* suf : {"-wal", "-shm", "-journal"}) {
            check(GetFileAttributesA((dbPath + suf).c_str()) == INVALID_FILE_ATTRIBUTES,
                  "F5: 强制重建后伴生文件全部清理");
        }
        DescQueryParams qDirty;
        qDirty.search = "dirty_sql_f5";
        DescQueryIdsResult rDirty;
        check(descQueryIds(qDirty, rDirty) && rDirty.ok && rDirty.ids.empty(),
              "F5: 强制重建索引零复用彻底清除旧库逻辑脏数据");
        check(vault::dataChanged() && vault::cacheDetailsMissing(),
              "F5: 索引骨架重建后标记为缺详情而非误报游戏数据变化");

        // 角色在世界内：强制重建索引完成后应自动挂起联动刷新，直接 startRefresh() 且复用刚重载的资源（不再二次重载 ARZ）
        const uint64_t epochAfterRepair = world_resources::resourceEpoch();
        const auto snapBeforeRefresh = lib::snapshot(nullptr);
        s_refreshCreateIdx = 0;
        desc_refresh::startRefresh();
        check(desc_refresh::busy() && world_resources::resourceEpoch() == epochAfterRepair,
              "F5: 强制重建索引在世界内自动联动刷新，且复用已重载资源不重复冻帧");
        // 刷新进行中绝不重置 lib:: 只读快照（消除缩略图 COW），也不把临时属性行塞入 lib::
        desc_refresh::stepRefresh();
        ItemRecord midRec;
        check(lib::snapshot(nullptr).get() == snapBeforeRefresh.get() || !desc_refresh::busy(),
              "P1-1: 刷新期间使用私有暂存区，不逐件破坏 lib:: 只读快照缓存");
        for (int i = 0; i < 5000 && desc_refresh::busy(); ++i) {
            desc_refresh::stepRefresh();
            Sleep(1);
        }
        std::vector<TextLine> rebuiltLines;
        check(!desc_refresh::busy() && !vault::dataChanged() && !vault::cacheDetailsMissing() &&
                  lib::read(it1.id, midRec, true) && midRec.lines.empty() && midRec.name == "Clean" &&
                  descLoadLines(it1.id, rebuiltLines) && !rebuiltLines.empty(),
              "F5/P1-1: 联动刷新完成后同步轻量元数据（内存免常驻 lines），SQLite 恢复完整属性并清除指纹提示");

        // F2: 刷新运行中时，P1 删除装备请求通过 onGameFrame 自动取消刷新并完成删除
        desc_refresh::requestRefresh();
        desc_refresh::startRefresh();
        check(desc_refresh::busy(), "F2: 启动批量刷新");
        vault::requestDelete(it2.id);
        desc_refresh::cancelIfRunning("删除装备");
        vault::processDelete(false);
        check(!desc_refresh::busy() && !lib::contains(it2.id) && lib::contains(it1.id),
              "F2: 删除装备自动中止刷新并成功删除目标装备");

        freeMsvcString(s_emptyMod);
        arz::close();
        storeShutdown();
        game::api() = savedApi;
    }
}

static void testSystemFontResolution(const std::string& root) {
    // 1) 动态获取系统字体目录，包含当前 Windows 真实盘符下的 \Fonts（不硬编码 C:）
    const auto sysDirs = platform::systemFontDirs();
    check(!sysDirs.empty(), "FONT: 动态获取系统字体目录非空");
    wchar_t winDir[MAX_PATH] = {};
    const UINT wlen = GetWindowsDirectoryW(winDir, MAX_PATH);
    if (wlen > 0 && wlen < MAX_PATH) {
        std::wstring expected(winDir, wlen);
        while (!expected.empty() && (expected.back() == L'\\' || expected.back() == L'/')) expected.pop_back();
        expected += L"\\Fonts";
        bool foundWinFonts = false;
        for (const auto& d : sysDirs) {
            if (_wcsicmp(d.c_str(), expected.c_str()) == 0) {
                foundWinFonts = true;
                break;
            }
        }
        check(foundWinFonts, "FONT: 候选目录包含当前 GetWindowsDirectoryW()\\Fonts（适配非 C 盘系统）");
    }

    // 2) 中文路径目录 + 缺 msyh.ttc 回退 simhei.ttf + 坏魔数文件跳过 + 优先级排序
    const std::wstring fontDir = platform::win_utf8::toWide(root) + L"\\非C盘字体目录测试";
    CreateDirectoryW(fontDir.c_str(), nullptr);
    auto writeRaw = [](const std::wstring& path, const std::vector<uint8_t>& bytes) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(h != INVALID_HANDLE_VALUE, "FONT: 写入合成测试字体文件");
        DWORD put = 0;
        check(WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &put, nullptr) && put == bytes.size(),
              "FONT: 写出完整测试字节");
        CloseHandle(h);
    };

    // 构造坏 msyh.ttc（非合法字体头）和合法 simhei.ttf（00 01 00 00 TrueType 魔数 + >100 字节）
    std::vector<uint8_t> badBytes(256, 'X');
    std::vector<uint8_t> goodTtf(256, 0);
    goodTtf[1] = 0x01;  // 00 01 00 00
    writeRaw(fontDir + L"\\msyh.ttc", badBytes);
    writeRaw(fontDir + L"\\simhei.ttf", goodTtf);

    const std::vector<std::wstring> customDirs{fontDir};
    const auto cands = platform::findFontCandidates(
        customDirs, platform::kCjkFontFileNames,
        sizeof(platform::kCjkFontFileNames) / sizeof(platform::kCjkFontFileNames[0]));
    check(cands.size() == 2 &&
              cands[0].find(L"msyh.ttc") != std::wstring::npos &&
              cands[1].find(L"simhei.ttf") != std::wstring::npos,
          "FONT: 字体候选按优先级排列（msyh.ttc 优先于 simhei.ttf）");

    auto allocFn = [](size_t sz) -> void* { return std::malloc(sz); };
    auto freeFn = [](void* p) { std::free(p); };
    size_t sz0 = 0;
    void* buf0 = platform::readFontFileBuffer(cands[0], sz0, allocFn, freeFn);
    check(buf0 == nullptr && sz0 == 0, "FONT: 非法魔数坏字体文件被拒绝并自动跳过");

    size_t sz1 = 0;
    void* buf1 = platform::readFontFileBuffer(cands[1], sz1, allocFn, freeFn);
    check(buf1 != nullptr && sz1 == 256, "FONT: 中文宽路径下的回退字体 simhei.ttf 成功读入内存");
    std::free(buf1);
}

int main(int argc, char** argv) {
    check(argc == 2, "必须提供空的临时测试目录");
    ScopedTestEnv env;
    // 覆盖层启动失败后的清理。不接触游戏，不安装任何真实钩子。
    check(MH_Initialize() == MH_OK, "准备覆盖层启动回滚测试");
    runtime::setHookAvailability(true, true);
    runtime::setCaptureReady(true);
    uninstallHooks();
    check(!runtime::captureReady() && !runtime::groundPickupAvailable() && !runtime::lootFilterAvailable(),
          "启动回滚清空捕获和过滤能力");
    check(MH_Initialize() == MH_OK && MH_Uninitialize() == MH_OK, "回滚后 MinHook 可正常重新初始化");
    testCacheMessages();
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
    testTransmuteIconFallbackAndFrameLoop(argv[1]);
    testPriorityIsolationAndCacheRebuild(argv[1]);
    testSystemFontResolution(argv[1]);
    storeShutdown();
    puts("存档、取回、拾取恢复、ImGui 删除和 WARP 渲染回归通过");
    return 0;
}
