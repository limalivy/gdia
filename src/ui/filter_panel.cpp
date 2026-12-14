#include "ui/filter_panel.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "imgui.h"

#include "core/codex_model.h"
#include "core/filter_model.h"
#include "core/text.h"
#include "game/filter_runtime.h"
#include "gdia.h"
#include "platform/arz.h"
#include "platform/codex_store.h"
#include "platform/filter_service.h"
#include "platform/icons.h"
#include "platform/paths.h"
#include "ui/panel_style.h"

namespace gdia::overlay {
namespace {

using namespace gdia::filter;
using namespace gdia::filter_svc;

std::string codexDbPath() {
    const std::string dir = storeDir();
    return dir.empty() ? std::string{} : (dir + "\\codex.db");
}

ImVec4 gradeTint(int grade) {
    const auto* color = arz::textStyleColor(3 + std::clamp(grade, 0, 4));
    if (color) return ImVec4(color->r, color->g, color->b, 1.0f);
    const ImU32 fallback[] = {
        panelStyle::ink,
        IM_COL32(238, 203, 101, 255),
        IM_COL32(110, 195, 97, 255),
        IM_COL32(120, 172, 241, 255),
        IM_COL32(189, 138, 229, 255),
    };
    return panelStyle::color(fallback[std::clamp(grade, 0, 4)]);
}

bool styledButton(const char* label, bool selected = false) {
    if (selected) {
        ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::goldHot));
        ImGui::PushStyleColor(ImGuiCol_Border, panelStyle::color(panelStyle::gold));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Border, panelStyle::color(panelStyle::edge));
    }
    const bool clicked = ImGui::Button(label);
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

void drawSmallIcon(const std::string& basePath, const std::string& iconName, float size,
                   bool hoverZoom = false, const EntryPreview* preview = nullptr) {
    ItemRecord rec;
    rec.baseRecord = basePath;
    rec.bitmapName = iconName.empty() ? localizedEntryIcon(basePath) : iconName;
    uint32_t w = 0, h = 0;
    auto* srv = icons::srvOf(rec, &w, &h);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    // 图标仅用于展示与悬停预览，不可点击
    ImGui::Dummy(ImVec2(size, size));
    if (srv && w && h) {
        const float scale = std::min(size / static_cast<float>(w), size / static_cast<float>(h));
        const ImVec2 sz(w * scale, h * scale);
        const ImVec2 a(pos.x + (size - sz.x) * 0.5f, pos.y + (size - sz.y) * 0.5f);
        ImGui::GetWindowDrawList()->AddImage(reinterpret_cast<ImTextureID>(srv), a, ImVec2(a.x + sz.x, a.y + sz.y));
    }
    if (hoverZoom && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::BeginTooltip();
        if (srv && w && h) {
            const float box = 112.0f;
            const float scale = std::min(box / static_cast<float>(w), box / static_cast<float>(h));
            const ImVec2 sz(w * scale, h * scale);
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            const ImVec2 p1(p0.x + box, p0.y + box);
            auto* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(p0, p1, ImGui::GetColorU32(panelStyle::card), 6.0f);
            dl->AddRect(p0, p1, ImGui::GetColorU32(preview ? gradeTint(preview->grade) : panelStyle::color(panelStyle::gold)),
                        6.0f, 0, 1.5f);
            const ImVec2 a(p0.x + (box - sz.x) * 0.5f, p0.y + (box - sz.y) * 0.5f);
            dl->AddImage(reinterpret_cast<ImTextureID>(srv), a, ImVec2(a.x + sz.x, a.y + sz.y));
            ImGui::Dummy(ImVec2(box, box));
            if (preview && !preview->title.empty()) ImGui::SameLine();
        }
        if (preview && !preview->title.empty()) {
            ImGui::BeginGroup();
            ImGui::PushStyleColor(ImGuiCol_Text, gradeTint(preview->grade));
            ImGui::TextUnformatted(preview->title.c_str());
            ImGui::PopStyleColor();
            if (!preview->meta.empty()) ImGui::TextDisabled("%s", preview->meta.c_str());
            if (!preview->nativeLines.empty() || !preview->properties.empty()) ImGui::Separator();
            int shown = 0;
            if (!preview->nativeLines.empty()) {
                for (const auto& line : preview->nativeLines) {
                    const std::string clean = text::stripColorCodes(line.text);
                    if (clean.empty()) continue;
                    ImGui::TextUnformatted(clean.c_str());
                    if (++shown >= 14) { ImGui::TextDisabled("…"); break; }
                }
            } else {
                for (const auto& p : preview->properties) {
                    std::string val;
                    if (!p.numeric) {
                        val = text::stripColorCodes(p.value);
                    } else {
                        const auto name = std::string_view(p.key).substr(p.key.find_last_of('.') + 1);
                        const bool duration = p.label.find("持续时间") != p.label.npos ||
                                              p.label.find("技能冷却") != p.label.npos ||
                                              p.label.find("恢复时间") != p.label.npos;
                        const bool percentage = name.find("Modifier") != name.npos ||
                            (name.find("Chance") != name.npos && name != "skillChanceWeight") ||
                            name.find("Pct") != name.npos || name.find("Percent") != name.npos ||
                            name == "blockAbsorption" ||
                            (p.label.find("抗性") != p.label.npos && !duration) || p.label == "护甲穿透" ||
                            (name.substr(0, 9) == "defensive" && duration);
                        const char* suffix = percentage ? "%" : duration ? " 秒" : "";
                        char buf[96];
                        if (std::abs(p.range.low - p.range.high) < 1e-5)
                            std::snprintf(buf, sizeof(buf), "%.6g%s", p.range.low, suffix);
                        else
                            std::snprintf(buf, sizeof(buf), "[%.6g%s ~ %.6g%s]", p.range.low, suffix, p.range.high, suffix);
                        val = buf;
                    }
                    ImGui::Text("%s  %s", p.label.c_str(), val.c_str());
                    if (++shown >= 14) { ImGui::TextDisabled("…"); break; }
                }
            }
            ImGui::EndGroup();
        }
        ImGui::EndTooltip();
    }
}

void drawEntryPreviewTooltip(const EntryPreview* preview, const std::string& fallbackPath) {
    ImGui::BeginTooltip();
    if (!preview || preview->title.empty()) {
        ImGui::TextDisabled("%s", fallbackPath.c_str());
        ImGui::EndTooltip();
        return;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, gradeTint(preview->grade));
    ImGui::TextUnformatted(preview->title.c_str());
    ImGui::PopStyleColor();
    if (!preview->meta.empty()) ImGui::TextDisabled("%s", preview->meta.c_str());
    if (!preview->nativeLines.empty() || !preview->properties.empty()) ImGui::Separator();

    int shown = 0;
    if (!preview->nativeLines.empty()) {
        for (const auto& line : preview->nativeLines) {
            const std::string clean = text::stripColorCodes(line.text);
            if (clean.empty()) continue;
            ImGui::TextUnformatted(clean.c_str());
            if (++shown >= 16) { ImGui::TextDisabled("…"); break; }
        }
    } else if (!preview->properties.empty()) {
        for (const auto& p : preview->properties) {
            std::string val;
            if (!p.numeric) {
                val = text::stripColorCodes(p.value);
            } else {
                const auto name = std::string_view(p.key).substr(p.key.find_last_of('.') + 1);
                const bool duration = p.label.find("持续时间") != p.label.npos ||
                                      p.label.find("技能冷却") != p.label.npos ||
                                      p.label.find("恢复时间") != p.label.npos;
                const bool percentage = name.find("Modifier") != name.npos ||
                    (name.find("Chance") != name.npos && name != "skillChanceWeight") ||
                    name.find("Pct") != name.npos || name.find("Percent") != name.npos ||
                    name == "blockAbsorption" ||
                    (p.label.find("抗性") != p.label.npos && !duration) || p.label == "护甲穿透" ||
                    (name.substr(0, 9) == "defensive" && duration);
                const char* suffix = percentage ? "%" : duration ? " 秒" : "";
                char buf[96];
                if (std::abs(p.range.low - p.range.high) < 1e-5)
                    std::snprintf(buf, sizeof(buf), "%.6g%s", p.range.low, suffix);
                else
                    std::snprintf(buf, sizeof(buf), "[%.6g%s ~ %.6g%s]", p.range.low, suffix, p.range.high, suffix);
                val = buf;
            }
            ImGui::Text("%s  %s", p.label.c_str(), val.c_str());
            if (++shown >= 16) { ImGui::TextDisabled("…"); break; }
        }
    } else {
        ImGui::TextDisabled("此档位无基础属性");
    }
    ImGui::EndTooltip();
}

bool matchSearch(std::string_view haystack, std::string_view query) {
    if (query.empty()) return true;
    const std::string q = codex::canonical(query);
    if (q.empty()) return true;
    size_t start = 0;
    while (start < q.size()) {
        while (start < q.size() && q[start] == ' ') ++start;
        if (start >= q.size()) break;
        size_t end = q.find(' ', start);
        if (end == std::string::npos) end = q.size();
        const std::string_view tok(q.data() + start, end - start);
        if (haystack.find(tok) == std::string_view::npos) return false;
        start = end;
    }
    return true;
}

const std::unordered_map<std::string, std::string>& statSearchIndex() {
    static const auto idx = []() {
        std::unordered_map<std::string, std::string> m;
        for (const auto& s : allStats()) {
            m[s.id] = codex::searchText(s.label) + "\n" + codex::searchText(s.category) + "\n" +
                      codex::canonical(s.id);
        }
        return m;
    }();
    return idx;
}

struct PanelState {
    // 选中的规则（精确区分精准/通用与 ruleId）
    bool selectedIsPrecision = true;
    uint64_t selectedRuleId = 0;

    // 规则列表筛选
    char ruleSearch[128]{};

    // 方案管理弹窗输入
    char profileNameBuf[96]{};
    bool openNewProfile = false;
    bool openRenameProfile = false;
    bool openDeleteProfileConfirm = false;
    bool showDropLog = false;

    // 装备选择器弹窗（新增精准规则 / 更换装备）
    bool basePickerForReplace = false;
    char basePickerSearch[128]{};
    std::string lastBaseQuery;
    uint64_t lastBaseEpoch = 0;
    std::vector<BaseSearchItem> baseResults;

    // 套装选择器缓存
    char setSearch[128]{};
    uint64_t cachedSetsEpoch = 0;
    std::vector<SetInfo> cachedSets;

    // 当前选中精准规则的图鉴联动缓存
    std::string cachedFamily;
    std::string cachedBasesKey;
    uint64_t cachedDetailEpoch = 0;
    std::vector<BaseTierInfo> cachedBaseTiers;
    std::vector<StatHint> cachedStatHints;
    std::unordered_map<std::string, StatHint> cachedStatHintMap;

    // 词缀选择器缓存
    int activeCondIndex = -1;
    AffixSlot cachedAffixSlot = AffixSlot::Any;
    std::string cachedAffixBasesKey;
    uint64_t cachedAffixEpoch = 0;
    std::vector<AffixFamilyOption> cachedAffixOpts;
    char affixSearch[128]{};

    // 属性选择器状态
    char statSearch[128]{};
    int statCategoryIdx = 0;  // 0=本装备常见, 1=全部, 2..=按分类
    bool statPickerForAffix = false;

    // 悬停属性预览缓存（按 codexIndexEpoch 自动失效，避免悬停时重复查 SQLite）
    uint64_t previewCacheEpoch = 0;
    std::unordered_map<std::string, EntryPreview> previewCache;

    // 记录显式进入“自选多档位”模式的精准规则 ID（避免仅剩 1 档时模式意外跳回“仅当前档位”）
    std::unordered_set<uint64_t> customTierRules;
};

PanelState& ui() {
    static PanelState st;
    return st;
}

const EntryPreview* getCachedPreview(PanelState& st, const std::string& path) {
    if (path.empty()) return nullptr;
    const uint64_t ep = codexIndexEpoch();
    if (st.previewCacheEpoch != ep) {
        st.previewCache.clear();
        st.previewCacheEpoch = ep;
    }
    const std::string cp = canonicalPath(path);
    auto it = st.previewCache.find(cp);
    if (it != st.previewCache.end()) {
        return it->second.path.empty() ? nullptr : &it->second;
    }
    EntryPreview epv;
    if (loadEntryPreview(codexDbPath(), cp, epv)) {
        auto [ins, _] = st.previewCache.emplace(cp, std::move(epv));
        return &ins->second;
    }
    st.previewCache.emplace(cp, EntryPreview{});
    return nullptr;
}

std::string makeBaseKey(const std::vector<std::string>& paths) {
    std::string k;
    for (const auto& p : paths) {
        if (!k.empty()) k.push_back('|');
        k += p;
    }
    return k;
}

void ensureSetsLoaded(PanelState& st) {
    const uint64_t ep = codexIndexEpoch();
    if (!st.cachedSets.empty() && st.cachedSetsEpoch == ep) return;
    st.cachedSets = listSets(codexDbPath());
    st.cachedSetsEpoch = ep;
}

void ensureBaseDetailLoaded(PanelState& st, const PrecisionRule& rule) {
    const uint64_t ep = codexIndexEpoch();
    const std::string bkey = makeBaseKey(rule.targetBaseRecords);
    const std::string anchor = !rule.primaryBaseRecord.empty() ? rule.primaryBaseRecord : rule.baseFamily;
    if (st.cachedFamily == anchor && st.cachedBasesKey == bkey && st.cachedDetailEpoch == ep) return;
    st.cachedFamily = anchor;
    st.cachedBasesKey = bkey;
    st.cachedDetailEpoch = ep;
    st.cachedBaseTiers = !rule.primaryBaseRecord.empty()
                             ? listBaseTiersByPath(codexDbPath(), rule.primaryBaseRecord)
                             : listBaseTiers(codexDbPath(), rule.baseFamily);
    if (st.cachedBaseTiers.empty() && !rule.baseFamily.empty()) {
        st.cachedBaseTiers = listBaseTiers(codexDbPath(), rule.baseFamily);
    }
    std::vector<std::string> targets = rule.targetBaseRecords;
    if (targets.empty() && !rule.primaryBaseRecord.empty()) targets.push_back(rule.primaryBaseRecord);
    st.cachedStatHints = listStatHintsForBases(codexDbPath(), targets);
    st.cachedStatHintMap.clear();
    for (const auto& h : st.cachedStatHints) st.cachedStatHintMap[h.statId] = h;
}

void ensureAffixOptionsLoaded(PanelState& st, const PrecisionRule& rule, AffixSlot slot) {
    const uint64_t ep = codexIndexEpoch();
    const std::string bkey = makeBaseKey(rule.targetBaseRecords);
    if (st.cachedAffixBasesKey == bkey && st.cachedAffixSlot == slot && st.cachedAffixEpoch == ep &&
        !st.cachedAffixOpts.empty()) {
        return;
    }
    st.cachedAffixBasesKey = bkey;
    st.cachedAffixSlot = slot;
    st.cachedAffixEpoch = ep;
    std::vector<std::string> targets = rule.targetBaseRecords;
    if (targets.empty() && !rule.primaryBaseRecord.empty()) targets.push_back(rule.primaryBaseRecord);
    st.cachedAffixOpts = listAffixesForBases(codexDbPath(), targets, slot);
}

bool drawCompareOpCombo(const char* id, CompareOp& op, bool allowStashBounds = false, float width = 76.0f) {
    bool changed = false;
    const float w = (allowStashBounds && isStashStatCompareOp(op)) ? 188.0f : width;
    ImGui::SetNextItemWidth(w);
    if (ImGui::BeginCombo(id, compareOpSymbol(op))) {
        constexpr CompareOp kBaseOps[] = {CompareOp::Ge, CompareOp::Gt, CompareOp::Le, CompareOp::Lt, CompareOp::Eq};
        for (CompareOp o : kBaseOps) {
            if (ImGui::Selectable(compareOpName(o), op == o)) {
                op = o;
                changed = true;
            }
        }
        if (allowStashBounds) {
            ImGui::Separator();
            constexpr CompareOp kStashOps[] = {CompareOp::GtStashMax, CompareOp::LtStashMin};
            for (CompareOp o : kStashOps) {
                if (ImGui::Selectable(compareOpName(o), op == o)) {
                    op = o;
                    changed = true;
                }
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

bool drawAffixSlotCombo(const char* id, AffixSlot& slot, float width = 104.0f) {
    bool changed = false;
    ImGui::SetNextItemWidth(width);
    if (ImGui::BeginCombo(id, affixSlotLabel(slot))) {
        constexpr AffixSlot kSlots[] = {AffixSlot::Any, AffixSlot::Prefix, AffixSlot::Suffix, AffixSlot::Ascendant};
        for (AffixSlot s : kSlots) {
            if (ImGui::Selectable(affixSlotLabel(s), slot == s)) {
                slot = s;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

bool drawActionEditor(FilterAction& action) {
    bool changed = false;
    ImGui::Separator();
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "命中后的过滤效果");

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("地面标签");
    ImGui::SameLine();
    if (styledButton("显示##act", action.visibility == VisibilityAction::Show)) {
        action.visibility = VisibilityAction::Show;
        changed = true;
    }
    ImGui::SameLine();
    if (styledButton("隐藏##act", action.visibility == VisibilityAction::Hide)) {
        action.visibility = VisibilityAction::Hide;
        changed = true;
    }
    ImGui::SameLine();
    if (styledButton("沿用原版##act", action.visibility == VisibilityAction::Vanilla)) {
        action.visibility = VisibilityAction::Vanilla;
        changed = true;
    }

    if (action.visibility == VisibilityAction::Hide) {
        ImGui::TextDisabled("隐藏装备时将同步关闭光柱、小地图星标与掉落音效。");
        return changed;
    }

    ImGui::SetNextItemWidth(150.0f);
    if (ImGui::BeginCombo("光柱样式##act", beamStyleLabel(action.beam))) {
        for (int i = 0; i <= static_cast<int>(BeamStyle::MiDoubleRare); ++i) {
            const auto b = static_cast<BeamStyle>(i);
            if (ImGui::Selectable(beamStyleLabel(b), action.beam == b)) {
                action.beam = b;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.0f);
    if (ImGui::BeginCombo("小地图星标##act", minimapStyleLabel(action.minimap))) {
        for (int i = 0; i <= static_cast<int>(MinimapStyle::MiDoubleRare); ++i) {
            const auto m = static_cast<MinimapStyle>(i);
            if (ImGui::Selectable(minimapStyleLabel(m), action.minimap == m)) {
                action.minimap = m;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SetNextItemWidth(150.0f);
    if (ImGui::BeginCombo("掉落音效##act", soundStyleLabel(action.sound))) {
        for (int i = 0; i <= static_cast<int>(SoundStyle::None); ++i) {
            const auto s = static_cast<SoundStyle>(i);
            if (ImGui::Selectable(soundStyleLabel(s), action.sound == s)) {
                action.sound = s;
                changed = true;
            }
        }
        ImGui::EndCombo();
    }
    return changed;
}

bool drawStatPickerPopup(const char* popupId, PanelState& st, std::string& statId, std::string& statLabel,
                         bool forAffix, bool& popupOpen) {
    bool picked = false;
    ImGui::SetNextWindowSize(ImVec2(440, 420), ImGuiCond_Appearing);
    if (!ImGui::BeginPopup(popupId)) return false;
    popupOpen = true;

    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##statSearch", "搜索属性中文 / 拼音 / 英文ID（如 oa / huokang / 冷却）",
                             st.statSearch, sizeof(st.statSearch));

    // 快捷分类栏
    const auto& cats = statCategories();
    const bool hasHints = !st.cachedStatHints.empty();
    if (hasHints) {
        if (styledButton(forAffix ? "可用词缀属性" : "本装备常见", st.statCategoryIdx == 0)) st.statCategoryIdx = 0;
        ImGui::SameLine();
    } else if (st.statCategoryIdx == 0) {
        st.statCategoryIdx = 1;
    }
    if (styledButton("全部", st.statCategoryIdx == 1)) st.statCategoryIdx = 1;
    for (size_t i = 0; i < cats.size(); ++i) {
        if (i % 5 != 4) ImGui::SameLine();
        if (styledButton(cats[i], st.statCategoryIdx == static_cast<int>(i + 2))) {
            st.statCategoryIdx = static_cast<int>(i + 2);
        }
    }
    ImGui::Separator();

    const auto& sidx = statSearchIndex();
    ImGui::BeginChild("##statList", ImVec2(0, 0));
    if (st.statCategoryIdx == 0 && hasHints && st.statSearch[0] == '\0') {
        for (const auto& h : st.cachedStatHints) {
            if (forAffix && !h.fromAffix) continue;
            const StatSpec* spec = findStat(h.statId);
            if (!spec) continue;
            std::string row = spec->label;
            if (h.hasRange) {
                char rangeBuf[64];
                std::snprintf(rangeBuf, sizeof(rangeBuf), "  [参考 %.4g–%.4g]", h.minVal, h.maxVal);
                row += rangeBuf;
            }
            if (h.fromBase && !forAffix) row += "  (底材)";
            if (ImGui::Selectable((row + "##" + spec->id).c_str(), statId == spec->id)) {
                statId = spec->id;
                statLabel = spec->label;
                picked = true;
                ImGui::CloseCurrentPopup();
            }
        }
    } else {
        const char* wantCat = (st.statCategoryIdx >= 2 &&
                               static_cast<size_t>(st.statCategoryIdx - 2) < cats.size())
                                  ? cats[static_cast<size_t>(st.statCategoryIdx - 2)]
                                  : nullptr;
        for (const auto& spec : allStats()) {
            if (wantCat && st.statSearch[0] == '\0' && std::strcmp(spec.category, wantCat) != 0) continue;
            auto sit = sidx.find(spec.id);
            if (st.statSearch[0] != '\0' && (sit == sidx.end() || !matchSearch(sit->second, st.statSearch))) continue;
            std::string row = std::string("[") + spec.category + "] " + spec.label;
            auto hit = st.cachedStatHintMap.find(spec.id);
            if (hit != st.cachedStatHintMap.end() && hit->second.hasRange) {
                char rangeBuf[64];
                std::snprintf(rangeBuf, sizeof(rangeBuf), "  [参考 %.4g–%.4g]", hit->second.minVal, hit->second.maxVal);
                row += rangeBuf;
            }
            if (ImGui::Selectable((row + "##" + spec.id).c_str(), statId == spec.id)) {
                statId = spec.id;
                statLabel = spec.label;
                picked = true;
                ImGui::CloseCurrentPopup();
            }
        }
    }
    ImGui::EndChild();
    ImGui::EndPopup();
    return picked;
}

bool drawAffixPickerPopup(const char* popupId, PanelState& st, const PrecisionRule& rule,
                          PrecisionCondition& cond, bool& popupOpen) {
    bool picked = false;
    ImGui::SetNextWindowSize(ImVec2(460, 420), ImGuiCond_Appearing);
    if (!ImGui::BeginPopup(popupId)) return false;
    popupOpen = true;

    ensureAffixOptionsLoaded(st, rule, cond.affixSlot);
    ImGui::SetNextItemWidth(-1.0f);
    ImGui::InputTextWithHint("##affixSearch", "搜索词缀名称 / 拼音（已优先联动该装备可用词缀池）",
                             st.affixSearch, sizeof(st.affixSearch));
    ImGui::Separator();

    ImGui::BeginChild("##affixList", ImVec2(0, 0));
    if (st.cachedAffixOpts.empty()) {
        ImGui::TextDisabled("图鉴索引尚未就绪或该装备无可用词缀。");
    }
    for (const auto& opt : st.cachedAffixOpts) {
        if (!matchSearch(opt.search, st.affixSearch)) continue;
        ImGui::PushID(opt.family.c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, gradeTint(opt.grade));
        std::string title = std::string("[") + affixSlotLabel(opt.slot) + "] " + opt.name +
                            " (" + std::to_string(opt.tiers.size()) + "档)";
        const bool sel = (cond.affixFamily == opt.family && cond.affixSlot == opt.slot);
        if (ImGui::Selectable(title.c_str(), sel)) {
            cond.affixSlot = opt.slot;
            cond.affixFamily = opt.family;
            cond.affixName = opt.name;
            cond.allTiers = true;
            cond.affixPaths.clear();
            for (const auto& t : opt.tiers) cond.affixPaths.push_back(t.path);
            picked = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor();
        if (!opt.preview.empty()) {
            ImGui::TextDisabled("  %s", opt.preview.c_str());
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::EndPopup();
    return picked;
}

void drawGeneralRuleEditor(GeneralRule& rule, PanelState& st, bool hardcore, bool& dirty, bool& popupOpen) {
    // 1. 装备品质（多选）
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "1. 装备品质（多选，全不选表示不限品质）");
    const auto& qopts = qualityOptions();
    for (size_t i = 0; i < qopts.size(); ++i) {
        if (i % 4 != 0) ImGui::SameLine();
        bool checked = (rule.qualityMask & qopts[i].bit) != 0;
        if (ImGui::Checkbox(qopts[i].label, &checked)) {
            if (checked) rule.qualityMask |= qopts[i].bit;
            else rule.qualityMask &= ~qopts[i].bit;
            dirty = true;
        }
    }

    ImGui::Separator();
    // 2. 穿戴需求等级
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "2. 装备等级（穿戴需求等级）");
    if (ImGui::Checkbox("启用等级条件##genLv", &rule.hasReqLevel)) dirty = true;
    if (rule.hasReqLevel) {
        ImGui::SameLine();
        if (drawCompareOpCombo("##genLvOp", rule.reqLevelOp)) dirty = true;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(120.0f);
        if (ImGui::InputInt("级##genLvVal", &rule.reqLevel, 0, 0)) {
            rule.reqLevel = std::clamp(rule.reqLevel, 0, 200);
            dirty = true;
        }
    }

    ImGui::Separator();
    // 3. 仓库中装备数量（普通/专家模式独立统计）
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "3. 仓库中同底材装备数量");
    if (ImGui::Checkbox("启用库存数量条件##genQty", &rule.hasStashCount)) dirty = true;
    if (rule.hasStashCount) {
        ImGui::SameLine();
        if (drawCompareOpCombo("##genQtyOp", rule.stashCountOp)) dirty = true;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(140.0f);
        if (ImGui::InputInt("件##genQtyVal", &rule.stashCount, 0, 0)) {
            rule.stashCount = std::clamp(rule.stashCount, 0, 500000);
            dirty = true;
        }
    }
    ImGui::TextDisabled("当前模式：%s（普通与专家库存严格分离，互不可见）", hardcore ? "专家 (HC)" : "普通");

    ImGui::Separator();
    // 4. 是否飞升装备
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "4. 是否是飞升装备");
    const char* ascLabels[] = {"不限", "仅飞升装备", "仅非飞升装备"};
    for (int i = 0; i < 3; ++i) {
        if (i) ImGui::SameLine();
        if (ImGui::RadioButton(ascLabels[i], rule.ascendedMode == i)) {
            rule.ascendedMode = i;
            dirty = true;
        }
    }

    ImGui::Separator();
    // 5. 是否属于 x 套装
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "5. 是否属于套装");
    const char* setLabels[] = {"不限", "属于套装", "不属于套装"};
    for (int i = 0; i < 3; ++i) {
        if (i) ImGui::SameLine();
        if (ImGui::RadioButton(setLabels[i], rule.setMode == i)) {
            rule.setMode = i;
            dirty = true;
        }
    }
    if (rule.setMode != 0) {
        if (styledButton("+ 选择指定套装")) {
            ensureSetsLoaded(st);
            st.setSearch[0] = '\0';
            ImGui::OpenPopup("套装选择器");
        }
        ImGui::SameLine();
        if (rule.setPaths.empty()) {
            ImGui::TextDisabled("未选具体套装 = 任意套装");
        } else if (styledButton("清空已选套装")) {
            rule.setPaths.clear();
            rule.setNames.clear();
            dirty = true;
        }
        for (size_t i = 0; i < rule.setPaths.size(); ++i) {
            ImGui::PushID(static_cast<int>(i));
            const std::string fallback = (i < rule.setNames.size() && !rule.setNames[i].empty())
                                             ? rule.setNames[i]
                                             : rule.setPaths[i];
            const std::string disp = localizedSetName(rule.setPaths[i], fallback);
            ImGui::BulletText("%s", disp.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("移除")) {
                rule.setPaths.erase(rule.setPaths.begin() + static_cast<ptrdiff_t>(i));
                if (i < rule.setNames.size()) rule.setNames.erase(rule.setNames.begin() + static_cast<ptrdiff_t>(i));
                dirty = true;
                ImGui::PopID();
                break;
            }
            ImGui::PopID();
        }

        ImGui::SetNextWindowSize(ImVec2(400, 380), ImGuiCond_Appearing);
        if (ImGui::BeginPopup("套装选择器")) {
            popupOpen = true;
            ensureSetsLoaded(st);
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::InputTextWithHint("##setSearch", "搜索套装名称 / 拼音", st.setSearch, sizeof(st.setSearch));
            ImGui::Separator();
            ImGui::BeginChild("##setList", ImVec2(0, 0));
            if (st.cachedSets.empty()) {
                ImGui::TextDisabled("请先打开一次「图鉴」建立游戏资料索引。");
            }
            for (const auto& s : st.cachedSets) {
                if (!matchSearch(s.search, st.setSearch)) continue;
                auto it = std::find(rule.setPaths.begin(), rule.setPaths.end(), s.path);
                bool chosen = (it != rule.setPaths.end());
                std::string label = s.name + " (" + std::to_string(s.pieceCount) + "件)##" + s.path;
                if (ImGui::Checkbox(label.c_str(), &chosen)) {
                    if (chosen) {
                        rule.setPaths.push_back(s.path);
                        rule.setNames.push_back(s.name);
                    } else if (it != rule.setPaths.end()) {
                        const auto idx = static_cast<size_t>(it - rule.setPaths.begin());
                        rule.setPaths.erase(it);
                        if (idx < rule.setNames.size()) {
                            rule.setNames.erase(rule.setNames.begin() + static_cast<ptrdiff_t>(idx));
                        }
                    }
                    dirty = true;
                }
            }
            ImGui::EndChild();
            ImGui::EndPopup();
        }
    }

    if (drawActionEditor(rule.action)) dirty = true;
}

void drawPrecisionRuleEditor(PrecisionRule& rule, PanelState& st, bool hardcore, bool& dirty, bool& popupOpen,
                             std::string& jumpCodexPath, bool& openBasePicker) {
    ensureBaseDetailLoaded(st, rule);

    // 1. 目标装备与档位选择
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "目标装备");
    const EntryPreview* basePreview = getCachedPreview(st, rule.primaryBaseRecord);
    drawSmallIcon(rule.primaryBaseRecord, {}, 40.0f, true, basePreview);
    ImGui::SameLine();
    ImGui::BeginGroup();
    const std::string liveBaseName = localizedEntryName(rule.primaryBaseRecord, rule.baseName);
    ImGui::TextUnformatted(liveBaseName.empty() ? rule.primaryBaseRecord.c_str() : liveBaseName.c_str());
    if (styledButton("去图鉴查看##base")) {
        jumpCodexPath = rule.primaryBaseRecord;
    }
    ImGui::SameLine();
    if (styledButton("更换装备##base")) {
        st.basePickerForReplace = true;
        openBasePicker = true;
    }
    ImGui::EndGroup();

    // 适用档位：三态严格互斥（仅当前档位 / 全部同名档位 / 自选多档位）
    ImGui::Spacing();
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "适用档位（互斥模式，悬停各档位可预览基础属性）");
    const bool hasMultiTiers = st.cachedBaseTiers.size() > 1;
    int primaryLv = basePreview ? basePreview->level : 0;
    if (primaryLv == 0) {
        for (const auto& t : st.cachedBaseTiers) {
            if (t.path == rule.primaryBaseRecord) { primaryLv = t.level; break; }
        }
    }
    // 判定当前互斥模式：0=仅当前档位，1=全部同名档位，2=自选多档位
    int tierMode = 0;
    if (rule.allTiers) {
        tierMode = 1;
    } else if (hasMultiTiers && (st.customTierRules.count(rule.id) > 0 ||
                                 rule.targetBaseRecords.size() != 1 ||
                                 rule.targetBaseRecords.front() != rule.primaryBaseRecord)) {
        tierMode = 2;
    }

    char curTierLbl[64];
    if (primaryLv > 0) std::snprintf(curTierLbl, sizeof(curTierLbl), "仅当前档位 (Lv%d)##tm0", primaryLv);
    else std::snprintf(curTierLbl, sizeof(curTierLbl), "仅当前档位##tm0");
    if (ImGui::RadioButton(curTierLbl, tierMode == 0)) {
        st.customTierRules.erase(rule.id);
        rule.allTiers = false;
        rule.targetBaseRecords.clear();
        if (!rule.primaryBaseRecord.empty()) rule.targetBaseRecords.push_back(rule.primaryBaseRecord);
        tierMode = 0;
        dirty = true;
    }
    if (ImGui::IsItemHovered()) {
        drawEntryPreviewTooltip(basePreview, rule.primaryBaseRecord);
    }

    if (hasMultiTiers) {
        ImGui::SameLine();
        char allTierLbl[64];
        std::snprintf(allTierLbl, sizeof(allTierLbl), "全部同名档位 (共%zu档)##tm1", st.cachedBaseTiers.size());
        if (ImGui::RadioButton(allTierLbl, tierMode == 1)) {
            st.customTierRules.erase(rule.id);
            rule.allTiers = true;
            rule.targetBaseRecords.clear();
            for (const auto& t : st.cachedBaseTiers) rule.targetBaseRecords.push_back(t.path);
            tierMode = 1;
            dirty = true;
        }
        ImGui::SameLine();
        if (ImGui::RadioButton("自选多档位##tm2", tierMode == 2)) {
            st.customTierRules.insert(rule.id);
            if (rule.allTiers) {
                rule.allTiers = false;
                rule.targetBaseRecords.clear();
                if (!rule.primaryBaseRecord.empty()) rule.targetBaseRecords.push_back(rule.primaryBaseRecord);
            }
            tierMode = 2;
            dirty = true;
        }

        // 具体档位复选框：仅在「自选多档位」下可勾选；选择「全部同名档位」或「仅当前档位」时置灰且清空单档勾选以明确互斥
        const bool customEditable = (tierMode == 2);
        if (tierMode == 1) {
            ImGui::TextDisabled("已启用「全部同名档位」（与下方单档勾选互斥，悬停可查看各档属性）");
        } else if (tierMode == 0) {
            ImGui::TextDisabled("已启用「仅当前档位」（切换「自选多档位」可勾选多个档位，悬停可预览）");
        }
        ImGui::BeginDisabled(!customEditable);
        for (size_t i = 0; i < st.cachedBaseTiers.size(); ++i) {
            const auto& t = st.cachedBaseTiers[i];
            if (i % 5 != 0) ImGui::SameLine();
            bool selected = customEditable &&
                            (std::find(rule.targetBaseRecords.begin(), rule.targetBaseRecords.end(), t.path) !=
                             rule.targetBaseRecords.end());
            char lbl[64];
            std::snprintf(lbl, sizeof(lbl), "Lv%d##btier%zu", t.level, i);
            if (ImGui::Checkbox(lbl, &selected) && customEditable) {
                auto it = std::find(rule.targetBaseRecords.begin(), rule.targetBaseRecords.end(), t.path);
                if (selected && it == rule.targetBaseRecords.end()) {
                    rule.targetBaseRecords.push_back(t.path);
                    dirty = true;
                } else if (!selected && it != rule.targetBaseRecords.end() && rule.targetBaseRecords.size() > 1) {
                    rule.targetBaseRecords.erase(it);
                    dirty = true;
                }
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                drawEntryPreviewTooltip(getCachedPreview(st, t.path), t.path);
            }
        }
        ImGui::EndDisabled();
    }

    // 2. 过滤条件列表（规则内全部为且关系）
    ImGui::Separator();
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "过滤条件（全部满足才命中，留空则任意掉落即命中）");
    if (styledButton("+ 装备属性")) {
        PrecisionCondition c;
        c.kind = PrecisionCondition::Kind::ItemStat;
        if (!st.cachedStatHints.empty()) {
            const auto* s = findStat(st.cachedStatHints.front().statId);
            if (s) {
                c.statId = s->id;
                c.statLabel = s->label;
                if (st.cachedStatHints.front().hasRange) c.value = std::round(st.cachedStatHints.front().minVal);
            }
        }
        if (c.statId.empty()) {
            c.statId = "oa";
            c.statLabel = "攻击能力 OA";
        }
        rule.conditions.push_back(std::move(c));
        dirty = true;
    }
    ImGui::SameLine();
    if (styledButton("+ 词缀")) {
        PrecisionCondition c;
        c.kind = PrecisionCondition::Kind::Affix;
        c.affixSlot = AffixSlot::Prefix;
        c.allTiers = true;
        rule.conditions.push_back(std::move(c));
        dirty = true;
    }
    ImGui::SameLine();
    if (styledButton("+ 词缀属性")) {
        PrecisionCondition c;
        c.kind = PrecisionCondition::Kind::AffixStat;
        c.affixSlot = AffixSlot::Any;
        c.statId = "oa";
        c.statLabel = "攻击能力 OA";
        rule.conditions.push_back(std::move(c));
        dirty = true;
    }

    int removeCondIdx = -1;
    for (size_t i = 0; i < rule.conditions.size(); ++i) {
        auto& cond = rule.conditions[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, panelStyle::color(panelStyle::card));
        ImGui::PushStyleColor(ImGuiCol_Border, panelStyle::color(panelStyle::edge));
        const bool cardOpen = ImGui::BeginChild("##condCard", ImVec2(0, 0),
                                                ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY);
        ImGui::PopStyleColor(2);
        if (cardOpen) {
            if (cond.kind == PrecisionCondition::Kind::ItemStat) {
                ImGui::TextDisabled("装备属性");
                ImGui::SameLine();
                const StatSpec* spec = findStat(cond.statId);
                const std::string btnLbl = std::string(spec ? spec->label :
                                                       (cond.statLabel.empty() ? "选择属性" : cond.statLabel)) +
                                           "##pickStat";
                if (styledButton(btnLbl.c_str())) {
                    st.statSearch[0] = '\0';
                    st.statCategoryIdx = st.cachedStatHints.empty() ? 1 : 0;
                    ImGui::OpenPopup("属性选择器");
                }
                if (drawStatPickerPopup("属性选择器", st, cond.statId, cond.statLabel, false, popupOpen)) {
                    auto hit = st.cachedStatHintMap.find(cond.statId);
                    if (hit != st.cachedStatHintMap.end() && hit->second.hasRange) {
                        cond.value = std::round(hit->second.minVal);
                    }
                    dirty = true;
                }
                ImGui::SameLine();
                if (drawCompareOpCombo("##statOp", cond.op, true)) dirty = true;
                if (!isStashStatCompareOp(cond.op)) {
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(120.0f);
                    if (ImGui::InputDouble("##statVal", &cond.value, 0.0, 0.0, "%.4g")) dirty = true;
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("删")) removeCondIdx = static_cast<int>(i);

                if (isStashStatCompareOp(cond.op)) {
                    ImGui::TextDisabled("与当前模式（%s）仓库内全部同底材装备的实测数值实时比较；仓库无同底材时：%s",
                                        hardcore ? "专家 HC" : "普通",
                                        cond.op == CompareOp::GtStashMax ? "默认满足" : "不满足");
                } else {
                    auto hit = st.cachedStatHintMap.find(cond.statId);
                    if (hit != st.cachedStatHintMap.end() && hit->second.hasRange) {
                        ImGui::TextDisabled("图鉴参考范围: %.4g – %.4g（按整件装备合并后实测数值判定）",
                                            hit->second.minVal, hit->second.maxVal);
                    }
                }
            } else if (cond.kind == PrecisionCondition::Kind::Affix) {
                ImGui::TextDisabled("指定词缀");
                ImGui::SameLine();
                if (drawAffixSlotCombo("##afSlot", cond.affixSlot)) dirty = true;
                ImGui::SameLine();
                const std::string liveAfName = !cond.affixPaths.empty()
                                                   ? localizedEntryName(cond.affixPaths.front(), cond.affixName)
                                                   : cond.affixName;
                const std::string btnLbl = (liveAfName.empty() ? "选择词缀..." : liveAfName) + "##pickAffix";
                if (styledButton(btnLbl.c_str())) {
                    st.affixSearch[0] = '\0';
                    ImGui::OpenPopup("词缀选择器");
                }
                if (drawAffixPickerPopup("词缀选择器", st, rule, cond, popupOpen)) dirty = true;
                if (!cond.affixPaths.empty()) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("图鉴")) jumpCodexPath = cond.affixPaths.front();
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("删")) removeCondIdx = static_cast<int>(i);

                // 词缀多档位选择（严格按规范 DBR 路径反查同族档位，跨汉化包零失效）
                if (!cond.affixPaths.empty() || !cond.affixFamily.empty()) {
                    ensureAffixOptionsLoaded(st, rule, cond.affixSlot);
                    const AffixFamilyOption* matchedOpt = nullptr;
                    for (const auto& opt : st.cachedAffixOpts) {
                        if (cond.affixSlot != AffixSlot::Any && opt.slot != cond.affixSlot) continue;
                        bool pathMatch = false;
                        for (const auto& t : opt.tiers) {
                            if (std::find(cond.affixPaths.begin(), cond.affixPaths.end(), t.path) !=
                                cond.affixPaths.end()) {
                                pathMatch = true;
                                break;
                            }
                        }
                        if (pathMatch || (!cond.affixFamily.empty() && opt.family == cond.affixFamily)) {
                            matchedOpt = &opt;
                            break;
                        }
                    }
                    if (matchedOpt && matchedOpt->tiers.size() > 1) {
                        // 词缀档位二态严格互斥：全部同名档位 vs 自选多档位
                        if (ImGui::RadioButton("全部同名档位##afAll", cond.allTiers)) {
                            cond.allTiers = true;
                            cond.affixPaths.clear();
                            for (const auto& t : matchedOpt->tiers) cond.affixPaths.push_back(t.path);
                            dirty = true;
                        }
                        ImGui::SameLine();
                        if (ImGui::RadioButton("自选多档位##afCustom", !cond.allTiers)) {
                            if (cond.allTiers) {
                                cond.allTiers = false;
                                if (cond.affixPaths.empty()) {
                                    cond.affixPaths.push_back(matchedOpt->tiers.back().path);
                                }
                                dirty = true;
                            }
                        }
                        if (cond.allTiers) {
                            ImGui::TextDisabled("已启用「全部同名档位」（与下方单档勾选互斥，悬停可预览词缀属性）");
                        }
                        const bool customAf = !cond.allTiers;
                        ImGui::BeginDisabled(!customAf);
                        for (size_t ti = 0; ti < matchedOpt->tiers.size(); ++ti) {
                            const auto& t = matchedOpt->tiers[ti];
                            if (ti % 6 != 0) ImGui::SameLine();
                            bool checked = customAf &&
                                           (std::find(cond.affixPaths.begin(), cond.affixPaths.end(), t.path) !=
                                            cond.affixPaths.end());
                            char tlbl[48];
                            std::snprintf(tlbl, sizeof(tlbl), "Lv%d##at%zu", t.level, ti);
                            if (ImGui::Checkbox(tlbl, &checked) && customAf) {
                                auto it = std::find(cond.affixPaths.begin(), cond.affixPaths.end(), t.path);
                                if (checked && it == cond.affixPaths.end()) {
                                    cond.affixPaths.push_back(t.path);
                                    dirty = true;
                                } else if (!checked && it != cond.affixPaths.end() && cond.affixPaths.size() > 1) {
                                    cond.affixPaths.erase(it);
                                    dirty = true;
                                }
                            }
                            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                                drawEntryPreviewTooltip(getCachedPreview(st, t.path), t.path);
                            }
                        }
                        ImGui::EndDisabled();
                    }
                }
            } else {
                // AffixStat（方案 A：词缀本身包含某属性）
                ImGui::TextDisabled("词缀属性");
                ImGui::SameLine();
                if (drawAffixSlotCombo("##asSlot", cond.affixSlot)) dirty = true;
                ImGui::SameLine();
                ImGui::TextDisabled("包含");
                ImGui::SameLine();
                const StatSpec* spec = findStat(cond.statId);
                const std::string btnLbl = std::string(spec ? spec->label :
                                                       (cond.statLabel.empty() ? "选择属性" : cond.statLabel)) +
                                           "##pickAs";
                if (styledButton(btnLbl.c_str())) {
                    st.statSearch[0] = '\0';
                    st.statCategoryIdx = st.cachedStatHints.empty() ? 1 : 0;
                    ImGui::OpenPopup("词缀属性选择器");
                }
                if (drawStatPickerPopup("词缀属性选择器", st, cond.statId, cond.statLabel, true, popupOpen)) {
                    dirty = true;
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("删")) removeCondIdx = static_cast<int>(i);
                ImGui::TextDisabled("判断掉落词缀自身是否带有该属性（如需数值门槛，可再加一条“装备属性”条件）");
            }
        }
        ImGui::EndChild();
        ImGui::PopID();
    }
    if (removeCondIdx >= 0) {
        rule.conditions.erase(rule.conditions.begin() + removeCondIdx);
        dirty = true;
    }

    if (drawActionEditor(rule.action)) dirty = true;
}

}  // namespace

void openFilterWithItem(const FilterLinkRequest& req) {
    const std::string base = canonicalPath(req.baseRecord);
    if (base.empty()) return;

    const std::string db = codexDbPath();
    BaseTierInfo info;
    const bool hasInfo = lookupBaseInfo(db, base, info);
    const std::string family = !req.baseFamily.empty() ? req.baseFamily : (hasInfo ? info.family : base);
    const std::string dispName = !req.baseName.empty()
                                     ? req.baseName
                                     : (hasInfo ? (info.style.empty() ? info.name : info.style + " " + info.name)
                                                : localizedEntryName(base, base));

    uint64_t createdId = 0;
    updateConfig([&](FilterConfig& cfg) {
        auto* prof = cfg.activeProfile();
        if (!prof) return;
        PrecisionRule r;
        r.id = cfg.nextRuleId++;
        r.enabled = true;
        r.baseFamily = family;
        r.baseName = dispName;
        r.primaryBaseRecord = base;
        r.allTiers = false;
        r.targetBaseRecords = {base};
        r.action.visibility = VisibilityAction::Show;
        r.action.beam = BeamStyle::Keep;
        r.action.minimap = MinimapStyle::Keep;
        r.action.sound = SoundStyle::Keep;

        if (req.autoAddAffixes) {
            auto addAffix = [&](const std::string& rawPath, AffixSlot fallbackSlot) {
                const std::string ap = canonicalPath(rawPath);
                if (ap.empty()) return;
                AffixFamilyOption af;
                PrecisionCondition c;
                c.kind = PrecisionCondition::Kind::Affix;
                if (lookupAffixInfo(db, ap, af)) {
                    c.affixSlot = af.slot == AffixSlot::Any ? fallbackSlot : af.slot;
                    c.affixFamily = af.family;
                    c.affixName = af.name;
                    c.allTiers = true;
                    for (const auto& t : af.tiers) c.affixPaths.push_back(t.path);
                } else {
                    c.affixSlot = fallbackSlot;
                    c.affixName = localizedEntryName(ap, ap);
                    c.allTiers = false;
                    c.affixPaths = {ap};
                }
                r.conditions.push_back(std::move(c));
            };
            addAffix(req.prefixRecord, AffixSlot::Prefix);
            addAffix(req.suffixRecord, AffixSlot::Suffix);
            addAffix(req.ascendantRecord, AffixSlot::Ascendant);
        }

        createdId = r.id;
        prof->precisionRules.push_back(std::move(r));
    });

    auto& st = ui();
    st.selectedIsPrecision = true;
    st.selectedRuleId = createdId;
    st.cachedFamily.clear();
    st.cachedBasesKey.clear();
}

int countPrecisionRulesForBase(const std::string& baseRecord) {
    const std::string cp = canonicalPath(baseRecord);
    if (cp.empty()) return 0;
    const auto cfg = configSnapshot();
    const auto* prof = cfg.activeProfile();
    if (!prof) return 0;
    int cnt = 0;
    for (const auto& r : prof->precisionRules) {
        if (r.primaryBaseRecord == cp ||
            std::find(r.targetBaseRecords.begin(), r.targetBaseRecords.end(), cp) != r.targetBaseRecords.end()) {
            ++cnt;
        }
    }
    return cnt;
}

std::string drawFilterPanel(float footerHeight, bool hardcore, uint64_t /*dataVersion*/,
                            bool& popupOpen) {
    auto& st = ui();
    std::string jumpCodexPath;

    // 自动确保图鉴已启动加载，使套装/词缀/装备联动可用
    const auto cState = codex::state();
    if (cState.status == codex::Status::Idle && !platform::gameRoot().empty()) {
        codex::openCatalog(platform::gameRoot(), storeDir());
    } else if (cState.status == codex::Status::Ready && cState.epoch != codexIndexEpoch()) {
        refreshCodexIndexIfNeeded(codexDbPath(), cState.epoch);
    }

    FilterConfig cfg = configSnapshot();
    cfg.ensureValid();
    bool dirty = false;
    bool openBasePicker = false;

    // ---- 顶栏：总开关 + 多方案切换与管理 + 全局兜底 + 掉落诊断
    {
        bool en = cfg.enabled;
        if (ImGui::Checkbox("启用装备过滤", &en)) {
            cfg.enabled = en;
            dirty = true;
        }
        if (!filter_rt::hooksActive()) {
            ImGui::SameLine();
            ImGui::TextColored(panelStyle::color(panelStyle::danger), "(过滤钩子未就绪)");
        }
        ImGui::SameLine();
        auto* prof = cfg.activeProfile();
        ImGui::SetNextItemWidth(160.0f);
        if (ImGui::BeginCombo("方案##prof", prof ? prof->name.c_str() : "默认方案")) {
            for (const auto& p : cfg.profiles) {
                if (ImGui::Selectable((p.name + "##" + p.id).c_str(), p.id == cfg.activeProfileId)) {
                    cfg.activeProfileId = p.id;
                    st.selectedRuleId = 0;
                    dirty = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (styledButton("方案管理")) ImGui::OpenPopup("方案管理弹窗");
        if (ImGui::BeginPopup("方案管理弹窗")) {
            popupOpen = true;
            if (ImGui::MenuItem("新建空白方案")) {
                std::snprintf(st.profileNameBuf, sizeof(st.profileNameBuf), "方案 %zu", cfg.profiles.size() + 1);
                st.openNewProfile = true;
            }
            if (ImGui::MenuItem("复制当前方案") && prof) {
                FilterProfile copy = *prof;
                copy.id = "profile_" + std::to_string(GetTickCount64());
                copy.name = prof->name + " (副本)";
                cfg.profiles.push_back(std::move(copy));
                cfg.activeProfileId = cfg.profiles.back().id;
                dirty = true;
            }
            if (ImGui::MenuItem("重命名当前方案") && prof) {
                std::snprintf(st.profileNameBuf, sizeof(st.profileNameBuf), "%s", prof->name.c_str());
                st.openRenameProfile = true;
            }
            if (ImGui::MenuItem("删除当前方案", nullptr, false, cfg.profiles.size() > 1)) {
                st.openDeleteProfileConfirm = true;
            }
            ImGui::EndPopup();
        }

        if (prof) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("未命中时");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(116.0f);
            if (ImGui::BeginCombo("##fallback", visibilityLabel(prof->fallback))) {
                constexpr VisibilityAction kFbs[] = {
                    VisibilityAction::Vanilla, VisibilityAction::Show, VisibilityAction::Hide};
                for (VisibilityAction fb : kFbs) {
                    if (ImGui::Selectable(visibilityLabel(fb), prof->fallback == fb)) {
                        prof->fallback = fb;
                        dirty = true;
                    }
                }
                ImGui::EndCombo();
            }
        }
        ImGui::SameLine();
        if (styledButton("掉落日志", st.showDropLog)) st.showDropLog = !st.showDropLog;
    }

    // 方案管理子弹窗
    if (st.openNewProfile) { ImGui::OpenPopup("新建方案"); st.openNewProfile = false; }
    if (ImGui::BeginPopupModal("新建方案", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        popupOpen = true;
        ImGui::InputText("方案名称", st.profileNameBuf, sizeof(st.profileNameBuf));
        if (styledButton("确定") && st.profileNameBuf[0] != '\0') {
            FilterProfile np;
            np.id = "profile_" + std::to_string(GetTickCount64());
            np.name = st.profileNameBuf;
            np.fallback = VisibilityAction::Vanilla;
            cfg.profiles.push_back(std::move(np));
            cfg.activeProfileId = cfg.profiles.back().id;
            st.selectedRuleId = 0;
            dirty = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (styledButton("取消")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (st.openRenameProfile) { ImGui::OpenPopup("重命名方案"); st.openRenameProfile = false; }
    if (ImGui::BeginPopupModal("重命名方案", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        popupOpen = true;
        ImGui::InputText("新名称", st.profileNameBuf, sizeof(st.profileNameBuf));
        if (styledButton("保存") && st.profileNameBuf[0] != '\0') {
            if (auto* p = cfg.activeProfile()) p->name = st.profileNameBuf;
            dirty = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (styledButton("取消")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (st.openDeleteProfileConfirm) { ImGui::OpenPopup("删除方案确认"); st.openDeleteProfileConfirm = false; }
    if (ImGui::BeginPopupModal("删除方案确认", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        popupOpen = true;
        const auto* p = cfg.activeProfile();
        ImGui::Text("确认删除方案「%s」及其中的全部规则？", p ? p->name.c_str() : "");
        if (styledButton("确认删除") && cfg.profiles.size() > 1) {
            cfg.profiles.erase(std::remove_if(cfg.profiles.begin(), cfg.profiles.end(),
                                              [&](const FilterProfile& x) { return x.id == cfg.activeProfileId; }),
                               cfg.profiles.end());
            cfg.activeProfileId = cfg.profiles.front().id;
            st.selectedRuleId = 0;
            dirty = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (styledButton("取消")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    auto* prof = cfg.activeProfile();
    if (!prof) return {};

    // 最近掉落诊断折叠栏
    if (st.showDropLog) {
        if (beginCard("掉落诊断日志", ImVec2(0, 128.0f))) {
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "最近掉落评估记录（当前模式：%s）",
                               hardcore ? "专家 HC" : "普通");
            ImGui::SameLine();
            if (ImGui::SmallButton("清空")) clearDropEvals();
            ImGui::Separator();
            const auto logs = recentDropEvals();
            if (logs.empty()) {
                ImGui::TextDisabled("暂无掉落记录（开启装备过滤并在世界中掉落装备后显示）");
            } else {
                for (const auto& e : logs) {
                    const std::string act = summarizeAction(e.action);
                    if (e.matched) {
                        ImGui::Text("%s (Lv%d) -> [%s#%llu] %s",
                                    e.displayName.c_str(), e.reqLevel,
                                    e.fromPrecision ? "精准" : "通用",
                                    static_cast<unsigned long long>(e.ruleId), act.c_str());
                    } else {
                        ImGui::TextDisabled("%s (Lv%d) -> 未命中，走兜底：%s",
                                            e.displayName.c_str(), e.reqLevel, act.c_str());
                    }
                }
            }
        }
        ImGui::EndChild();
    }

    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float usableH = std::max(1.0f, avail.y - footerHeight - ImGui::GetStyle().ItemSpacing.y);
    const float leftW = std::clamp(avail.x * 0.40f, 260.0f, 520.0f);

    // ---- 左栏：精准规则 + 通用规则列表（均支持手动调整执行顺序与单条启用/停用）
    if (beginCard("过滤规则列表", ImVec2(leftW, usableH))) {
        ImGui::TextDisabled("精准优先、通用其次；组内自上而下匹配，命中首条即停");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##ruleSearch", "按装备/备注/摘要筛选规则", st.ruleSearch, sizeof(st.ruleSearch));
        ImGui::Separator();

        ImGui::BeginChild("##rulesScroll", ImVec2(0, 0));

        // ---- 1) 精准规则段
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "精准规则 (%zu)", prof->precisionRules.size());
        ImGui::SameLine();
        if (ImGui::SmallButton("+ 添加精准规则")) {
            st.basePickerForReplace = false;
            openBasePicker = true;
        }
        if (prof->precisionRules.empty()) {
            ImGui::TextDisabled("  暂无精准规则（可在「图鉴」或「仓库」详情页一键添加）");
        }
        int swapPreA = -1, swapPreB = -1, delPreIdx = -1;
        for (size_t i = 0; i < prof->precisionRules.size(); ++i) {
            auto& r = prof->precisionRules[i];
            const std::string liveName = localizedEntryName(r.primaryBaseRecord, r.baseName);
            const std::string summary = summarizePrecisionRule(r);
            if (st.ruleSearch[0] != '\0') {
                const std::string hay = codex::searchText(liveName + " " + r.name + " " + summary) + "\n" +
                                        r.primaryBaseRecord;
                if (!matchSearch(hay, st.ruleSearch)) continue;
            }
            ImGui::PushID(static_cast<int>(r.id));
            bool en = r.enabled;
            if (ImGui::Checkbox("##en", &en)) {
                r.enabled = en;
                dirty = true;
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(i == 0);
            if (ImGui::SmallButton("上")) { swapPreA = static_cast<int>(i); swapPreB = static_cast<int>(i - 1); }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(i + 1 >= prof->precisionRules.size());
            if (ImGui::SmallButton("下")) { swapPreA = static_cast<int>(i); swapPreB = static_cast<int>(i + 1); }
            ImGui::EndDisabled();
            ImGui::SameLine();
            const bool isSel = st.selectedIsPrecision && st.selectedRuleId == r.id;
            std::string title = "#" + std::to_string(i + 1) + " " +
                                (liveName.empty() ? r.primaryBaseRecord : liveName);
            if (r.allTiers) title += " [全档]";
            else if (r.targetBaseRecords.size() > 1) title += " [" + std::to_string(r.targetBaseRecords.size()) + "档]";
            if (!r.name.empty()) title += " · " + r.name;
            if (!r.enabled) ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::dim));
            if (ImGui::Selectable((title + "##pre").c_str(), isSel)) {
                st.selectedIsPrecision = true;
                st.selectedRuleId = r.id;
            }
            if (!r.enabled) ImGui::PopStyleColor();
            ImGui::TextDisabled("      %s", summary.c_str());
            ImGui::PopID();
        }
        if (swapPreA >= 0 && swapPreB >= 0) {
            std::swap(prof->precisionRules[static_cast<size_t>(swapPreA)],
                      prof->precisionRules[static_cast<size_t>(swapPreB)]);
            dirty = true;
        }
        if (delPreIdx >= 0) {
            prof->precisionRules.erase(prof->precisionRules.begin() + delPreIdx);
            dirty = true;
        }

        ImGui::Spacing();
        ImGui::Separator();

        // ---- 2) 通用规则段
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "通用规则 (%zu)", prof->generalRules.size());
        ImGui::SameLine();
        if (ImGui::SmallButton("+ 添加通用规则")) {
            GeneralRule g;
            g.id = cfg.nextRuleId++;
            g.enabled = true;
            g.action.visibility = VisibilityAction::Show;
            prof->generalRules.push_back(std::move(g));
            st.selectedIsPrecision = false;
            st.selectedRuleId = prof->generalRules.back().id;
            dirty = true;
        }
        if (prof->generalRules.empty()) {
            ImGui::TextDisabled("  暂无通用规则（未命中任何规则时将沿用上方兜底选项）");
        }
        int swapGenA = -1, swapGenB = -1;
        for (size_t i = 0; i < prof->generalRules.size(); ++i) {
            auto& r = prof->generalRules[i];
            const std::string summary = summarizeGeneralRule(r);
            if (st.ruleSearch[0] != '\0') {
                const std::string hay = codex::searchText(r.name + " " + summary);
                if (!matchSearch(hay, st.ruleSearch)) continue;
            }
            ImGui::PushID(static_cast<int>(r.id));
            bool en = r.enabled;
            if (ImGui::Checkbox("##en", &en)) {
                r.enabled = en;
                dirty = true;
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(i == 0);
            if (ImGui::SmallButton("上")) { swapGenA = static_cast<int>(i); swapGenB = static_cast<int>(i - 1); }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(i + 1 >= prof->generalRules.size());
            if (ImGui::SmallButton("下")) { swapGenA = static_cast<int>(i); swapGenB = static_cast<int>(i + 1); }
            ImGui::EndDisabled();
            ImGui::SameLine();
            const bool isSel = !st.selectedIsPrecision && st.selectedRuleId == r.id;
            std::string title = "#" + std::to_string(i + 1) + " " + (r.name.empty() ? summary : r.name);
            if (!r.enabled) ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::dim));
            if (ImGui::Selectable((title + "##gen").c_str(), isSel)) {
                st.selectedIsPrecision = false;
                st.selectedRuleId = r.id;
            }
            if (!r.enabled) ImGui::PopStyleColor();
            if (!r.name.empty()) ImGui::TextDisabled("      %s", summary.c_str());
            ImGui::PopID();
        }
        if (swapGenA >= 0 && swapGenB >= 0) {
            std::swap(prof->generalRules[static_cast<size_t>(swapGenA)],
                      prof->generalRules[static_cast<size_t>(swapGenB)]);
            dirty = true;
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();

    ImGui::SameLine();

    // ---- 右栏：规则详情编辑器
    PrecisionRule* activePre = nullptr;
    GeneralRule* activeGen = nullptr;
    if (st.selectedIsPrecision) {
        for (auto& r : prof->precisionRules) {
            if (r.id == st.selectedRuleId) { activePre = &r; break; }
        }
    } else {
        for (auto& r : prof->generalRules) {
            if (r.id == st.selectedRuleId) { activeGen = &r; break; }
        }
    }
    // 自动选中第一条有效规则，避免空白
    if (!activePre && !activeGen) {
        if (!prof->precisionRules.empty()) {
            activePre = &prof->precisionRules.front();
            st.selectedIsPrecision = true;
            st.selectedRuleId = activePre->id;
        } else if (!prof->generalRules.empty()) {
            activeGen = &prof->generalRules.front();
            st.selectedIsPrecision = false;
            st.selectedRuleId = activeGen->id;
        }
    }

    if (beginCard("过滤规则编辑", ImVec2(0, usableH))) {
        if (!activePre && !activeGen) {
            ImGui::TextDisabled("请在左侧点击「+ 添加精准规则」或「+ 添加通用规则」。");
            ImGui::Spacing();
            ImGui::TextDisabled("小提示：在「图鉴」或「仓库」查看任意装备时，也可一键创建精准过滤规则。");
        } else if (activePre) {
            ImGui::PushID(static_cast<int>(activePre->id));
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "精准规则编辑");
            ImGui::SameLine();
            if (ImGui::Checkbox("启用##edPreEn", &activePre->enabled)) dirty = true;
            ImGui::SameLine();
            if (styledButton("复制规则##pre")) {
                PrecisionRule copy = *activePre;
                copy.id = cfg.nextRuleId++;
                prof->precisionRules.push_back(std::move(copy));
                st.selectedRuleId = prof->precisionRules.back().id;
                dirty = true;
            }
            ImGui::SameLine();
            bool deleteThis = false;
            ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::danger));
            if (ImGui::Button("删除规则##pre")) deleteThis = true;
            ImGui::PopStyleColor();

            char nameBuf[128]{};
            std::snprintf(nameBuf, sizeof(nameBuf), "%s", activePre->name.c_str());
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::InputTextWithHint("##preName", "规则备注（可选，例如：高OA双抗毕业裤）", nameBuf, sizeof(nameBuf))) {
                activePre->name = nameBuf;
                dirty = true;
            }
            ImGui::Separator();

            ImGui::BeginChild("##preBody", ImVec2(0, 0));
            drawPrecisionRuleEditor(*activePre, st, hardcore, dirty, popupOpen, jumpCodexPath, openBasePicker);
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextDisabled("摘要：%s", summarizePrecisionRule(*activePre).c_str());
            ImGui::EndChild();
            ImGui::PopID();

            if (deleteThis) {
                const uint64_t delId = activePre->id;
                prof->precisionRules.erase(
                    std::remove_if(prof->precisionRules.begin(), prof->precisionRules.end(),
                                   [delId](const PrecisionRule& x) { return x.id == delId; }),
                    prof->precisionRules.end());
                st.selectedRuleId = 0;
                dirty = true;
            }
        } else if (activeGen) {
            ImGui::PushID(static_cast<int>(activeGen->id));
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "通用规则编辑");
            ImGui::SameLine();
            if (ImGui::Checkbox("启用##edGenEn", &activeGen->enabled)) dirty = true;
            ImGui::SameLine();
            if (styledButton("复制规则##gen")) {
                GeneralRule copy = *activeGen;
                copy.id = cfg.nextRuleId++;
                prof->generalRules.push_back(std::move(copy));
                st.selectedRuleId = prof->generalRules.back().id;
                dirty = true;
            }
            ImGui::SameLine();
            bool deleteThis = false;
            ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::danger));
            if (ImGui::Button("删除规则##gen")) deleteThis = true;
            ImGui::PopStyleColor();

            char nameBuf[128]{};
            std::snprintf(nameBuf, sizeof(nameBuf), "%s", activeGen->name.c_str());
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::InputTextWithHint("##genName", "规则备注（可选，例如：隐藏低级白黄装）", nameBuf, sizeof(nameBuf))) {
                activeGen->name = nameBuf;
                dirty = true;
            }
            ImGui::Separator();

            ImGui::BeginChild("##genBody", ImVec2(0, 0));
            drawGeneralRuleEditor(*activeGen, st, hardcore, dirty, popupOpen);
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextDisabled("摘要：%s", summarizeGeneralRule(*activeGen).c_str());
            ImGui::EndChild();
            ImGui::PopID();

            if (deleteThis) {
                const uint64_t delId = activeGen->id;
                prof->generalRules.erase(
                    std::remove_if(prof->generalRules.begin(), prof->generalRules.end(),
                                   [delId](const GeneralRule& x) { return x.id == delId; }),
                    prof->generalRules.end());
                st.selectedRuleId = 0;
                dirty = true;
            }
        }
    }
    ImGui::EndChild();

    // ---- 装备选择器弹窗（联动图鉴，支持名称/拼音搜索）
    if (openBasePicker) {
        st.basePickerSearch[0] = '\0';
        st.lastBaseQuery = "\x01";  // 强制首次刷新
        ImGui::OpenPopup("选择目标装备");
    }
    ImGui::SetNextWindowSize(ImVec2(500, 460), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("选择目标装备", nullptr)) {
        popupOpen = true;
        ImGui::SetNextItemWidth(-80.0f);
        ImGui::InputTextWithHint("##bpSearch", "输入装备名称 / 拼音 / DBR 路径（如 亚历山大 / ylsd）",
                                 st.basePickerSearch, sizeof(st.basePickerSearch));
        ImGui::SameLine();
        if (styledButton("关闭")) ImGui::CloseCurrentPopup();

        const uint64_t ep = codexIndexEpoch();
        if (st.lastBaseQuery != st.basePickerSearch || st.lastBaseEpoch != ep) {
            st.lastBaseQuery = st.basePickerSearch;
            st.lastBaseEpoch = ep;
            st.baseResults = searchBaseItems(codexDbPath(), st.basePickerSearch, 100);
        }
        ImGui::Separator();
        ImGui::BeginChild("##bpList", ImVec2(0, 0));
        if (st.baseResults.empty()) {
            ImGui::TextDisabled("未找到匹配装备（若首次使用，请稍候图鉴索引建立完成）。");
        }
        for (const auto& item : st.baseResults) {
            ImGui::PushID(item.path.c_str());
            drawSmallIcon(item.path, item.icon, 26.0f, true, getCachedPreview(st, item.path));
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, gradeTint(item.grade));
            std::string label = item.style.empty() ? item.name : (item.style + " " + item.name);
            std::string meta = item.slot + " · Lv" + std::to_string(item.minLevel);
            if (item.maxLevel > item.minLevel) meta += "–" + std::to_string(item.maxLevel);
            if (item.tiers > 1) meta += " (" + std::to_string(item.tiers) + "档)";
            if (ImGui::Selectable((label + "   " + meta + "##pick").c_str(), false, 0, ImVec2(0, 26.0f))) {
                if (st.basePickerForReplace && activePre) {
                    activePre->baseFamily = item.family;
                    activePre->baseName = label;
                    activePre->primaryBaseRecord = item.path;
                    activePre->allTiers = false;
                    activePre->targetBaseRecords = {item.path};
                    st.cachedFamily.clear();
                    st.cachedBasesKey.clear();
                    dirty = true;
                } else {
                    PrecisionRule nr;
                    nr.id = cfg.nextRuleId++;
                    nr.enabled = true;
                    nr.baseFamily = item.family;
                    nr.baseName = label;
                    nr.primaryBaseRecord = item.path;
                    nr.allTiers = false;
                    nr.targetBaseRecords = {item.path};
                    nr.action.visibility = VisibilityAction::Show;
                    prof->precisionRules.push_back(std::move(nr));
                    st.selectedIsPrecision = true;
                    st.selectedRuleId = prof->precisionRules.back().id;
                    st.cachedFamily.clear();
                    st.cachedBasesKey.clear();
                    dirty = true;
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor();
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::EndPopup();
    }

    if (dirty) {
        updateConfig([&](FilterConfig& dst) { dst = cfg; });
    }
    return jumpCodexPath;
}

}  // namespace gdia::overlay
