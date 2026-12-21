#include "ui/filter_panel.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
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

// 按 UTF-8 字符边界安全拷贝到定长缓冲，避免超长中文在多字节中间被截断
void copyUtf8Truncated(char* dst, size_t cap, const std::string& src) {
    if (!dst || cap == 0) return;
    if (src.size() < cap) {
        std::memcpy(dst, src.data(), src.size());
        dst[src.size()] = '\0';
        return;
    }
    size_t len = cap - 1;
    while (len > 0 && (static_cast<unsigned char>(src[len]) & 0xC0) == 0x80) {
        --len;
    }
    std::memcpy(dst, src.data(), len);
    dst[len] = '\0';
}

// 计算控件实际可见宽度（自动忽略 ## 后的 ImGui 隐藏 ID）
float textWidth(const char* label) {
    return ImGui::CalcTextSize(label, nullptr, true).x;
}

float buttonWidth(const char* label) {
    return textWidth(label) + ImGui::GetStyle().FramePadding.x * 2.0f;
}

float checkboxWidth(const char* label) {
    const float tw = textWidth(label);
    return ImGui::GetFrameHeight() + (tw > 0.0f ? (ImGui::GetStyle().ItemInnerSpacing.x + tw) : 0.0f);
}

float comboWidth(float boxW, const char* label) {
    const float tw = textWidth(label);
    return boxW + (tw > 0.0f ? (ImGui::GetStyle().ItemInnerSpacing.x + tw) : 0.0f);
}

// 水平流式布局器：自行追踪当前行右边界，横向空间足够时自动 SameLine，不足时自动换行；
// 不依赖跨窗口共享的 GImGui->LastItemData，避免悬停 Tooltip 或 Popup 干扰同行判定。
struct FlowRow {
    float lineLeft = 0.0f;
    float lineRight = 0.0f;
    float lastRight = 0.0f;
    float spacing = 0.0f;
    bool hasItem = false;

    FlowRow()
        : lineLeft(ImGui::GetCursorScreenPos().x),
          lineRight(lineLeft + ImGui::GetContentRegionAvail().x),
          lastRight(lineLeft),
          spacing(ImGui::GetStyle().ItemSpacing.x) {}

    void place(float nextWidth) {
        if (hasItem && lastRight + spacing + nextWidth <= lineRight + 0.5f) {
            ImGui::SameLine();
            lastRight += spacing + nextWidth;
        } else {
            lastRight = lineLeft + nextWidth;
            hasItem = true;
        }
    }

    // 仅在提交不含内部弹窗的常规控件后、触发 Tooltip/Popup 之前调用，记录精确右边界
    void commitLastItem() {
        lastRight = ImGui::GetItemRectMax().x;
        hasItem = true;
    }
};

// 为 BeginPopup（内部恒带 AlwaysAutoResize）锁定目标尺寸，避免首次弹出时第 2 帧被自动收缩为极小窗口
void prepareSizedPopup(const ImVec2& size) {
    ImGui::SetNextWindowSizeConstraints(size, size);
    ImGui::SetNextWindowSize(size, ImGuiCond_Always);
}

void drawWrappedDisabled(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

std::string makeUniqueProfileId(const FilterConfig& cfg) {
    static uint64_t seq = 1;
    while (true) {
        const std::string cand = "profile_" + std::to_string(seq++);
        bool dup = false;
        for (const auto& p : cfg.profiles) {
            if (p.id == cand) { dup = true; break; }
        }
        if (!dup) return cand;
    }
}

void drawPreviewPropertySections(const std::vector<codex::Property>& props, int maxLines) {
    const float indentStep = std::max(12.0f, ImGui::GetFontSize() * 0.75f);
    int shown = 0;
    bool truncated = false;
    auto takeLine = [&]() -> bool {
        if (shown >= maxLines) { truncated = true; return false; }
        ++shown;
        return true;
    };
    for (const auto& sec : codex::groupProperties(props, false)) {
        if (truncated) break;
        if (sec.kind == codex::PropertySectionKind::Base) {
            for (const auto& p : sec.items) {
                if (!takeLine()) break;
                const std::string val = text::stripColorCodes(codex::formatProperty(p));
                ImGui::TextWrapped("%s  %s", p.label.c_str(), val.c_str());
            }
            continue;
        }
        if (!takeLine()) break;
        ImVec4 hdrColor = panelStyle::color(panelStyle::goldHot);
        if (sec.kind == codex::PropertySectionKind::GrantedSkill) hdrColor = ImVec4(0.45f, 0.85f, 0.96f, 1.0f);
        else if (sec.kind == codex::PropertySectionKind::PetBonus) hdrColor = ImVec4(0.58f, 0.88f, 0.62f, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, hdrColor);
        ImGui::TextWrapped("%s", sec.title.c_str());
        ImGui::PopStyleColor();
        ImGui::Indent(indentStep);
        if (!sec.subtitle.empty() && takeLine()) {
            drawWrappedDisabled(sec.subtitle.c_str());
        }
        if (!sec.description.empty() && takeLine()) {
            drawWrappedDisabled(text::stripColorCodes(sec.description).c_str());
        }
        for (const auto& p : sec.items) {
            if (!takeLine()) break;
            const std::string val = text::stripColorCodes(codex::formatProperty(p));
            ImGui::TextWrapped("%s  %s", p.label.c_str(), val.c_str());
        }
        ImGui::Unindent(indentStep);
    }
    if (truncated) ImGui::TextDisabled("…");
}

void prepareConfirmModal(const char* name, float fs) {
    if (!ImGui::IsPopupOpen(name)) return;
    const float minW = std::max(380.0f, fs * 22.0f);
    const float maxW = std::max(540.0f, fs * 32.0f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(minW, 0.0f), ImVec2(maxW, FLT_MAX));
    if (const auto* vp = ImGui::GetMainViewport()) {
        ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    }
}

void drawSmallIcon(const std::string& basePath, const std::string& iconName, float size,
                   bool hoverZoom = false,
                   const std::function<const EntryPreview*()>& lazyPreview = {}) {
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
        const EntryPreview* preview = lazyPreview ? lazyPreview() : nullptr;
        const float fs = ImGui::GetFontSize();
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(fs * 22.0f);
        if (srv && w && h) {
            const float box = std::max(112.0f, fs * 4.0f);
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
            ImGui::TextWrapped("%s", preview->title.c_str());
            ImGui::PopStyleColor();
            if (!preview->meta.empty()) drawWrappedDisabled(preview->meta.c_str());
            if (!preview->properties.empty()) {
                ImGui::Separator();
                drawPreviewPropertySections(preview->properties, 14);
            }
            ImGui::EndGroup();
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void drawEntryPreviewTooltip(const EntryPreview* preview, const std::string& fallbackPath) {
    const float fs = ImGui::GetFontSize();
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(fs * 22.0f);
    if (!preview || preview->title.empty()) {
        drawWrappedDisabled(fallbackPath.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
        return;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, gradeTint(preview->grade));
    ImGui::TextWrapped("%s", preview->title.c_str());
    ImGui::PopStyleColor();
    if (!preview->meta.empty()) drawWrappedDisabled(preview->meta.c_str());
    if (!preview->properties.empty()) ImGui::Separator();

    if (!preview->properties.empty()) {
        drawPreviewPropertySections(preview->properties, 16);
    } else {
        drawWrappedDisabled("此档位无基础属性");
    }
    ImGui::PopTextWrapPos();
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
    std::unique_ptr<FilterConfig> conflictingDraft;
    // 选中的规则（精确区分精准/通用与 ruleId）
    bool selectedIsPrecision = true;
    uint64_t selectedRuleId = 0;
    bool revealSelection = false;

    // 规则列表筛选
    char ruleSearch[128]{};

    // 方案管理弹窗输入
    char profileNameBuf[96]{};
    bool openNewProfile = false;
    bool openRenameProfile = false;
    bool openDeleteProfileConfirm = false;
    bool openDeleteRuleConfirm = false;
    bool pendingDeleteIsPrecision = true;
    uint64_t pendingDeleteRuleId = 0;
    std::string pendingDeleteRuleTitle;
    bool showDropLog = false;

    // 装备选择器弹窗（新增精准规则 / 更换装备，含 180ms 防抖）
    bool basePickerForReplace = false;
    char basePickerSearch[128]{};
    std::string lastBaseQuery;
    std::string pendingBaseQuery;
    uint64_t baseQueryEditedAt = 0;
    uint64_t lastBaseEpoch = 0;
    std::vector<BaseSearchItem> baseResults;

    // 套装选择器缓存
    char setSearch[128]{};
    bool setsLoaded = false;
    uint64_t cachedSetsEpoch = 0;
    std::vector<SetInfo> cachedSets;

    // 当前选中精准规则的图鉴联动缓存
    std::string cachedFamily;
    std::string cachedBasesKey;
    uint64_t cachedDetailEpoch = 0;
    std::vector<BaseTierInfo> cachedBaseTiers;
    std::vector<StatHint> cachedStatHints;
    std::unordered_map<std::string, StatHint> cachedStatHintMap;

    // 词缀选择器多槽位缓存（避免双绿规则前后缀同帧互踢缓存）
    int activeCondIndex = -1;
    uint64_t cachedAffixEpoch = 0;
    std::unordered_map<std::string, std::vector<AffixFamilyOption>> cachedAffixByKey;
    char affixSearch[128]{};
    AffixSlot pickerSlot = AffixSlot::Prefix;

    // 属性选择器状态
    char statSearch[128]{};
    int statCategoryIdx = 0;  // 0=本装备常见, 1=全部, 2..=按分类
    bool statPickerForAffix = false;

    // 悬停属性预览缓存（按 codexIndexEpoch 自动失效）
    uint64_t previewCacheEpoch = 0;
    std::unordered_map<std::string, EntryPreview> previewCache;

    // 记录显式进入“自选多档位”模式的精准规则 ID（避免仅剩 1 档时模式意外跳回“仅当前档位”）
    std::unordered_set<uint64_t> customTierRules;
};

PanelState& ui() {
    static PanelState st;
    return st;
}

// Esc 先交给输入框撤销文本。组合输入由游戏窗口的输入层优先处理。
void cancelModalOnEscape(bool textChanged = false) {
    if (!textChanged && ImGui::IsKeyPressed(ImGuiKey_Escape, false))
        ImGui::CloseCurrentPopup();
}

bool coversBase(const PrecisionRule& rule, const std::string& base, const AffixStatIndex* index) {
    if (rule.allTiers && index) {
        const auto& anchor = rule.primaryBaseRecord.empty() && !rule.targetBaseRecords.empty()
                                 ? rule.targetBaseRecords.front() : rule.primaryBaseRecord;
        if (const auto* paths = index->siblingPathsByRecord(canonicalPath(anchor), rule.baseFamily)) {
            if (std::find(paths->begin(), paths->end(), base) != paths->end()) return true;
        }
    }
    if (rule.targetBaseRecords.empty()) return canonicalPath(rule.primaryBaseRecord) == base;
    return std::any_of(rule.targetBaseRecords.begin(), rule.targetBaseRecords.end(),
                       [&](const auto& path) { return canonicalPath(path) == base; });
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
    if (st.previewCache.size() >= 256) {
        size_t toDrop = st.previewCache.size() / 2;
        for (auto eit = st.previewCache.begin(); eit != st.previewCache.end() && toDrop > 0; --toDrop) {
            eit = st.previewCache.erase(eit);
        }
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
    if (st.setsLoaded && st.cachedSetsEpoch == ep) return;
    st.cachedSets = listSets(codexDbPath());
    st.cachedSetsEpoch = ep;
    st.setsLoaded = true;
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

const std::vector<AffixFamilyOption>& getAffixOptionsCached(PanelState& st, const PrecisionRule* precision,
                                                            AffixSlot slot) {
    const uint64_t ep = codexIndexEpoch();
    if (st.cachedAffixEpoch != ep) {
        st.cachedAffixByKey.clear();
        st.cachedAffixEpoch = ep;
    }
    // 通用规则不绑定底材，使用当前槽位的全部图鉴词缀，与精准规则的底材缓存隔离。
    std::string key = "all";
    if (precision) {
        key = "base:" + (precision->targetBaseRecords.empty() ? precision->primaryBaseRecord
                                                             : makeBaseKey(precision->targetBaseRecords));
    }
    key += "#" + std::to_string(static_cast<int>(slot));
    auto it = st.cachedAffixByKey.find(key);
    if (it != st.cachedAffixByKey.end()) return it->second;
    if (st.cachedAffixByKey.size() >= 32) st.cachedAffixByKey.clear();
    std::vector<std::string> targets;
    if (precision) {
        targets = precision->targetBaseRecords;
        if (targets.empty() && !precision->primaryBaseRecord.empty()) targets.push_back(precision->primaryBaseRecord);
    }
    auto [ins, _] = st.cachedAffixByKey.emplace(key, listAffixesForBases(codexDbPath(), targets, slot));
    return ins->second;
}

bool drawCompareOpCombo(const char* id, CompareOp& op, bool allowStashBounds = false) {
    bool changed = false;
    const float fs = ImGui::GetFontSize();
    const float w = (allowStashBounds && isStashStatCompareOp(op)) ? (fs * 11.5f) : (fs * 4.2f);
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

bool drawAffixSlotCombo(const char* id, AffixSlot& slot) {
    bool changed = false;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 5.8f);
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
        drawWrappedDisabled("隐藏装备时将同步关闭光柱、小地图星标与掉落音效。");
        return changed;
    }

    const float fs = ImGui::GetFontSize();
    const float comboW = fs * 8.2f;
    FlowRow actRow;
    actRow.place(comboWidth(comboW, "光柱样式##act"));
    ImGui::SetNextItemWidth(comboW);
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
    actRow.place(comboWidth(comboW, "小地图星标##act"));
    ImGui::SetNextItemWidth(comboW);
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
    actRow.place(comboWidth(comboW, "掉落音效##act"));
    ImGui::SetNextItemWidth(comboW);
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
    const float fs = ImGui::GetFontSize();
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    prepareSizedPopup(ImVec2(std::min(disp.x * 0.80f, std::max(460.0f, fs * 26.0f)),
                             std::min(disp.y * 0.76f, std::max(380.0f, fs * 20.0f))));
    if (!ImGui::BeginPopup(popupId)) return false;
    popupOpen = true;

    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::InputTextWithHint("##statSearch", "搜索属性中文 / 拼音 / 英文ID（如 oa / huokang / 冷却）",
                             st.statSearch, sizeof(st.statSearch));

    // 快捷分类栏：横向流式填充，超出弹窗可用宽度时自动换行（词缀属性模式隐藏无 DBR 键的永假项与空分类）
    const auto& cats = statCategories();
    bool hasHints = false;
    if (st.selectedIsPrecision) {
        for (const auto& h : st.cachedStatHints) {
            if (forAffix && !h.fromAffix) continue;
            const StatSpec* sp = findStat(h.statId);
            if (sp && (!forAffix || statSupportsAffixIndex(*sp))) { hasHints = true; break; }
        }
    }
    FlowRow catRow;
    if (hasHints) {
        const char* hintLbl = forAffix ? "可用词缀属性" : "本装备常见";
        catRow.place(buttonWidth(hintLbl));
        if (styledButton(hintLbl, st.statCategoryIdx == 0)) st.statCategoryIdx = 0;
        catRow.commitLastItem();
    } else if (st.statCategoryIdx == 0) {
        st.statCategoryIdx = 1;
    }
    catRow.place(buttonWidth("全部"));
    if (styledButton("全部", st.statCategoryIdx == 1)) st.statCategoryIdx = 1;
    catRow.commitLastItem();
    for (size_t i = 0; i < cats.size(); ++i) {
        if (forAffix) {
            bool anyInCat = false;
            for (const auto& sp : allStats()) {
                if (std::strcmp(sp.category, cats[i]) == 0 && statSupportsAffixIndex(sp)) {
                    anyInCat = true;
                    break;
                }
            }
            if (!anyInCat) continue;
        }
        catRow.place(buttonWidth(cats[i]));
        if (styledButton(cats[i], st.statCategoryIdx == static_cast<int>(i + 2))) {
            st.statCategoryIdx = static_cast<int>(i + 2);
        }
        catRow.commitLastItem();
    }
    ImGui::Separator();

    const auto& sidx = statSearchIndex();
    ImGui::BeginChild("##statList", ImVec2(0, 0));
    if (st.statCategoryIdx == 0 && hasHints && st.statSearch[0] == '\0') {
        for (const auto& h : st.cachedStatHints) {
            if (forAffix && !h.fromAffix) continue;
            const StatSpec* spec = findStat(h.statId);
            if (!spec || (forAffix && !statSupportsAffixIndex(*spec))) continue;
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
            if (forAffix && !statSupportsAffixIndex(spec)) continue;
            if (wantCat && st.statSearch[0] == '\0' && std::strcmp(spec.category, wantCat) != 0) continue;
            auto sit = sidx.find(spec.id);
            if (st.statSearch[0] != '\0' && (sit == sidx.end() || !matchSearch(sit->second, st.statSearch))) continue;
            std::string row = std::string("[") + spec.category + "] " + spec.label;
            auto hit = st.cachedStatHintMap.find(spec.id);
            if (st.selectedIsPrecision && hit != st.cachedStatHintMap.end() && hit->second.hasRange) {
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

bool sameAffix(const PrecisionCondition& cond, const AffixFamilyOption& opt) {
    if (cond.affixSlot != AffixSlot::Any && cond.affixSlot != opt.slot) return false;
    // 配置只持久化规范路径，不能依赖当前会话的族名。
    return std::any_of(opt.tiers.begin(), opt.tiers.end(), [&](const auto& tier) {
        return std::find(cond.affixPaths.begin(), cond.affixPaths.end(), tier.path) != cond.affixPaths.end();
    });
}

void openAffixPicker(const char* popupId, PanelState& st, AffixSlot slot) {
    st.affixSearch[0] = '\0';
    st.pickerSlot = slot;
    ImGui::OpenPopup(popupId);
}

bool drawAffixPickerPopup(const char* popupId, PanelState& st, const PrecisionRule* precision,
                          PrecisionCondition& cond, bool& popupOpen) {
    bool picked = false;
    const float fs = ImGui::GetFontSize();
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    prepareSizedPopup(ImVec2(std::min(disp.x * 0.78f, std::max(460.0f, fs * 26.0f)),
                             std::min(disp.y * 0.76f, std::max(380.0f, fs * 20.0f))));
    if (!ImGui::BeginPopup(popupId)) return false;
    popupOpen = true;

    const bool slotPicked = drawAffixSlotCombo("##pickerSlot", st.pickerSlot);
    ImGui::SameLine();
    if (styledButton("取消")) ImGui::CloseCurrentPopup();
    const auto& opts = getAffixOptionsCached(st, precision, st.pickerSlot);
    ImGui::SetNextItemWidth(-1.0f);
    const char* hint = precision ? "搜索词缀名称 / 拼音（已优先联动该装备可用词缀池）"
                                 : "搜索词缀名称 / 拼音（全部装备）";
    // 打开弹窗或选完槽位后，下一次输入直接进入搜索框，其他帧尊重用户切换的焦点。
    if (ImGui::IsWindowAppearing() || slotPicked) ImGui::SetKeyboardFocusHere();
    ImGui::InputTextWithHint("##affixSearch", hint, st.affixSearch, sizeof(st.affixSearch));
    ImGui::Separator();

    ImGui::BeginChild("##affixList", ImVec2(0, 0));
    if (opts.empty()) {
        drawWrappedDisabled(precision ? "图鉴索引尚未就绪或该装备无可用词缀。"
                                      : "图鉴索引尚未就绪或当前槽位无可用词缀。");
    }
    for (const auto& opt : opts) {
        if (!matchSearch(opt.search, st.affixSearch)) continue;
        ImGui::PushID(opt.family.c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, gradeTint(opt.grade));
        std::string title = std::string("[") + affixSlotLabel(opt.slot) + "] " + opt.name +
                            " (" + std::to_string(opt.tiers.size()) + "档)";
        const bool sel = sameAffix(cond, opt);
        if (ImGui::Selectable(title.c_str(), sel)) {
            picked = !sel || cond.affixSlot != st.pickerSlot;
            cond.affixSlot = st.pickerSlot;
            if (!sel) {
                cond.affixFamily = opt.family;
                cond.affixName = opt.name;
                cond.allTiers = true;
                cond.affixPaths.clear();
                for (const auto& t : opt.tiers) cond.affixPaths.push_back(t.path);
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor();
        if (!opt.preview.empty()) {
            drawWrappedDisabled(("  " + opt.preview).c_str());
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::EndPopup();
    return picked;
}

void drawRuleConditions(std::vector<PrecisionCondition>& conditions, const PrecisionRule* precision,
                        PanelState& st, bool hardcore, bool& dirty, bool& popupOpen, std::string& jumpCodexPath);

void drawGeneralRuleEditor(GeneralRule& rule, PanelState& st, bool hardcore, bool& dirty, bool& popupOpen,
                           std::string& jumpCodexPath) {
    // 1. 装备品质（多选，横向流式排布并自动换行）
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "1. 装备品质（多选，全不选表示不限品质）");
    const float fs = ImGui::GetFontSize();
    const auto& qopts = qualityOptions();
    FlowRow qualRow;
    for (size_t i = 0; i < qopts.size(); ++i) {
        qualRow.place(checkboxWidth(qopts[i].label));
        bool checked = (rule.qualityMask & qopts[i].bit) != 0;
        if (ImGui::Checkbox(qopts[i].label, &checked)) {
            if (checked) rule.qualityMask |= qopts[i].bit;
            else rule.qualityMask &= ~qopts[i].bit;
            dirty = true;
        }
        qualRow.commitLastItem();
    }

    ImGui::Separator();
    // 2. 穿戴需求等级
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "2. 装备等级（穿戴需求等级）");
    {
        FlowRow lvRow;
        lvRow.place(checkboxWidth("启用等级条件##genLv"));
        if (ImGui::Checkbox("启用等级条件##genLv", &rule.hasReqLevel)) dirty = true;
        lvRow.commitLastItem();
        if (rule.hasReqLevel) {
            const float opW = fs * 4.2f;
            const float valW = comboWidth(fs * 5.0f, "级##genLvVal");
            lvRow.place(opW + ImGui::GetStyle().ItemSpacing.x + valW);
            if (drawCompareOpCombo("##genLvOp", rule.reqLevelOp)) dirty = true;
            ImGui::SameLine();
            ImGui::SetNextItemWidth(fs * 5.0f);
            if (ImGui::InputInt("级##genLvVal", &rule.reqLevel, 0, 0)) {
                rule.reqLevel = std::clamp(rule.reqLevel, 0, 200);
                dirty = true;
            }
            lvRow.commitLastItem();
        }
    }

    ImGui::Separator();
    // 3. 仓库中装备数量（普通/专家模式独立统计）
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "3. 仓库中同底材装备数量");
    {
        FlowRow qtyRow;
        qtyRow.place(checkboxWidth("启用库存数量条件##genQty"));
        if (ImGui::Checkbox("启用库存数量条件##genQty", &rule.hasStashCount)) dirty = true;
        qtyRow.commitLastItem();
        if (rule.hasStashCount) {
            const float opW = fs * 4.2f;
            const float valW = comboWidth(fs * 5.6f, "件##genQtyVal");
            qtyRow.place(opW + ImGui::GetStyle().ItemSpacing.x + valW);
            if (drawCompareOpCombo("##genQtyOp", rule.stashCountOp)) dirty = true;
            ImGui::SameLine();
            ImGui::SetNextItemWidth(fs * 5.6f);
            if (ImGui::InputInt("件##genQtyVal", &rule.stashCount, 0, 0)) {
                rule.stashCount = std::clamp(rule.stashCount, 0, 500000);
                dirty = true;
            }
            qtyRow.commitLastItem();
        }
    }
    drawWrappedDisabled(hardcore ? "当前模式：专家 (HC)（普通与专家库存严格分离，互不可见）"
                                 : "当前模式：普通（普通与专家库存严格分离，互不可见）");

    ImGui::Separator();
    // 4. 是否飞升装备（附加 ##asc 避免与下方套装栏 "不限" 发生 ImGui ID 冲突）
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "4. 是否是飞升装备");
    const char* ascLabels[] = {"不限##asc", "仅飞升装备##asc", "仅非飞升装备##asc"};
    {
        FlowRow ascRow;
        for (int i = 0; i < 3; ++i) {
            ascRow.place(checkboxWidth(ascLabels[i]));
            if (ImGui::RadioButton(ascLabels[i], rule.ascendedMode == i)) {
                rule.ascendedMode = i;
                dirty = true;
            }
            ascRow.commitLastItem();
        }
    }

    ImGui::Separator();
    // 5. 是否属于 x 套装（附加 ##set 避免与飞升栏 "不限" 发生 ImGui ID 冲突）
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "5. 是否属于套装");
    const char* setLabels[] = {"不限##set", "属于套装##set", "不属于套装##set"};
    {
        FlowRow setRow;
        for (int i = 0; i < 3; ++i) {
            setRow.place(checkboxWidth(setLabels[i]));
            if (ImGui::RadioButton(setLabels[i], rule.setMode == i)) {
                rule.setMode = i;
                dirty = true;
            }
            setRow.commitLastItem();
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

        const ImVec2 disp = ImGui::GetIO().DisplaySize;
        prepareSizedPopup(ImVec2(std::min(disp.x * 0.74f, std::max(420.0f, fs * 24.0f)),
                                 std::min(disp.y * 0.74f, std::max(360.0f, fs * 19.0f))));
        if (ImGui::BeginPopup("套装选择器")) {
            popupOpen = true;
            ensureSetsLoaded(st);
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            ImGui::InputTextWithHint("##setSearch", "搜索套装名称 / 拼音", st.setSearch, sizeof(st.setSearch));
            ImGui::Separator();
            ImGui::BeginChild("##setList", ImVec2(0, 0));
            if (st.cachedSets.empty()) {
                drawWrappedDisabled("请先打开一次「图鉴」建立游戏资料索引。");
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

    ImGui::Separator();
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "6. 词缀条件（全部满足才命中，留空则不限词缀）");
    drawRuleConditions(rule.conditions, nullptr, st, hardcore, dirty, popupOpen, jumpCodexPath);
    if (drawActionEditor(rule.action)) dirty = true;
}

void drawPrecisionRuleEditor(PrecisionRule& rule, PanelState& st, bool hardcore, bool& dirty, bool& popupOpen,
                             std::string& jumpCodexPath, bool& openBasePicker) {
    ensureBaseDetailLoaded(st, rule);

    // 1. 目标装备与档位选择
    const float fh = ImGui::GetFrameHeight();
    ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "目标装备");
    const EntryPreview* basePreview = getCachedPreview(st, rule.primaryBaseRecord);
    drawSmallIcon(rule.primaryBaseRecord, {}, std::max(44.0f, fh * 1.3f), true,
                  [&]() { return getCachedPreview(st, rule.primaryBaseRecord); });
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

    FlowRow modeRow;
    char curTierLbl[64];
    if (primaryLv > 0) std::snprintf(curTierLbl, sizeof(curTierLbl), "仅当前档位 (Lv%d)##tm0", primaryLv);
    else std::snprintf(curTierLbl, sizeof(curTierLbl), "仅当前档位##tm0");
    modeRow.place(checkboxWidth(curTierLbl));
    if (ImGui::RadioButton(curTierLbl, tierMode == 0)) {
        st.customTierRules.erase(rule.id);
        rule.allTiers = false;
        rule.targetBaseRecords.clear();
        if (!rule.primaryBaseRecord.empty()) rule.targetBaseRecords.push_back(rule.primaryBaseRecord);
        tierMode = 0;
        dirty = true;
    }
    modeRow.commitLastItem();
    if (ImGui::IsItemHovered()) {
        drawEntryPreviewTooltip(basePreview, rule.primaryBaseRecord);
    }

    if (hasMultiTiers) {
        char allTierLbl[64];
        std::snprintf(allTierLbl, sizeof(allTierLbl), "全部同名档位 (共%zu档)##tm1", st.cachedBaseTiers.size());
        modeRow.place(checkboxWidth(allTierLbl));
        if (ImGui::RadioButton(allTierLbl, tierMode == 1)) {
            st.customTierRules.erase(rule.id);
            rule.allTiers = true;
            rule.targetBaseRecords.clear();
            for (const auto& t : st.cachedBaseTiers) rule.targetBaseRecords.push_back(t.path);
            tierMode = 1;
            dirty = true;
        }
        modeRow.commitLastItem();
        modeRow.place(checkboxWidth("自选多档位##tm2"));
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
        modeRow.commitLastItem();

        // 具体档位复选框：横向流式展开，超出横向空间自动换行；选择「全部同名档位」或「仅当前档位」时置灰以明确互斥
        const bool customEditable = (tierMode == 2);
        if (tierMode == 1) {
            drawWrappedDisabled("已启用「全部同名档位」（与下方单档勾选互斥，悬停可查看各档属性）");
        } else if (tierMode == 0) {
            drawWrappedDisabled("已启用「仅当前档位」（切换「自选多档位」可勾选多个档位，悬停可预览）");
        }
        ImGui::BeginDisabled(!customEditable);
        FlowRow tierRow;
        for (size_t i = 0; i < st.cachedBaseTiers.size(); ++i) {
            const auto& t = st.cachedBaseTiers[i];
            bool selected = customEditable &&
                            (std::find(rule.targetBaseRecords.begin(), rule.targetBaseRecords.end(), t.path) !=
                             rule.targetBaseRecords.end());
            char lbl[64];
            std::snprintf(lbl, sizeof(lbl), "Lv%d##btier%zu", t.level, i);
            tierRow.place(checkboxWidth(lbl));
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
            tierRow.commitLastItem();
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
    drawRuleConditions(rule.conditions, &rule, st, hardcore, dirty, popupOpen, jumpCodexPath);
    if (drawActionEditor(rule.action)) dirty = true;
}

void drawRuleConditions(std::vector<PrecisionCondition>& conditions, const PrecisionRule* precision,
                        PanelState& st, bool hardcore, bool& dirty, bool& popupOpen, std::string& jumpCodexPath) {
    const float fs = ImGui::GetFontSize();
    if (styledButton("+ 词缀")) openAffixPicker("添加词缀", st, AffixSlot::Prefix);
    // 新条件留在选择器中，用户明确选择后才进入实时过滤和配置文件。
    PrecisionCondition pending;
    pending.kind = PrecisionCondition::Kind::Affix;
    if (drawAffixPickerPopup("添加词缀", st, precision, pending, popupOpen)) {
        conditions.push_back(std::move(pending));
        dirty = true;
    }
    ImGui::SameLine();
    if (styledButton("+ 词缀属性")) {
        PrecisionCondition c;
        c.kind = PrecisionCondition::Kind::AffixStat;
        c.affixSlot = AffixSlot::Any;
        c.statId = "oa";
        c.statLabel = "攻击能力 OA";
        conditions.push_back(std::move(c));
        dirty = true;
    }

    int removeCondIdx = -1;
    for (size_t i = 0; i < conditions.size(); ++i) {
        auto& cond = conditions[i];
        ImGui::PushID(static_cast<int>(i));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, panelStyle::color(panelStyle::card));
        ImGui::PushStyleColor(ImGuiCol_Border, panelStyle::color(panelStyle::edge));
        const bool cardOpen = ImGui::BeginChild("##condCard", ImVec2(0, 0),
                                                ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY);
        ImGui::PopStyleColor(2);
        if (cardOpen) {
            if (cond.kind == PrecisionCondition::Kind::ItemStat) {
                FlowRow condRow;
                condRow.place(textWidth("装备属性"));
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("装备属性");
                condRow.commitLastItem();
                const StatSpec* spec = findStat(cond.statId);
                const std::string statName = spec ? spec->label :
                                             (cond.statLabel.empty() ? "选择属性" : cond.statLabel);
                const std::string btnLbl = statName + "##pickStat";
                condRow.place(buttonWidth(btnLbl.c_str()));
                if (styledButton(btnLbl.c_str())) {
                    st.statSearch[0] = '\0';
                    st.statCategoryIdx = st.cachedStatHints.empty() ? 1 : 0;
                    ImGui::OpenPopup("属性选择器");
                }
                condRow.commitLastItem();
                if (drawStatPickerPopup("属性选择器", st, cond.statId, cond.statLabel, false, popupOpen)) {
                    auto hit = st.cachedStatHintMap.find(cond.statId);
                    if (hit != st.cachedStatHintMap.end() && hit->second.hasRange) {
                        cond.value = std::round(hit->second.minVal);
                    }
                    dirty = true;
                }
                condRow.place(isStashStatCompareOp(cond.op) ? (fs * 11.5f) : (fs * 4.2f));
                if (drawCompareOpCombo("##statOp", cond.op, true)) dirty = true;
                if (!isStashStatCompareOp(cond.op)) {
                    condRow.place(fs * 5.0f);
                    ImGui::SetNextItemWidth(fs * 5.0f);
                    if (ImGui::InputDouble("##statVal", &cond.value, 0.0, 0.0, "%.6g")) {
                        if (!std::isfinite(cond.value)) cond.value = 0.0;
                        dirty = true;
                    }
                    condRow.commitLastItem();
                }
                condRow.place(buttonWidth("删"));
                if (ImGui::SmallButton("删")) removeCondIdx = static_cast<int>(i);
                condRow.commitLastItem();

                if (isStashStatCompareOp(cond.op)) {
                    char msg[256];
                    std::snprintf(msg, sizeof(msg),
                                  "与当前模式（%s）仓库内全部同底材装备的实测裸装数值比较；仓库无同底材时：%s",
                                  hardcore ? "专家 HC" : "普通",
                                  cond.op == CompareOp::GtStashMax ? "默认满足" : "不满足");
                    drawWrappedDisabled(msg);
                } else {
                    auto hit = st.cachedStatHintMap.find(cond.statId);
                    if (hit != st.cachedStatHintMap.end() && hit->second.hasRange) {
                        char msg[192];
                        std::snprintf(msg, sizeof(msg),
                                      "图鉴参考范围: %.4g – %.4g（按整件装备合并后实测数值判定）",
                                      hit->second.minVal, hit->second.maxVal);
                        drawWrappedDisabled(msg);
                    }
                }
            } else if (cond.kind == PrecisionCondition::Kind::Affix) {
                FlowRow condRow;
                condRow.place(textWidth("指定词缀"));
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("指定词缀");
                condRow.commitLastItem();
                condRow.place(fs * 5.8f);
                auto slot = cond.affixSlot;
                if (drawAffixSlotCombo("##afSlot", slot) && slot != cond.affixSlot) {
                    // 缩窄槽位时先核对现有路径，不兼容时等新词缀选定再一起提交。
                    const auto& choices = getAffixOptionsCached(st, precision, slot);
                    if (slot == AffixSlot::Any || std::any_of(choices.begin(), choices.end(),
                            [&](const auto& opt) { return sameAffix(cond, opt); })) {
                        cond.affixSlot = slot;
                        dirty = true;
                    } else {
                        openAffixPicker("词缀选择器", st, slot);
                    }
                }
                const std::string liveAfName = !cond.affixPaths.empty()
                                                   ? localizedEntryName(cond.affixPaths.front(), cond.affixName)
                                                   : cond.affixName;
                const std::string dispAf = liveAfName.empty() ? "选择词缀..." : liveAfName;
                const std::string btnLbl = dispAf + "##pickAffix";
                condRow.place(buttonWidth(btnLbl.c_str()));
                if (styledButton(btnLbl.c_str())) openAffixPicker("词缀选择器", st, cond.affixSlot);
                condRow.commitLastItem();
                if (drawAffixPickerPopup("词缀选择器", st, precision, cond, popupOpen)) dirty = true;
                if (!cond.affixPaths.empty()) {
                    condRow.place(buttonWidth("图鉴"));
                    if (ImGui::SmallButton("图鉴")) jumpCodexPath = cond.affixPaths.front();
                    condRow.commitLastItem();
                }
                condRow.place(buttonWidth("删"));
                if (ImGui::SmallButton("删")) removeCondIdx = static_cast<int>(i);
                condRow.commitLastItem();

                // 词缀多档位选择（多槽位独立缓存，严格按规范 DBR 路径反查同族档位，跨汉化包零失效）
                if (!cond.affixPaths.empty() || !cond.affixFamily.empty()) {
                    const auto& afOpts = getAffixOptionsCached(st, precision, cond.affixSlot);
                    const auto matchedOpt = std::find_if(afOpts.begin(), afOpts.end(),
                        [&](const auto& opt) { return sameAffix(cond, opt); });
                    if (matchedOpt == afOpts.end() && !afOpts.empty()) {
                        ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::danger));
                        ImGui::TextWrapped("当前候选中没有此词缀，已保留原条件，请核对装备、档位和词缀槽位。");
                        ImGui::PopStyleColor();
                    }
                    if (matchedOpt != afOpts.end() && matchedOpt->tiers.size() > 1) {
                        // 词缀档位二态严格互斥：全部同名档位 vs 自选多档位
                        FlowRow afModeRow;
                        afModeRow.place(checkboxWidth("全部同名档位##afAll"));
                        if (ImGui::RadioButton("全部同名档位##afAll", cond.allTiers)) {
                            cond.allTiers = true;
                            cond.affixPaths.clear();
                            for (const auto& t : matchedOpt->tiers) cond.affixPaths.push_back(t.path);
                            dirty = true;
                        }
                        afModeRow.commitLastItem();
                        afModeRow.place(checkboxWidth("自选多档位##afCustom"));
                        if (ImGui::RadioButton("自选多档位##afCustom", !cond.allTiers)) {
                            if (cond.allTiers) {
                                cond.allTiers = false;
                                if (cond.affixPaths.empty()) {
                                    cond.affixPaths.push_back(matchedOpt->tiers.back().path);
                                }
                                dirty = true;
                            }
                        }
                        afModeRow.commitLastItem();
                        if (cond.allTiers) {
                            drawWrappedDisabled("已启用「全部同名档位」（与下方单档勾选互斥，悬停可预览词缀属性）");
                        }
                        const bool customAf = !cond.allTiers;
                        ImGui::BeginDisabled(!customAf);
                        FlowRow afTierRow;
                        for (size_t ti = 0; ti < matchedOpt->tiers.size(); ++ti) {
                            const auto& t = matchedOpt->tiers[ti];
                            bool checked = customAf &&
                                           (std::find(cond.affixPaths.begin(), cond.affixPaths.end(), t.path) !=
                                            cond.affixPaths.end());
                            char tlbl[48];
                            std::snprintf(tlbl, sizeof(tlbl), "Lv%d##at%zu", t.level, ti);
                            afTierRow.place(checkboxWidth(tlbl));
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
                            afTierRow.commitLastItem();
                            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                                drawEntryPreviewTooltip(getCachedPreview(st, t.path), t.path);
                            }
                        }
                        ImGui::EndDisabled();
                    }
                }
            } else {
                // AffixStat（方案 A：词缀本身包含某属性）
                FlowRow condRow;
                condRow.place(textWidth("词缀属性"));
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("词缀属性");
                condRow.commitLastItem();
                condRow.place(fs * 5.8f);
                if (drawAffixSlotCombo("##asSlot", cond.affixSlot)) dirty = true;
                condRow.place(textWidth("包含"));
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("包含");
                condRow.commitLastItem();
                const StatSpec* spec = findStat(cond.statId);
                const std::string statName = spec ? spec->label :
                                             (cond.statLabel.empty() ? "选择属性" : cond.statLabel);
                const std::string btnLbl = statName + "##pickAs";
                condRow.place(buttonWidth(btnLbl.c_str()));
                if (styledButton(btnLbl.c_str())) {
                    st.statSearch[0] = '\0';
                    st.statCategoryIdx = precision && !st.cachedStatHints.empty() ? 0 : 1;
                    ImGui::OpenPopup("词缀属性选择器");
                }
                condRow.commitLastItem();
                if (drawStatPickerPopup("词缀属性选择器", st, cond.statId, cond.statLabel, true, popupOpen)) {
                    dirty = true;
                }
                condRow.place(buttonWidth("删"));
                if (ImGui::SmallButton("删")) removeCondIdx = static_cast<int>(i);
                condRow.commitLastItem();
                drawWrappedDisabled(precision ? "判断掉落词缀自身是否带有该属性（如需数值门槛，可再加一条“装备属性”条件）"
                                              : "仅判断掉落词缀自身是否带有该属性。");
            }
        }
        ImGui::EndChild();
        ImGui::PopID();
    }
    if (removeCondIdx >= 0) {
        conditions.erase(conditions.begin() + removeCondIdx);
        dirty = true;
    }
}

}  // namespace

void openFilterWithItem(const FilterLinkRequest& req) {
    const std::string base = canonicalPath(req.baseRecord);
    if (base.empty() || persistenceStatus().writeBlocked) return;

    const std::string db = codexDbPath();
    BaseTierInfo info;
    const bool hasInfo = lookupBaseInfo(db, base, info);
    const std::string family = !req.baseFamily.empty() ? req.baseFamily : (hasInfo ? info.family : base);
    const std::string dispName = !req.baseName.empty()
                                     ? req.baseName
                                     : (hasInfo ? (info.style.empty() ? info.name : info.style + " " + info.name)
                                                : localizedEntryName(base, base));

    // 图鉴查询和名称回退会访问过滤服务，必须先完成，再进入持锁的配置更新回调。
    PrecisionRule r;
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
        addAffix(req.ascendantRecord2, AffixSlot::Ascendant);
    }

    uint64_t createdId = 0;
    updateConfig([&](FilterConfig& cfg) {
        auto* prof = cfg.activeProfile();
        if (!prof) return;

        // 若已存在目标底材与条件完全相同的精准规则，直接定位到该规则避免重复堆积
        for (const auto& existing : prof->precisionRules) {
            if (!existing.enabled || existing.allTiers != r.allTiers) continue;
            if (!coversBase(existing, base, nullptr)) continue;
            if (existing.conditions.size() != r.conditions.size()) continue;
            bool same = true;
            for (size_t ci = 0; ci < r.conditions.size(); ++ci) {
                const auto& a = existing.conditions[ci];
                const auto& b = r.conditions[ci];
                // 外部导入的档位顺序可能不同，保留原始首路径供图鉴定位。
                if (a.kind != b.kind || a.affixSlot != b.affixSlot || a.allTiers != b.allTiers ||
                    !std::is_permutation(a.affixPaths.begin(), a.affixPaths.end(),
                                         b.affixPaths.begin(), b.affixPaths.end())) {
                    same = false;
                    break;
                }
            }
            if (same) {
                createdId = existing.id;
                return;
            }
        }

        r.id = cfg.nextRuleId++;
        createdId = r.id;
        prof->precisionRules.push_back(std::move(r));
    });

    if (!createdId) return;
    auto& st = ui();
    st.ruleSearch[0] = '\0';
    st.selectedIsPrecision = true;
    st.selectedRuleId = createdId;
    st.revealSelection = true;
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
    const auto index = affixStatIndex();
    for (const auto& r : prof->precisionRules) {
        if (coversBase(r, cp, index.get())) ++cnt;
    }
    return cnt;
}

std::string drawFilterPanel(float footerHeight, bool hardcore, uint64_t /*dataVersion*/,
                            bool& popupOpen) {
    auto& st = ui();
    std::string jumpCodexPath;
    const float fs = ImGui::GetFontSize();
    const float fh = ImGui::GetFrameHeight();

    // 自动确保图鉴后台加载已启动（索引刷新由 codex_service 工作线程异步推送，避免渲染线程同步扫库卡帧）
    const auto cState = codex::state();
    if (cState.status == codex::Status::Idle && !platform::gameRoot().empty()) {
        codex::openCatalog(platform::gameRoot(), storeDir());
    }

    // 定期落盘此前防抖暂存的配置修改
    flushPendingSave(false);
    if (!affixStatIndex())
        ImGui::TextWrapped("当前世界的词缀索引尚未就绪。依赖未知词缀属性的判定会保留原版显示。");
    const auto pstat = persistenceStatus();
    if (st.conflictingDraft && !pstat.writeBlocked) {
        ImGui::TextWrapped("配置已被其他操作更新，本帧编辑保留为草稿。");
        if (styledButton("用草稿替换当前配置")) {
            updateConfig([&](FilterConfig& dst) { dst = *st.conflictingDraft; });
            st.conflictingDraft.reset();
        }
        ImGui::SameLine();
        if (styledButton("放弃草稿")) st.conflictingDraft.reset();
    }

    // 若配置读取/保存出现异常（坏配置已备份 / 文件被占用只读保护 / 写盘失败），在顶栏明确提示
    if (pstat.loadStatus == ConfigLoadStatus::IoErrorBlocked ||
        pstat.loadStatus == ConfigLoadStatus::UnsupportedVersion || pstat.loadStatus == ConfigLoadStatus::BackupFailed ||
        pstat.loadStatus == ConfigLoadStatus::ParseErrorBackedUp ||
        pstat.saveFailed) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, panelStyle::color(panelStyle::card));
        ImGui::PushStyleColor(ImGuiCol_Border, panelStyle::color(panelStyle::danger));
        if (ImGui::BeginChild("##filterPersistWarn", ImVec2(0, 0),
                              ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY)) {
            const std::string& msg = !pstat.loadNotice.empty() ? pstat.loadNotice : pstat.saveNotice;
            ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::danger));
            ImGui::TextWrapped("%s", msg.c_str());
            ImGui::PopStyleColor();
            if (pstat.writeBlocked) ImGui::TextWrapped("当前配置只读，已暂停编辑和从图鉴、仓库添加规则。");
            if (pstat.loadStatus == ConfigLoadStatus::IoErrorBlocked) {
                if (styledButton("重试读取配置")) retryLoadConfig();
                ImGui::SameLine();
                if (styledButton("放弃旧文件并允许覆盖保存")) allowOverwriteAfterIoError();
            } else if (pstat.loadStatus == ConfigLoadStatus::BackupFailed ||
                       pstat.loadStatus == ConfigLoadStatus::UnsupportedVersion) {
                if (styledButton("重试读取配置")) retryLoadConfig();
            } else if (pstat.loadStatus == ConfigLoadStatus::ParseErrorBackedUp) {
                if (styledButton("我知道了")) allowOverwriteAfterIoError();
            } else if (pstat.saveFailed) {
                if (styledButton("重试保存")) flushPendingSave(true);
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }

    if (pstat.writeBlocked) return {};
    uint64_t snapVer = 0;
    FilterConfig cfg = configSnapshot(&snapVer);
    cfg.ensureValid();
    bool dirty = false;
    bool flushNow = false;
    bool openBasePicker = false;

    // ---- 顶栏：总开关 + 多方案切换与管理 + 全局兜底 + 掉落日志（严格单行排布，窄窗下自动压缩下拉框宽度）
    {
        const auto& style = ImGui::GetStyle();
        const float availW = ImGui::GetContentRegionAvail().x;
        const float tightGap = std::max(4.0f, style.ItemInnerSpacing.x);
        const float itemGap = style.ItemSpacing.x;
        const bool hooksReady = filter_rt::hooksActive();
        auto* prof = cfg.activeProfile();

        float fixedW = checkboxWidth("启用装备过滤") +
                       textWidth("方案") + tightGap +
                       buttonWidth("方案管理") +
                       buttonWidth("掉落日志") +
                       itemGap * 4.0f;
        if (!hooksReady) fixedW += textWidth("(过滤钩子未就绪)") + itemGap;
        if (prof) fixedW += textWidth("未命中时") + tightGap + itemGap;

        const float remForCombos = std::max(0.0f, availW - fixedW);
        float profComboW = fs * 8.5f;
        float fbComboW = fs * 6.8f;
        if (prof) {
            const float wantTotal = profComboW + fbComboW;
            if (remForCombos < wantTotal) {
                const float scale = std::clamp(remForCombos / std::max(1.0f, wantTotal), 0.45f, 1.0f);
                profComboW = std::max(fs * 4.2f, profComboW * scale);
                fbComboW = std::max(fs * 4.2f, fbComboW * scale);
            }
        } else if (remForCombos < profComboW) {
            profComboW = std::max(fs * 4.2f, remForCombos);
        }

        bool en = cfg.enabled;
        if (ImGui::Checkbox("启用装备过滤", &en)) {
            cfg.enabled = en;
            dirty = true;
            flushNow = true;
        }
        if (!hooksReady) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(panelStyle::color(panelStyle::danger), "(过滤钩子未就绪)");
        }
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("方案");
        ImGui::SameLine(0.0f, tightGap);
        ImGui::SetNextItemWidth(profComboW);
        if (ImGui::BeginCombo("##prof", prof ? prof->name.c_str() : "默认方案")) {
            for (const auto& p : cfg.profiles) {
                if (ImGui::Selectable((p.name + "##" + p.id).c_str(), p.id == cfg.activeProfileId)) {
                    cfg.activeProfileId = p.id;
                    st.selectedRuleId = 0;
                    dirty = true;
                    flushNow = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (styledButton("方案管理")) ImGui::OpenPopup("方案管理弹窗");

        prof = cfg.activeProfile();
        if (prof) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("未命中时");
            ImGui::SameLine(0.0f, tightGap);
            ImGui::SetNextItemWidth(fbComboW);
            if (ImGui::BeginCombo("##fallback", visibilityLabel(prof->fallback))) {
                constexpr VisibilityAction kFbs[] = {
                    VisibilityAction::Vanilla, VisibilityAction::Show, VisibilityAction::Hide};
                for (VisibilityAction fb : kFbs) {
                    if (ImGui::Selectable(visibilityLabel(fb), prof->fallback == fb)) {
                        prof->fallback = fb;
                        dirty = true;
                        flushNow = true;
                    }
                }
                ImGui::EndCombo();
            }
        }
        ImGui::SameLine();
        if (styledButton("掉落日志", st.showDropLog)) st.showDropLog = !st.showDropLog;

        if (ImGui::BeginPopup("方案管理弹窗")) {
            popupOpen = true;
            prof = cfg.activeProfile();
            if (ImGui::MenuItem("新建空白方案")) {
                std::snprintf(st.profileNameBuf, sizeof(st.profileNameBuf), "方案 %zu", cfg.profiles.size() + 1);
                st.openNewProfile = true;
            }
            if (ImGui::MenuItem("复制当前方案") && prof) {
                FilterProfile copy = *prof;
                copy.id = makeUniqueProfileId(cfg);
                copy.name = prof->name + " (副本)";
                // 在切换方案前分配独立 ID，同时迁移当前选择和自选档位的编辑状态。
                const uint64_t selected = st.selectedRuleId;
                for (auto& rule : copy.precisionRules) {
                    const auto old = rule.id;
                    rule.id = cfg.nextRuleId++;
                    if (old == selected) st.selectedRuleId = rule.id;
                    if (st.customTierRules.count(old)) st.customTierRules.insert(rule.id);
                }
                for (auto& rule : copy.generalRules) {
                    if (rule.id == selected) st.selectedRuleId = cfg.nextRuleId;
                    rule.id = cfg.nextRuleId++;
                }
                st.revealSelection = true;
                cfg.profiles.push_back(std::move(copy));
                cfg.activeProfileId = cfg.profiles.back().id;
                prof = cfg.activeProfile();
                dirty = true;
                flushNow = true;
            }
            if (ImGui::MenuItem("重命名当前方案") && prof) {
                copyUtf8Truncated(st.profileNameBuf, sizeof(st.profileNameBuf), prof->name);
                st.openRenameProfile = true;
            }
            if (ImGui::MenuItem("删除当前方案", nullptr, false, cfg.profiles.size() > 1)) {
                st.openDeleteProfileConfirm = true;
            }
            ImGui::EndPopup();
        }
    }

    // 方案管理子弹窗
    if (st.openNewProfile) { ImGui::OpenPopup("新建方案"); st.openNewProfile = false; }
    if (ImGui::BeginPopupModal("新建方案", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        popupOpen = true;
        ImGui::SetNextItemWidth(fs * 14.0f);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        const bool edited = ImGui::InputText("方案名称", st.profileNameBuf, sizeof(st.profileNameBuf),
                                             ImGuiInputTextFlags_AutoSelectAll);
        cancelModalOnEscape(edited);
        if (styledButton("确定") && st.profileNameBuf[0] != '\0') {
            FilterProfile np;
            np.id = makeUniqueProfileId(cfg);
            np.name = st.profileNameBuf;
            np.fallback = VisibilityAction::Vanilla;
            cfg.profiles.push_back(std::move(np));
            cfg.activeProfileId = cfg.profiles.back().id;
            st.selectedRuleId = 0;
            dirty = true;
            flushNow = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (styledButton("取消")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (st.openRenameProfile) { ImGui::OpenPopup("重命名方案"); st.openRenameProfile = false; }
    if (ImGui::BeginPopupModal("重命名方案", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        popupOpen = true;
        ImGui::SetNextItemWidth(fs * 14.0f);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        const bool edited = ImGui::InputText("新名称", st.profileNameBuf, sizeof(st.profileNameBuf),
                                             ImGuiInputTextFlags_AutoSelectAll);
        cancelModalOnEscape(edited);
        if (styledButton("保存") && st.profileNameBuf[0] != '\0') {
            if (auto* p = cfg.activeProfile()) p->name = st.profileNameBuf;
            dirty = true;
            flushNow = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (styledButton("取消")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    if (st.openDeleteProfileConfirm) { ImGui::OpenPopup("删除方案确认"); st.openDeleteProfileConfirm = false; }
    prepareConfirmModal("删除方案确认", fs);
    if (ImGui::BeginPopupModal("删除方案确认", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        popupOpen = true;
        cancelModalOnEscape();
        const auto* p = cfg.activeProfile();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(340.0f, fs * 20.0f));
        ImGui::TextWrapped("确认删除方案「%s」及其中的全部规则？", p ? p->name.c_str() : "");
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (styledButton("确认删除") && cfg.profiles.size() > 1) {
            for (auto it = cfg.profiles.begin(); it != cfg.profiles.end(); ++it) {
                if (it->id == cfg.activeProfileId) {
                    for (const auto& rule : it->precisionRules) st.customTierRules.erase(rule.id);
                    cfg.profiles.erase(it);
                    break;
                }
            }
            cfg.ensureValid();
            cfg.activeProfileId = cfg.profiles.front().id;
            st.selectedRuleId = 0;
            dirty = true;
            flushNow = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (styledButton("取消")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    auto* prof = cfg.activeProfile();
    if (!prof) return {};

    // 删除单条规则二次确认弹窗
    if (st.openDeleteRuleConfirm) { ImGui::OpenPopup("删除规则确认"); st.openDeleteRuleConfirm = false; }
    prepareConfirmModal("删除规则确认", fs);
    if (ImGui::BeginPopupModal("删除规则确认", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        popupOpen = true;
        cancelModalOnEscape();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(340.0f, fs * 20.0f));
        ImGui::TextWrapped("确认删除%s规则「%s」？删除后无法撤销。",
                           st.pendingDeleteIsPrecision ? "精准" : "通用",
                           st.pendingDeleteRuleTitle.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (styledButton("确认删除##rule")) {
            const uint64_t delId = st.pendingDeleteRuleId;
            if (st.pendingDeleteIsPrecision) {
                st.customTierRules.erase(delId);
                prof->precisionRules.erase(
                    std::remove_if(prof->precisionRules.begin(), prof->precisionRules.end(),
                                   [delId](const PrecisionRule& x) { return x.id == delId; }),
                    prof->precisionRules.end());
            } else {
                prof->generalRules.erase(
                    std::remove_if(prof->generalRules.begin(), prof->generalRules.end(),
                                   [delId](const GeneralRule& x) { return x.id == delId; }),
                    prof->generalRules.end());
            }
            if (st.selectedRuleId == delId) st.selectedRuleId = 0;
            dirty = true;
            flushNow = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (styledButton("取消##rule")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }

    // 最近掉落诊断折叠栏（按当前模式普通/专家隔离，并反查当前方案列表位置序号）
    if (st.showDropLog) {
        const float room = ImGui::GetContentRegionAvail().y - footerHeight;
        const float logH = std::min(std::max(160.0f, fh * 5.2f), std::max(fh * 2.8f, room * 0.30f));
        if (beginCard("掉落诊断日志", ImVec2(0, logH))) {
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "最近掉落评估记录（当前模式：%s）",
                               hardcore ? "专家 HC" : "普通");
            ImGui::SameLine();
            if (ImGui::SmallButton("清空")) clearDropEvals(hardcore);
            ImGui::Separator();
            const auto logs = recentDropEvals(hardcore);
            if (logs.empty()) {
                drawWrappedDisabled("暂无掉落记录（开启装备过滤并在世界中掉落装备后显示）");
            } else {
                auto findRulePos = [&](bool isPre, uint64_t rid) -> int {
                    if (isPre) {
                        for (size_t i = 0; i < prof->precisionRules.size(); ++i) {
                            if (prof->precisionRules[i].id == rid) return static_cast<int>(i + 1);
                        }
                    } else {
                        for (size_t i = 0; i < prof->generalRules.size(); ++i) {
                            if (prof->generalRules[i].id == rid) return static_cast<int>(i + 1);
                        }
                    }
                    return -1;
                };
                for (const auto& e : logs) {
                    const std::string act = summarizeAction(e.action);
                    std::string itemDesc = e.displayName;
                    if (!e.affixSummary.empty()) itemDesc += " [" + e.affixSummary + "]";
                    if (e.matched) {
                        const int pos = findRulePos(e.fromPrecision, e.ruleId);
                        char ruleTag[48];
                        if (pos > 0) {
                            std::snprintf(ruleTag, sizeof(ruleTag), "%s#%d", e.fromPrecision ? "精准" : "通用", pos);
                        } else {
                            std::snprintf(ruleTag, sizeof(ruleTag), "%s(旧规则)", e.fromPrecision ? "精准" : "通用");
                        }
                        ImGui::TextWrapped("%s (Lv%d) -> [%s] %s",
                                           itemDesc.c_str(), e.reqLevel, ruleTag, act.c_str());
                    } else {
                        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                        ImGui::TextWrapped("%s (Lv%d) -> 未命中，走兜底：%s",
                                           itemDesc.c_str(), e.reqLevel, act.c_str());
                        ImGui::PopStyleColor();
                    }
                }
            }
        }
        ImGui::EndChild();
    }

    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float usableH = std::max(1.0f, avail.y - footerHeight - ImGui::GetStyle().ItemSpacing.y);
    const float leftW = std::clamp(avail.x * 0.40f, std::min(avail.x * 0.45f, 260.0f), 520.0f);
    uint64_t firstVisible = 0;
    bool firstIsPrecision = false;

    // ---- 左栏：精准规则 + 通用规则列表（均支持手动调整执行顺序与单条启用/停用）
    if (beginCard("过滤规则列表", ImVec2(leftW, usableH))) {
        drawWrappedDisabled("精准优先、通用其次；组内自上而下匹配，命中首条即停");
        ImGui::SetNextItemWidth(-1.0f);
        const bool searchChanged = ImGui::InputTextWithHint("##ruleSearch", "按装备/备注/摘要筛选规则",
                                                           st.ruleSearch, sizeof(st.ruleSearch));
        const bool ruleFiltered = (st.ruleSearch[0] != '\0');
        ImGui::Separator();

        ImGui::BeginChild("##rulesScroll", ImVec2(0, 0));
        // 搜索变更时只允许选中可见行。编辑导致自身不再匹配时，固定当前行，避免输入中切换对象。
        auto listRule = [&](uint64_t id, bool precision, bool matches) {
            const bool selected = st.selectedRuleId == id && st.selectedIsPrecision == precision;
            if (!matches) {
                if (!selected) return false;
                if (searchChanged) {
                    st.selectedRuleId = 0;
                    return false;
                }
                drawWrappedDisabled("正在编辑（已不匹配搜索）");
            }
            if (!firstVisible) {
                firstVisible = id;
                firstIsPrecision = precision;
            }
            return true;
        };
        auto reveal = [&](bool selected) {
            if (selected && (st.revealSelection || searchChanged)) {
                ImGui::SetScrollHereY(0.5f);
                st.revealSelection = false;
            }
        };

        // ---- 1) 精准规则段
        ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "精准规则 (%zu)", prof->precisionRules.size());
        ImGui::SameLine();
        if (ImGui::SmallButton("+ 添加精准规则")) {
            st.basePickerForReplace = false;
            openBasePicker = true;
        }
        if (prof->precisionRules.empty()) {
            drawWrappedDisabled("  暂无精准规则（可在「图鉴」或「仓库」详情页一键添加）");
        }
        int swapPreA = -1, swapPreB = -1;
        for (size_t i = 0; i < prof->precisionRules.size(); ++i) {
            auto& r = prof->precisionRules[i];
            const std::string liveName = localizedEntryName(r.primaryBaseRecord, r.baseName);
            const std::string summary = summarizePrecisionRule(r);
            bool matches = true;
            if (ruleFiltered) {
                const std::string hay = codex::searchText(liveName + " " + r.name + " " + summary) + "\n" +
                                        r.primaryBaseRecord;
                matches = matchSearch(hay, st.ruleSearch);
            }
            if (!listRule(r.id, true, matches)) continue;
            ImGui::PushID(static_cast<int>(r.id));
            bool en = r.enabled;
            if (ImGui::Checkbox("##en", &en)) {
                r.enabled = en;
                dirty = true;
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(ruleFiltered || i == 0);
            if (ImGui::SmallButton("上")) { swapPreA = static_cast<int>(i); swapPreB = static_cast<int>(i - 1); }
            ImGui::EndDisabled();
            if (ruleFiltered && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("清空搜索关键词后再调整执行顺序");
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(ruleFiltered || i + 1 >= prof->precisionRules.size());
            if (ImGui::SmallButton("下")) { swapPreA = static_cast<int>(i); swapPreB = static_cast<int>(i + 1); }
            ImGui::EndDisabled();
            if (ruleFiltered && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("清空搜索关键词后再调整执行顺序");
            }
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
            reveal(isSel);
            if (!r.enabled) ImGui::PopStyleColor();
            drawWrappedDisabled(("      " + summary).c_str());
            ImGui::PopID();
        }
        if (swapPreA >= 0 && swapPreB >= 0) {
            std::swap(prof->precisionRules[static_cast<size_t>(swapPreA)],
                      prof->precisionRules[static_cast<size_t>(swapPreB)]);
            dirty = true;
            flushNow = true;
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
            st.ruleSearch[0] = '\0';
            st.selectedIsPrecision = false;
            st.selectedRuleId = prof->generalRules.back().id;
            st.revealSelection = true;
            dirty = true;
            flushNow = true;
        }
        if (prof->generalRules.empty()) {
            drawWrappedDisabled("  暂无通用规则（未命中任何规则时将沿用上方兜底选项）");
        }
        int swapGenA = -1, swapGenB = -1;
        for (size_t i = 0; i < prof->generalRules.size(); ++i) {
            auto& r = prof->generalRules[i];
            const std::string summary = summarizeGeneralRule(r);
            bool matches = true;
            if (ruleFiltered) {
                const std::string hay = codex::searchText(r.name + " " + summary);
                matches = matchSearch(hay, st.ruleSearch);
            }
            if (!listRule(r.id, false, matches)) continue;
            ImGui::PushID(static_cast<int>(r.id));
            bool en = r.enabled;
            if (ImGui::Checkbox("##en", &en)) {
                r.enabled = en;
                dirty = true;
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(ruleFiltered || i == 0);
            if (ImGui::SmallButton("上")) { swapGenA = static_cast<int>(i); swapGenB = static_cast<int>(i - 1); }
            ImGui::EndDisabled();
            if (ruleFiltered && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("清空搜索关键词后再调整执行顺序");
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(ruleFiltered || i + 1 >= prof->generalRules.size());
            if (ImGui::SmallButton("下")) { swapGenA = static_cast<int>(i); swapGenB = static_cast<int>(i + 1); }
            ImGui::EndDisabled();
            if (ruleFiltered && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("清空搜索关键词后再调整执行顺序");
            }
            ImGui::SameLine();
            const bool isSel = !st.selectedIsPrecision && st.selectedRuleId == r.id;
            std::string title = "#" + std::to_string(i + 1) + " " + (r.name.empty() ? summary : r.name);
            if (!r.enabled) ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::dim));
            if (ImGui::Selectable((title + "##gen").c_str(), isSel)) {
                st.selectedIsPrecision = false;
                st.selectedRuleId = r.id;
            }
            reveal(isSel);
            if (!r.enabled) ImGui::PopStyleColor();
            if (!r.name.empty()) drawWrappedDisabled(("      " + summary).c_str());
            ImGui::PopID();
        }
        if (swapGenA >= 0 && swapGenB >= 0) {
            std::swap(prof->generalRules[static_cast<size_t>(swapGenA)],
                      prof->generalRules[static_cast<size_t>(swapGenB)]);
            dirty = true;
            flushNow = true;
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();

    ImGui::SameLine();

    // ---- 右栏：规则详情编辑器
    auto resolveActivePre = [&]() -> PrecisionRule* {
        if (!st.selectedIsPrecision) return nullptr;
        for (auto& r : prof->precisionRules) {
            if (r.id == st.selectedRuleId) return &r;
        }
        return nullptr;
    };
    auto resolveActiveGen = [&]() -> GeneralRule* {
        if (st.selectedIsPrecision) return nullptr;
        for (auto& r : prof->generalRules) {
            if (r.id == st.selectedRuleId) return &r;
        }
        return nullptr;
    };
    PrecisionRule* activePre = resolveActivePre();
    GeneralRule* activeGen = resolveActiveGen();
    if (!activePre && !activeGen && firstVisible) {
        st.selectedRuleId = firstVisible;
        st.selectedIsPrecision = firstIsPrecision;
        st.revealSelection = true;
        activePre = resolveActivePre();
        activeGen = resolveActiveGen();
    }

    if (beginCard("过滤规则编辑", ImVec2(0, usableH))) {
        if (!activePre && !activeGen) {
            drawWrappedDisabled(st.ruleSearch[0] ? "没有匹配的规则，请修改或清空搜索。"
                                               : "请在左侧点击「+ 添加精准规则」或「+ 添加通用规则」。");
            ImGui::Spacing();
            drawWrappedDisabled("小提示：在「图鉴」或「仓库」查看任意装备时，也可一键创建精准过滤规则。");
        } else if (activePre) {
            bool copyThis = false;
            ImGui::PushID(static_cast<int>(activePre->id));
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "精准规则编辑");
            ImGui::SameLine();
            if (ImGui::Checkbox("启用##edPreEn", &activePre->enabled)) dirty = true;
            ImGui::SameLine();
            if (styledButton("复制规则##pre")) copyThis = true;
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::danger));
            if (ImGui::Button("删除规则##pre")) {
                st.openDeleteRuleConfirm = true;
                st.pendingDeleteIsPrecision = true;
                st.pendingDeleteRuleId = activePre->id;
                st.pendingDeleteRuleTitle = !activePre->name.empty()
                                                ? activePre->name
                                                : localizedEntryName(activePre->primaryBaseRecord, activePre->baseName);
            }
            ImGui::PopStyleColor();

            char nameBuf[128]{};
            copyUtf8Truncated(nameBuf, sizeof(nameBuf), activePre->name);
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
            drawWrappedDisabled(("摘要：" + summarizePrecisionRule(*activePre)).c_str());
            ImGui::EndChild();
            ImGui::PopID();

            // 延后到 PopID() 后执行 push_back，避免 vector 扩容使 activePre 在同帧内悬空 UAF
            if (copyThis) {
                PrecisionRule copy = *activePre;
                copy.id = cfg.nextRuleId++;
                if (st.customTierRules.count(activePre->id)) st.customTierRules.insert(copy.id);
                prof->precisionRules.push_back(std::move(copy));
                st.selectedRuleId = prof->precisionRules.back().id;
                st.revealSelection = true;
                activePre = &prof->precisionRules.back();
                dirty = true;
                flushNow = true;
            }
        } else if (activeGen) {
            bool copyThis = false;
            ImGui::PushID(static_cast<int>(activeGen->id));
            ImGui::TextColored(panelStyle::color(panelStyle::goldHot), "通用规则编辑");
            ImGui::SameLine();
            if (ImGui::Checkbox("启用##edGenEn", &activeGen->enabled)) dirty = true;
            ImGui::SameLine();
            if (styledButton("复制规则##gen")) copyThis = true;
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, panelStyle::color(panelStyle::danger));
            if (ImGui::Button("删除规则##gen")) {
                st.openDeleteRuleConfirm = true;
                st.pendingDeleteIsPrecision = false;
                st.pendingDeleteRuleId = activeGen->id;
                st.pendingDeleteRuleTitle = !activeGen->name.empty()
                                                ? activeGen->name
                                                : summarizeGeneralRule(*activeGen);
            }
            ImGui::PopStyleColor();

            char nameBuf[128]{};
            copyUtf8Truncated(nameBuf, sizeof(nameBuf), activeGen->name);
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::InputTextWithHint("##genName", "规则备注（可选，例如：隐藏低级白黄装）", nameBuf, sizeof(nameBuf))) {
                activeGen->name = nameBuf;
                dirty = true;
            }
            ImGui::Separator();

            ImGui::BeginChild("##genBody", ImVec2(0, 0));
            drawGeneralRuleEditor(*activeGen, st, hardcore, dirty, popupOpen, jumpCodexPath);
            ImGui::Spacing();
            ImGui::Separator();
            drawWrappedDisabled(("摘要：" + summarizeGeneralRule(*activeGen)).c_str());
            ImGui::EndChild();
            ImGui::PopID();

            if (copyThis) {
                GeneralRule copy = *activeGen;
                copy.id = cfg.nextRuleId++;
                prof->generalRules.push_back(std::move(copy));
                st.selectedRuleId = prof->generalRules.back().id;
                st.revealSelection = true;
                activeGen = &prof->generalRules.back();
                dirty = true;
                flushNow = true;
            }
        }
    }
    ImGui::EndChild();

    // ---- 装备选择器弹窗（联动图鉴，支持名称/拼音搜索、180ms 防抖与按需悬停预览）
    if (openBasePicker) {
        st.basePickerSearch[0] = '\0';
        st.lastBaseQuery = "\x01";  // 强制首次立即刷新
        st.pendingBaseQuery.clear();
        st.baseQueryEditedAt = 0;
        ImGui::OpenPopup("选择目标装备");
    }
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(std::min(disp.x * 0.78f, fs * 28.0f),
                                    std::min(disp.y * 0.78f, fs * 22.0f)),
                             ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("选择目标装备", nullptr)) {
        popupOpen = true;
        const float closeW = ImGui::CalcTextSize("关闭").x + ImGui::GetStyle().FramePadding.x * 2.0f +
                             ImGui::GetStyle().ItemSpacing.x;
        ImGui::SetNextItemWidth(std::max(120.0f, ImGui::GetContentRegionAvail().x - closeW));
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        const bool edited = ImGui::InputTextWithHint("##bpSearch", "输入装备名称 / 拼音 / DBR 路径（如 亚历山大 / ylsd）",
                                                     st.basePickerSearch, sizeof(st.basePickerSearch));
        cancelModalOnEscape(edited);
        if (edited) {
            st.pendingBaseQuery = st.basePickerSearch;
            st.baseQueryEditedAt = GetTickCount64();
        }
        ImGui::SameLine();
        if (styledButton("关闭")) ImGui::CloseCurrentPopup();

        const uint64_t ep = codexIndexEpoch();
        const uint64_t nowMs = GetTickCount64();
        const bool forceFirst = (st.lastBaseQuery == "\x01" || st.lastBaseEpoch != ep);
        const bool debouncedReady = (st.lastBaseQuery != st.basePickerSearch &&
                                     (st.baseQueryEditedAt == 0 || nowMs - st.baseQueryEditedAt >= 180));
        if (forceFirst || debouncedReady) {
            st.lastBaseQuery = st.basePickerSearch;
            st.lastBaseEpoch = ep;
            st.baseResults = searchBaseItems(codexDbPath(), st.basePickerSearch, 100);
        }
        ImGui::Separator();
        ImGui::BeginChild("##bpList", ImVec2(0, 0));
        if (st.baseResults.empty()) {
            drawWrappedDisabled("未找到匹配装备（若首次使用，请稍候图鉴索引建立完成）。");
        }
        const float rowH = std::max(fh, fs + 10.0f);
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(st.baseResults.size()), rowH + ImGui::GetStyle().ItemSpacing.y);
        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const auto& item = st.baseResults[static_cast<size_t>(row)];
                ImGui::PushID(item.path.c_str());
                // 仅在真正悬停图标时惰性查询图鉴详情，避免打开弹窗瞬间同步查库 100 次
                drawSmallIcon(item.path, item.icon, rowH, true,
                              [&st, p = item.path]() { return getCachedPreview(st, p); });
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, gradeTint(item.grade));
                std::string label = item.style.empty() ? item.name : (item.style + " " + item.name);
                std::string meta = item.slot + " · Lv" + std::to_string(item.minLevel);
                if (item.maxLevel > item.minLevel) meta += "–" + std::to_string(item.maxLevel);
                if (item.tiers > 1) meta += " (" + std::to_string(item.tiers) + "档)";
                if (ImGui::Selectable((label + "   " + meta + "##pick").c_str(), false, 0, ImVec2(0, rowH))) {
                    PrecisionRule* targetPre = st.basePickerForReplace ? resolveActivePre() : nullptr;
                    if (targetPre) {
                        st.customTierRules.erase(targetPre->id);
                        targetPre->baseFamily = item.family;
                        targetPre->baseName = label;
                        targetPre->primaryBaseRecord = item.path;
                        targetPre->allTiers = false;
                        targetPre->targetBaseRecords = {item.path};
                        st.cachedFamily.clear();
                        st.cachedBasesKey.clear();
                        dirty = true;
                        flushNow = true;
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
                        st.ruleSearch[0] = '\0';
                        st.selectedIsPrecision = true;
                        st.selectedRuleId = prof->precisionRules.back().id;
                        st.revealSelection = true;
                        st.cachedFamily.clear();
                        st.cachedBasesKey.clear();
                        dirty = true;
                        flushNow = true;
                    }
                    ImGui::CloseCurrentPopup();
                }
                ImGui::PopStyleColor();
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        ImGui::EndPopup();
    }

    if (dirty) {
        if (!updateConfigMemory([&](FilterConfig& dst) { dst = cfg; }, snapVer))
            st.conflictingDraft = std::make_unique<FilterConfig>(std::move(cfg));
        else if (flushNow) flushPendingSave(true);
    }
    return jumpCodexPath;
}

}  // namespace gdia::overlay
