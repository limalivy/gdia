#include "ui/panel_filters.h"
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

#include "imgui.h"

#include "core/panel_model.h"
#include "core/text.h"
#include "ui/panel_style.h"
#include "ui/panel_widgets.h"

namespace gdia {
namespace overlay {
namespace {

enum class IntParseResult : uint8_t { Empty, Valid, Invalid };

IntParseResult parseStatLimitStrict(const char* input, int& outValue) {
    if (!input) return IntParseResult::Empty;
    const char* p = input;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '\0') return IntParseResult::Empty;
    char* end = nullptr;
    errno = 0;
    const long long value = std::strtoll(p, &end, 10);
    if (end == p) return IntParseResult::Invalid;
    while (*end == ' ' || *end == '\t') ++end;
    if (*end != '\0') return IntParseResult::Invalid;
    if (errno == ERANGE ||
        value < static_cast<long long>((std::numeric_limits<int>::min)()) ||
        value > static_cast<long long>((std::numeric_limits<int>::max)())) {
        return IntParseResult::Invalid;
    }
    outValue = static_cast<int>(value);
    return IntParseResult::Valid;
}

void normalizeStatRangeIfIdle(PanelViewState& state) {
    if (!state.statRangeEditing && !state.statMinInvalid && !state.statMaxInvalid &&
        state.statMinText[0] && state.statMaxText[0] && state.statMin > state.statMax) {
        std::swap(state.statMin, state.statMax);
        std::swap(state.statMinText, state.statMaxText);
    }
}

void drawLevelFields(PanelViewState& state, float fieldWidth) {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Lv");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fieldWidth);
    ImGui::InputInt("##lmin", &state.levelMin, 0, 0);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("下限为 0 时包含尚未刷新等级的装备。");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fieldWidth);
    ImGui::InputInt("##lmax", &state.levelMax, 0, 0);
}

void drawStatFields(PanelViewState& state) {
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::InputTextWithHint("##stat", "属性关键词", state.statName, sizeof(state.statName));
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##statPresets", "常用属性")) {
        for (const char* preset : {"物理伤害", "穿刺伤害", "火焰伤害", "冰冷伤害", "闪电伤害", "流血伤害",
                                   "火焰抗性", "冰冷抗性", "闪电抗性", "毒酸抗性", "元素抗性",
                                   "攻击能力", "防御能力", "攻击速度", "移动速度", "生命值"}) {
            if (ImGui::Selectable(preset, std::strcmp(preset, state.statName) == 0))
                std::snprintf(state.statName, sizeof(state.statName), "%s", preset);
        }
        ImGui::EndCombo();
    }
    const float width = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    ImGui::SetNextItemWidth(width);
    const bool minEdited = ImGui::InputTextWithHint("##statmin", "整数下限", state.statMinText,
                                                    sizeof(state.statMinText), ImGuiInputTextFlags_CharsDecimal);
    const bool minActive = ImGui::IsItemActive();
    if (minEdited) {
        int parsed = 0;
        const auto res = parseStatLimitStrict(state.statMinText, parsed);
        if (res == IntParseResult::Empty) {
            state.statMin = panel::kStatMinDefault;
            state.statMinInvalid = false;
        } else if (res == IntParseResult::Valid) {
            state.statMin = parsed;
            state.statMinInvalid = false;
        } else {
            state.statMinInvalid = true;
        }
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(width);
    const bool maxEdited = ImGui::InputTextWithHint("##statmax", "整数上限", state.statMaxText,
                                                    sizeof(state.statMaxText), ImGuiInputTextFlags_CharsDecimal);
    const bool maxActive = ImGui::IsItemActive();
    if (maxEdited) {
        int parsed = 0;
        const auto res = parseStatLimitStrict(state.statMaxText, parsed);
        if (res == IntParseResult::Empty) {
            state.statMax = panel::kStatMaxDefault;
            state.statMaxInvalid = false;
        } else if (res == IntParseResult::Valid) {
            state.statMax = parsed;
            state.statMaxInvalid = false;
        } else {
            state.statMaxInvalid = true;
        }
    }
    state.statRangeEditing = minActive || maxActive;
    normalizeStatRangeIfIdle(state);
    if (state.statMinInvalid || state.statMaxInvalid) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot),
                           "数值区间仅支持整数，当前保留上次有效条件");
        ImGui::PopTextWrapPos();
    }
}

void drawQualityFilter(const IPanelHost& host, PanelViewState& state, float width, int count) {
    char selected[40];
    std::snprintf(selected, sizeof(selected), "%d 档品质", count);
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo("##quality", count == 5 ? "全部品质" : selected)) {
        const char* names[] = {"普通", "魔法", "稀有", "史诗", "传奇"};
        for (int i = 0; i < 5; ++i) {
            ImGui::PushStyleColor(ImGuiCol_CheckMark, colorForClass(host, text::kNormalClass + i));
            ImGui::Checkbox(names[i], &state.rar[i]);
            ImGui::PopStyleColor();
        }
        ImGui::EndCombo();
    }
}

}  // namespace

namespace panel_detail {

void drawTypeFilter(PanelViewState& state, float width) {
    const auto& types = state.query.types();
    if (!state.typeFilter.empty() && std::find(types.begin(), types.end(), state.typeFilter) == types.end())
        state.typeFilter.clear();
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo("##type", !state.typeFilter.empty() ? state.typeFilter.c_str() : "全部类型")) {
        if (ImGui::Selectable("全部类型", state.typeFilter.empty())) state.typeFilter.clear();
        for (const auto& type : types)
            if (ImGui::Selectable(type.c_str(), state.typeFilter == type)) state.typeFilter = type;
        ImGui::EndCombo();
    }
}

void drawFilterOptions(const IPanelHost& host, PanelViewState& state, bool horizontal,
                       float qualityWidth, float typeWidth, int qualityCount) {
    drawQualityFilter(host, state, horizontal ? qualityWidth : -1.0f, qualityCount);
    if (horizontal) ImGui::SameLine();
    drawTypeFilter(state, horizontal ? typeWidth : -1.0f);
    if (horizontal) ImGui::SameLine();
    ImGui::Checkbox("镶嵌", &state.socketedOnly);
    ImGui::SameLine();
    ImGui::Checkbox("飞升", &state.ascendedOnly);
    if (!horizontal) {
        ImGui::Separator();
        drawStatFields(state);
        return;
    }
    ImGui::SameLine();
    if (ImGui::Button("属性")) ImGui::OpenPopup("属性筛选");
    ImGui::SetNextWindowSizeConstraints(ImVec2(270, 0), ImVec2(420, 600));
    if (ImGui::BeginPopup("属性筛选")) {
        drawStatFields(state);
        ImGui::EndPopup();
    }
}

void drawToolbar(IPanelHost& host, const PanelHostSnapshot& snap, PanelViewState& state, bool storeBlocked) {
    if (!beginSurface("toolbar", ImVec2(0, ImGui::GetFrameHeight() + 22.0f))) {
        ImGui::EndChild();
        return;
    }
    const bool busy = snap.refresh.busy;
    const char* mode = snap.world.hardcore ? "专家" : "普通";
    const float start = ImGui::GetCursorPosX();
    const float width = ImGui::GetContentRegionAvail().x;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float padding = ImGui::GetStyle().FramePadding.x * 2.0f;
    const float icon = ImGui::GetFrameHeight();
    const float iconsWidth = 4 * icon + 3 * gap;
    const float modeWidth = ImGui::CalcTextSize(mode).x + 14.0f;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(mode);
    const ImVec2 statusMin = ImGui::GetItemRectMin(), statusMax = ImGui::GetItemRectMax();
    ImGui::GetWindowDrawList()->AddCircleFilled(
        ImVec2(statusMax.x + 8, (statusMin.y + statusMax.y) * 0.5f), 2.8f,
        ImGui::GetColorU32(snap.world.gameConnected ? IM_COL32(104, 201, 138, 255) : panelStyle::dim));

    float rightWidth = iconsWidth;
    const int qualityCount = static_cast<int>(std::count(std::begin(state.rar), std::end(state.rar), true));
    const bool levelActive = state.levelMin != 0 || state.levelMax != 100;
    const bool statActive = state.statName[0] || state.statMinText[0] || state.statMaxText[0];
    const int filterCount = levelActive + (qualityCount != 5) + (!state.typeFilter.empty()) +
                            state.socketedOnly + state.ascendedOnly + statActive;
    const bool anyFilter = state.search[0] || filterCount;
    char filters[40];
    std::snprintf(filters, sizeof(filters), filterCount ? "筛选 %d" : "筛选", filterCount);
    const float compactWidth = ImGui::CalcTextSize(filters).x + padding;
    const float levelField = ImGui::CalcTextSize("100").x + padding + 4.0f;
    const float levelWidth = ImGui::CalcTextSize("Lv").x + ImGui::CalcTextSize("~").x + levelField * 2.0f + gap * 3.0f;
    const float qualityWidth = ImGui::CalcTextSize("全部品质").x + padding + icon;
    const float typeWidth = ImGui::CalcTextSize("全部类型").x + padding + icon;
    const float attrWidth = ImGui::CalcTextSize("属性").x + padding;
    const float flagsWidth = ImGui::CalcTextSize("镶嵌").x + ImGui::CalcTextSize("飞升").x +
                             (icon + ImGui::GetStyle().ItemInnerSpacing.x) * 2.0f;
    const float advancedWidth = qualityWidth + typeWidth + flagsWidth + attrWidth + gap * 4.0f;
    const float clearWidth = ImGui::CalcTextSize("清除条件").x + padding;
    const float minSearch = std::max(132.0f, ImGui::CalcTextSize("关键词 / 拼音").x + padding);
    const float base = modeWidth + minSearch + compactWidth + iconsWidth + 3.0f * gap;
    const bool showClear = width >= base + clearWidth + gap;
    if (showClear) rightWidth += clearWidth + gap;
    const float withLevel = base + (showClear ? clearWidth + gap : 0.0f) + levelWidth + gap;
    const bool showLevels = width >= withLevel;
    const bool inlineFilters = showLevels && width >= withLevel - compactWidth + advancedWidth;
    const float searchWidth = width - modeWidth - rightWidth - (inlineFilters ? advancedWidth : compactWidth) -
                              (showLevels ? levelWidth + gap : 0.0f) - 3.0f * gap;

    ImGui::BeginDisabled(busy);
    ImGui::SameLine(0, 14.0f + gap);
    ImGui::SetNextItemWidth(std::max(80.0f, searchWidth));
    ImGui::InputTextWithHint("##search", "关键词 / 拼音", state.search, sizeof(state.search));
    if (showLevels) {
        ImGui::SameLine();
        drawLevelFields(state, levelField);
    }
    ImGui::SameLine();
    if (inlineFilters) {
        drawFilterOptions(host, state, true, qualityWidth, typeWidth, qualityCount);
    } else {
        const std::string button = std::string(filters) + "###filters";
        if (ImGui::Button(button.c_str())) ImGui::OpenPopup("筛选条件");
        ImGui::SetNextWindowSizeConstraints(ImVec2(285, 0), ImVec2(420, 620));
        if (ImGui::BeginPopup("筛选条件")) {
            if (!showLevels) drawLevelFields(state, levelField);
            drawFilterOptions(host, state, false, qualityWidth, typeWidth, qualityCount);
            if (!showClear && anyFilter && textButton("清除条件", panelStyle::dim)) state.clearFilters();
            ImGui::EndPopup();
        }
    }

    const float rightX = start + width - rightWidth;
    if (ImGui::GetCursorPosX() <= rightX) ImGui::SameLine(rightX);
    else ImGui::SameLine();
    if (showClear) {
        if (anyFilter) {
            if (textButton("清除条件", panelStyle::dim)) state.clearFilters();
        } else {
            ImGui::Dummy(ImVec2(clearWidth, icon));
        }
        ImGui::SameLine();
    }
    if (toolbarIcon(ToolbarIcon::Sort, "##sort", "排序", state.sort != 0)) ImGui::OpenPopup("排序选项");
    if (ImGui::BeginPopup("排序选项")) {
        const char* sorts[] = {"等级降序", "等级升序", "名称", "最近入库", "数量降序"};
        for (int i = 0; i < IM_ARRAYSIZE(sorts); ++i) {
            if (ImGui::Selectable(sorts[i], state.sort == i)) {
                state.sort = i;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    if (toolbarIcon(state.grid ? ToolbarIcon::Grid : ToolbarIcon::List, "##view",
                    state.grid ? "切换为列表" : "切换为缩略图"))
        state.setGridView(!state.grid);
    ImGui::EndDisabled();
    ImGui::SameLine();
    const ImU32 settingsDot =
        (snap.settings.interaction.groundPickup || snap.settings.lootFilterConfig.enabled)
            ? IM_COL32(104, 201, 138, 255)
            : (snap.refresh.dataChanged && snap.refresh.canRefreshCache) ? panelStyle::goldHot : 0;
    if (toolbarIcon(ToolbarIcon::Settings, "##settings", "设置", false, settingsDot))
        ImGui::OpenPopup("设置##toolbar");
    drawSettingsPopup(host, snap, state.popups, storeBlocked, state.fullscreen);
    ImGui::SameLine();
    ImGui::BeginDisabled(busy);
    if (toolbarIcon(ToolbarIcon::Close, "##close", "关闭（ESC / F8）")) {
        host.requestClosePanel();
    }
    ImGui::EndDisabled();
    ImGui::EndChild();
}

DescQueryParams currentFilters(PanelViewState& state, int modeKey, bool readOnly) {
    normalizeStatRangeIfIdle(state);
    if (state.query.typesMode() != modeKey) state.typeFilter.clear();
    DescQueryParams cur;
    cur.search = state.search;
    cur.statName = state.statName;
    cur.levelMin = state.levelMin;
    cur.levelMax = state.levelMax;
    cur.statMin = state.statMin;
    cur.statMax = state.statMax;
    cur.typeLabel = state.typeFilter;
    cur.sort = state.sort;
    cur.hardcore = modeKey != 0;
    cur.socketedOnly = state.socketedOnly;
    cur.ascendedOnly = state.ascendedOnly;
    cur.grouped = state.grid;
    cur.restrictToSnapshot = readOnly;
    cur.pinnedId = state.pinned;
    for (int i = 0; i < 5; ++i) cur.rar[i] = state.rar[i];
    return cur;
}

}  // namespace panel_detail
}  // namespace overlay
}  // namespace gdia
