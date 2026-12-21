// 仅编入离线 UI 测试。用合成物品和图鉴驱动真实面板、配置读写和过滤求值。
#include "imgui_internal.h"
#include "ui/filter_panel.cpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>

using namespace gdia;
using namespace gdia::filter;
static std::string testRoot;

namespace gdia {
namespace lib {
uint64_t version() { return 1; }
std::shared_ptr<const ItemList> snapshot(uint64_t* version) {
    if (version) *version = 1;
    return std::make_shared<const ItemList>();
}
}
std::string storeDir() { return testRoot; }
void logf(const char*, ...) {}
namespace filter_rt { bool hooksActive() { return true; } }
namespace arz { const text::Color* textStyleColor(uint32_t) { return nullptr; } }
namespace icons { ID3D11ShaderResourceView* srvOf(const ItemRecord&, uint32_t*, uint32_t*) { return nullptr; } }
namespace codex {
State state() { return {}; }
void openCatalog(const std::string&, const std::string&, bool, const std::string&) {}
}
}

static int checks;
static void check(bool ok, const char* message) {
    ++checks;
    if (ok) return;
    std::fprintf(stderr, "过滤面板回归失败 #%d：%s\n", checks, message);
    std::exit(1);
}

// 只记录本帧控件和裁剪区，通过鼠标与键盘事件操作，不依赖固定像素坐标。
struct Control {
    ImRect box;
    bool disabled;
    std::string label;
};
static std::unordered_map<ImGuiID, Control> added;
static std::vector<Control> items;
void ImGuiTestEngineHook_ItemAdd(ImGuiContext* ctx, ImGuiID id, const ImRect& rect, const ImGuiLastItemData*) {
    if (!ctx->CurrentWindow) return;
    ImRect visible = rect;
    visible.ClipWith(ctx->CurrentWindow->ClipRect);
    added[id] = {visible, bool(ctx->CurrentItemFlags & ImGuiItemFlags_Disabled), {}};
}
void ImGuiTestEngineHook_ItemInfo(ImGuiContext*, ImGuiID id, const char* label, ImGuiItemStatusFlags) {
    if (!label || !added.count(id)) return;
    auto item = added.at(id);
    item.label = label;
    items.push_back(std::move(item));
}
void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}
const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return ""; }

namespace {
auto& panel = overlay::ui();
std::string captured;

void frame(int count = 1, bool capture = false) {
    for (int i = 0; i < count; ++i) {
        added.clear();
        items.clear();
        bool popup = false;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("filter", nullptr, ImGuiWindowFlags_NoSavedSettings);
        if (capture) ImGui::LogToBuffer();
        ImGui::Dummy({50, ImGui::GetFrameHeight()});
        const float footer = ImGui::GetTextLineHeight() + ImGui::GetStyle().WindowPadding.y * 2 + 4;
        overlay::drawFilterPanel(footer, false, 1, popup);
        if (capture) {
            captured = GImGui->LogBuffer.c_str();
            ImGui::LogFinish();
        }
        ImGui::End();
        ImGui::Render();
    }
}

const Control* find(const std::string& label, int index = 0) {
    for (const auto& item : items) {
        if (item.label == label && index-- == 0) return &item;
    }
    // ImGui 的下拉框只提交 ID。
    for (auto* w : GImGui->Windows) {
        if (!w->Active) continue;
        auto it = added.find(w->GetID(label.c_str()));
        if (it != added.end()) return &it->second;
    }
    return nullptr;
}

void click(const std::string& label, int index = 0, int releaseFrames = 4) {
    const auto* item = find(label, index);
    check(item && !item->disabled && !item->box.IsInverted(), label.c_str());
    const auto center = item->box.GetCenter();
    auto& io = ImGui::GetIO();
    io.AddMousePosEvent(center.x, center.y);
    frame();
    io.AddMouseButtonEvent(0, true);
    frame();
    io.AddMouseButtonEvent(0, false);
    frame(releaseFrames);
}

void key(ImGuiKey k) {
    auto& io = ImGui::GetIO();
    io.AddKeyEvent(k, true);
    frame();
    io.AddKeyEvent(k, false);
    frame(3);
}

void edit(const char* label, const char* text) {
    click(label);
    auto& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    key(ImGuiKey_A);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    io.AddInputCharactersUTF8(text);
    frame(2);
    key(ImGuiKey_Enter);
}

FilterProfile current() { return *filter_svc::configSnapshot().activeProfile(); }

void reset(bool precision, int count = 1) {
    panel = {};
    check(filter_svc::updateConfig([&](FilterConfig& cfg) {
        cfg = {};
        cfg.ensureValid();
        cfg.enabled = true;
        auto& profile = *cfg.activeProfile();
        profile.fallback = VisibilityAction::Hide;
        for (int i = 1; i <= count; ++i) {
            const auto name = "rule" + std::to_string(i);
            if (precision) {
                PrecisionRule r;
                r.id = i;
                r.name = name;
                r.primaryBaseRecord = "test/base.dbr";
                r.baseName = "Sword";
                r.targetBaseRecords = {r.primaryBaseRecord};
                r.action.visibility = VisibilityAction::Show;
                profile.precisionRules.push_back(r);
            } else {
                GeneralRule r;
                r.id = i;
                r.name = name;
                r.action.visibility = VisibilityAction::Show;
                profile.generalRules.push_back(r);
            }
        }
    }), "初始化合成配置");
    frame(5);
}

struct Drop : IItemView {
    int effectiveClass() override { return 2; }
    int baseClass() override { return 2; }
    int prefixClass() override { return 2; }
    int suffixClass() override { return 2; }
    int reqLevel() override { return 100; }
    bool isAscended() override { return false; }
    std::string_view baseRecord() override { return "test/base.dbr"; }
    std::string_view prefixRecord() override { return "test/pre1.dbr"; }
    std::string_view suffixRecord() override { return "test/post1.dbr"; }
    std::string_view ascendant1() override { return {}; }
    std::string_view ascendant2() override { return {}; }
    std::string_view setRecord() override { return {}; }
    int stashCountSameBase() override { return 0; }
    float readStat(const StatSpec&) override { return 100; }
};

FilterDecision decide() {
    Drop item;
    return evaluate(*filter_svc::compiledProfile(), item, filter_svc::affixStatIndex().get());
}

void loadIndex() {
    check(filter_svc::loadCodexIndexFromPath(testRoot + "\\codex.db"), "加载合成图鉴");
}

void catalog() {
    codex::Database db;
    codex::Catalog cat;
    auto add = [&](codex::Kind k, std::string path, const char* family, const char* name, int lv) {
        codex::Entry e;
        e.kind = k;
        e.path = "test/" + path + ".dbr";
        e.family = family;
        e.name = name;
        e.level = lv;
        e.grade = 2;
        e.slot = "手";
        cat.entries.push_back(e);
    };
    add(codex::Kind::Base, "base", "b", "Sword", 94);
    add(codex::Kind::Base, "base0", "b", "Sword", 84);
    add(codex::Kind::Base, "axe", "x", "Axe", 94);
    add(codex::Kind::Prefix, "pre1", "p", "锐利", 84);
    add(codex::Kind::Prefix, "pre2", "p", "锐利", 94);
    add(codex::Kind::Prefix, "prex", "px", "强壮", 94);
    add(codex::Kind::Suffix, "post1", "s", "力量", 94);
    cat.pools.push_back({"test/base.dbr", "sword", "boss", codex::Slot::RarePrefix, {1, 200, 10}});
    cat.members.push_back({"sword", "test/pre1.dbr", {1, 200, 10}});
    cat.members.push_back({"sword", "test/pre2.dbr", {1, 200, 10}});
    cat.pools.push_back({"test/axe.dbr", "axe", "boss", codex::Slot::RarePrefix, {1, 200, 10}});
    cat.members.push_back({"axe", "test/prex.dbr", {1, 200, 10}});
    check(db.open(testRoot + "\\codex.db") && db.replace(cat, "synthetic"), "创建合成图鉴");
    loadIndex();
}

void reload() {
    filter_svc::flushPendingSave(true);
    filter_svc::init(testRoot);
    loadIndex();
    frame(4);
}

void typeText(const char* text) {
    ImGui::GetIO().AddInputCharactersUTF8(text);
    frame(2);
}

void testPopupFocus() {
    reset(false);
    // 第一帧测量、第二帧显示，弹出后不点击输入框直接输入。
    click("+ 词缀", 0, 2);
    typeText("r");
    const bool autoTyped = std::string(panel.affixSearch) == "r";
    edit("##affixSearch", "锐利");
    check(std::string(panel.affixSearch) == "锐利", "首次打开后点击搜索框可输入中文");
    check(autoTyped, "首次打开通用词缀选择器直接接收首个字符");
    click("取消");
    click("+ 词缀");
    typeText("强");
    check(std::string(panel.affixSearch) == "强" && find("[前缀] 强壮 (1档)") && !find("[前缀] 锐利 (2档)"),
          "重新打开词缀选择器直接输入中文并筛选");
    click("##pickerSlot");
    click("后缀");
    check(panel.pickerSlot == AffixSlot::Suffix, "自动聚焦不阻碍槽位切换");
    check(ImGui::GetIO().WantTextInput, "选完槽位可继续输入");
    click("取消");

    click("+ 词缀属性");
    click("攻击能力 OA##pickAs");
    typeText("oa");
    check(std::string(panel.statSearch) == "oa", "词缀属性选择器直接输入");
    key(ImGuiKey_Enter);
    key(ImGuiKey_Escape);
    click("属于套装##set");
    click("+ 选择指定套装");
    typeText("套装");
    check(std::string(panel.setSearch) == "套装", "套装选择器直接输入");
    key(ImGuiKey_Enter);
    key(ImGuiKey_Escape);

    reset(true);
    click("+ 装备属性");
    click("攻击能力 OA##pickStat");
    typeText("oa");
    check(std::string(panel.statSearch) == "oa", "装备属性选择器直接输入");
    key(ImGuiKey_Enter);
    key(ImGuiKey_Escape);
    click("更换装备##base");
    typeText("sword");
    check(std::string(panel.basePickerSearch) == "sword", "目标装备选择器直接输入");
    key(ImGuiKey_Escape);
    check(!panel.basePickerSearch[0] && GImGui->OpenPopupStack.Size == 1, "Esc 先撤销装备搜索文本");
    key(ImGuiKey_Escape);
    check(GImGui->OpenPopupStack.empty(), "再次 Esc 退出装备选择");
    for (const char* item : {"新建空白方案", "重命名当前方案"}) {
        click("方案管理");
        click(item);
        const std::string initial = panel.profileNameBuf;
        typeText("测试");
        check(std::string(panel.profileNameBuf) == "测试", "方案名称直接输入可替换默认值");
        key(ImGuiKey_Escape);
        check(initial == panel.profileNameBuf && GImGui->OpenPopupStack.Size == 1, "Esc 优先还原方案名称");
        click("取消");
    }
}

void testSelection() {
    reset(false, 3);
    edit("##ruleSearch", "rule2");
    click("隐藏##act");
    auto rules = current().generalRules;
    check(panel.selectedRuleId == 2 && rules[0].action.visibility == VisibilityAction::Show &&
          rules[1].action.visibility == VisibilityAction::Hide, "UI-01 搜索后编辑可见规则");
    click("复制规则##gen");
    edit("##genName", "renamed");
    check(panel.selectedRuleId == 4 && find("#4 renamed##gen"), "UI-01 改名后固定编辑中的副本");
    click("删除规则##gen");
    check(panel.pendingDeleteRuleId == 4, "UI-01 删除指向编辑中的副本");
    click("确认删除##rule");
    check(panel.selectedRuleId == 2 && current().generalRules.size() == 3, "UI-01 删除后回到可见行");
    click("方案管理");
    click("复制当前方案");
    auto copy = current();
    check(panel.selectedRuleId == copy.generalRules[1].id && panel.selectedRuleId != 2,
          "UI-04 复制方案后保留筛选和选中位置");
    click("显示##act");
    check(filter_svc::configSnapshot().profiles.front().generalRules[1].action.visibility == VisibilityAction::Hide,
          "UI-04 副本编辑不影响原方案");
    edit("##ruleSearch", "missing");
    check(!find("复制规则##gen") && !find("删除规则##gen") && !panel.selectedRuleId, "UI-01 零结果禁止误操作");
    reset(false, 80);
    click("复制规则##gen");
    const auto* last = find("#81 rule1##gen");
    check(last && !last->box.IsInverted() && panel.selectedRuleId == 81, "UI-05 自动定位长列表副本");
    click("隐藏##act");
    check(current().generalRules.back().action.visibility == VisibilityAction::Hide &&
          decide().matchedRuleId == 1, "UI-05 副本可编辑且保留首条命中语义");
}

void testAffixes(bool precision) {
    reset(precision);
    auto condition = [&] {
        auto p = current();
        const auto& conditions = precision ? p.precisionRules.front().conditions : p.generalRules.front().conditions;
        check(conditions.size() == 1, "仅有一条指定词缀条件");
        return conditions.front();
    };
    click("+ 词缀");
    check(decide().matchedRuleId == 1 && !filter_svc::persistenceStatus().dirtyPending,
          "UI-06 未选择时不更改已生效的条件");
    click("取消");
    reload();
    check(decide().matchedRuleId == 1, "UI-06 取消后重读仍显示");
    click("+ 词缀");
    click("[前缀] 锐利 (2档)");
    click("自选多档位##afCustom");
    click("Lv94##at1");
    check(condition().affixPaths.size() == 1, "选择单档词缀");
    reload();
    click("锐利##pickAffix");
    typeText("锐");
    check(std::string(panel.affixSearch) == "锐", "通用与精准规则重选词缀时直接输入");
    click("[前缀] 锐利 (2档)");
    check(!condition().allTiers && condition().affixPaths.size() == 1, "UI-08 重载重选保留单档");
    click("##afSlot");
    click("任意词缀");
    click("锐利##pickAffix");
    click("[前缀] 锐利 (2档)");
    check(condition().affixSlot == AffixSlot::Any && !condition().allTiers, "UI-08 保留任意槽位");
    click("##afSlot");
    click("前缀");
    click("##afSlot");
    click("后缀");
    typeText("力");
    check(std::string(panel.affixSearch) == "力", "切到新槽位弹窗后直接输入");
    check(condition().affixSlot == AffixSlot::Prefix && decide().matchedRuleId == 1,
          "UI-02 选定新词缀之前仍匹配旧条件");
    click("取消");
    check(condition().affixSlot == AffixSlot::Prefix, "UI-02 取消换槽保留前缀");
    click("##afSlot");
    click("后缀");
    click("[后缀] 力量 (1档)");
    reload();
    const auto changed = condition();
    check(changed.affixSlot == AffixSlot::Suffix && changed.affixPaths == std::vector<std::string>{"test/post1.dbr"} &&
          decide().matchedRuleId == 1, "UI-02 后缀与路径一起提交，重读后仍命中");
}

void testPrecision() {
    reset(true);
    click("+ 词缀");
    click("[前缀] 锐利 (2档)");
    click("自选多档位##tm2");
    click("复制规则##pre");
    click("Lv84##btier0");
    click("Lv94##btier1");
    const auto rules = current().precisionRules;
    check(rules.size() == 2 && rules[0].targetBaseRecords.front() == "test/base.dbr" &&
          rules[1].targetBaseRecords == std::vector<std::string>{"test/base0.dbr"}, "UI-10 复制自选单档仍可独立编辑");
    check(overlay::countPrecisionRulesForBase("test/base.dbr") == 1 &&
          overlay::countPrecisionRulesForBase("test/base0.dbr") == 1, "UI-09 不统计已取消的主档");
    click("更换装备##base");
    click("Axe   手 · Lv94##pick");
    frame(2, true);
    check(current().precisionRules[1].conditions.front().affixName == "锐利" &&
          captured.find("当前候选中没有此词缀") != std::string::npos, "UI-07 保留并提示核对跨底材词缀");
    click("锐利##pickAffix");
    click("[前缀] 强壮 (1档)");
    frame(2, true);
    check(captured.find("当前候选中没有此词缀") == std::string::npos, "UI-07 更换可用词缀后提示消失");
}

void testImportedAffixOrder() {
    reset(true, 0);
    overlay::FilterLinkRequest link;
    link.baseRecord = "test/base.dbr";
    link.autoAddAffixes = true;
    link.prefixRecord = "test/pre1.dbr";
    overlay::openFilterWithItem(link);
    check(filter_svc::updateConfig([](FilterConfig& cfg) {
        auto& rule = cfg.activeProfile()->precisionRules.at(0);
        rule.name = "导入备注";
        rule.conditions.at(0).affixPaths = {"test/pre2.dbr", "test/pre1.dbr"};
    }), "模拟外部导入的逆序档位");
    reload();
    overlay::openFilterWithItem(link);
    const auto rules = current().precisionRules;
    check(rules.size() == 1 && rules[0].name == "导入备注" &&
          rules[0].conditions[0].affixPaths.front() == "test/pre2.dbr" && panel.selectedRuleId == rules[0].id,
          "相同档位不同顺序只定位原规则，保留备注和首路径");
    link.prefixRecord = "test/prex.dbr";
    overlay::openFilterWithItem(link);
    check(current().precisionRules.size() == 2, "不同词缀仍建立新规则");
}

void testModals() {
    reset(false);
    auto escape = [] {
        check(GImGui->OpenPopupStack.Size == 1, "UI-11 弹窗已打开");
        key(ImGuiKey_Escape);
        check(GImGui->OpenPopupStack.empty(), "UI-11 Esc 取消弹窗");
    };
    click("删除规则##gen");
    escape();
    click("+ 添加精准规则");
    escape();
    click("方案管理");
    click("复制当前方案");
    for (const char* item : {"新建空白方案", "重命名当前方案", "删除当前方案"}) {
        click("方案管理");
        click(item);
        escape();
    }
    check(filter_svc::configSnapshot().profiles.size() == 2 && current().generalRules.size() == 1,
          "UI-11 Esc 不新建、不删除");
}

void testReadOnly() {
    const auto path = filter_svc::configFilePath();
    const std::string future = R"({"schemaVersion":22,"profiles":[]})";
    std::ofstream(path) << future;
    filter_svc::init(testRoot);
    frame(4);
    check(!find("+ 添加通用规则") && !find("方案管理"), "UI-03 保护状态不能建立无法保存的编辑");
    overlay::FilterLinkRequest link;
    link.baseRecord = "test/base.dbr";
    overlay::openFilterWithItem(link);
    check(current().precisionRules.empty() && !filter_svc::persistenceStatus().dirtyPending,
          "UI-03 联动入口不能绕过只读保护");
    click("重试读取配置");
    std::string actual;
    std::getline(std::ifstream(path), actual);
    check(actual == future && !find("方案管理"), "UI-03 重试失败仍保护原文件");
    std::ofstream(path) << serializeConfigJson(filter_svc::configSnapshot());
    click("重试读取配置");
    check(find("方案管理"), "UI-03 重试成功恢复编辑");
}

void testLayout() {
    ImGui::GetIO().DisplaySize = {980, 620};
    reset(false);
    click("掉落日志");
    unsigned checked = 0;
    for (auto* w : GImGui->Windows) {
        if (w->Active && (std::strstr(w->Name, "/##rulesScroll_") || std::strstr(w->Name, "/##genBody_"))) {
            check(w->Size.y >= 105, "UI-13 小窗口展开日志后仍保留编辑空间");
            ++checked;
        }
    }
    check(checked == 2, "UI-13 列表和编辑器均可见");
    click("复制规则##gen");
    check(current().generalRules.size() == 2, "UI-13 小窗口仍可复制");
}
}  // namespace

int main(int argc, char** argv) {
    check(argc == 2 && std::filesystem::is_directory(argv[1]) && std::filesystem::is_empty(argv[1]),
          "测试必须使用独立空目录");
    testRoot = argv[1];
    filter_svc::init(testRoot);
    catalog();
    for (bool compact : {false, true}) {
        auto& ctx = *ImGui::CreateContext();
        ctx.TestEngineHookItems = true;
        auto& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        io.DisplaySize = {1500, 1150};
        io.IniFilename = io.LogFilename = nullptr;
        ImFontConfig font;
        font.SizePixels = compact ? 30.0f : 13.0f;
        io.Fonts->AddFontDefault(&font);
        io.Fonts->Build();
        overlay::panelStyle::apply();
        if (compact) {
            testLayout();
        } else {
            testPopupFocus();
            testSelection();
            testAffixes(false);
            testAffixes(true);
            testPrecision();
            testImportedAffixOrder();
            testModals();
            testReadOnly();
        }
        ImGui::DestroyContext();
    }
    std::printf("过滤面板 ImGui 交互回归通过，共 %d 项检查\n", checks);
}
