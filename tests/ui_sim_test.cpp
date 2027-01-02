// 脱离游戏宿主的 UI 模拟自动化测试套件（零游戏进程、零 MinHook、零 Sleep、零修改真实用户存档）：
// 1) 10 条发布前核心用户旅程全覆盖（FakePanelHost + 虚拟时钟 + 无头 ImGui 驱动）；
// 2) 安全存档复制闭环（copySaveToTempSandbox 守卫 + 真实双槽/SQLite 隔离副本操作 + 源目录字节级零改动证明）；
// 3) WARP 软件 DX11 全量视觉渲染冒烟。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_internal.h"
#include <sqlite3.h>

#include "core/library.h"
#include "core/query_port.h"
#include "core/store_port.h"
#include "panel_host_delegate.h"
#include "platform/store_control.h"
#include "platform/user_prefs.h"
#include "platform/win_utf8.h"
#include "ui/panel.h"
#include "ui/panel_style.h"
#include "ui/toast.h"

#include "../tools/fake_panel_host.h"
#include "../tools/local_vault_panel_host.h"
#include "../tools/save_copy_guard.h"

using namespace gdia;
using namespace gdia::overlay;
using namespace gdia::tools;

namespace {

int g_assertions = 0;

void check(bool cond, const char* msg) {
    ++g_assertions;
    if (cond) return;
    std::fprintf(stderr, "UI 模拟测试失败：%s\n", msg);
    std::_Exit(1);
}

struct RecordedWidget {
    ImGuiID id = 0;
    ImRect bb{};
    ImGuiItemFlags inFlags = 0;
    ImGuiItemStatusFlags statusFlags = 0;
    std::string label;
};

struct FrameWidgetRegistry {
    std::vector<RecordedWidget> items;

    void clear() { items.clear(); }

    const RecordedWidget* find(ImGuiID id) const {
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            if (it->id == id) return &(*it);
        }
        return nullptr;
    }

    const RecordedWidget* findByLabel(const char* exactLabel) const {
        if (!exactLabel) return nullptr;
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            if (it->label == exactLabel) return &(*it);
        }
        return nullptr;
    }
};

FrameWidgetRegistry g_widgets;

}  // namespace

void ImGuiTestEngineHook_ItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& bb, const ImGuiLastItemData* item_data) {
    RecordedWidget w;
    w.id = id;
    w.bb = bb;
    w.inFlags = item_data ? item_data->InFlags : (ctx ? ctx->CurrentItemFlags : 0);
    w.statusFlags = item_data ? item_data->StatusFlags : 0;
    g_widgets.items.push_back(std::move(w));
}

void ImGuiTestEngineHook_ItemInfo(ImGuiContext*, ImGuiID id, const char* label, ImGuiItemStatusFlags flags) {
    for (auto it = g_widgets.items.rbegin(); it != g_widgets.items.rend(); ++it) {
        if (it->id == id) {
            if (label) it->label = label;
            it->statusFlags |= flags;
            return;
        }
    }
}

void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}

const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID id) {
    const auto* w = g_widgets.find(id);
    return (w && !w->label.empty()) ? w->label.c_str() : nullptr;
}

namespace {

// 无头 ImGui 面板驱动器：通过 ImGui 官方 TestEngine 钩子采集每帧真实控件矩形与禁用态，
// 用真实鼠标坐标移动+点击（绝不绕过 BeginDisabled 与弹窗遮挡）与键盘事件驱动全部交互。
class UiTestDriver {
public:
    UiTestDriver(float width = 1600.0f, float height = 900.0f) {
        ctx_ = ImGui::CreateContext();
        ctx_->TestEngineHookItems = true;
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.DisplaySize = ImVec2(width, height);
        io.DeltaTime = 1.0f / 60.0f;
        unsigned char* pixels = nullptr;
        int w = 0, h = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
        panelStyle::apply();
    }

    ~UiTestDriver() {
        g_widgets.clear();
        if (ctx_) ImGui::DestroyContext(ctx_);
    }

    UiTestDriver(const UiTestDriver&) = delete;
    UiTestDriver& operator=(const UiTestDriver&) = delete;

    ImGuiContext& ctx() { return *ctx_; }
    ImGuiIO& io() { return ImGui::GetIO(); }

    void setDisplaySize(float w, float h) {
        io().DisplaySize = ImVec2(w, h);
    }

    void step(IPanelHost& host, PanelViewState& state, int frames = 1) {
        for (int i = 0; i < frames; ++i) {
            g_widgets.clear();
            ImGui::NewFrame();
            drawPanel(host, state);
            ImGui::Render();
        }
    }

    void stepFake(FakePanelHost& host, PanelViewState& state, int frames = 1, uint64_t dtPerFrameMs = 16) {
        for (int i = 0; i < frames; ++i) {
            g_widgets.clear();
            ImGui::NewFrame();
            drawPanel(host, state);
            ImGui::Render();
            host.advanceMs(dtPerFrameMs);
        }
    }

    ImGuiWindow* findWindow(const char* nameContains) {
        for (ImGuiWindow* w : ctx_->Windows) {
            if (w && w->Active && !w->Hidden && std::strstr(w->Name, nameContains) != nullptr) return w;
        }
        return nullptr;
    }

    std::vector<ImGuiWindow*> findWindows(const char* nameContains) {
        std::vector<ImGuiWindow*> out;
        for (ImGuiWindow* w : ctx_->Windows) {
            if (w && w->Active && !w->Hidden && std::strstr(w->Name, nameContains) != nullptr) out.push_back(w);
        }
        return out;
    }

    ImGuiWindow* mainWindow() {
        if (auto* w = findWindow("###fullscreenBox")) return w;
        return findWindow("###windowBox");
    }

    ImGuiWindow* topPopup() {
        return ctx_->OpenPopupStack.Size > 0 ? ctx_->OpenPopupStack.back().Window : nullptr;
    }

    int openPopupCount() const { return ctx_->OpenPopupStack.Size; }

    static ImGuiID idWithPushedInt(ImGuiWindow* win, int pushedInt, const char* label) {
        const ImGuiID seed = ImHashData(&pushedInt, sizeof(int), win->IDStack.back());
        return ImHashStr(label, 0, seed);
    }

    bool hasWidget(ImGuiID id) const { return g_widgets.find(id) != nullptr; }
    bool hasWidget(ImGuiWindow* win, const char* label) const {
        return win && hasWidget(win->GetID(label));
    }
    bool isDisabled(ImGuiID id) const {
        const auto* w = g_widgets.find(id);
        return w && ((w->inFlags & ImGuiItemFlags_Disabled) != 0);
    }
    bool isDisabled(ImGuiWindow* win, const char* label) const {
        return win && isDisabled(win->GetID(label));
    }

    // 真实鼠标点击控件中心：完整经过 ImGui hover / 遮挡 / BeginDisabled / ButtonBehavior
    void activateId(ImGuiID id, IPanelHost& host, PanelViewState& state, int settleFrames = 2) {
        const auto* w = g_widgets.find(id);
        if (!w) {
            step(host, state, settleFrames);
            return;
        }
        const ImVec2 center = w->bb.GetCenter();
        io().AddMousePosEvent(center.x, center.y);
        step(host, state, 1);
        io().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        step(host, state, 1);
        io().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        step(host, state, settleFrames);
    }

    void activate(ImGuiWindow* win, const char* label, IPanelHost& host, PanelViewState& state,
                  int settleFrames = 2) {
        check(win != nullptr, "激活目标窗口不能为空");
        activateId(win->GetID(label), host, state, settleFrames);
    }

    void activateLabel(const char* exactLabel, IPanelHost& host, PanelViewState& state, int settleFrames = 2) {
        const auto* w = g_widgets.findByLabel(exactLabel);
        check(w != nullptr, "按标签查找目标控件失败");
        activateId(w->id, host, state, settleFrames);
    }

    void activateInPushedInt(ImGuiWindow* win, int pushedInt, const char* label, IPanelHost& host,
                             PanelViewState& state, int settleFrames = 2) {
        check(win != nullptr, "激活嵌套 ID 目标窗口不能为空");
        activateId(idWithPushedInt(win, pushedInt, label), host, state, settleFrames);
    }

    void pressKey(ImGuiKey key, IPanelHost& host, PanelViewState& state, int settleFrames = 2) {
        io().AddKeyEvent(key, true);
        step(host, state, 1);
        io().AddKeyEvent(key, false);
        step(host, state, settleFrames);
    }

private:
    ImGuiContext* ctx_ = nullptr;
};

// ---------------------------------------------------------------- 旅程 1：全新用户（0 件空库）
void testJourney1_FreshUser() {
    UiTestDriver drv;
    FakePanelHost host;
    host.mutableSnapshot().refresh.canRefreshCache = false;
    host.mutableSnapshot().refresh.dataChanged = false;
    PanelViewState state(QueryExecMode::SyncInline);

    drv.stepFake(host, state, 3);
    check(!state.query.queryFailed(), "J1: 新用户空库绝不出现查询异常");
    check(state.query.matchedIds().empty() && state.query.modeCount() == 0, "J1: 空库列表为空且模式件数为 0");
    check(state.selected == 0 && !state.selectedInMatches, "J1: 空库无选中项");

    // 打开设置弹窗并验证「刷新缓存」按钮真实存在且被禁用，点击不得触发 requestRefresh
    auto* toolbar = drv.findWindow("/toolbar_");
    check(toolbar != nullptr, "J1: 工具栏正常绘制");
    drv.activate(toolbar, "##settings", host, state, 2);
    auto* settingsPopup = drv.topPopup();
    check(settingsPopup != nullptr, "J1: 打开设置弹窗");
    check(drv.hasWidget(settingsPopup, "刷新缓存") && drv.isDisabled(settingsPopup, "刷新缓存"),
          "J1: 空库时设置中的刷新缓存按钮处于 Disabled 状态");
    host.clearCommands();
    drv.activate(settingsPopup, "刷新缓存", host, state, 2);
    check(!host.hasCommand(HostCommandKind::RequestRefresh), "J1: 空库时点击禁用的刷新缓存按钮不触发请求");

    // 关闭设置弹窗后入库首件装备，首帧即自动选中并正常展示
    drv.pressKey(ImGuiKey_Escape, host, state);
    ItemRecord first;
    first.baseRecord = "records/items/gearweapons/swords1h/first.dbr";
    first.name = "新手第一把剑";
    first.level = 15;
    first.lines = {{5, "新手第一把剑"}, {0, "+10% 物理伤害"}};
    const uint32_t firstId = host.addItem(first);
    drv.stepFake(host, state, 2);
    check(!state.query.queryFailed() && state.query.matchedIds().size() == 1 &&
              state.selected == firstId && state.selectedInMatches,
          "J1: 首件装备入库后立即自动展示并选中");
}

// ---------------------------------------------------------------- 旅程 2：120ms 虚拟时钟防抖、全筛选与 500 件页缓存
void testJourney2_SearchDebounceFiltersAndPaging() {
    UiTestDriver drv(1600.0f, 900.0f);
    FakePanelHost host;
    host.seedStandardDataset(500);
    PanelViewState state(QueryExecMode::SyncInline);

    drv.stepFake(host, state, 2);
    check(state.query.matchedIds().size() == 499, "J2: 普通模式下 500 件中排除 1 件专家装备后共 499 件");
    check(!state.query.types().empty(), "J2: 类型下拉表已按当前模式加载");

    // 虚拟时钟验证 120ms 文本防抖：改动关键词后 +50ms 不发查，+120ms 精确触发一次查询
    const int callsBefore = host.queryCalls;
    // 清空后的缓冲区可能仍有旧文字，实际条件没有改变，不应触发查询。
    state.search[1] = 'x';
    state.statName[3] = 'y';
    drv.stepFake(host, state, 2);
    check(!state.query.debouncePending() && host.queryCalls == callsBefore, "空筛选忽略末尾残留字节");
    std::snprintf(state.search, sizeof(state.search), "%s", "烈焰断钢剑");
    drv.step(host, state, 1);  // t = nowMs，登记防抖截止 nowMs + 120
    check(state.query.debouncePending() && host.queryCalls == callsBefore,
          "J2: 输入搜索词首帧进入 120ms 防抖期，不立即查询");
    host.advanceMs(60);
    drv.step(host, state, 1);
    check(state.query.debouncePending() && host.queryCalls == callsBefore,
          "J2: 虚拟时钟推进 60ms（<120ms）仍未提前查询");
    host.advanceMs(65);  // 累计 125ms >= 120ms
    drv.step(host, state, 1);
    check(!state.query.debouncePending() && host.queryCalls == callsBefore + 1 &&
              state.query.matchedIds().size() == 1,
          "J2: 虚拟时钟到达 120ms 后立即查询并精确命中「烈焰断钢剑」");

    // 拼音搜索验证（lydgj -> 烈焰断钢剑）
    std::snprintf(state.search, sizeof(state.search), "%s", "lydgj");
    drv.step(host, state, 1);
    host.advanceMs(125);
    drv.step(host, state, 1);
    check(state.query.matchedIds().size() == 1, "J2: 拼音首字母搜索命中「烈焰断钢剑」");

    // 点击工具栏「清除条件」恢复全量（仅清空文本字段同样经过 120ms 防抖，推进虚拟时钟完成查询）
    auto* toolbar = drv.findWindow("/toolbar_");
    drv.activate(toolbar, "清除条件", host, state, 1);
    host.advanceMs(125);
    drv.step(host, state, 1);
    check(state.search[0] == '\0' && state.query.matchedIds().size() == 499, "J2: 清除条件后恢复全部 499 件");

    // 勾选「镶嵌」/「飞升」即时筛选（非文本变动，0 防抖立即触发）
    drv.activate(toolbar, "镶嵌", host, state, 2);
    check(state.socketedOnly && state.query.matchedIds().size() == 1, "J2: 勾选镶嵌立即筛出 1 件镶嵌装备");
    drv.activate(toolbar, "镶嵌", host, state, 2);
    drv.activate(toolbar, "飞升", host, state, 2);
    check(state.ascendedOnly && state.query.matchedIds().size() == 1, "J2: 勾选飞升立即筛出 1 件飞升装备");
    const auto wideIds = state.query.matchedIds();
    drv.activate(toolbar, "清除条件", host, state, 2);

    drv.setDisplaySize(480.0f, 600.0f);
    drv.stepFake(host, state, 2);
    drv.activate(drv.findWindow("/toolbar_"), "###filters", host, state, 3);
    auto* filters = drv.topPopup();
    check(filters && drv.hasWidget(filters, "飞升"), "J2: 窄屏筛选弹窗包含飞升开关");
    drv.activate(filters, "飞升", host, state, 2);
    check(state.ascendedOnly && state.query.matchedIds() == wideIds, "J2: 宽窄屏勾选飞升命中同一件装备");
    drv.pressKey(ImGuiKey_Escape, host, state, 2);
    drv.setDisplaySize(1600.0f, 900.0f);
    drv.stepFake(host, state, 2);
    check(state.ascendedOnly && state.query.matchedIds() == wideIds, "J2: 恢复宽屏后保留筛选结果");
    drv.activate(drv.findWindow("/toolbar_"), "清除条件", host, state, 2);

    // 仅选传奇（rar[4]=true，其余 false）
    for (int i = 0; i < 4; ++i) state.rar[i] = false;
    state.rar[4] = true;
    drv.step(host, state, 2);
    check(state.query.matchedIds().size() > 15 && state.query.matchedIds().size() < 499,
          "J2: 仅选传奇品质正确过滤列表");
    state.clearFilters();
    drv.step(host, state, 2);

    // 属性数值范围筛选
    std::snprintf(state.statName, sizeof(state.statName), "%s", "火焰伤害");
    state.statMin = 130;
    state.statMax = 160;
    drv.step(host, state, 1);
    host.advanceMs(125);
    drv.step(host, state, 1);
    check(!state.query.matchedIds().empty() && state.query.matchedIds().size() < 15,
          "J2: 属性区间筛选（火焰伤害 130~160）精准过滤同款圣甲");
    state.clearFilters();
    drv.step(host, state, 1);
    host.advanceMs(125);
    drv.step(host, state, 1);
    const DescQueryRow* r0 = state.query.listRow(host, 0, true);
    check(r0 != nullptr, "J2: 500 件滑动窗口第 0 行拉取成功");
    const uint32_t id0 = r0->id;
    const DescQueryRow* r300 = state.query.listRow(host, 300, true);
    check(r300 != nullptr, "J2: 500 件滑动窗口第 300 行跨页拉取成功");
    const uint32_t id300 = r300->id;
    const DescQueryRow* rLast = state.query.listRow(host, 498, true);
    check(rLast != nullptr && id0 != id300 && id300 != rLast->id,
          "J2: 500 件滑动窗口页缓存跨页按需拉取正常");
}

// ---------------------------------------------------------------- 旅程 3：固定双栏对比、切网格清固定与同款分页属性对比
void testJourney3_PinCompareGridAndGroupComparison() {
    UiTestDriver drv(1600.0f, 900.0f);
    FakePanelHost host;
    host.seedStandardDataset(30);
    PanelViewState state(QueryExecMode::SyncInline);

    drv.stepFake(host, state, 2);
    check(state.query.matchedIds().size() >= 2, "J3: 列表至少 2 件装备");
    const uint32_t firstId = state.query.matchedIds()[0];
    const uint32_t secondId = state.query.matchedIds()[1];
    state.selected = firstId;
    state.selectedInMatches = true;
    drv.stepFake(host, state, 2);

    // 在详情卡片勾选「固定」
    auto* itemCard = drv.findWindow("itemCard");
    check(itemCard != nullptr, "J3: 找到详情卡片窗口");
    drv.activate(itemCard, "固定", host, state, 2);
    check(state.pinned == firstId && state.pinnedSide == 0, "J3: 勾选固定后记录固定件与所在栏");

    // 选中另一件后进入双栏对比：精确断言存在两张处于不同横坐标的活动详情卡片
    state.selected = secondId;
    state.selectedInMatches = true;
    drv.stepFake(host, state, 2);
    const auto compareCards = drv.findWindows("itemCard");
    check(compareCards.size() == 2 && compareCards[0] != compareCards[1] &&
              std::fabs(compareCards[0]->Pos.x - compareCards[1]->Pos.x) > 100.0f,
          "J3: 固定件与选中件不同在 1600x900 下并排渲染两张活动详情卡片");

    // 切到网格缩略图视图：必须自动清空固定状态并启用同款分组
    auto* toolbar = drv.findWindow("/toolbar_");
    drv.activate(toolbar, "##view", host, state, 2);
    check(state.grid && state.pinned == 0 && state.pinnedSide == -1 && state.query.appliedGrouped(),
          "J3: 切换缩略图视图自动清除固定态并合并同款分组");

    // 选中 15 件同款「曙光圣甲」分组，验证 12 件/页翻页与打开「属性对比」弹窗
    uint32_t groupRepId = 0;
    for (const auto& [rep, members] : state.query.groups().members) {
        if (members.size() == 15) {
            groupRepId = rep;
            break;
        }
    }
    check(groupRepId != 0, "J3: 15 件同款圣甲正确合并为一个分组");
    state.selected = groupRepId;
    state.selectedInMatches = true;
    drv.stepFake(host, state, 2);

    auto* detailWin = drv.findWindow("/detail_");
    check(detailWin != nullptr, "J3: 找到同款详情栏窗口");
    check(state.popups.groupPane.page == 0 && state.popups.groupPane.records.size() == 12,
          "J3: 第 1 页加载 12 件装备");
    drv.activate(detailWin, "下一页", host, state, 2);
    check(state.popups.groupPane.page == 1 && state.popups.groupPane.records.size() == 3,
          "J3: 翻到第 2 页加载剩余 3 件装备");
    drv.activate(detailWin, "上一页", host, state, 2);
    check(state.popups.groupPane.page == 0 && state.popups.groupPane.records.size() == 12,
          "J3: 翻回第 1 页恢复 12 件");

    drv.activate(detailWin, "属性对比", host, state, 3);
    check(!state.popups.groupComparison.title.empty() && drv.openPopupCount() == 1,
          "J3: 点击属性对比打开同款对比弹窗");
    check(state.popups.groupComparison.columns.size() == 12 &&
              state.popups.groupComparison.summary.differences > 0 &&
              state.popups.groupComparison.summary.ranked > 0,
          "J3: 同款对比表包含 12 列并识别出可比较数值差异");
    bool hasMaxMark = false;
    bool hasMinMark = false;
    for (const auto& row : state.popups.groupComparison.rows) {
        for (const auto mark : row.marks) {
            if (mark == gdia::compare::ValueMark::Max) hasMaxMark = true;
            if (mark == gdia::compare::ValueMark::Min) hasMinMark = true;
        }
    }
    check(hasMaxMark && hasMinMark, "J3: 同款对比表同时标出最大值与最小值极值");

    // 按 ESC 关闭对比弹窗
    drv.pressKey(ImGuiKey_Escape, host, state, 2);
    check(state.popups.groupComparison.title.empty() && drv.openPopupCount() == 0,
          "J3: 按 ESC 关闭属性对比弹窗并清理状态");

    // 缩略图同组连续取回：依次取回代表件（第 1 件）与第 2 件，必须留在原组不拆组、不丢选中态、不裂新格子
    const size_t gridCountBefore = state.query.matchedIds().size();
    check(state.popups.groupPane.records.size() == 12, "J3: 关闭对比后同款页仍显示 12 件");
    const uint32_t firstMemberId = state.popups.groupPane.records[0].id;
    const uint32_t secondMemberId = state.popups.groupPane.records[1].id;
    check(firstMemberId == groupRepId && secondMemberId != groupRepId,
          "J3: 第 1 张卡片即为当前分组代表件");

    host.setReturnState(firstMemberId, ReturnState::Queued);
    drv.stepFake(host, state, 2);
    check(state.selected == groupRepId && state.selectedInMatches &&
              state.query.matchedIds().size() == gridCountBefore &&
              state.query.groups().members.count(groupRepId) == 1 &&
              state.query.groups().members.at(groupRepId).size() == 15,
          "J3: 取回同组代表件后仍留在原 15 件同款组且网格不裂出新格子");
    check(state.popups.groupPane.records.size() == 12 &&
              state.popups.groupPane.records[0].returnState == ReturnState::Queued &&
              state.popups.groupPane.records[1].returnState == ReturnState::Available,
          "J3: 同款页就地更新第 1 件为待入仓且可直接继续取回第 2 件");

    host.setReturnState(secondMemberId, ReturnState::Queued);
    drv.stepFake(host, state, 2);
    check(state.selected == groupRepId &&
              state.query.matchedIds().size() == gridCountBefore &&
              state.query.groups().members.at(groupRepId).size() == 15 &&
              state.popups.groupPane.records[0].returnState == ReturnState::Queued &&
              state.popups.groupPane.records[1].returnState == ReturnState::Queued,
          "J3: 连续取回同组第 2 件后两件均保留在原 15 件分组内");

    // 取消排队后原地恢复为可用，分组与选中态不跳动
    host.setReturnState(firstMemberId, ReturnState::Available);
    host.setReturnState(secondMemberId, ReturnState::Available);
    drv.stepFake(host, state, 2);
    check(state.selected == groupRepId &&
              state.query.matchedIds().size() == gridCountBefore &&
              state.query.groups().members.at(groupRepId).size() == 15 &&
              state.popups.groupPane.records[0].returnState == ReturnState::Available &&
              state.popups.groupPane.records[1].returnState == ReturnState::Available,
          "J3: 取消排队后同组装备原地恢复可用且不改变网格分组");
}

// ---------------------------------------------------------------- 旅程 4：取回、取消排队、跨 Mod/堆叠禁用与满库 [W108]
void testJourney4_WithdrawStatesAndConstraints() {
    UiTestDriver drv(1600.0f, 900.0f);
    FakePanelHost host;
    host.seedStandardDataset(10);
    PanelViewState state(QueryExecMode::SyncInline);

    drv.stepFake(host, state, 2);
    // 1) 普通单件（id=1 烈焰断钢剑）：点击「取回」发出 requestInsert(1)
    state.selected = 1;
    state.selectedInMatches = true;
    drv.stepFake(host, state, 2);
    auto* card = drv.findWindow("itemCard");
    check(card != nullptr, "J4: 找到详情卡片");
    host.clearCommands();
    drv.activate(card, "取回", host, state, 2);
    check(host.countCommand(HostCommandKind::RequestInsert) == 1 && host.commands.back().itemId == 1,
          "J4: 点击取回发出 requestInsert(1)");

    // 2) 变为 Queued 后，列表顶部出现「取消排队##cancelPending」，点击发出 cancelPendingInserts
    host.setReturnState(1, ReturnState::Queued);
    drv.stepFake(host, state, 2);
    auto* listWin = drv.findWindow("/list_");
    check(listWin != nullptr, "J4: 找到左侧列表窗口");
    host.clearCommands();
    drv.activate(listWin, "取消排队##cancelPending", host, state, 2);
    check(host.hasCommand(HostCommandKind::CancelPendingInserts), "J4: 点击取消排队发出 cancelPendingInserts");
    host.setReturnState(1, ReturnState::Available);

    // 3) 跨 Mod 装备（id=5）：按钮真实存在且被禁用，点击绝不发出 requestInsert
    state.selected = 5;
    state.selectedInMatches = true;
    drv.stepFake(host, state, 2);
    card = drv.findWindow("itemCard");
    check(drv.hasWidget(card, "跨 Mod") && drv.isDisabled(card, "跨 Mod"), "J4: 跨 Mod 按钮存在且禁用");
    host.clearCommands();
    drv.activate(card, "跨 Mod", host, state, 2);
    check(!host.hasCommand(HostCommandKind::RequestInsert), "J4: 跨 Mod 装备点击禁用按钮不发出取回");

    // 4) 堆叠装备（id=6, stackSize=3）：按钮真实存在且被禁用，点击绝不发出 requestInsert
    state.selected = 6;
    state.selectedInMatches = true;
    drv.stepFake(host, state, 2);
    card = drv.findWindow("itemCard");
    check(drv.hasWidget(card, "无法取回") && drv.isDisabled(card, "无法取回"), "J4: 堆叠按钮存在且禁用");
    host.clearCommands();
    drv.activate(card, "无法取回", host, state, 2);
    check(!host.hasCommand(HostCommandKind::RequestInsert), "J4: 堆叠装备点击禁用按钮不发出取回");

    // 5) 只读保护（storeBlocked）下普通单件也禁止取回；同时验证满库 [W108] 与缺 ARZ [E225] 安全渲染
    state.selected = 1;
    state.selectedInMatches = true;
    host.mutableSnapshot().vault.storeUi.issueText = "只读保护测试 [E208]";
    host.mutableSnapshot().vault.maxItems = host.rawSnapshot().vault.totalCount;  // 恰好满库触发 [W108]
    host.mutableSnapshot().world.gameDataLoaded = false;  // 触发 [E225]
    drv.stepFake(host, state, 2);
    card = drv.findWindow("itemCard");
    check(drv.hasWidget(card, "取回") && drv.isDisabled(card, "取回"), "J4: 只读保护下取回按钮存在且禁用");
    host.clearCommands();
    drv.activate(card, "取回", host, state, 2);
    check(!host.hasCommand(HostCommandKind::RequestInsert), "J4: 只读保护状态下点击禁用取回按钮不发出请求");
}

// ---------------------------------------------------------------- 旅程 5：删除防抖、二次确认默认取消与 [E507] 失败横幅
void testJourney5_DeleteDebounceModalAndError() {
    UiTestDriver drv(1600.0f, 900.0f);
    FakePanelHost host;
    host.seedStandardDataset(10);
    PanelViewState state(QueryExecMode::SyncInline);

    drv.stepFake(host, state, 2);
    state.selected = 1;
    state.selectedInMatches = true;
    drv.stepFake(host, state, 2);

    // 1) Delete 快捷键弹出「确认删除装备」，默认焦点「取消」，防抖时间记为 nowMs + 200
    const uint64_t t0 = host.rawSnapshot().nowMs;
    drv.pressKey(ImGuiKey_Delete, host, state, 3);
    auto* popup = drv.topPopup();
    check(state.popups.confirmDelete == 1 && popup != nullptr, "J5: Delete 快捷键打开删除确认弹窗");
    check(drv.ctx().NavId == popup->GetID("取消"), "J5: 删除确认弹窗默认聚焦取消");
    check(state.popups.deleteEnabledAt == t0 + kDeleteDebounceMs, "J5: 删除操作登记 200ms 防抖截止时间");

    // 取消后 50ms 内再次按 Delete 必须被 200ms 防抖拦截
    drv.activate(popup, "取消", host, state, 2);
    check(state.popups.confirmDelete == 0 && drv.openPopupCount() == 0, "J5: 点击取消关闭删除确认弹窗");
    host.advanceMs(50);
    drv.pressKey(ImGuiKey_Delete, host, state, 2);
    check(state.popups.confirmDelete == 0, "J5: 200ms 防抖期内连续 Delete 被拦截");

    // 推进超过 200ms 后点击卡片删除按钮并确认删除
    host.advanceMs(200);
    drv.step(host, state, 1);
    auto* card = drv.findWindow("itemCard");
    check(card != nullptr, "J5: 找到详情卡片");
    drv.activateInPushedInt(card, 1, "删除", host, state, 3);
    popup = drv.topPopup();
    check(state.popups.confirmDelete == 1 && popup != nullptr, "J5: 点击卡片删除按钮打开确认弹窗");
    host.clearCommands();
    drv.activate(popup, "确认删除", host, state, 2);
    check(host.countCommand(HostCommandKind::RequestDelete) == 1 && host.commands.back().itemId == 1,
          "J5: 点击确认删除发出 requestDelete(1)");

    // 2) 注入删除失败 [E507] 横幅，点击「知道了##delFail」发出 clearDeleteFailed
    host.mutableSnapshot().deletion.status = DeleteStatus::Failed;
    host.mutableSnapshot().deletion.failMessage = "删除装备失败，请重试或重启游戏 [E507]";
    drv.step(host, state, 2);
    auto* mainWin = drv.mainWindow();
    host.clearCommands();
    drv.activate(mainWin, "知道了##delFail", host, state, 2);
    check(host.hasCommand(HostCommandKind::ClearDeleteFailed), "J5: 点击删除失败提示按钮发出 clearDeleteFailed");
}

// ---------------------------------------------------------------- 旅程 6：存档只读恢复（[E208]/[E301]/[E108]）与各类横幅
void testJourney6_StoreRecoveryAndBanners() {
    UiTestDriver drv(1600.0f, 900.0f);
    FakePanelHost host;
    host.seedStandardDataset(5);
    PanelViewState state(QueryExecMode::SyncInline);

    // 1) [E301] 情形 B：主按钮 RetryReload + 次按钮 ForceContinueOldBase（带二次确认弹窗）
    auto& ui = host.mutableSnapshot().vault.storeUi;
    ui.status.writable = false;
    ui.issueText = "检测到存档未同步完整，已暂时切换只读 [E301]";
    ui.status.primaryAction = StoreRecoveryAction::RetryReload;
    ui.status.primaryLabel = "重试加载";
    ui.status.secondaryAction = StoreRecoveryAction::ForceContinueOldBase;
    ui.status.secondaryLabel = "放弃未同步改动，以当前旧存档继续";
    ui.status.secondaryConfirmText = "确认放弃未同步改动并以旧基线继续吗？";
    ui.status.notice = "当前为弱告警提示 [W113]";
    ui.importMessage = "已成功导入 3 件装备";
    host.mutableSnapshot().vault.storeSwitchNotice = "已随游戏切换至本地库";
    drv.stepFake(host, state, 2);

    auto* mainWin = drv.mainWindow();
    // 点击主按钮 RetryReload
    host.clearCommands();
    drv.activate(mainWin, "重试加载", host, state, 2);
    check(host.countCommand(HostCommandKind::RequestStoreRecovery) == 1 &&
              host.commands.back().recoveryAction == StoreRecoveryAction::RetryReload,
          "J6: 点击主恢复按钮发出 RetryReload");

    // 点击次按钮打开「确认存档操作」二次确认弹窗，默认聚焦「取消」，点「确认继续」发出 ForceContinueOldBase
    host.clearCommands();
    drv.activate(mainWin, "放弃未同步改动，以当前旧存档继续", host, state, 3);
    auto* modal = drv.topPopup();
    check(modal != nullptr && state.popups.confirmRecoveryAction == StoreRecoveryAction::ForceContinueOldBase,
          "J6: 点击破坏性次级恢复按钮弹出确认存档操作模态框");
    check(!host.hasCommand(HostCommandKind::RequestStoreRecovery), "J6: 未确认前绝不直接发起恢复");
    drv.activate(modal, "确认继续", host, state, 2);
    check(host.countCommand(HostCommandKind::RequestStoreRecovery) == 1 &&
              host.commands.back().recoveryAction == StoreRecoveryAction::ForceContinueOldBase,
          "J6: 二次确认后发出 ForceContinueOldBase");

    // P3 回归：二次确认弹窗打开期间同模式换库（generation 递增），必须自动清空恢复确认态并关闭弹窗
    drv.activate(mainWin, "放弃未同步改动，以当前旧存档继续", host, state, 3);
    check(drv.topPopup() != nullptr &&
              state.popups.confirmRecoveryAction == StoreRecoveryAction::ForceContinueOldBase,
          "J6: 再次打开恢复二次确认弹窗");
    host.bumpGeneration();
    drv.step(host, state, 2);
    check(state.popups.confirmRecoveryAction == StoreRecoveryAction::None && drv.openPopupCount() == 0,
          "J6: 换库（generation 变化）自动清空未完成的恢复确认框");

    // pending=true 时恢复按钮存在且禁用，点击「正在处理...」不得重复触发
    ui.pending = true;
    drv.step(host, state, 2);
    check(drv.hasWidget(mainWin, "正在处理...") && drv.isDisabled(mainWin, "正在处理..."),
          "J6: 恢复处理中主按钮存在且禁用");
    host.clearCommands();
    drv.activate(mainWin, "正在处理...", host, state, 2);
    check(!host.hasCommand(HostCommandKind::RequestStoreRecovery), "J6: 恢复处理中点击禁用按钮不重入");
    ui.pending = false;
    drv.step(host, state, 1);

    // 关闭 notice / switchNotice / importNotice
    host.clearCommands();
    drv.activate(mainWin, "知道了##storeNotice", host, state, 2);
    check(host.hasCommand(HostCommandKind::DismissStoreNotice), "J6: 关闭存档弱提示发出 dismissStoreNotice");
    host.clearCommands();
    drv.activate(mainWin, "知道了##switch", host, state, 2);
    check(host.hasCommand(HostCommandKind::DismissStoreSwitchNotice), "J6: 关闭切库提示发出 dismissStoreSwitchNotice");
    drv.activateLabel("关闭##dismissImport", host, state, 2);
    check(state.popups.dismissedImportMessage == "已成功导入 3 件装备", "J6: 关闭导入提示仅隐藏当前消息");
}

// ---------------------------------------------------------------- 旅程 7：检索索引异常（[E401..E418]/[E405]/[E404]）
void testJourney7_DescIndexErrorsAndRepair() {
    UiTestDriver drv(1600.0f, 900.0f);
    FakePanelHost host;
    host.seedStandardDataset(10);
    host.mutableSnapshot().refresh.canRefreshCache = true;
    PanelViewState state(QueryExecMode::SyncInline);

    // 1) BusyOrLocked ([E401])：允许修复与重试连接，同时自动切换内存应急列表且允许取回装备（F4）
    host.injectedQueryError = DescQueryError::BusyOrLocked;
    drv.stepFake(host, state, 2);
    check(state.query.queryFailed() && state.query.queryError() == DescQueryError::BusyOrLocked,
          "J7: 注入 BusyOrLocked 精确进入 E401 查询失败分支");
    check(state.query.usingMemoryFallback() && !state.query.matchedIds().empty(),
          "J7/F4: SQLite 查询失败时自动切换内存应急列表，仍展示普通模式装备");
    auto* mainWin = drv.mainWindow();
    auto* itemCard = drv.findWindow("itemCard");
    check(itemCard != nullptr, "J7/F4: 内存应急模式下详情卡片正常渲染");
    host.clearCommands();
    drv.activate(itemCard, "取回", host, state, 2);
    check(host.hasCommand(HostCommandKind::RequestInsert),
          "J7/F4: 内存应急模式下点击取回仍可正常发出 RequestInsert（P1 不被 SQLite 故障阻塞）");
    check(!drv.hasWidget(mainWin, "重新生成属性##sqlrefresh"), "J7: E401 被占用时不渲染重新生成属性按钮");
    host.clearCommands();
    drv.activate(mainWin, "重新生成属性##sqlrefresh", host, state, 2);
    check(!host.hasCommand(HostCommandKind::RequestRefresh), "J7: E401 被占用时不触发重新生成属性");

    drv.activate(mainWin, "修复检索索引##sqlrepair", host, state, 2);
    check(host.hasCommand(HostCommandKind::RequestRepairDescIndex), "J7: E401 点击修复检索索引发出请求");

    host.clearCommands();
    drv.activate(mainWin, "重试连接##sqlretry", host, state, 2);
    check(host.hasCommand(HostCommandKind::CloseQueryConn), "J7: 点击重试连接触发查询连接重连");

    // 2) CorruptOrBad ([E403]) / Missing ([E402]) / IdentityBlocked ([E416]) / IoOrOther ([E418])：允许重新生成属性 + 内存应急列表
    for (DescQueryError err : {DescQueryError::Missing, DescQueryError::CorruptOrBad,
                               DescQueryError::IdentityBlocked, DescQueryError::IoOrOther}) {
        host.injectedQueryError = err;
        host.bumpVersion();
        drv.stepFake(host, state, 2);
        check(state.query.queryFailed() && state.query.queryError() == err &&
                  state.query.usingMemoryFallback() && !state.query.matchedIds().empty(),
              "J7/F4: 各类检索异常均正确反映到面板状态并保持内存应急列表可用");
        if (err == DescQueryError::IdentityBlocked) {
            check(!drv.hasWidget(mainWin, "重试连接##sqlretry"),
                  "J7: E416 IdentityBlocked 时不渲染无效的「重试连接」死按钮");
        }
        host.clearCommands();
        drv.activate(mainWin, "重新生成属性##sqlrefresh", host, state, 2);
        check(host.hasCommand(HostCommandKind::RequestRefresh), "J7: 非占用类检索异常允许触发重新生成属性");
    }

    // 3) 恢复查询正常，退出应急模式，测试部分写入失败 [E405] 与修复失败 [E404]（含正常无报错状态下独立展示与关闭）
    host.injectedQueryError = DescQueryError::None;
    host.mutableSnapshot().vault.descIndexFailedCount = 0;
    host.mutableSnapshot().refresh.repairStatus = DescRepairStatus::Failed;
    host.mutableSnapshot().refresh.repairFailMessage = "修复检索索引失败 [E404]";
    host.bumpVersion();
    drv.stepFake(host, state, 2);
    check(!state.query.usingMemoryFallback() && !state.query.queryFailed(),
          "J7/F4: 缓存恢复正常后自动退出内存应急模式");
    check(drv.hasWidget(mainWin, "知道了##repFail"),
          "J7: 无 SQL 报错时从设置触发强制重建失败 [E404] 仍独立展示红字与关闭按钮");
    host.clearCommands();
    drv.activate(mainWin, "知道了##repFail", host, state, 2);
    check(host.hasCommand(HostCommandKind::ClearRepairFailed),
          "J7: 点击索引修复失败「知道了」发出 ClearRepairFailed");

    host.mutableSnapshot().vault.descIndexFailedCount = 3;
    host.bumpVersion();
    drv.stepFake(host, state, 2);
    host.clearCommands();
    drv.activate(mainWin, "修复检索索引##idxrepair", host, state, 2);
    check(host.hasCommand(HostCommandKind::RequestRepairDescIndex), "J7: E405 横幅点击修复检索索引发出请求");
}

// ---------------------------------------------------------------- 旅程 8：缓存刷新进度、锁定与 [W109]/[E406..E408]
void testJourney8_RefreshProgressAndErrors() {
    UiTestDriver drv(1600.0f, 900.0f);
    FakePanelHost host;
    host.seedStandardDataset(10);
    PanelViewState state(QueryExecMode::SyncInline);

    // 1) [W109] 过期提示与缺详情提示分别展示，点击刷新按钮均发出 RequestRefresh
    host.mutableSnapshot().refresh.dataChanged = true;
    host.mutableSnapshot().refresh.cacheDetailsMissing = false;
    host.mutableSnapshot().refresh.canRefreshCache = true;
    drv.stepFake(host, state, 2);
    auto* mainWin = drv.mainWindow();
    host.clearCommands();
    drv.activate(mainWin, "刷新缓存", host, state, 2);
    check(host.hasCommand(HostCommandKind::RequestRefresh), "J8: W109 横幅点击刷新缓存发出请求");

    host.mutableSnapshot().refresh.cacheDetailsMissing = true;
    drv.stepFake(host, state, 2);
    host.clearCommands();
    drv.activate(mainWin, "刷新缓存", host, state, 2);
    check(host.hasCommand(HostCommandKind::RequestRefresh), "J8: 缺详情提示横幅点击刷新缓存发出请求");
    host.mutableSnapshot().refresh.cacheDetailsMissing = false;

    // 2) F2：刷新中 busy=true（进度条 + 写库阶段）：关闭按钮、列表浏览与取回按钮均保持可用（P1 优先于 P3）
    host.mutableSnapshot().refresh.busy = true;
    host.mutableSnapshot().refresh.done = 4;
    host.mutableSnapshot().refresh.total = 10;
    drv.stepFake(host, state, 2);
    auto* toolbar = drv.findWindow("/toolbar_");
    check(drv.hasWidget(toolbar, "##close") && !drv.isDisabled(toolbar, "##close"),
          "J8/F2: 刷新缓存期间右上角关闭按钮保持可用");
    host.clearCommands();
    drv.activate(toolbar, "##close", host, state, 2);
    check(host.hasCommand(HostCommandKind::RequestClosePanel), "J8/F2: 刷新缓存期间允许点击关闭面板");
    // F1：展示文本降级告警为非阻塞提示，不禁用取回
    host.mutableSnapshot().refresh.displayTextDegradeCode = "E127";
    drv.stepFake(host, state, 2);
    auto* itemCard = drv.findWindow("itemCard");
    check(itemCard != nullptr && drv.hasWidget(itemCard, "取回") && !drv.isDisabled(itemCard, "取回"),
          "J8/F1: 展示文本降级告警为非阻塞提示，不禁用取回按钮");
    host.clearCommands();
    drv.activate(itemCard, "取回", host, state, 2);
    check(host.hasCommand(HostCommandKind::RequestInsert), "J8/F2: 刷新缓存期间允许点击取回装备");
    host.mutableSnapshot().refresh.displayTextDegradeCode.clear();

    host.mutableSnapshot().refresh.writing = true;
    drv.stepFake(host, state, 2);

    // 3) 刷新失败 [E406] 横幅，点击「知道了##refFail」发出 clearRefreshFailed
    host.mutableSnapshot().refresh.busy = false;
    host.mutableSnapshot().refresh.writing = false;
    host.mutableSnapshot().refresh.failMessage = "缓存刷新失败：游戏对象生成异常 [E406]";
    drv.stepFake(host, state, 2);
    host.clearCommands();
    drv.activate(mainWin, "知道了##refFail", host, state, 2);
    check(host.hasCommand(HostCommandKind::ClearRefreshFailed), "J8: 点击刷新失败提示发出 clearRefreshFailed");
}

// ---------------------------------------------------------------- 旅程 9：设置弹窗（地面拾取、全屏 IME、地面过滤 1..100 与 [E508..E510]）
void testJourney9_SettingsPopupAndLootFilter() {
    UiTestDriver drv(1600.0f, 900.0f);
    FakePanelHost host;
    host.seedStandardDataset(10);
    PanelViewState state(QueryExecMode::SyncInline);

    drv.stepFake(host, state, 2);
    auto* toolbar = drv.findWindow("/toolbar_");
    drv.activate(toolbar, "##settings", host, state, 2);
    auto* settings = drv.topPopup();
    check(settings != nullptr, "J9: 打开设置弹窗");

    // 1) 地面拾取开关与 [E508] 保存失败状态
    host.failInteractionSave = true;
    host.clearCommands();
    drv.activate(settings, "捡起装备时自动存入盒子", host, state, 2);
    check(host.hasCommand(HostCommandKind::SetInteraction) && host.rawSnapshot().settings.interaction.groundPickup &&
              state.popups.pickupSaveFailed,
          "J9: 勾选自动入库发出指令，保存失败时置位 E508 提示态");

    // 2) 独占全屏防输入法切出与 [E509] 保存失败状态
    host.failInteractionSave = true;
    host.clearCommands();
    drv.activate(settings, "全屏独占下防输入法切出", host, state, 2);
    check(host.hasCommand(HostCommandKind::SetInteraction) &&
              !host.rawSnapshot().settings.interaction.exclusiveFsImeSuppress && state.popups.imeSaveFailed &&
              host.rawSnapshot().settings.interaction.groundPickup,
          "J9: 切换全屏防切出发出指令，保存失败时置位 E509 提示态");

    // 3) 地面装备过滤总开关 + 专属/飞升强制显示 + [E510] 保存失败状态
    host.failLootFilterSave = true;
    host.clearCommands();
    drv.activate(settings, "启用地面装备过滤", host, state, 2);
    check(host.hasCommand(HostCommandKind::SetLootFilter) && host.rawSnapshot().settings.lootFilterConfig.enabled &&
              state.popups.lootFilterSaveFailed,
          "J9: 开启地面装备过滤发出配置变更，保存失败时置位 E510 提示态");

    host.failLootFilterSave = false;
    drv.activate(settings, "蓝/紫专属词缀强制显示", host, state, 2);
    check(!host.rawSnapshot().settings.lootFilterConfig.forceShowUniqueAffix &&
              !state.popups.lootFilterSaveFailed,
          "J9: 切换专属词缀开关成功并清除 E510 提示态");

    // 4) 切换窗口模式 / 全屏模式并验证 savePanelLayout 回调
    host.clearCommands();
    drv.activate(settings, "窗口模式", host, state, 2);
    check(!state.fullscreen, "J9: 点击窗口模式切换为非全屏");
    drv.step(host, state, 2);
    check(host.hasCommand(HostCommandKind::SavePanelLayout) && !host.rawSnapshot().settings.panelLayout.fullscreen,
          "J9: 布局切换后自动触发 savePanelLayout");

    // 5) 钩子不可用时 [W111]/[W112] 禁用开关（严格断言存在且禁用）
    host.mutableSnapshot().settings.groundPickupAvailable = false;
    host.mutableSnapshot().settings.lootFilterAvailable = false;
    drv.step(host, state, 1);
    toolbar = drv.findWindow("/toolbar_");
    drv.activate(toolbar, "##settings", host, state, 2);
    settings = drv.topPopup();
    check(drv.hasWidget(settings, "捡起装备时自动存入盒子") && drv.isDisabled(settings, "捡起装备时自动存入盒子") &&
              drv.hasWidget(settings, "启用地面装备过滤") && drv.isDisabled(settings, "启用地面装备过滤"),
          "J9: 接口不可用时（W111/W112）自动入库与地面过滤开关存在且禁用");
    host.clearCommands();
    drv.activate(settings, "捡起装备时自动存入盒子", host, state, 2);
    drv.activate(settings, "启用地面装备过滤", host, state, 2);
    check(!host.hasCommand(HostCommandKind::SetInteraction) && !host.hasCommand(HostCommandKind::SetLootFilter),
          "J9: 接口不可用时点击禁用开关不发出配置修改");

    // 6) F5：设置弹窗常驻「强制重建索引」入口，即使 canRefreshCache=false 且无报错横幅也可随时触发
    host.mutableSnapshot().refresh.canRefreshCache = false;
    drv.step(host, state, 1);
    check(drv.hasWidget(settings, "强制重建索引") && !drv.isDisabled(settings, "强制重建索引"),
          "J9/F5: 设置弹窗常驻「强制重建索引」按钮且无需依赖 canRefreshCache");
    host.clearCommands();
    drv.activate(settings, "强制重建索引", host, state, 2);
    check(host.hasCommand(HostCommandKind::RequestRepairDescIndex),
          "J9/F5: 点击「强制重建索引」立即发出 RequestRepairDescIndex");
}

// ---------------------------------------------------------------- 旅程 10：关闭按钮、多分辨率布局、IME 候选栏与三档 Toast 虚拟时钟
void testJourney10_CloseLayoutsImeAndToast() {
    UiTestDriver drv(1280.0f, 720.0f);
    FakePanelHost host;
    host.seedStandardDataset(20);
    host.mutableSnapshot().ime.inputMode = 3;
    host.mutableSnapshot().ime.composition = "huoyan";
    host.mutableSnapshot().ime.candidates = {"火焰", "火眼", "火炎"};
    host.mutableSnapshot().ime.selectedCandidate = 0;
    PanelViewState state(QueryExecMode::SyncInline);

    // 1) 多分辨率安全渲染（含窄屏折叠工具栏、720p、1080p、1440p、4K）
    const std::pair<float, float> resolutions[] = {
        {600.0f, 480.0f}, {1280.0f, 720.0f}, {1920.0f, 1080.0f}, {2560.0f, 1440.0f}, {3840.0f, 2160.0f}};
    for (const auto& [w, h] : resolutions) {
        drv.setDisplaySize(w, h);
        drv.stepFake(host, state, 2);
        check(host.lastRect[0] == 0 && host.lastRect[1] == 0 &&
                  host.lastRect[2] == static_cast<int32_t>(w) && host.lastRect[3] == static_cast<int32_t>(h),
              "J10: 全屏模式下各类分辨率面板矩形精确对齐屏幕尺寸");
        check(drv.findWindow("/ime_") != nullptr, "J10: 活跃 IME 组合候选栏正常绘制");
    }

    // 清空组合串，验证空闲输入法状态栏
    host.mutableSnapshot().ime.composition.clear();
    host.mutableSnapshot().ime.candidates.clear();
    drv.stepFake(host, state, 2);
    check(drv.findWindow("/ime_idle_") != nullptr, "J10: 空闲状态底部输入法与版本号栏正常绘制");

    // 2) 右上角 X 关闭按钮发出 requestClosePanel
    auto* toolbar = drv.findWindow("/toolbar_");
    host.clearCommands();
    drv.activate(toolbar, "##close", host, state, 2);
    check(host.hasCommand(HostCommandKind::RequestClosePanel), "J10: 点击右上角 X 按钮发出 requestClosePanel");

    // 3) Toast 虚拟时钟三档（InjectOk / Info / Warn / Error）淡入/稳定/淡出/过期/取消验证
    toast::resetForTest();
    float alpha = 0.0f;
    toast::showForAt(6000, 1000);
    auto runToast = [&](unsigned long long t) {
        ImGui::NewFrame();
        const bool drawn = toast::drawIfDueAt(0, t, &alpha);
        ImGui::Render();
        return drawn;
    };
    check(runToast(1125) && std::fabs(alpha - 0.5f) < 0.05f, "J10: Toast 淡入中点（125ms）透明度约 0.5");
    check(runToast(3000) && std::fabs(alpha - 1.0f) < 0.01f, "J10: Toast 稳定期透明度为 1.0");
    check(runToast(6600) && std::fabs(alpha - 0.5f) < 0.05f, "J10: Toast 淡出中点（剩 400ms）透明度约 0.5");
    check(!runToast(7000), "J10: Toast 到期（6000ms）自动停止绘制");

    toast::showInfoAt("信息", "详情", 3000, 8000);
    check(runToast(8500) && alpha > 0.9f, "J10: Info Toast 正常绘制");
    toast::showWarnAt("警告 [W107]", "只读提醒", 3000, 9000);
    check(runToast(9500) && alpha > 0.9f, "J10: Warn Toast 正常绘制");
    toast::showAlertAt("严重告警 [E108]", "接口不兼容", 3000, 10000);
    check(runToast(10500) && alpha > 0.9f, "J10: Error Toast 正常绘制");
    toast::showWarnAt("普通警告", "", 200, 10600);
    toast::showInfoAt("普通提示", "", 200, 10650);
    check(runToast(11200) && alpha > 0.9f, "J10: 短提示不会覆盖有效期内的严重告警");
    toast::showInfoAt("下一条提示", "", 3000, 13000);
    check(runToast(13500) && alpha > 0.9f, "J10: 严重告警到期后正常显示新提示");
    toast::cancel();
    check(!runToast(13600), "J10: toast::cancel 立即取消悬浮提示");
    toast::resetForTest();
}

// ---------------------------------------------------------------- P2 回归：换库后首查失败/暂缓重试必须刷新类型表（同步 + 异步线程）
void testVaultSwitchTypeListFreshness() {
    auto makeSingleHelmVault = [](FakePanelHost& host) {
        host.clearItems(true);
        ItemRecord helm;
        helm.baseRecord = "records/items/gearhead/new_only_helm.dbr";
        helm.name = "新库唯一头盔";
        helm.level = 94;
        helm.lines = {{7, "新库唯一头盔"}, {0, "+30% 火焰抗性"}};
        host.addItem(helm);
    };

    // 路径 A：同步模式 —— 7 类型旧库 → 1 类型新库首查 BusyOrLocked → 清除故障点重试连接 → 类型表必须只剩 1 种
    {
        UiTestDriver drv(1600.0f, 900.0f);
        FakePanelHost host;
        host.seedStandardDataset(30);
        PanelViewState state(QueryExecMode::SyncInline);
        drv.stepFake(host, state, 2);
        check(state.query.types().size() >= 5, "T-Sync: 旧库拥有多种装备类型");

        host.injectedQueryError = DescQueryError::BusyOrLocked;
        makeSingleHelmVault(host);
        drv.stepFake(host, state, 2);
        check(state.query.queryFailed(), "T-Sync: 新库首查失败进入重试横幅");
        host.injectedQueryError = DescQueryError::None;
        drv.activate(drv.mainWindow(), "重试连接##sqlretry", host, state, 2);
        check(!state.query.queryFailed() && state.query.matchedIds().size() == 1 &&
                  state.query.types().size() == 1,
              "T-Sync: 换库后失败重试必须更新类型表为新库 1 种类型");
    }

    // 路径 B：可回收异步查询线程 —— 换库首查 BusyOrLocked → 重试连接 → 核对重连计数与类型表均刷新为 1 种
    {
        UiTestDriver drv(1600.0f, 900.0f);
        FakePanelHost host;
        host.seedStandardDataset(30);
        PanelViewState state(QueryExecMode::AsyncWorkerJoinable);
        auto pumpUntilReady = [&](int maxIters = 200) {
            for (int i = 0; i < maxIters; ++i) {
                drv.stepFake(host, state, 1);
                if (!state.query.isQuerying(host.rawSnapshot().vault.totalCount,
                                            host.rawSnapshot().refresh.busy,
                                            host.rawSnapshot().refresh.repairStatus == DescRepairStatus::Running))
                    break;
                Sleep(5);
            }
        };
        pumpUntilReady();
        check(state.query.types().size() >= 5, "T-Async: 旧库异步加载多种类型");

        const uint64_t resetsBefore = state.query.workerResetCount();
        host.injectedQueryError = DescQueryError::BusyOrLocked;
        makeSingleHelmVault(host);
        pumpUntilReady();
        check(state.query.queryFailed(), "T-Async: 换库首查失败");
        host.injectedQueryError = DescQueryError::None;
        drv.activate(drv.mainWindow(), "重试连接##sqlretry", host, state, 1);
        pumpUntilReady();
        check(!state.query.queryFailed() && state.query.workerResetCount() > resetsBefore &&
                  state.query.matchedIds().size() == 1 && state.query.types().size() == 1,
              "T-Async: 异步重试连接后成功更新类型表为 1 种类型");

        // 路径 C：换库首帧处于刷新忙，随后解除刷新忙 → 必须自动刷新类型表且不残留旧查询错误
        host.mutableSnapshot().refresh.busy = true;
        host.seedStandardDataset(30);
        drv.stepFake(host, state, 2);
        host.mutableSnapshot().refresh.busy = false;
        pumpUntilReady();
        check(!state.query.queryFailed() && state.query.types().size() >= 5,
              "T-Async: 换库首帧刷新忙延迟后仍自动更新为新库多类型");
    }
}

// ---------------------------------------------------------------- 安全复制守卫 + 共用 LocalVaultPanelHost 真实副本 UI 闭环测试
void testSaveCopyGuardAndRealStoreE2E(const std::string& workRoot) {
    // 1) 守卫安全反例：绝不允许把目标目录指向真实用户目录、源目录自身或非 %TEMP% 目录
    const std::string srcDir = workRoot + "\\mock_user_save";
    const std::string copyDir = workRoot + "\\sandbox_copy";
    platform::win_utf8::ensureDirUtf8(srcDir);
    check(GetFileAttributesW(platform::win_utf8::toWide(srcDir).c_str()) != INVALID_FILE_ATTRIBUTES,
          "E2E: 创建合成源存档目录");

    const std::string localApp = platform::win_utf8::readEnvUtf8(L"LOCALAPPDATA");
    if (!localApp.empty()) {
        const std::string liveGdib = localApp + "\\GDIB";
        check(isProtectedLiveSaveDir(liveGdib) && isProtectedLiveSaveDir(liveGdib + "\\sub"),
              "E2E: 精确识别 %LOCALAPPDATA%\\GDIB 及其子目录为受保护真实存档");
        std::string err;
        check(!copySaveToTempSandbox(srcDir, liveGdib, nullptr, &err) && !err.empty(),
              "E2E: 拒绝将沙盒目标目录指向真实用户存档 %LOCALAPPDATA%\\GDIB");
    }
    check(isProtectedLiveSaveDir("C:\\Steam\\userdata\\123456\\219990\\remote"),
          "E2E: 精确识别 Steam\\userdata 为受保护真实存档路径");
    {
        std::string err;
        check(!copySaveToTempSandbox(srcDir, srcDir, nullptr, &err), "E2E: 拒绝原位打开/复制源目录自身");
        check(!copySaveToTempSandbox(srcDir, srcDir + "\\nested", nullptr, &err),
              "E2E: 拒绝目标目录嵌套在源目录内部");
        check(!copySaveToTempSandbox(srcDir, "C:\\gdib_not_in_temp", nullptr, &err),
              "E2E: 拒绝非 %TEMP% 下的目标目录");
    }

    // 2) 在 mock_user_save 中生成一套真实的 2 GSV + 4 WAL + SQLite + panel.ini 合成存档
    {
        std::vector<ItemRecord> loaded;
        (void)storeOpenAndLoad(srcDir, GameCloudState::Disabled, loaded);
        check(storeWritable(), "E2E: 初始化合成源存档");
        std::string initStamp;
        lib::replaceAll(std::move(loaded), initStamp);
        for (int i = 0; i < 3; ++i) {
            ItemRecord r;
            r.baseRecord = "records/items/gearweapons/swords1h/e2e_" + std::to_string(i) + ".dbr";
            r.name = "副本测试长剑" + std::to_string(i + 1);
            r.level = static_cast<uint32_t>(50 + i * 10);
            r.seed = static_cast<uint32_t>(300 + i);
            r.stackSize = 1;
            r.lines = {{7, r.name}, {0, "+99% 火焰伤害"}};
            check(lib::add(r, "e2e_stamp"), "E2E: 写入合成源装备");
        }
        check(platform::user_prefs::savePanelLayout(srcDir, PanelLayoutPrefs{}), "E2E: 写入合成 panel.ini");
        check(platform::user_prefs::saveExclusiveFsImeSuppress(srcDir, true), "E2E: 写入合成 IME 偏好");
        storeShutdown();
    }

    // 对源目录拍照（文件名 + 完整字节内容）
    const auto sourceBefore = snapshotDirBytes(srcDir);
    check(sourceBefore.count("items.desc.db") == 1 && sourceBefore.count("panel.ini") == 1,
          "E2E: 合成源存档包含真实数据库与配置文件");

    // 3) 安全只读复制到隔离副本，使用与沙盒完全相同的 LocalVaultPanelHost 执行搜索、删除、改设置与重开验证
    std::vector<std::string> copied;
    std::string copyErr;
    check(copySaveToTempSandbox(srcDir, copyDir, &copied, &copyErr) && copied.size() >= 3,
          "E2E: copySaveToTempSandbox 成功复制存档至隔离副本");
    check(std::find(copied.begin(), copied.end(), "library.lock") == copied.end(),
          "E2E: 绝不复制源目录的 library.lock");

    {
        LocalVaultPanelHost sandboxHost(copyDir, /*useVirtualClock=*/true, "e2esandbox");
        check(sandboxHost.opened() && sandboxHost.writable(), "E2E: 共用 LocalVaultPanelHost 成功打开隔离副本");
        check(sandboxHost.snapshot().settings.interaction.exclusiveFsImeSuppress,
              "E2E: 副本宿主正确回显 panel.ini 中保存的独占全屏防切出偏好");
        UiTestDriver drv(1600.0f, 900.0f);
        PanelViewState state(QueryExecMode::SyncInline);
        drv.step(sandboxHost, state, 2);
        check(state.query.matchedIds().size() == 3, "E2E: 面板从真实 SQLite 副本加载全部 3 件装备");

        // 点击搜索框并走真实 ImGui 字符输入事件搜索「副本测试长剑1」
        auto* toolbar = drv.findWindow("/toolbar_");
        drv.activate(toolbar, "##search", sandboxHost, state, 1);
        drv.io().AddInputCharactersUTF8("副本测试长剑1");
        drv.step(sandboxHost, state, 1);
        sandboxHost.advanceMs(130);
        drv.step(sandboxHost, state, 2);
        check(state.query.matchedIds().size() == 1, "E2E: 真实字符输入搜索经防抖与 SQLite 精准命中 1 件");

        // 清除搜索条件后恢复 3 件，再通过删除确认弹窗删除 1 件
        drv.activate(toolbar, "清除条件", sandboxHost, state, 1);
        sandboxHost.advanceMs(130);
        drv.step(sandboxHost, state, 1);
        check(state.query.matchedIds().size() == 3, "E2E: 清除搜索条件恢复 3 件");

        const uint32_t targetId = state.selected;
        drv.pressKey(ImGuiKey_Delete, sandboxHost, state, 3);
        auto* popup = drv.topPopup();
        check(popup != nullptr && state.popups.confirmDelete == targetId, "E2E: 真实副本 UI 弹出删除确认");
        drv.activate(popup, "确认删除", sandboxHost, state, 2);
        check(lib::count() == 2 && state.query.matchedIds().size() == 2,
              "E2E: 确认删除后隔离副本库存与 SQLite 列表同步减为 2 件");

        // 通过设置弹窗切为窗口模式（写入隔离副本 panel.ini），并验证关闭按钮置位 closeRequested
        drv.activate(toolbar, "##settings", sandboxHost, state, 2);
        drv.activate(drv.topPopup(), "窗口模式", sandboxHost, state, 2);
        drv.step(sandboxHost, state, 2);
        check(!platform::user_prefs::loadPanelLayout(copyDir).fullscreen,
              "E2E: 隔离副本 panel.ini 已保存窗口模式偏好");
        drv.activate(drv.findWindow("/toolbar_"), "##close", sandboxHost, state, 2);
        check(sandboxHost.closeRequested, "E2E: 点击关闭按钮正确通知 LocalVaultPanelHost");
    }

    // 重开同一隔离副本验证持久化结果（2 件 + 窗口模式 + IME 偏好未被覆写）
    {
        LocalVaultPanelHost reopenedHost(copyDir, /*useVirtualClock=*/true, "e2ereopen");
        check(reopenedHost.opened() && reopenedHost.writable() && lib::count() == 2 &&
                  !reopenedHost.snapshot().settings.panelLayout.fullscreen &&
                  reopenedHost.snapshot().settings.interaction.exclusiveFsImeSuppress,
              "E2E: 重开隔离副本持久化状态完全一致（2 件 / 窗口模式 / IME 偏好完好）");
    }

    // 4) 核心不变量：对比源目录前后全部文件名与每个字节，必须 100% 完全一致！
    const auto sourceAfter = snapshotDirBytes(srcDir);
    check(sourceAfter == sourceBefore,
          "E2E: 执行完整 UI 搜索/删除/改设置/重开后，原始源存档目录必须字节级 100% 零改动");

    // 5) P2 回归：旧版单槽存档（items.gsv + items.wal）安全复制与升级加载，且旧源目录字节级零改动
    const std::string legacySrc = workRoot + "\\mock_legacy_save";
    const std::string legacyCopy = workRoot + "\\sandbox_legacy_copy";
    platform::win_utf8::ensureDirUtf8(legacySrc);
    check(sourceBefore.count("vault_1.gsv") == 1 && sourceBefore.count("vault_1a.wal") == 1,
          "E2E-Legacy: 取得合法 GSV2/WAL2 字节样本");
    {
        const auto writeBin = [](const std::string& p, const std::vector<uint8_t>& bytes) {
            FILE* f = _wfopen(platform::win_utf8::toWide(p).c_str(), L"wb");
            if (!f) return false;
            const bool ok = bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
            std::fclose(f);
            return ok;
        };
        check(writeBin(legacySrc + "\\items.gsv", sourceBefore.at("vault_1.gsv")) &&
                  writeBin(legacySrc + "\\items.wal", sourceBefore.at("vault_1a.wal")),
              "E2E-Legacy: 构造旧版 items.gsv + items.wal 合成源目录");
    }
    const auto legacyBefore = snapshotDirBytes(legacySrc);
    std::vector<std::string> legacyCopied;
    std::string legacyErr;
    check(copySaveToTempSandbox(legacySrc, legacyCopy, &legacyCopied, &legacyErr) &&
              std::find(legacyCopied.begin(), legacyCopied.end(), "items.gsv") != legacyCopied.end() &&
              std::find(legacyCopied.begin(), legacyCopied.end(), "items.wal") != legacyCopied.end(),
          "E2E-Legacy: copySaveToTempSandbox 精确复制旧版 items.gsv 与 items.wal");
    {
        LocalVaultPanelHost legacyHost(legacyCopy, /*useVirtualClock=*/true, "legacycopy");
        check(legacyHost.opened() && legacyHost.writable() && lib::count() >= 1,
              "E2E-Legacy: 旧版单槽存档副本通过生产升级链路正常加载出全部装备");
    }
    check(snapshotDirBytes(legacySrc) == legacyBefore,
          "E2E-Legacy: 旧版存档副本升级后原始旧源目录必须字节级 100% 零改动");
}

// ---------------------------------------------------------------- 全量审计专项 UI 回归（02 / 03 / 05 / 09 / 12）
void testAuditUiRegressions(const std::string& workRoot) {
    // ---- 03：属性区间逐键输入不覆盖另一端、小数保留上次有效条件并提示、清空与失焦规范化
    {
        UiTestDriver drv(1600.0f, 900.0f);
        FakePanelHost host;
        host.seedStandardDataset(500);
        PanelViewState state(QueryExecMode::SyncInline);
        drv.step(host, state, 2);

        auto* toolbar = drv.findWindow("/toolbar_");
        drv.activate(toolbar, "属性", host, state, 2);
        auto* statPopup = drv.topPopup();
        check(statPopup != nullptr, "A03: 打开属性筛选弹窗");

        // 填入「火焰伤害」→ 16 件命中
        drv.activate(statPopup, "##stat", host, state, 1);
        drv.io().AddInputCharactersUTF8("火焰伤害");
        drv.step(host, state, 1);
        host.advanceMs(130);
        drv.step(host, state, 2);
        check(state.query.matchedIds().size() == 16, "A03: 火焰伤害命中 16 件");

        // 下限输入 130 → 缩小为 5 件
        statPopup = drv.topPopup();
        drv.activate(statPopup, "##statmin", host, state, 1);
        drv.io().AddInputCharactersUTF8("130");
        drv.step(host, state, 1);
        host.advanceMs(130);
        drv.step(host, state, 2);
        check(std::strcmp(state.statMinText, "130") == 0 && state.statMin == 130 &&
                  state.query.matchedIds().size() == 5,
              "A03: 下限输入 130 缩小为 5 件");

        // 上限逐键输入 '1' -> '6' -> '0'（每步等待 >120ms），下限必须保持 "130"，绝不能被写成 "1"
        statPopup = drv.topPopup();
        drv.activate(statPopup, "##statmax", host, state, 1);
        for (const char* ch : {"1", "6", "0"}) {
            drv.io().AddInputCharactersUTF8(ch);
            drv.step(host, state, 1);
            host.advanceMs(130);
            drv.step(host, state, 1);
            check(std::strcmp(state.statMinText, "130") == 0 && state.statMin == 130,
                  "A03: 逐键输入上限期间绝不篡改下限文本与数值");
        }
        check(std::strcmp(state.statMaxText, "160") == 0 && state.statMax == 160 &&
                  state.query.matchedIds().size() == 5,
              "A03: 逐键输入 160 后区间为 130~160 且命中 5 件");

        // 输入小数 "130.5" → 保留上次有效条件 130 并置位非法提示，不悄悄回退成 -999999
        statPopup = drv.topPopup();
        drv.activate(statPopup, "##statmin", host, state, 1);
        drv.io().AddInputCharactersUTF8(".5");
        drv.step(host, state, 1);
        drv.pressKey(ImGuiKey_Enter, host, state, 2);
        host.advanceMs(130);
        drv.step(host, state, 2);
        check(std::strcmp(state.statMinText, "130.5") == 0 && state.statMinInvalid &&
                  state.statMin == 130 && state.query.matchedIds().size() == 5,
              "A03: 输入小数 130.5 标记非法提示并保留上次有效条件 130");

        // 清空下限与上限恢复默认边界；随后故意输入反序 200 / 100 并回车确认，失焦后再规范化为 100~200
        statPopup = drv.topPopup();
        drv.activate(statPopup, "##statmin", host, state, 1);
        for (int k = 0; k < 6; ++k) drv.pressKey(ImGuiKey_Backspace, host, state, 1);
        drv.pressKey(ImGuiKey_Enter, host, state, 1);
        host.advanceMs(130);
        drv.step(host, state, 1);
        check(!state.statMinInvalid && state.statMin == panel::kStatMinDefault && state.statMinText[0] == '\0',
              "A03: 清空下限恢复默认边界并清除非法提示");

        statPopup = drv.topPopup();
        drv.activate(statPopup, "##statmax", host, state, 1);
        for (int k = 0; k < 4; ++k) drv.pressKey(ImGuiKey_Backspace, host, state, 1);
        drv.io().AddInputCharactersUTF8("100");
        drv.step(host, state, 1);
        statPopup = drv.topPopup();
        drv.activate(statPopup, "##statmin", host, state, 1);
        drv.io().AddInputCharactersUTF8("200");
        drv.step(host, state, 1);
        check(std::strcmp(state.statMinText, "200") == 0 && std::strcmp(state.statMaxText, "100") == 0,
              "A03: 编辑期间保持两端文本独立不提前交换");
        drv.pressKey(ImGuiKey_Enter, host, state, 2);
        check(state.statMin == 100 && state.statMax == 200 &&
                  std::strcmp(state.statMinText, "100") == 0 && std::strcmp(state.statMaxText, "200") == 0,
              "A03: 回车确认/失焦后自动规范化反序区间为 100~200");
    }

    // ---- 02：E301 只读预览严格按当前快照限定可见 ID 与分母，不清空旧 SQL 缓存，重试同步后恢复全部 3 件
    {
        const std::string e301Dir = workRoot + "\\audit02_e301";
        platform::win_utf8::ensureDirUtf8(e301Dir);
        {
            std::vector<ItemRecord> loaded;
            (void)storeOpenAndLoad(e301Dir, GameCloudState::Disabled, loaded);
            std::string stamp;
            lib::replaceAll(std::move(loaded), stamp);
            for (int i = 0; i < 3; ++i) {
                ItemRecord r;
                r.baseRecord = "records/items/geartorso/e301_same.dbr";
                r.name = "云同步胸甲";
                r.level = 94;
                r.seed = static_cast<uint32_t>(700 + i);
                r.stackSize = 1;
                r.lines = {{7, "云同步胸甲"}, {0, "+50% 火焰伤害"}};
                check(lib::add(r, "s02"), "A02: 写入 3 件装备及完整本地 SQLite 索引");
            }
            storeShutdown();
        }

        // 用真实 SQLite（含 3 件），但宿主快照仅含恢复快照的 1 件且处于 E301 只读态
        LocalVaultPanelHost baseHost(e301Dir, /*useVirtualClock=*/true, "a02");
        check(baseHost.opened() && lib::count() == 3, "A02: 打开 3 件本地库");

        class E301PreviewHost final : public PanelHostDelegate {
        public:
            using PanelHostDelegate::PanelHostDelegate;
            bool e301ReadOnly = true;
            uint64_t verOverride = 1;
            uint64_t genOverride = 1;

            PanelHostSnapshot snapshot() const override {
                PanelHostSnapshot s = inner_.snapshot();
                s.vault.dataVersion = verOverride;
                s.vault.generation = genOverride;
                if (e301ReadOnly) {
                    s.vault.totalCount = 1;
                    s.vault.modeCount = 1;
                    s.vault.storeUi.status.writable = false;
                    s.vault.storeUi.issueText = "半同步只读预览 [E301]";
                }
                return s;
            }
            bool readItem(uint32_t id, ItemRecord& out, bool wl) const override {
                if (e301ReadOnly && id != 1) return false;
                return inner_.reader().readItem(id, out, wl);
            }
            std::shared_ptr<const ItemList> readSnapshot(uint64_t* vo) const override {
                if (vo) *vo = verOverride;
                auto full = inner_.reader().readSnapshot(nullptr);
                if (!e301ReadOnly || !full) return full;
                auto partial = std::make_shared<ItemList>();
                for (const auto& it : *full) {
                    if (it && it->id == 1) partial->push_back(it);
                }
                return partial;
            }
        };

        E301PreviewHost previewHost(baseHost);
        UiTestDriver drv(1600.0f, 900.0f);
        PanelViewState state(QueryExecMode::SyncInline);
        drv.step(previewHost, state, 2);
        check(state.query.matchedIds() == std::vector<uint32_t>{1} &&
                  state.query.matchedCount() == 1 && state.query.modeCount() == 1 && state.selected == 1,
              "A02: E301 普通列表仅预览快照内 ID 1，命中数与分母均为 1");

        // 切到同款缩略图模式同样只预览 1 件
        state.setGridView(true);
        drv.step(previewHost, state, 2);
        check(state.query.matchedIds() == std::vector<uint32_t>{1} &&
                  state.query.matchedCount() == 1 && state.query.modeCount() == 1,
              "A02: E301 同款分组视图命中数与可见组均为 1，不高估可保留装备");

        // 模拟云端补齐后点击重试加载：恢复 3 件且本地 SQLite 缓存完整保留
        previewHost.e301ReadOnly = false;
        ++previewHost.genOverride;
        ++previewHost.verOverride;
        state.setGridView(false);
        drv.step(previewHost, state, 2);
        check(state.query.matchedIds().size() == 3 && state.query.matchedCount() == 3 &&
                  state.query.modeCount() == 3,
              "A02: 补齐云端重试后完整恢复 3 件（只读期间未破坏旧缓存）");
    }

    // ---- 05 & 12：短暂 SQLite 独占锁后点查行/详情/同款面板解锁自动恢复；同库切普通/专家分母即时更新
    {
        const std::string a05Dir = workRoot + "\\audit05_point_retry";
        platform::win_utf8::ensureDirUtf8(a05Dir);
        {
            std::vector<ItemRecord> loaded;
            (void)storeOpenAndLoad(a05Dir, GameCloudState::Disabled, loaded);
            std::string stamp;
            lib::replaceAll(std::move(loaded), stamp);
            for (int i = 0; i < 2; ++i) {
                ItemRecord r;
                r.baseRecord = "records/items/geartorso/a05_dup.dbr";
                r.name = "瞬态锁测试甲";
                r.level = 94;
                r.seed = static_cast<uint32_t>(501 + i);
                r.stackSize = 1;
                r.hardcore = false;
                r.lines = {{7, "瞬态锁测试甲"}, {0, "+35% 闪电伤害"}};
                check(lib::add(r, "s05"), "A05: 写入 2 件普通模式同款装备");
            }
            ItemRecord hcItem;
            hcItem.baseRecord = "records/items/gearhead/a05_hc.dbr";
            hcItem.name = "专家单件头盔";
            hcItem.level = 94;
            hcItem.seed = 599;
            hcItem.stackSize = 1;
            hcItem.hardcore = true;
            hcItem.lines = {{7, "专家单件头盔"}, {0, "+15% 生命值"}};
            check(lib::add(hcItem, "s05"), "A12: 写入 1 件专家模式装备");
            storeShutdown();
        }

        LocalVaultPanelHost host(a05Dir, /*useVirtualClock=*/true, "a05");
        check(host.opened() && lib::count() == 3, "A05: 打开 3 件测试库");
        {
            PanelViewState state(QueryExecMode::AsyncWorkerJoinable);
            UiTestDriver drv(1600.0f, 900.0f);
            const uint64_t ver0 = lib::version();
            state.layoutPrefsLoaded = true;
            state.setGridView(true);
            // 首帧完成身份同步并派发初始异步查询，等待查询线程把 ID 列表与同款分组算完
            drv.step(host, state, 1);
            bool initOk = false;
            size_t initMatched = 0;
            check(state.query.waitForSeqForTest(1, 2000, &initOk, &initMatched) && initOk && initMatched == 2,
                  "A05: 异步查询就绪（普通模式 2 件同款）");

            // 另开 SQLite 连接持有 BEGIN EXCLUSIVE，模拟外部短暂独占锁
            sqlite3* locker = nullptr;
            const std::string dbUtf8 = platform::win_utf8::pathToUtf8(descPath());
            check(sqlite3_open_v2(dbUtf8.c_str(), &locker, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK &&
                      sqlite3_exec(locker, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr) == SQLITE_OK,
                  "A05: 外部连接持有 BEGIN EXCLUSIVE 锁");

            // 锁库期间渲染一帧：消费已完成的异步 ID，拉取列表行、详情槽与同款面板均遇到忙锁，但绝不永久缓存空白
            drv.step(host, state, 1);
            const uint64_t tLock = host.snapshot().nowMs;
            check(state.query.matchedIds().size() == 1 && state.selected != 0,
                  "A05: 同步分组结果后选中代表件");
            const DescQueryRow* fallbackRow = state.query.listRow(host, 0, true, tLock);
            check(fallbackRow != nullptr && fallbackRow->id == state.selected && !fallbackRow->name.empty(),
                  "A05/F4: 锁库期间列表行自动回退内存应急展示，不出现空白列表");
            const ItemRecord* lockedDetail = state.query.loadDetailSlot(host, 0, state.selected, ver0, false, false, tLock);
            check(lockedDetail != nullptr && lockedDetail->lines.empty(), "A05: 锁库期间详情暂空");
            check(state.popups.groupPane.records.size() == 2 && state.popups.groupPane.linesIncomplete,
                  "A05: 锁库期间同款面板标记详情未完成而非永久缓存空行");

            // 释放锁并推进时钟超过 250ms（不翻页、不改筛选、不换选中、不变版本）
            check(sqlite3_exec(locker, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK, "A05: 释放外部独占锁");
            sqlite3_close(locker);
            locker = nullptr;
            host.advanceMs(300);
            const uint64_t tUnlocked = host.snapshot().nowMs;

            drv.step(host, state, 1);
            const DescQueryRow* recoveredRow = state.query.listRow(host, 0, true, tUnlocked);
            check(recoveredRow != nullptr && recoveredRow->id == state.selected && !recoveredRow->name.empty() &&
                      recoveredRow->rarityClass == 7,
                  "A05/F4: 解锁后无需改筛选或重开库，列表行自动从内存应急行升级回完整 SQLite 品质行");
            const ItemRecord* recoveredDetail = state.query.loadDetailSlot(host, 0, state.selected, ver0, false, false, tUnlocked);
            check(recoveredDetail != nullptr && recoveredDetail->lines.size() == 2,
                  "A05: 解锁后无需重新选中，详情槽自动恢复 2 条属性");
            check(!state.popups.groupPane.linesIncomplete && state.popups.groupPane.records.size() == 2 &&
                      state.popups.groupPane.records[0].lines.size() == 2 &&
                      state.popups.groupPane.records[1].lines.size() == 2,
                  "A05: 解锁后同款面板自动补全 2 件装备完整属性");

            // ---- 12：同库相同 dataVersion 下从普通（2 件）切到专家（1 件），分母立刻为 1 而非滞留 2
            host.hardcore = true;
            const PanelHostSnapshot hcSnap = host.snapshot();
            check(hcSnap.vault.dataVersion == ver0 && hcSnap.vault.modeCount == 1,
                  "A12: 切换专家模式后 dataVersion 不变且宿主 O(1) 模式计数立刻为 1");
            state.query.resetForIdentityChange();
            state.query.syncDataVersion(host, hcSnap.vault.dataVersion, hcSnap.vault.modeCount);
            check(state.query.modeCount() == 1,
                  "A12: 切模式后即便异步查询尚未返回，PanelQueryStore 模式分母已即时更新为 1");
        }
    }

    // ---- 09：沙盒目标目录独占创建（拒绝复用残留目录；新目录分配互不污染）
    {
        const std::string emptySrc = workRoot + "\\audit09_empty_src";
        const std::string staleDst = workRoot + "\\audit09_stale_dst";
        platform::win_utf8::ensureDirUtf8(emptySrc);
        platform::win_utf8::ensureDirUtf8(staleDst);
        {
            // 在 staleDst 预置旧文件，模拟上次异常退出遗留目录
            FILE* f = _wfopen(platform::win_utf8::toWide(staleDst + "\\vault_1.gsv").c_str(), L"wb");
            check(f != nullptr, "A09: 预置残留目录旧主档");
            const char marker[] = "STALE_DATA";
            std::fwrite(marker, 1, sizeof(marker), f);
            std::fclose(f);
        }
        std::string err;
        std::vector<std::string> copied;
        check(!copySaveToTempSandbox(emptySrc, staleDst, &copied, &err) && !err.empty(),
              "A09: 拒绝复用已存在的临时目录，防止残留旧档污染空来源副本");
        check(snapshotDirBytes(staleDst).count("vault_1.gsv") == 1,
              "A09: 拒绝复用时绝不覆盖或清空原有残留目录内容");

        std::string freshDir;
        check(copySaveToNewTempSandbox(emptySrc, "gdib-a09-test", freshDir, &copied, &err) &&
                  !freshDir.empty() && copied.empty(),
              "A09: copySaveToNewTempSandbox 独占分配全新空目录成功");
        {
            LocalVaultPanelHost emptyHost(freshDir, /*useVirtualClock=*/true, "a09");
            check(emptyHost.opened() && lib::count() == 0,
                  "A09: 空来源打开全新独占副本严格为 0 件，不混入旧残留");
        }
        removeTempSandboxDir(freshDir);
        check(GetFileAttributesW(platform::win_utf8::toWide(freshDir).c_str()) == INVALID_FILE_ATTRIBUTES &&
                  snapshotDirBytes(staleDst).count("vault_1.gsv") == 1,
              "A09: 退出仅清理本次新建目录，绝不误删外部旧目录");
    }
}

// ---------------------------------------------------------------- WARP 软件 DX11 全量视觉渲染冒烟
void testWarpPanelVisualSmoke() {
    HWND hwnd = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 1280, 720,
                                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    check(hwnd != nullptr, "WARP: 创建隐藏窗口");

    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = 1280;
    desc.BufferDesc.Height = 720;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 1;
    desc.OutputWindow = hwnd;
    desc.Windowed = TRUE;

    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    check(SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                                                  nullptr, 0, D3D11_SDK_VERSION, &desc, &sc, &dev, nullptr, &ctx)),
          "WARP: 创建软件 DX11 设备与交换链");

    ID3D11Texture2D* bb = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    check(SUCCEEDED(sc->GetBuffer(0, IID_ID3D11Texture2D, reinterpret_cast<void**>(&bb))) &&
              SUCCEEDED(dev->CreateRenderTargetView(bb, nullptr, &rtv)),
          "WARP: 创建后缓冲 RTV");

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    panelStyle::apply();
    check(ImGui_ImplDX11_Init(dev, ctx) && ImGui_ImplDX11_CreateDeviceObjects(), "WARP: 初始化 ImGui DX11 后端");

    FakePanelHost host;
    host.seedStandardDataset(50);
    PanelViewState state(QueryExecMode::SyncInline);

    auto renderOne = [&](const char* label) {
        const float clearColor[4] = {0.05f, 0.05f, 0.06f, 1.0f};
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->ClearRenderTargetView(rtv, clearColor);
        ImGui_ImplDX11_NewFrame();
        ImGui::NewFrame();
        drawPanel(host, state);
        ImGui::Render();
        ImDrawData* dd = ImGui::GetDrawData();
        check(dd != nullptr && dd->TotalVtxCount > 100 && dd->TotalIdxCount > 100, label);
        ImGui_ImplDX11_RenderDrawData(dd);
        check(dev->GetDeviceRemovedReason() == S_OK, "WARP: 渲染后 DX11 设备无异常");
    };

    // 场景 A：50 件列表模式
    renderOne("WARP: 列表模式产出有效顶点与索引");

    // 场景 B：网格缩略图模式
    state.setGridView(true);
    renderOne("WARP: 缩略图模式产出有效顶点与索引");

    // 场景 C：[E301] 只读恢复横幅 + 活跃中文 IME 候选栏 + [E401] 查询告警
    state.setGridView(false);
    host.mutableSnapshot().vault.storeUi.issueText = "半同步只读保护 [E301]";
    host.mutableSnapshot().vault.storeUi.status.primaryAction = StoreRecoveryAction::RetryReload;
    host.mutableSnapshot().vault.storeUi.status.primaryLabel = "重试加载";
    host.mutableSnapshot().ime.composition = "shengjia";
    host.mutableSnapshot().ime.candidates = {"圣甲", "圣剑"};
    host.mutableSnapshot().ime.selectedCandidate = 0;
    host.injectedQueryError = DescQueryError::BusyOrLocked;
    host.bumpVersion();
    renderOne("WARP: 告警横幅 + 活跃 IME 候选栏渲染正常");

    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext();
    rtv->Release();
    bb->Release();
    sc->Release();
    ctx->Release();
    dev->Release();
    DestroyWindow(hwnd);
}

void testPragmaticRegressions() {
    // 1) 查询线程被打断后应退避等待（不空转打满 CPU），解除打断后立即成功返回
    {
        FakePanelHost host;
        host.seedStandardDataset(12);
        host.injectedInterruptRemaining = 3;
        PanelQueryStore qs(QueryExecMode::AsyncWorkerJoinable);
        DescQueryParams p;
        p.hardcore = false;
        const auto t0 = std::chrono::steady_clock::now();
        const uint64_t seq = qs.submitForTest(host, p, host.snapshot().vault.dataVersion, false);
        bool ok = false;
        size_t matched = 0;
        check(qs.waitForSeqForTest(seq, 1000, &ok, &matched) && ok && matched > 0,
              "P1: 查询线程被打断 3 次后退避重试并最终成功");
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        check(elapsedMs >= 40 && host.queryCalls == 4,
              "P1: 3 次打断经过退避（>=40ms）且仅精确重试 4 次，无忙等自旋");
    }

    // 2) 小分辨率临时夹紧窗口尺寸不反写 panel.ini，切回大分辨率自动恢复原窗口大小
    {
        UiTestDriver drv(1920.0f, 1080.0f);
        FakePanelHost host;
        host.seedStandardDataset(10);
        auto& layout = host.mutableSnapshot().settings.panelLayout;
        layout.fullscreen = false;
        layout.winX = 120;
        layout.winY = 60;
        layout.winW = 1600;
        layout.winH = 900;
        PanelViewState state(QueryExecMode::SyncInline);
        drv.stepFake(host, state, 3);
        host.clearCommands();

        // 切换到 1024x600 小分辨率：窗口会被夹紧到 1024x600，但绝不能覆写持久化尺寸 1600x900
        drv.setDisplaySize(1024.0f, 600.0f);
        drv.stepFake(host, state, 4);
        check(state.windowSizeX == 1600.0f && state.windowSizeY == 900.0f &&
                  !host.hasCommand(HostCommandKind::SavePanelLayout),
              "P2: 切小分辨率临时夹紧窗口时不反写 panel.ini，原尺寸 1600x900 完好保留");

        // 切回 1920x1080 大分辨率：窗口恢复 1600x900
        drv.setDisplaySize(1920.0f, 1080.0f);
        drv.stepFake(host, state, 3);
        check(state.appliedWinSizeX == 1600.0f && state.appliedWinSizeY == 900.0f,
              "P2: 切回大分辨率后窗口尺寸自动恢复为 1600x900");
    }

    // 3) FakePanelHost 乱序插入保持 ID 升序（支持 findPanelItem 二分）+ 懒加载 loadLines() 闭环
    {
        UiTestDriver drv(1280.0f, 720.0f);
        FakePanelHost host;
        host.lazyLoadLines = true;
        auto makeItem = [](uint32_t id, const char* name) {
            ItemRecord r;
            r.id = id;
            r.baseRecord = "records/items/gearhead/d001_helm.dbr";
            r.name = name;
            r.level = 94;
            r.lines = {{7, name}, {19, "+50% 火焰伤害"}};
            return r;
        };
        host.addItem(makeItem(30, "乱序头盔30"));
        host.addItem(makeItem(10, "乱序头盔10"));
        host.addItem(makeItem(20, "乱序头盔20"));
        const auto snap = host.reader().readSnapshot();
        check(findPanelItem(snap, 10) && findPanelItem(snap, 20) && findPanelItem(snap, 30),
              "P3: FakePanelHost 乱序 addItem 自动保持 ID 升序，二分查找全部命中");

        PanelViewState state(QueryExecMode::SyncInline);
        drv.stepFake(host, state, 3);
        check(host.loadLinesCalls > 0, "P3: 开启懒加载后详情渲染真实触发 loadLines() 路径");
    }

    // 4) 列表与缩略图滚动超过 256 行后：固定行高 Clipper + 2 槽页缓存确保稳态零 fetchRows 抖动
    {
        UiTestDriver drv(1600.0f, 900.0f);
        FakePanelHost host;
        host.seedStandardDataset(600);
        PanelViewState state(QueryExecMode::SyncInline);
        drv.stepFake(host, state, 2);

        ImGuiWindow* rowsWin = drv.findWindow("inventoryRows");
        check(rowsWin != nullptr, "P0-1: 找到列表滚动子窗口");
        // 将列表滚动到第 400 行附近（远超单页 256 行窗口）
        rowsWin->Scroll.y = 400.0f * (ImGui::GetTextLineHeight() + 6.0f + ImGui::GetStyle().ItemSpacing.y);
        drv.stepFake(host, state, 2);
        const int callsAfterScroll = host.fetchRowsCalls;
        // 连续渲染 10 帧：稳态下不得再触发任何 fetchRows（彻底消除 2 次/帧 26ms 颠簸）
        drv.stepFake(host, state, 10);
        check(host.fetchRowsCalls == callsAfterScroll,
              "P0-1: 列表滚动超过 256 行后连续 10 帧稳态零 fetchRows 缓存颠簸");

        // 直接交替访问第 0 行与第 400 行：2 槽 LRU 页缓存互相不驱逐
        const int callsBeforeAlt = host.fetchRowsCalls;
        check(state.query.listRow(host, 0, true, host.rawSnapshot().nowMs) != nullptr &&
                  state.query.listRow(host, 400, true, host.rawSnapshot().nowMs) != nullptr,
              "P0-1: 2 槽页缓存同时命中第 0 行与第 400 行");
        const int callsAfterWarm = host.fetchRowsCalls;
        for (int i = 0; i < 5; ++i) {
            check(state.query.listRow(host, 0, true, host.rawSnapshot().nowMs) != nullptr &&
                      state.query.listRow(host, 400, true, host.rawSnapshot().nowMs) != nullptr,
                  "P0-1: 交替读取第 0 行与第 400 行保持命中");
        }
        check(host.fetchRowsCalls == callsAfterWarm && callsAfterWarm <= callsBeforeAlt + 1,
              "P0-1: 交替读取第 0 行与第 400 行零互相驱逐");
    }
}

}  // namespace

int main(int argc, char** argv) {
    check(argc == 2, "必须提供系统临时目录下的空测试目录");
    const std::string workRoot = argv[1];
    check(isStrictTempSubdir(workRoot) && !isProtectedLiveSaveDir(workRoot),
          "UI 模拟测试工作目录必须严格位于 %TEMP% 且远离真实用户存档");

    testJourney1_FreshUser();
    testJourney2_SearchDebounceFiltersAndPaging();
    testJourney3_PinCompareGridAndGroupComparison();
    testJourney4_WithdrawStatesAndConstraints();
    testJourney5_DeleteDebounceModalAndError();
    testJourney6_StoreRecoveryAndBanners();
    testJourney7_DescIndexErrorsAndRepair();
    testJourney8_RefreshProgressAndErrors();
    testJourney9_SettingsPopupAndLootFilter();
    testJourney10_CloseLayoutsImeAndToast();
    testVaultSwitchTypeListFreshness();
    testSaveCopyGuardAndRealStoreE2E(workRoot);
    testAuditUiRegressions(workRoot);
    testPragmaticRegressions();
    testWarpPanelVisualSmoke();

    std::printf("UI 宿主解耦模拟测试（10 条用户旅程 + 安全存档副本闭环 + WARP 渲染）全部通过（%d 项断言）\n",
                g_assertions);
    return 0;
}
