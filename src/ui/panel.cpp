// 面板：纯绘制 + 本地视图状态（筛选条件、选中、固定）。
// 业务规则（筛选/排序/标签）在 core/panel_model；这里只把 PanelView 画出来。
#include "ui/panel.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "imgui.h"

#include "core/panel_model.h"
#include "core/query.h"
#include "core/text.h"
#include "gdia.h"
#include "platform/arz.h"
#include "platform/icons.h"

namespace gdia {
namespace overlay {

// 面板自己的视图状态：选中/固定（只影响显示，不影响库存）
static int g_selected = -1;   // 当前选中的物品 id
static int g_pinned = -1;     // 被固定的物品 id；<=0 表示没有
static int g_pinnedSide = -1; // 固定件所在栏：0=左 1=右

// GD 的文本内嵌 ^X 颜色码（^y 魔法词缀、^g 稀有词缀、^E 物理伤害、^H 随机范围…）。
// 大写比小写更亮；^n / ^- 是复位（^- 恢复上一段颜色）。
static ImVec4 colorForCode(char c, const ImVec4& base) {
    const bool bright = (c >= 'A' && c <= 'Z');
    const char k = bright ? (char)(c - 'A' + 'a') : c;
    ImVec4 v = base;
    switch (k) {
        case 'w': v = ImVec4(0.92f, 0.92f, 0.92f, 1.0f); break;  // 白
        case 'y': v = ImVec4(0.90f, 0.80f, 0.28f, 1.0f); break;  // 黄：魔法词缀
        case 'g': v = ImVec4(0.35f, 0.85f, 0.35f, 1.0f); break;  // 绿：稀有词缀
        case 'c': v = ImVec4(0.40f, 0.85f, 1.00f, 1.0f); break;  // 青：闪电
        case 'b': v = ImVec4(0.40f, 0.55f, 1.00f, 1.0f); break;  // 蓝
        case 'r': v = ImVec4(0.90f, 0.30f, 0.30f, 1.0f); break;  // 红
        case 'o': v = ImVec4(0.95f, 0.65f, 0.20f, 1.0f); break;  // 橙
        case 'e': v = ImVec4(0.88f, 0.62f, 0.38f, 1.0f); break;  // 物理伤害（土黄）
        case 'p': v = ImVec4(0.75f, 0.50f, 0.95f, 1.0f); break;  // 紫
        case 'm': v = ImVec4(0.90f, 0.35f, 0.55f, 1.0f); break;  // 品红：流血
        case 't': v = ImVec4(0.55f, 0.45f, 0.85f, 1.0f); break;  // 虚化
        case 'f': v = ImVec4(0.80f, 0.30f, 0.40f, 1.0f); break;  // 活力
        case 'l': v = ImVec4(0.60f, 0.80f, 1.00f, 1.0f); break;  // 浅蓝
        case 's': v = ImVec4(0.70f, 0.70f, 0.70f, 1.0f); break;  // 银：每秒攻击
        case 'h': v = ImVec4(0.55f, 0.55f, 0.55f, 1.0f); break;  // 灰：随机范围
        case 'z': v = ImVec4(0.80f, 0.80f, 0.55f, 1.0f); break;
        case 'n': return base;                                   // 复位
        default: return base;
    }
    if (bright) {
        v.x = std::min(1.0f, v.x * 1.18f + 0.06f);
        v.y = std::min(1.0f, v.y * 1.18f + 0.06f);
        v.z = std::min(1.0f, v.z * 1.18f + 0.06f);
    }
    return v;
}

// 逐段渲染带 ^X 颜色码的文本；没有颜色码时保持 TextWrapped 的换行行为
static void drawGameText(const std::string& raw, const ImVec4& base) {
    if (raw.find('^') == std::string::npos) {
        ImGui::PushStyleColor(ImGuiCol_Text, base);
        ImGui::TextWrapped("%s", raw.c_str());
        ImGui::PopStyleColor();
        return;
    }

    std::vector<ImVec4> stack;
    ImVec4 cur = base;
    size_t i = 0;
    bool first = true;
    auto drawSegment = [&](size_t b, size_t e) {
        ImGui::PushStyleColor(ImGuiCol_Text, cur);
        if (first)
            ImGui::TextUnformatted(raw.c_str() + b, raw.c_str() + e);
        else {
            ImGui::SameLine(0.0f, 0.0f);
            ImGui::TextUnformatted(raw.c_str() + b, raw.c_str() + e);
        }
        ImGui::PopStyleColor();
        first = false;
    };
    while (i < raw.size()) {
        if (raw[i] == '^' && i + 1 < raw.size()) {
            const char code = raw[i + 1];
            if (code == '-') {
                if (!stack.empty()) {
                    cur = stack.back();
                    stack.pop_back();
                }
            } else {
                stack.push_back(cur);
                cur = colorForCode(code, base);
            }
            i += 2;
            continue;
        }
        size_t j = i;
        while (j < raw.size() && raw[j] != '^') ++j;
        if (j > i) {
            drawSegment(i, j);
        } else {
            // 行尾孤立的 '^'（后面没有颜色码）：按普通字符画出来，并且必须前进，
            // 否则 i 原地打转，Present 钩子永不返回。
            drawSegment(i, i + 1);
        }
        i = (j > i) ? j : i + 1;
    }
    if (first) ImGui::TextUnformatted("");
}

// GD 的文本里内嵌自己的颜色标记（^y、^E、^- 等），面板不做逐段上色，
// 直接剥掉：整行颜色由 textClass 决定，读起来干净。

// GAME::GameTextClass → 颜色（对齐游戏里的稀有度配色）
static ImVec4 colorForClass(uint32_t cls) {
    switch (cls) {
        case 3: return ImVec4(0.95f, 0.95f, 0.95f, 1.0f);  // 普通
        case 4: return ImVec4(1.00f, 0.90f, 0.30f, 1.0f);  // 魔法（黄）
        case 5: return ImVec4(0.35f, 0.95f, 0.45f, 1.0f);  // 稀有（绿）
        case 6: return ImVec4(0.35f, 0.70f, 1.00f, 1.0f);  // 史诗（蓝）
        case 7: return ImVec4(0.85f, 0.45f, 1.00f, 1.0f);  // 传奇（紫）
        case 8: return ImVec4(0.60f, 0.60f, 0.60f, 1.0f);  // 破损
        case 10: return ImVec4(1.00f, 0.65f, 0.25f, 1.0f);  // 圣物
        case 0xC: return ImVec4(1.00f, 0.80f, 0.30f, 1.0f);
        case 0xE: return ImVec4(1.00f, 0.70f, 0.30f, 1.0f);
        default: return ImVec4(0.82f, 0.82f, 0.82f, 1.0f);
    }
}

// ---------------------------------------------------------------- 搜索

// ---- 搜索状态（对齐 iagd ItemSearchRequest 里我们能支撑的部分）
static char g_search[160] = "";
static char g_statName[80] = "";
static const int kStatMinDefault = panel::kStatMinDefault;   // 下限默认值（不启用数值过滤）
static const int kStatMaxDefault = panel::kStatMaxDefault;   // 上限默认值
static int g_statMin = kStatMinDefault;
static int g_statMax = kStatMaxDefault;
// 界面显示用：空 = 用默认值（不启用该侧边界）
static char g_statMinText[16] = "";
static char g_statMaxText[16] = "";
static int g_typeFilter = 0;                            // 0=全部，>0 为类型表下标+1
static bool g_rar[5] = {true, true, true, true, true};  // 普通/魔法/稀有/史诗/传奇
static bool g_socketedOnly = false;
static bool g_ascendedOnly = false;
static int g_levelMin = 1;
static int g_levelMax = 100;
static int g_sort = 0;  // 0=等级降序 1=等级升序 2=名称 3=最近入库

// ---------------------------------------------------------------- 面板
// 一栏装备详情：栏头两个按钮（固定 / 取回）+ 图标 + 逐行文本
static void drawDetailPane(const ItemRecord* it, int side) {
    if (!it) {
        ImGui::TextDisabled("（没有可显示的物品）");
        ImGui::TextDisabled("把装备拖进共享仓库最后一页，它就会被收进来。");
        return;
    }

    // 复选框：勾上 = 固定这一栏的装备（会顶掉之前固定那件，全局只保留一个）
    bool pinnedHere = (g_pinned == (int)it->id) && (g_pinnedSide == side);
    if (ImGui::Checkbox("固定", &pinnedHere)) {
        if (pinnedHere) {
            g_pinned = (int)it->id;
            g_pinnedSide = side;
        } else {
            g_pinned = -1;
            g_pinnedSide = -1;
            g_selected = (int)it->id;   // 取消固定后仍匹配的装备继续显示
        }
    }
    ImGui::SameLine(0.0f, 28.0f);   // 与复选框拉开距离，避免误点
    const bool requested = it->returnState != ReturnState::Available;
    const bool pickupLocked = groundPickupRecordLocked(it->id);
    const char* returnLabel = pickupLocked ? "待核对" : requested ? "已取回" : "取回";
    ImGui::BeginDisabled(requested || pickupLocked);
    if (ImGui::Button(returnLabel, ImVec2(96, 0)))
        requestInsert(it->id);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (pickupLocked) ImGui::SetTooltip("请先核对地面拾取的装备归属。");
        else if (requested) ImGui::SetTooltip("已发起取回。完成回填后自动从列表移除。仓库满时请先整理空间。");
    }
    ImGui::Separator();

    uint32_t iw = 0, ih = 0, ow = 0, oh = 0;
    ID3D11ShaderResourceView* iconSrv = icons::srvOf(it->id, &iw, &ih);
    ID3D11ShaderResourceView* ovlSrv = icons::srvOverlayOf(it->id, &ow, &oh);
    const ImVec2 imgPos = ImGui::GetCursorScreenPos();
    float drawW = 56.0f, drawH = 56.0f;
    if (iconSrv) {
        const float maxW = 72.0f, maxH = 96.0f;
        const float w = (float)iw;
        const float h = (float)ih;
        float scale = 1.0f;
        if (w > 0 && h > 0) scale = std::min(maxW / w, maxH / h);
        drawW = w * scale;
        drawH = h * scale;
        ImGui::Image((ImTextureID)(intptr_t)iconSrv, ImVec2(drawW, drawH));
    } else {
        ImVec2 q(imgPos.x + drawW, imgPos.y + drawH);
        ImU32 col = ImGui::ColorConvertFloat4ToU32(colorForClass(text::rarityOf(*it)));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(imgPos, q, col, 8.0f);
        dl->AddRect(imgPos, q, IM_COL32(0, 0, 0, 140), 8.0f);
        ImGui::Dummy(ImVec2(drawW, drawH));
    }
    if (ovlSrv) {
        // 游戏里镶嵌物画在物品格右下角，约占格子 30%（64px 格子实测约 19px）
        const float cell = std::max(drawW, drawH);
        const float side = cell * 0.30f;
        float oW = side, oH = side;
        if (ow && oh) {   // 保持贴图长宽比
            if (ow >= oh)
                oH = side * (float)oh / (float)ow;
            else
                oW = side * (float)ow / (float)oh;
        }
        const float pad = std::max(1.0f, cell * 0.02f);
        ImVec2 a(imgPos.x + drawW - oW - pad, imgPos.y + drawH - oH - pad);
        ImGui::GetWindowDrawList()->AddImage((ImTextureID)(intptr_t)ovlSrv, a,
                                             ImVec2(a.x + oW, a.y + oH));
    }
    ImGui::SameLine();
    ImGui::BeginGroup();
    for (const auto& l : it->lines) {
        if (text::stripColorCodes(l.text).empty()) {
            ImGui::Spacing();
            continue;
        }
        drawGameText(l.text, colorForClass(l.cls));   // 按 ^X 逐段上色
    }
    ImGui::EndGroup();
}
// ---------------------------------------------------------------- 面板数据快照
// 每帧深拷贝 1200 件（4.3 万个 string、约 3.2ms）纯属浪费，而且拷贝时还持着 g_mutex，
// 会拖住游戏线程的 AddItem 钩子。所以分成两级缓存：
//   数据版本没变 → 复用上一份只读快照（一次原子读，不拷贝、不加锁）
//   筛选条件没变 → 复用上一帧的视图（标签、颜色都已算好，本帧零分配）
static std::shared_ptr<const std::vector<ItemRecord>> g_snap;
static uint64_t g_snapVersion = 0;

static std::vector<std::string> g_types;   // 当前模式下的中文装备类型
static uint64_t g_typesVersion = 0;
static int g_typesMode = -1;               // 类型表对应的模式（0=普通 1=专家）
static size_t g_modeCount = 0;             // 当前模式的件数

static std::string_view itemTypeLabel(const ItemRecord& item) {
    return query::typeLabelOf(item, arz::classOf(item.baseRecord));
}

struct FilterKey {
    char search[160];
    char stat[80];
    int lmin, lmax, smin, smax, type, sort;
    bool rar[5];
    bool socketedOnly, ascendedOnly;
    uint32_t pinnedId;
    int hc;   // 0=普通 1=专家
    bool operator==(const FilterKey& o) const {
        return lmin == o.lmin && lmax == o.lmax && smin == o.smin && smax == o.smax &&
               type == o.type && sort == o.sort && hc == o.hc &&
               socketedOnly == o.socketedOnly && ascendedOnly == o.ascendedOnly && pinnedId == o.pinnedId &&
               memcmp(search, o.search, sizeof(search)) == 0 &&
               memcmp(stat, o.stat, sizeof(stat)) == 0 && memcmp(rar, o.rar, sizeof(rar)) == 0;
    }
};
static std::vector<panel::Row> g_view;
static FilterKey g_viewKey;
static uint64_t g_viewVersion = 0;
static bool g_viewValid = false;

static void drawGroundPickup(bool busy) {
    const PickupState state = groundPickupState();
    const bool available = groundPickupAvailable();
    const bool writable = !storeIssue();
    bool enabled = groundPickupEnabled();
    ImGui::BeginDisabled(!available || !writable || busy || state != PickupState::Ready);
    if (ImGui::Checkbox("捡起装备时自动存入 GDIA", &enabled)) setGroundPickupEnabled(enabled);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(available ? "单人游戏中，从地面成功拾取的未绑定装备自动入库。每次启动默认关闭。"
                                    : "当前游戏的地面拾取接口不可用。");
    }

    switch (state) {
    case PickupState::Ready:
        break;
    case PickupState::Saving:
        ImGui::TextDisabled("已保存拾取装备的恢复副本，正在重试入库。");
        break;
    case PickupState::Cleaning:
        ImGui::TextDisabled("正在清理地面拾取的恢复副本。");
        break;
    case PickupState::Unreadable:
        ImGui::TextDisabled("地面拾取的恢复文件无法读取。文件已保留，详情见 gdia.log。");
        break;
    case PickupState::Review:
        ImGui::SameLine(0.0f, 20.0f);
        ImGui::BeginDisabled(!writable || busy);
        if (ImGui::Button("核对上次拾取")) ImGui::OpenPopup("地面拾取待核对");
        ImGui::EndDisabled();
        break;
    }
    if (ImGui::BeginPopup("地面拾取待核对")) {
        ImGui::TextUnformatted("请根据 gdia.log 核对对应装备是否仍在原角色的背包或装备栏。");
        ImGui::BeginDisabled(state != PickupState::Review || !writable || busy);
        if (ImGui::Button("原件已移除，确认入库")) {
            requestGroundPickupResolution(true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("原件仍在角色身上，撤销入库")) {
            requestGroundPickupResolution(false);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::EndPopup();
    }
}

void drawPanel(bool* visible) {
    // 快照：数据变了才重新取（全量拷贝只发生在变化后的这一帧）
    {
        const uint64_t v = dataVersion();
        if (!g_snap || v != g_snapVersion) {
            uint64_t got = 0;
            g_snap = snapshotShared(&got);
            g_snapVersion = got;
            g_viewValid = false;   // 旧视图里的指针属于旧快照，立刻作废
            g_view.clear();
            logf("UI 快照 v=%llu（%zu 件）", (unsigned long long)got, g_snap ? g_snap->size() : 0);
        }
    }
    const std::vector<ItemRecord>& items = *g_snap;
    const bool hc = g_hardcore != 0;   // 普通 / 专家（HC）库存互不可见
    const bool busy = refreshBusy();   // 重建中：功能区整体禁用，只留进度条

    // 类型表和模式计数跟着库存快照及模式重算。
    const int modeKey = hc ? 1 : 0;
    if (g_typesVersion != g_snapVersion || g_typesMode != modeKey) {
        panel::buildTypes(items, hc, g_types, itemTypeLabel);
        g_typesVersion = g_snapVersion;
        g_typesMode = modeKey;
        g_modeCount = 0;
        for (const auto& it : items) {
            if (it.hardcore != hc) continue;
            ++g_modeCount;
        }
    }

    // 固定全屏：不要标题栏（不能拖动）、不可移动/缩放/折叠
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize, ImGuiCond_Always);
    ImGui::Begin("GD 装备助手 (GDIA)", visible,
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

    ImGui::TextColored(ImVec4(0.5f, 1.0f, 0.5f, 1.0f), "%s · 库存 %zu 件 · 本次取回 %ld 件",
                       hc ? "专家模式（HC）" : "普通模式", g_modeCount, g_returned);
    if (refreshFailed() > 0) {
        ImGui::SameLine(0.0f, 16.0f);
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.40f, 1.0f), "上次重建 %ld 件失败（见 gdia.log）",
                           refreshFailed());
    }
    ImGui::SameLine(0.0f, 20.0f);
    ImGui::TextDisabled("引擎%s · 收货页 = 最后一页 · 取回后打开共享仓库，装备放入倒数第二页（只有一页就是这一页）",
                        g_engine ? "就绪" : "等待中");
    if (const char* issue = storeIssue())
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.40f, 1.0f), "%s", issue);
    drawGroundPickup(busy);
    ImGui::Separator();

    // 第 1 行：关键词 + 等级区间 + 排序 + 清除（重建期间整行禁用）
    if (busy) ImGui::BeginDisabled();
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
    const char* kSorts[] = {"等级降序", "等级升序", "名称", "最近入库"};
    ImGui::Combo("##sort", &g_sort, kSorts, 4);
    ImGui::SameLine(0.0f, 20.0f);
    if (ImGui::Button("清除条件")) {
        g_search[0] = 0;
        g_statName[0] = 0;
        g_statMin = kStatMinDefault;
        g_statMax = kStatMaxDefault;
        g_statMinText[0] = 0;
        g_statMaxText[0] = 0;
        g_typeFilter = 0;
        g_socketedOnly = false;
        g_ascendedOnly = false;
        g_levelMin = 1;
        g_levelMax = 100;
        for (bool& b : g_rar) b = true;
    }
    if (busy) ImGui::EndDisabled();

    // 第 1 行最右侧空白处：刷新缓存。库里的名称/属性是**捕获那一刻**的快照，
    // ARZ 或 Text_*.arc 更新后必须按当前游戏数据重建，否则显示和搜索都还是旧值。
    {
        const float rightEdge = ImGui::GetWindowContentRegionMax().x;
        if (busy) {
            const float w = 260.0f;
            const long total = refreshTotal();
            const long done = refreshDone();
            char label[64];
            snprintf(label, sizeof(label), "重建中 %ld/%ld", done, total);
            ImGui::SameLine(rightEdge - w);
            ImGui::ProgressBar(total > 0 ? (float)done / (float)total : 0.0f, ImVec2(w, 0.0f), label);
        } else {
            const char* kBtn = "刷新缓存";
            const float btnW = ImGui::CalcTextSize(kBtn).x + ImGui::GetStyle().FramePadding.x * 2.0f;
            if (dataChanged()) {
                const char* kHint = "游戏数据已更新";
                ImGui::SameLine(rightEdge - btnW - ImGui::CalcTextSize(kHint).x - 16.0f);
                ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f), "%s", kHint);
            }
            ImGui::SameLine(rightEdge - btnW);
            if (ImGui::Button(kBtn)) {
                requestRefresh();
                logf("面板：请求重建全部装备文本");
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("按当前游戏数据重新生成全部装备的名称与属性（期间面板锁定）");
        }
    }

    // 以下操作区在重建期间统一禁用（BeginChild 会继承禁用标记）
    if (busy) ImGui::BeginDisabled();

    // 第 2 行：稀有度 + 类型 + 镶嵌和飞升
    const char* kRarNames[] = {"普通", "魔法", "稀有", "史诗", "传奇"};
    for (int i = 0; i < 5; ++i) {
        if (i) ImGui::SameLine();
        ImGui::Checkbox(kRarNames[i], &g_rar[i]);
    }
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextUnformatted("类型");
    ImGui::SameLine();
    std::vector<const char*> typeLabels;
    typeLabels.reserve(g_types.size() + 1);
    typeLabels.push_back("全部");
    for (const auto& s : g_types) typeLabels.push_back(s.c_str());
    ImGui::SetNextItemWidth(140.0f);
    if (g_typeFilter >= (int)typeLabels.size()) g_typeFilter = 0;
    ImGui::Combo("##type", &g_typeFilter, typeLabels.data(), (int)typeLabels.size());
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::Checkbox("镶嵌", &g_socketedOnly);
    ImGui::SameLine();
    ImGui::Checkbox("飞升", &g_ascendedOnly);

    // 第 3 行：属性数值门槛
    ImGui::TextUnformatted("属性含");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.0f);
    ImGui::InputTextWithHint("##stat", "如 物理伤害", g_statName, sizeof(g_statName));
    ImGui::SameLine();
    ImGui::TextUnformatted("数值");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f);
    if (ImGui::InputTextWithHint("##statmin", "下限", g_statMinText, sizeof(g_statMinText),
                                 ImGuiInputTextFlags_CharsDecimal))
        g_statMin = g_statMinText[0] ? atoi(g_statMinText) : kStatMinDefault;
    ImGui::SameLine();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f);
    if (ImGui::InputTextWithHint("##statmax", "上限", g_statMaxText, sizeof(g_statMaxText),
                                 ImGuiInputTextFlags_CharsDecimal))
        g_statMax = g_statMaxText[0] ? atoi(g_statMaxText) : kStatMaxDefault;
    // 两侧都显式填写且填反 → 交换（只有一侧为空时不判断）
    if (g_statMinText[0] && g_statMaxText[0] && g_statMin > g_statMax) {
        const int tmp = g_statMin;
        g_statMin = g_statMax;
        g_statMax = tmp;
        char tmpText[16];
        memcpy(tmpText, g_statMinText, sizeof(tmpText));
        memcpy(g_statMinText, g_statMaxText, sizeof(g_statMinText));
        memcpy(g_statMaxText, tmpText, sizeof(g_statMaxText));
    }
    if (busy) ImGui::EndDisabled();

    // 筛选条件：任何一项变了才重算视图（命中时本帧零分配，标签上次已算好）
    FilterKey cur = {};
    memcpy(cur.search, g_search, sizeof(cur.search));
    memcpy(cur.stat, g_statName, sizeof(cur.stat));
    cur.lmin = g_levelMin;
    cur.lmax = g_levelMax;
    cur.smin = g_statMin;
    cur.smax = g_statMax;
    cur.type = g_typeFilter;
    cur.sort = g_sort;
    cur.hc = modeKey;
    cur.socketedOnly = g_socketedOnly;
    cur.ascendedOnly = g_ascendedOnly;
    if ((cur.socketedOnly || cur.ascendedOnly) && g_pinned > 0)
        cur.pinnedId = (uint32_t)g_pinned;
    for (int i = 0; i < 5; ++i) cur.rar[i] = g_rar[i];

    if (!g_viewValid || g_viewVersion != g_snapVersion || !(cur == g_viewKey)) {
        panel::Query q;
        q.search = std::string_view(g_search);
        q.statName = std::string_view(g_statName);
        q.statMin = g_statMin;
        q.statMax = g_statMax;
        q.type = g_typeFilter;
        q.socketedOnly = cur.socketedOnly;
        q.ascendedOnly = cur.ascendedOnly;
        q.pinnedId = cur.pinnedId;
        for (int i = 0; i < 5; ++i) q.rar[i] = g_rar[i];
        q.levelMin = g_levelMin;
        q.levelMax = g_levelMax;
        q.sort = g_sort;
        q.hardcore = hc;
        g_view = panel::compute(items, g_types, q, itemTypeLabel);

        g_viewKey = cur;
        g_viewVersion = g_snapVersion;
        g_viewValid = true;
    }

    ImGui::SameLine(0.0f, 24.0f);
    ImGui::TextDisabled("匹配 %zu / %zu", g_view.size(), g_modeCount);
    ImGui::Separator();

    // 结果列表 + 详情：重建期间同样锁定（不能取回、不能切换固定）
    if (busy) ImGui::BeginDisabled();

    const ItemRecord* sel = nullptr;
    for (const auto& row : g_view)
        if ((int)row.it->id == g_selected) sel = row.it;
    if (!sel && !g_view.empty()) {
        sel = g_view.front().it;
        g_selected = (int)sel->id;
    }

    // ---- 固定件：从**全部库存**里找（即使被当前搜索过滤掉，对比参照也要保留在栏里）
    const ItemRecord* pinned = nullptr;
    if (g_pinned > 0) {
        for (const auto& it : items)
            if ((int)it.id == g_pinned && it.hardcore == hc) pinned = &it;
        if (!pinned) {   // 条目已删除或不在当前模式 → 清掉固定状态
            g_pinned = -1;
            g_pinnedSide = -1;
        }
    }
    if (pinned && g_pinnedSide < 0) g_pinnedSide = 0;

    // 左：结果列表
    ImGui::BeginChild("list", ImVec2(420, -34), true);
    if (g_view.empty()) {
        ImGui::TextDisabled(g_modeCount == 0 ? "（本模式还没有装备）把装备拖进共享仓库最后一页试试"
                                             : "（没有匹配的装备）");
    } else {
        for (const auto& row : g_view) {
            const ItemRecord* it = row.it;
            ImGui::PushID((int)it->id);
            const char* label = row.label.c_str();
            std::string pinnedLabel;
            if (g_pinned == (int)it->id) {
                pinnedLabel = panel::itemLabel(*it, true);
                label = pinnedLabel.c_str();
            }
            ImGui::PushStyleColor(ImGuiCol_Text, colorForClass(row.rarityClass));
            if (ImGui::Selectable(label, g_selected == (int)it->id)) {
                // 点中的是固定件 → 忽略（不会取消固定、也不切换另一栏）
                if (g_pinned != (int)it->id) g_selected = (int)it->id;
            }
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", label);
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::SameLine();

    // 右：详情。只有"固定件与当前选中不是同一件"时才分两栏——
    // 否则同一件装备会被显示两遍（且两个勾选框都像是"已固定"）。
    const ItemRecord* single = sel ? sel : pinned;
    const bool compare = pinned && single && (pinned->id != single->id);
    if (compare) {
        const float half =
            (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        const ItemRecord* leftIt = (g_pinnedSide == 0) ? pinned : sel;
        const ItemRecord* rightIt = (g_pinnedSide == 0) ? sel : pinned;
        ImGui::BeginChild("detailL", ImVec2(half, -34), true);
        drawDetailPane(leftIt, 0);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("detailR", ImVec2(0, -34), true);
        drawDetailPane(rightIt, 1);
        ImGui::EndChild();
    } else {
        ImGui::BeginChild("detail", ImVec2(0, -34), true);
        // 单栏时把 side 传固定件所在侧，勾选框状态才正确
        drawDetailPane(single, (pinned && g_pinnedSide >= 0) ? g_pinnedSide : 0);
        ImGui::EndChild();
    }
    if (busy) ImGui::EndDisabled();
    ImGui::End();
}


}  // namespace overlay
}  // namespace gdia
