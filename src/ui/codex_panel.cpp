#include "ui/codex_panel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>

#include "imgui.h"

#include "core/text.h"
#include "gdia.h"
#include "platform/arz.h"
#include "platform/codex_store.h"
#include "platform/filter_service.h"
#include "platform/icons.h"
#include "platform/paths.h"
#include "ui/filter_panel.h"
#include "ui/panel_style.h"

namespace gdia::overlay {
namespace {

using namespace codex;

const char* const qualities[] = {"普通", "魔法", "稀有", "史诗", "传奇"};
const char* const tabs[] = {"底材", "前缀", "后缀", "特殊词缀"};

struct View {
    Query query;
    char name[160]{}, stat[120]{}, low[24]{}, high[24]{};
    std::string mod;
    std::vector<std::string> mods;
    bool modsLoaded = false;
    bool grid = false, dirty = true, resetList = false, resetDetail = false;
    double due = 0;
    uint64_t seq = 0, epoch = 0, version = 0;
    int mode = -1;
};

View& view() {
    static View v;
    return v;
}

ImVec4 tint(int grade) {
    const auto* color = arz::textStyleColor(3 + std::clamp(grade, 0, 4));
    if (color) return ImVec4(color->r, color->g, color->b, 1.0f);
    const ImU32 grades[] = {panelStyle::ink, IM_COL32(238, 203, 101, 255),
        IM_COL32(110, 195, 97, 255), IM_COL32(120, 172, 241, 255), IM_COL32(189, 138, 229, 255)};
    return panelStyle::color(grades[std::clamp(grade, 0, 4)]);
}

bool button(const char* name, bool selected = false) {
    if (selected) {
        ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::goldHot));
        ImGui::PushStyleColor(ImGuiCol_Border, panelStyle::color(panelStyle::gold));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Border, panelStyle::color(panelStyle::edge));
    }
    const bool clicked = ImGui::Button(name);
    ImGui::PopStyleColor(selected ? 2 : 1);
    return clicked;
}

bool beginCard(const char* id, ImVec2 size) {
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12, 10));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, panelStyle::color(panelStyle::pane));
    ImGui::PushStyleColor(ImGuiCol_Border, panelStyle::color(panelStyle::edge));
    const bool shown = ImGui::BeginChild(id, size, ImGuiChildFlags_Border);
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
    return shown;
}

void richText(const std::string& raw, const ImVec4& base) {
    if (raw.find_first_of("^&{}\r\n") == raw.npos) {
        ImGui::PushStyleColor(ImGuiCol_Text, base);
        ImGui::TextWrapped("%s", raw.c_str());
        ImGui::PopStyleColor();
        return;
    }
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float size = ImGui::GetFontSize();
    const float line = ImGui::GetTextLineHeight();
    ImFont* font = ImGui::GetFont();
    auto* draw = ImGui::GetWindowDrawList();
    ImVec2 cursor = origin;
    text::GameText gameText(raw);
    while (const auto span = gameText.next()) {
        if (span.text == "\n") {
            cursor = ImVec2(origin.x, cursor.y + line);
            continue;
        }
        const auto color = span.color ? ImVec4(span.color->r, span.color->g, span.color->b, base.w) : base;
        const auto* begin = span.text.data();
        const auto* end = begin + span.text.size();
        while (begin < end) {
            const float available = origin.x + width - cursor.x;
            const auto* cut = font->CalcWordWrapPositionA(size / font->FontSize, begin, end, std::max(1.0f, available));
            if (cut == begin) {
                if (cursor.x > origin.x) {
                    cursor = ImVec2(origin.x, cursor.y + line);
                    continue;
                }
                ++cut;
                while (cut < end && (static_cast<unsigned char>(*cut) & 0xc0) == 0x80) ++cut;
            }
            draw->AddText(font, size, cursor, ImGui::GetColorU32(color), begin, cut);
            cursor.x += font->CalcTextSizeA(size, 1e8f, 0, begin, cut).x;
            begin = cut;
            if (begin < end) {
                cursor = ImVec2(origin.x, cursor.y + line);
                while (begin < end && (*begin == ' ' || *begin == '\t')) ++begin;
            }
        }
    }
    ImGui::Dummy(ImVec2(0, cursor.y - origin.y + line));
}

void showIcon(const Row& row, ImVec2 box, ImVec2 position) {
    ItemRecord item;
    item.baseRecord = row.path;
    item.bitmapName = row.icon;
    uint32_t w = 0, h = 0;
    auto* srv = icons::srvOf(item, &w, &h);
    if (!srv || !w || !h) return;
    const float scale = std::min(box.x / w, box.y / h);
    const ImVec2 size(w * scale, h * scale);
    const ImVec2 a(position.x + (box.x - size.x) / 2, position.y + (box.y - size.y) / 2);
    ImGui::GetWindowDrawList()->AddImage(reinterpret_cast<ImTextureID>(srv), a, ImVec2(a.x + size.x, a.y + size.y));
}

void changed(View& v, bool clear = false, bool debounce = false) {
    if (clear) {
        v.query.filter.page = 0;
        v.query.selection.clear();
        v.query.relationPage = 0;
        v.query.relationSlot = -1;
        v.query.tierCompare = 0;
        v.resetList = true;
        v.resetDetail = true;
    }
    v.dirty = true;
    v.due = ImGui::GetTime() + (debounce ? 0.13 : 0.0);
}

void clearFilters(View& v) {
    const int tab = v.query.filter.pageKind;
    v.query.filter = {};
    v.query.filter.pageKind = tab;
    v.name[0] = v.stat[0] = v.low[0] = v.high[0] = 0;
    changed(v, true);
}

int tabFor(Kind kind) {
    if (kind == Kind::Base) return 0;
    if (kind == Kind::Prefix || kind == Kind::UniquePrefix) return 1;
    if (kind == Kind::Suffix || kind == Kind::UniqueSuffix) return 2;
    return 3;
}

void select(View& v, const Row& row, bool follow = false) {
    if (follow) {
        clearFilters(v);
        v.query.filter.pageKind = tabFor(row.kind);
        if (row.flags & Flag::Unreferenced) v.query.filter.showHidden = true;
    }
    v.query.selection = row.path;
    v.query.relationSlot = -1;
    v.query.relationPage = 0;
    v.query.tierCompare = 0;
    v.resetDetail = true;
    changed(v);
}

double limit(const char* s, double fallback) {
    char* end = nullptr;
    const double n = std::strtod(s, &end);
    return end == s || *end || !std::isfinite(n) ? fallback : n;
}

void filterPopup(View& v, const Page* page, bool& popupOpen) {
    if (!ImGui::BeginPopup("图鉴筛选")) return;
    popupOpen = true;
    auto& f = v.query.filter;
    bool updated = false;
    ImGui::SetNextItemWidth(180);
    if (ImGui::BeginCombo("部位", f.slot.empty() ? "全部部位" : f.slot.c_str())) {
        if (ImGui::Selectable("全部部位", f.slot.empty())) { f.slot.clear(); updated = true; }
        if (page) {
            for (const auto& type : page->types)
                if (ImGui::Selectable(type.c_str(), f.slot == type)) { f.slot = type; updated = true; }
        }
        ImGui::EndCombo();
    }
    if (f.pageKind != 3) {
        ImGui::SetNextItemWidth(180);
        if (ImGui::BeginCombo("品质", f.grade < 0 ? "全部品质" : qualities[f.grade])) {
            if (ImGui::Selectable("全部品质", f.grade < 0)) { f.grade = -1; updated = true; }
            const int first = f.pageKind == 0 ? 0 : 1;
            const int last = f.pageKind == 0 ? 4 : 2;
            for (int i = first; i <= last; ++i)
                if (ImGui::Selectable(qualities[i], f.grade == i)) { f.grade = i; updated = true; }
            ImGui::EndCombo();
        }
    }
    if (f.pageKind != 0) {
        ImGui::SetNextItemWidth(180);
        if (ImGui::BeginCombo("类别", f.kind < 0 ? "全部类别" : kindLabel(static_cast<Kind>(f.kind), f.grade))) {
            if (ImGui::Selectable("全部类别", f.kind < 0)) { f.kind = -1; updated = true; }
            for (int i = 1; i <= static_cast<int>(Kind::Component); ++i) {
                auto kind = static_cast<Kind>(i);
                if (tabFor(kind) != f.pageKind) continue;
                const char* name = kind == Kind::Prefix ? "通用前缀" :
                                   kind == Kind::Suffix ? "通用后缀" : kindLabel(kind);
                if (ImGui::Selectable(name, f.kind == i)) { f.kind = i; updated = true; }
            }
            ImGui::EndCombo();
        }
    }
    ImGui::SetNextItemWidth(82);
    updated |= ImGui::InputInt("##起始等级", &f.minLevel, 0);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(82);
    updated |= ImGui::InputInt("等级范围", &f.maxLevel, 0);
    ImGui::Separator();
    ImGui::SetNextItemWidth(180);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    bool typed = ImGui::InputTextWithHint("属性", "例如 火焰伤害", v.stat, sizeof(v.stat));
    ImGui::SetNextItemWidth(82);
    typed |= ImGui::InputTextWithHint("##属性下限", "下限", v.low, sizeof(v.low), ImGuiInputTextFlags_CharsDecimal);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(82);
    typed |= ImGui::InputTextWithHint("数值范围", "上限", v.high, sizeof(v.high), ImGuiInputTextFlags_CharsDecimal);
    if (typed) {
        f.stat = v.stat;
        f.withRange = v.low[0] || v.high[0];
        f.low = limit(v.low, -1e9);
        f.high = limit(v.high, 1e9);
    }
    if (f.pageKind == 0) {
        bool mi = (f.flags & Flag::Monster) != 0, awakened = (f.flags & Flag::Awakened) != 0;
        updated |= ImGui::Checkbox("仅怪物专属（MI）", &mi);
        updated |= ImGui::Checkbox("仅觉醒底材", &awakened);
        f.flags = (mi ? Flag::Monster : 0) | (awakened ? Flag::Awakened : 0);
        updated |= ImGui::Checkbox("仅仓库未拥有", &f.unowned);
        updated |= ImGui::Checkbox("包含未检出来源", &f.showHidden);
    } else {
        const std::pair<const char*, const char*> feature[]{{"全部能力", ""}, {"赋予技能", "itemSkillName"},
            {"技能修正", "modifiedSkill"}, {"宠物加成", "petBonus"}, {"伤害转化", "conversion"}};
        const char* current = feature[0].first;
        for (const auto& [name, key] : feature) if (f.feature == key) current = name;
        ImGui::SetNextItemWidth(180);
        if (ImGui::BeginCombo("能力", current)) {
            for (const auto& [name, key] : feature)
                if (ImGui::Selectable(name, f.feature == key)) { f.feature = key; updated = true; }
            ImGui::EndCombo();
        }
    }
    updated |= ImGui::Checkbox("合并同名档位", &f.grouped);
    if (updated || typed) changed(v, true, typed && !updated);
    if (button("清除条件")) clearFilters(v);
    ImGui::EndPopup();
}

void toolbar(View& v, const State& state, bool& popupOpen, bool& fullscreen) {
    auto& f = v.query.filter;
    const float width = ImGui::GetContentRegionAvail().x;
    const float tabWidth = ImGui::CalcTextSize("底材前缀后缀特殊词缀").x +
                           ImGui::GetStyle().FramePadding.x * 8 + ImGui::GetStyle().ItemSpacing.x * 4;
    const bool compact = width < tabWidth + 425;
    for (int tab = 0; tab < IM_ARRAYSIZE(tabs); ++tab) {
        if (tab) ImGui::SameLine();
        if (button(tabs[tab], f.pageKind == tab) && tab != f.pageKind) {
            clearFilters(v);
            f.pageKind = tab;
            v.query.relationSlot = -1;
        }
    }
    if (!compact) ImGui::SameLine();
    const float controls = ImGui::CalcTextSize(f.pageKind == 0 ? "筛选排序缩略图设置" : "筛选排序设置").x +
        (ImGui::GetStyle().FramePadding.x * 2 + ImGui::GetStyle().ItemSpacing.x) * (f.pageKind == 0 ? 4 : 3);
    ImGui::SetNextItemWidth(std::max(60.0f, ImGui::GetContentRegionAvail().x - controls - 12));
    if (ImGui::InputTextWithHint("##图鉴搜索", "名称 / 拼音 / 路径", v.name, sizeof(v.name))) {
        f.name = v.name;
        changed(v, true, true);
    }
    ImGui::SameLine();
    if (button("筛选")) ImGui::OpenPopup("图鉴筛选");
    filterPopup(v, state.page.get(), popupOpen);
    ImGui::SameLine();
    if (button("排序", f.sort != 0)) ImGui::OpenPopup("图鉴排序");
    if (ImGui::BeginPopup("图鉴排序")) {
        popupOpen = true;
        const char* sorts[] = {"等级降序", "等级升序", "名称"};
        for (int i = 0; i < IM_ARRAYSIZE(sorts); ++i)
            if (ImGui::Selectable(sorts[i], f.sort == i)) { f.sort = i; changed(v, true); }
        ImGui::EndPopup();
    }
    if (f.pageKind == 0) {
        ImGui::SameLine();
        if (button(v.grid ? "列表" : "缩略图")) { v.grid = !v.grid; v.resetList = true; }
    }
    ImGui::SameLine();
    if (button("设置")) ImGui::OpenPopup("图鉴设置");
    if (ImGui::BeginPopup("图鉴设置")) {
        popupOpen = true;
        if (ImGui::Button(fullscreen ? "窗口模式" : "全屏模式")) {
            fullscreen = !fullscreen;
            ImGui::CloseCurrentPopup();
        }
        if (!v.mods.empty() && ImGui::BeginCombo("资料来源", v.mod.empty() ? "原版及资料片" : v.mod.c_str())) {
            auto setMod = [&](const std::string& name) {
                v.mod = name;
                openCatalog(platform::gameRoot(), storeDir(), false, v.mod);
                clearFilters(v);
            };
            if (ImGui::Selectable("原版及资料片", v.mod.empty()) && !v.mod.empty()) setMod({});
            for (const auto& mod : v.mods)
                if (ImGui::Selectable(mod.c_str(), v.mod == mod) && v.mod != mod) setMod(mod);
            ImGui::EndCombo();
        }
        ImGui::BeginDisabled(state.status == Status::Loading);
        if (ImGui::Button("重建图鉴索引")) {
            openCatalog(platform::gameRoot(), storeDir(), true, v.mod);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::EndPopup();
    }
}

bool pager(const char* id, int& page, int total) {
    if (total <= kPageSize) { page = 0; return false; }
    const int count = (total - 1) / kPageSize + 1;
    page = std::clamp(page, 0, count - 1);
    ImGui::PushID(id);
    const auto old = page;
    ImGui::BeginDisabled(!page);
    if (button("上一页")) --page;
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%d / %d", page + 1, count);
    ImGui::SameLine();
    ImGui::BeginDisabled(page + 1 >= count);
    if (button("下一页")) ++page;
    ImGui::EndDisabled();
    ImGui::PopID();
    return old != page;
}

std::string rowLabel(const Row& row) {
    std::string name = row.name;
    if (!row.style.empty()) name = row.style + " " + name;
    return name;
}

std::string rowInfo(const Row& row) {
    auto level = row.lowest > 0 ? "Lv" + std::to_string(row.lowest) : std::string{};
    if (row.highest > row.lowest)
        level += (level.empty() ? "Lv" : "–") + std::to_string(row.highest);
    auto result = row.kind == Kind::Base ? row.slot : kindLabel(row.kind, row.grade);
    if (!level.empty()) result += " · " + level;
    if (row.owned) result += "    库 ×" + std::to_string(row.owned);
    return result;
}

void list(View& v, const Page& page, ImVec2 size, bool stale) {
    if (beginCard("图鉴目录", size)) {
        const int tabIdx = std::clamp(page.pageKind, 0, 3);
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "%s · %d%s",
                           tabs[tabIdx], page.total, stale ? "  (查询中…)" : "");
        if (pager("目录分页", v.query.filter.page, page.total)) {
            v.query.selection.clear();
            v.query.relationPage = 0;
            v.query.relationSlot = -1;
            v.query.tierCompare = 0;
            v.resetList = v.resetDetail = true;
            changed(v);
        }
        ImGui::Separator();
        ImGui::BeginChild("##目录滚动");
        if (!stale && v.resetList) { ImGui::SetScrollY(0); v.resetList = false; }
        if (page.rows.empty()) ImGui::TextDisabled("没有匹配的条目");
        if (v.grid && tabIdx == 0) {
            const float width = ImGui::GetContentRegionAvail().x;
            const float gap = ImGui::GetStyle().ItemSpacing.x;
            const int columns = std::clamp(static_cast<int>((width + gap) / 114), 1, 8);
            const float cell = (width - (columns - 1) * gap) / columns;
            const float height = 76.0f + ImGui::GetTextLineHeightWithSpacing() * 2;
            ImGuiListClipper clip;
            clip.Begin((static_cast<int>(page.rows.size()) + columns - 1) / columns, height + ImGui::GetStyle().ItemSpacing.y);
            while (clip.Step()) {
                for (int line = clip.DisplayStart; line < clip.DisplayEnd; ++line) {
                    for (int col = 0; col < columns; ++col) {
                        const auto i = static_cast<size_t>(line * columns + col);
                        if (i >= page.rows.size()) break;
                        const auto& row = page.rows[i];
                        if (col) ImGui::SameLine();
                        const auto pos = ImGui::GetCursorScreenPos();
                        ImGui::PushID(row.path.c_str());
                        if (ImGui::Selectable("##图鉴缩略图", row.path == page.selected.path, 0, ImVec2(cell, height)))
                            select(v, row);
                        const auto name = rowLabel(row);
                        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s", name.c_str(), rowInfo(row).c_str());
                        if (ImGui::IsItemVisible()) {
                            showIcon(row, ImVec2(cell, 66), ImVec2(pos.x, pos.y + 3));
                            auto* dl = ImGui::GetWindowDrawList();
                            dl->PushClipRect(pos, ImVec2(pos.x + cell - 2, pos.y + height), true);
                            dl->AddText(ImVec2(pos.x + 4, pos.y + 69), ImGui::GetColorU32(tint(row.grade)), name.c_str());
                            dl->AddText(ImVec2(pos.x + 4, pos.y + 69 + ImGui::GetTextLineHeightWithSpacing()),
                                        panelStyle::goldHot, rowInfo(row).c_str());
                            dl->PopClipRect();
                        }
                        ImGui::PopID();
                    }
                }
            }
        } else {
            const float line = ImGui::GetTextLineHeightWithSpacing();
            const float height = line * 2 + 5;
            ImGuiListClipper clip;
            clip.Begin(static_cast<int>(page.rows.size()), height + ImGui::GetStyle().ItemSpacing.y);
            while (clip.Step())
                for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
                    const auto& row = page.rows[static_cast<size_t>(i)];
                    const auto pos = ImGui::GetCursorScreenPos();
                    const float width = ImGui::GetContentRegionAvail().x;
                    ImGui::PushID(row.path.c_str());
                    if (ImGui::Selectable("##图鉴条目", row.path == page.selected.path, 0, ImVec2(width, height)))
                        select(v, row);
                    const auto name = rowLabel(row);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s", name.c_str(), rowInfo(row).c_str());
                    auto* dl = ImGui::GetWindowDrawList();
                    dl->PushClipRect(pos, ImVec2(pos.x + width - 1, pos.y + height), true);
                    dl->AddText(ImVec2(pos.x + 6, pos.y + 3), ImGui::GetColorU32(tint(row.grade)), name.c_str());
                    dl->AddText(ImVec2(pos.x + 6, pos.y + line + 3), panelStyle::goldHot, rowInfo(row).c_str());
                    dl->PopClipRect();
                    ImGui::PopID();
                }
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();
}

std::string format(const Property& p) { return formatProperty(p); }

ImVec4 sectionHeaderTint(PropertySectionKind kind) {
    switch (kind) {
    case PropertySectionKind::GrantedSkill: return ImVec4(0.45f, 0.85f, 0.96f, 1.0f);
    case PropertySectionKind::PetBonus:     return ImVec4(0.58f, 0.88f, 0.62f, 1.0f);
    case PropertySectionKind::SkillModifier:
    case PropertySectionKind::SetTier:      return panelStyle::color(panelStyle::goldHot);
    case PropertySectionKind::Base:         return panelStyle::color(panelStyle::ink);
    }
    return panelStyle::color(panelStyle::ink);
}

void drawPropertyLine(const Property& prop, ImVec4 color) {
    const std::string val = format(prop);
    richText(val.empty() ? prop.label : (prop.label + "    " + val), color);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", prop.key.c_str());
}

void drawPropertySections(const std::vector<PropertySection>& sections, ImVec4 baseColor) {
    const float indentStep = std::max(14.0f, ImGui::GetFontSize() * 0.85f);
    bool drewAny = false;
    for (const auto& sec : sections) {
        const float outerIndent = static_cast<float>(sec.indent) * indentStep;
        if (outerIndent > 0.0f) ImGui::Indent(outerIndent);

        if (sec.kind == PropertySectionKind::Base) {
            if (!sec.description.empty()) {
                richText(sec.description, panelStyle::color(panelStyle::dim));
                drewAny = true;
            }
            for (const auto& prop : sec.items) {
                drawPropertyLine(prop, baseColor);
                drewAny = true;
            }
        } else {
            if (drewAny) ImGui::Spacing();
            const ImVec4 hdrTint = sectionHeaderTint(sec.kind);
            if (!sec.title.empty()) {
                richText(sec.title, hdrTint);
                if (!sec.tooltipKey.empty() && ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", sec.tooltipKey.c_str());
                drewAny = true;
            }
            if (!sec.subtitle.empty()) {
                ImGui::Indent(indentStep * 0.5f);
                richText(sec.subtitle, panelStyle::color(panelStyle::dim));
                ImGui::Unindent(indentStep * 0.5f);
                drewAny = true;
            }
            const bool hasBody = !sec.description.empty() || !sec.items.empty();
            if (hasBody) {
                ImGui::Indent(indentStep);
                if (!sec.description.empty()) {
                    richText(sec.description, panelStyle::color(panelStyle::dim));
                    drewAny = true;
                }
                for (const auto& prop : sec.items) {
                    drawPropertyLine(prop, baseColor);
                    drewAny = true;
                }
                ImGui::Unindent(indentStep);
            }
        }

        if (outerIndent > 0.0f) ImGui::Unindent(outerIndent);
    }
}

void tierSelector(View& v, const Page& page) {
    if (page.tiers.size() < 2) return;
    const auto tierLabel = [&](const Row& row) {
        return (row.level ? "Lv" + std::to_string(row.level) : std::string("不限等级")) +
               (row.style.empty() ? "" : " · " + row.style);
    };
    ImGui::SetNextItemWidth(std::min(200.0f, ImGui::GetContentRegionAvail().x));
    if (ImGui::BeginCombo("档位", tierLabel(page.selected).c_str())) {
        for (const auto& row : page.tiers) {
            ImGui::PushID(row.path.c_str());
            if (ImGui::Selectable(tierLabel(row).c_str(), row.path == page.selected.path)) select(v, row);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", row.path.c_str());
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    bool compare = v.query.tierCompare > 0;
    if (ImGui::Checkbox("档位对照", &compare)) {
        v.query.tierCompare = compare ? 1 : 0;
        changed(v);
    }
}

void tierTable(View& v, const Page& page) {
    if (v.query.tierCompare <= 0 || page.tierProperties.empty()) return;
    const auto& tiers = page.tierProperties;
    if (page.tiers.size() > 12) {
        const int start = v.query.tierCompare;
        ImGui::BeginDisabled(start <= 1);
        if (button("上一组", false)) { v.query.tierCompare -= 12; changed(v); }
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(static_cast<size_t>(start + 12) > page.tiers.size());
        if (button("下一组", false)) { v.query.tierCompare += 12; changed(v); }
        ImGui::EndDisabled();
    }
    const int columns = static_cast<int>(tiers.size()) + 1;
    struct TierRow {
        std::string section;
        std::string label;
        std::vector<std::string> cells;
    };
    std::map<std::string, TierRow> values;
    for (size_t i = 0; i < tiers.size(); ++i) {
        for (const auto& sec : groupProperties(tiers[i].second, false)) {
            for (const auto& prop : sec.items) {
                auto& row = values[prop.key];
                if (sec.kind != PropertySectionKind::Base) row.section = sec.title;
                row.label = prop.label;
                row.cells.resize(tiers.size());
                row.cells[i] = text::stripColorCodes(format(prop));
            }
        }
    }
    ImGui::TextDisabled("档位对照使用资料库属性");
    const auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollX |
                       ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
    const float height = std::min(240.0f, (values.size() + 2) * ImGui::GetTextLineHeightWithSpacing());
    if (ImGui::BeginTable("图鉴档位对照", columns, flags, ImVec2(0, height))) {
        ImGui::TableSetupScrollFreeze(1, 1);
        ImGui::TableSetupColumn("属性", ImGuiTableColumnFlags_WidthFixed, 178);
        for (const auto& [row, props] : tiers) {
            const auto level = row.level > 0 ? "Lv" + std::to_string(row.level) : "不限等级";
            ImGui::TableSetupColumn(level.c_str(), ImGuiTableColumnFlags_WidthFixed, 111);
        }
        ImGui::TableHeadersRow();
        for (const auto& [key, row] : values) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if (!row.section.empty()) {
                ImGui::TextDisabled("%s", row.section.c_str());
                ImGui::Indent(10.0f);
                ImGui::TextWrapped("%s", row.label.c_str());
                ImGui::Unindent(10.0f);
            } else {
                ImGui::TextWrapped("%s", row.label.c_str());
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", key.c_str());
            for (size_t i = 0; i < row.cells.size(); ++i) {
                ImGui::TableSetColumnIndex(static_cast<int>(i + 1));
                ImGui::TextWrapped("%s", row.cells[i].empty() ? "—" : row.cells[i].c_str());
            }
        }
        ImGui::EndTable();
    }
}

void linkRow(View& v, const Row& row, const std::string& summary) {
    ImGui::PushStyleColor(ImGuiCol_Text, tint(row.grade));
    const auto label = rowLabel(row) + "##打开";
    if (ImGui::Selectable(label.c_str(), false)) select(v, row, true);
    ImGui::PopStyleColor();
    ImGui::TextDisabled("%s", summary.c_str());
}

void related(View& v, const Page& page, CodexPanelAction& action) {
    const auto& e = page.detail;
    std::string setName;
    for (const auto& prop : e.properties) {
        if (prop.key == "itemSetName" && !prop.value.empty()) {
            setName = prop.value;
            break;
        }
    }
    if ((!setName.empty() || !page.setPieces.empty() || !page.setProperties.empty()) &&
        ImGui::CollapsingHeader("套装组件与奖励")) {
        if (!setName.empty()) {
            richText(setName, panelStyle::color(panelStyle::goldHot));
        }
        for (const auto& row : page.setPieces) {
            ImGui::PushID(row.path.c_str());
            linkRow(v, row, rowInfo(row));
            ImGui::PopID();
        }
        if (!page.setProperties.empty()) {
            ImGui::Separator();
            drawPropertySections(groupProperties(page.setProperties, true), panelStyle::color(panelStyle::dim));
        }
    }
    if ((page.relationTotal || v.query.relationSlot >= 0) &&
        ImGui::CollapsingHeader(e.kind == Kind::Base ? "可用词缀池" : "适用底材与词缀池")) {
        auto& slot = v.query.relationSlot;
        ImGui::SetNextItemWidth(190);
        if (ImGui::BeginCombo("词缀池", slot < 0 ? "全部" : slotLabel(static_cast<Slot>(slot)))) {
            if (ImGui::Selectable("全部", slot < 0)) { slot = -1; v.query.relationPage = 0; changed(v); }
            for (int i = 0; i <= static_cast<int>(Slot::Ascended); ++i) {
                if (ImGui::Selectable(slotLabel(static_cast<Slot>(i)), slot == i)) {
                    slot = i; v.query.relationPage = 0; changed(v);
                }
            }
            ImGui::EndCombo();
        }
        if (pager("词缀池分页", v.query.relationPage, page.relationTotal)) changed(v);
        if (!page.relationTotal) ImGui::TextDisabled("没有匹配的词缀池");
        for (size_t i = 0; i < page.links.size(); ++i) {
            const auto& link = page.links[i];
            ImGui::PushID(static_cast<int>(i));
            const auto level = std::to_string(link.band.low) + "–" +
                               (link.band.high ? std::to_string(link.band.high) : "不限");
            char weights[96];
            snprintf(weights, sizeof(weights), "  权重 %.6g / %.6g", link.band.weight, link.memberWeight);
            linkRow(v, link.row, std::string(slotLabel(link.slot)) + " · Lv" + level + weights);
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::Text("来源  %s", link.sourceName.c_str());
                ImGui::Text("词缀池  %s", link.tableName.c_str());
                ImGui::EndTooltip();
            }
            if (e.kind == Kind::Base && link.slot != Slot::Relic) {
                ImGui::SameLine();
                if (ImGui::SmallButton("+ 词缀过滤")) {
                    action.createFilter = {};
                    action.createFilter.baseRecord = e.path;
                    action.createFilter.baseFamily = e.family;
                    action.createFilter.baseName = rowLabel(page.selected);
                    action.createFilter.autoAddAffixes = true;
                    if (link.slot == Slot::Prefix || link.slot == Slot::RarePrefix) {
                        action.createFilter.prefixRecord = link.row.path;
                    } else if (link.slot == Slot::Suffix || link.slot == Slot::RareSuffix) {
                        action.createFilter.suffixRecord = link.row.path;
                    } else if (link.slot == Slot::Ascended) {
                        action.createFilter.ascendantRecord = link.row.path;
                    }
                }
            }
            ImGui::PopID();
        }
    }
    if (!page.sources.empty() && ImGui::CollapsingHeader("资料来源")) {
        for (size_t i = 0; i < page.sources.size(); ++i) {
            const auto& source = page.sources[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "[%s]", source.label.c_str());
            if (source.name != source.label) {
                ImGui::SameLine();
                ImGui::TextWrapped("%s", source.name.c_str());
            }
            ImGui::PopID();
        }
    }
}

CodexPanelAction detail(View& v, const Page& page, ImVec2 size, bool stale) {
    CodexPanelAction result;
    if (beginCard("图鉴详情", size)) {
        if (!stale && v.resetDetail) { ImGui::SetScrollY(0); v.resetDetail = false; }
        if (page.selected.path.empty()) {
            ImGui::TextDisabled("选择左侧条目查看详情");
        } else {
            const auto& row = page.selected;
            const auto& e = page.detail;
            ImGui::PushID(row.path.c_str());
            if (row.kind == Kind::Base && !row.icon.empty()) {
                const auto pos = ImGui::GetCursorScreenPos();
                ImGui::Dummy(ImVec2(48, 48));
                showIcon(row, ImVec2(48, 48), pos);
                ImGui::SameLine();
                ImGui::BeginGroup();
            }
            richText(rowLabel(row), tint(row.grade));
            ImGui::TextDisabled("%s", rowInfo(row).c_str());
            if (row.kind == Kind::Base && !row.icon.empty()) ImGui::EndGroup();
            if (e.itemLevel && e.kind == Kind::Base) ImGui::TextDisabled("物品等级 %d", e.itemLevel);
            if (e.kind != Kind::Base) ImGui::TextDisabled(e.jitter ? "随机浮动 ±%.4g%%" : "固定数值", e.jitter);
            if (e.flags & Flag::Monster) ImGui::TextDisabled("怪物专属（MI）");
            if (e.flags & Flag::Awakened) ImGui::TextDisabled("觉醒");
            if (e.flags & Flag::Unreferenced) ImGui::TextDisabled("未检出资料来源");
            if (!e.dropInfo.empty()) ImGui::TextWrapped("%s", e.dropInfo.c_str());
            tierSelector(v, page);
            if (row.kind == Kind::Base) {
                const int existingRules = countPrecisionRulesForBase(e.path);
                const std::string flbl = existingRules > 0
                                             ? ("+ 精准过滤（已有" + std::to_string(existingRules) + "条）")
                                             : "+ 建精准过滤";
                if (button(flbl.c_str())) {
                    result.createFilter = {};
                    result.createFilter.baseRecord = e.path;
                    result.createFilter.baseFamily = e.family;
                    result.createFilter.baseName = rowLabel(row);
                    result.createFilter.autoAddAffixes = false;
                }
            }
            if (row.kind == Kind::Base && row.owned) {
                ImGui::SameLine();
                const auto label = "在仓库查看（" + std::to_string(row.owned) + "件）";
        if (button(label.c_str())) {
            result.locateInWarehouse = e.path;
            result.ownershipMod = v.mod;
        }
            }
            if (!e.description.empty()) richText(e.description, panelStyle::color(panelStyle::dim));
            ImGui::Separator();
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "%s",
                               e.kind == Kind::Base ? "装备属性范围" : "词缀属性范围");
            const auto groupedProps = groupProperties(e.properties, false);
            if (!groupedProps.empty()) {
                drawPropertySections(groupedProps, panelStyle::color(panelStyle::ink));
            } else {
                ImGui::TextDisabled("此档位没有可显示的属性");
            }
            if (!page.applicable.empty()) {
                std::string slots;
                for (const auto& slot : page.applicable) slots += (slots.empty() ? "" : " / ") + slot;
                ImGui::TextWrapped("适用部位  %s", slots.c_str());
            }
            tierTable(v, page);
            related(v, page, result);
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    return result;
}

}  // namespace

void focusCodexEntry(const std::string& entryPath) {
    const std::string cp = canonical(entryPath);
    if (cp.empty()) return;
    auto& v = view();
    clearFilters(v);
    // 根据路径或图鉴库自动切换所属标签页
    const std::string db = storeDir().empty() ? std::string{} : (storeDir() + "\\codex.db");
    filter_svc::AffixFamilyOption af;
    filter_svc::BaseTierInfo bi;
    if (filter_svc::lookupBaseInfo(db, cp, bi)) {
        if (bi.flags & Flag::Unreferenced) v.query.filter.showHidden = true;
        v.query.filter.pageKind = 0;
    } else if (filter_svc::lookupAffixInfo(db, cp, af)) {
        if (af.slot == filter::AffixSlot::Prefix) v.query.filter.pageKind = 1;
        else if (af.slot == filter::AffixSlot::Suffix) v.query.filter.pageKind = 2;
        else v.query.filter.pageKind = 3;
    }
    v.query.selection = cp;
    v.resetDetail = true;
    changed(v);
}

CodexPanelAction drawCodexPanel(float footerHeight, bool hardcore, uint64_t version, bool& popupOpen,
                                bool& fullscreen) {
    auto& v = view();
    auto state = codex::state();
    if (!v.modsLoaded && !platform::gameRoot().empty()) {
        v.mods = installedMods(platform::gameRoot());
        v.modsLoaded = true;
    }
    if (state.status == Status::Idle) {
        openCatalog(platform::gameRoot(), storeDir());
        state = codex::state();
    }
    if (v.epoch != state.epoch || v.version != version || v.mode != static_cast<int>(hardcore)) {
        v.epoch = state.epoch;
        v.version = version;
        v.mode = hardcore;
        changed(v);
    }
    toolbar(v, state, popupOpen, fullscreen);
    auto& f = v.query.filter;
    if (f.minLevel > f.maxLevel || (f.withRange && f.low > f.high))
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "范围下限大于上限");
    if (v.dirty && ImGui::GetTime() >= v.due && state.status == Status::Ready) {
        requestPage(v.query, ++v.seq, version, hardcore);
        v.dirty = false;
    }
    if (state.outdated) {
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "游戏资料或语言已变更");
        ImGui::SameLine();
        if (button("更新索引")) openCatalog(platform::gameRoot(), storeDir(), true, v.mod);
    }
    if (state.status == Status::Idle || state.status == Status::Loading) {
        ImGui::TextDisabled("正在从本地游戏资料建立图鉴索引…");
        return {};
    }
    if (state.status == Status::Error) {
        ImGui::TextColored(panelStyle::color(panelStyle::danger), "图鉴索引读取失败，详情见盒子日志。");
        if (button("重试")) openCatalog(platform::gameRoot(), storeDir(), true, v.mod);
        return {};
    }
    if (!state.page) return {};

    const bool stale = (state.seq != v.seq);
    const auto& page = *state.page;
    const auto available = ImGui::GetContentRegionAvail();
    const auto spacing = ImGui::GetStyle().ItemSpacing;
    const float usable = std::max(1.0f, available.y - footerHeight - spacing.y);
    if (available.x < 470) {
        const float top = usable * 0.40f;
        list(v, page, ImVec2(0, top), stale);
        return detail(v, page, ImVec2(0, std::max(1.0f, usable - top - spacing.y)), stale);
    }
    list(v, page, ImVec2(std::clamp(available.x * 0.36f, 213.0f, 550.0f), usable), stale);
    ImGui::SameLine();
    return detail(v, page, ImVec2(0, usable), stale);
}

}  // namespace gdia::overlay
