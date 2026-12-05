// 面板：纯绘制 + 本地视图状态（筛选条件、选中、固定）。
// 业务规则（筛选/排序/标签）在 core/panel_model；这里只把 PanelView 画出来。
#include "ui/panel.h"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

#include "imgui.h"

#include "core/library.h"
#include "core/panel_model.h"
#include "core/query.h"
#include "core/store_port.h"
#include "core/text.h"
#include "gdia.h"
#include "platform/arz.h"
#include "platform/icons.h"
#include "ui/ime.h"

namespace gdia {
namespace overlay {

// 面板自己的视图状态：选中/固定（只影响显示，不影响库存）
static int g_selected = -1;   // 当前选中的物品 id
static int g_pinned = -1;     // 被固定的物品 id；<=0 表示没有
static int g_pinnedSide = -1; // 固定件所在栏：0=左 1=右

static ImVec4 spanColor(const text::Color* color, const ImVec4& base) {
    return color ? ImVec4(color->r, color->g, color->b, base.w) : base;
}

static void drawGameText(const std::string& raw, const ImVec4& base) {
    if (raw.find_first_of("^&{}\r\n") == std::string::npos) {
        ImGui::PushStyleColor(ImGuiCol_Text, base);
        ImGui::TextWrapped("%s", raw.c_str());
        ImGui::PopStyleColor();
        return;
    }

    text::GameText gameText(raw);
    bool startOfLine = true;
    while (const auto span = gameText.next()) {
        if (span.text == "\n") {
            if (startOfLine) ImGui::NewLine();
            startOfLine = true;
            continue;
        }
        if (!startOfLine) ImGui::SameLine(0.0f, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, spanColor(span.color, base));
        ImGui::TextUnformatted(span.text.data(), span.text.data() + span.text.size());
        ImGui::PopStyleColor();
        startOfLine = false;
    }
    if (startOfLine) ImGui::NewLine();
}

// Selectable 保留整行点击和高亮，名称由绘制列表覆盖到原位置。
static void drawListText(const std::string& raw, const ImVec4& base, ImVec2 pos) {
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    const float startX = pos.x;
    text::GameText gameText(raw);
    while (const auto span = gameText.next()) {
        if (span.text == "\n") {
            pos.x = startX;
            pos.y += ImGui::GetTextLineHeight();
            continue;
        }
        const char* begin = span.text.data();
        const char* end = begin + span.text.size();
        drawList->AddText(pos, ImGui::GetColorU32(spanColor(span.color, base)), begin, end);
        pos.x += ImGui::CalcTextSize(begin, end).x;
    }
}

// GAME::GameTextClass 对应游戏 DBR 的基础字体颜色。
static ImVec4 colorForClass(uint32_t cls) {
    const auto* color = arz::textStyleColor(cls);
    return color ? ImVec4(color->r, color->g, color->b, color->a) : ImGui::GetStyleColorVec4(ImGuiCol_Text);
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
static constexpr uint64_t kDeleteDebounceMs = 200;
static uint64_t g_deleteEnabledAt = 0;  // 所有详情栏共用，切换装备时仍然生效

// 一栏装备详情：固定、取回、删除 + 图标 + 逐行文本
static void drawDetailPane(const ItemRecord* it, int side, bool deleteBlocked) {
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
    if (ImGui::Button(returnLabel, ImVec2(144, 0)))
        requestInsert(it->id);
    ImGui::EndDisabled();
    const float returnRight = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (pickupLocked) ImGui::SetTooltip("请先核对地面拾取的装备归属。");
        else if (requested) ImGui::SetTooltip("已发起取回。完成回填后自动从列表移除。仓库满时请先整理空间。");
    }

    const char* deleteLabel = "删除";
    const ImGuiStyle& style = ImGui::GetStyle();
    const float deleteWidth = ImGui::CalcTextSize(deleteLabel).x + 2.0f * style.FramePadding.x;
    const float deleteX = ImGui::GetWindowContentRegionMax().x - deleteWidth;
    if (deleteX >= returnRight + style.ItemSpacing.x)
        ImGui::SameLine(deleteX);
    else
        ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), deleteX));
    ImGui::PushID((int)it->id);
    const uint64_t now = GetTickCount64();
    ImGui::BeginDisabled(deleteBlocked || requested || pickupLocked || now < g_deleteEnabledAt);
    if (ImGui::Button(deleteLabel)) {
        g_deleteEnabledAt = now + kDeleteDebounceMs;
        requestDelete(it->id);
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("永久从 GDIB 删除这件装备。");
    ImGui::PopID();
    ImGui::Separator();

    uint32_t iw = 0, ih = 0, ow = 0, oh = 0;
    ID3D11ShaderResourceView* iconSrv = icons::srvOf(*it, &iw, &ih);
    ID3D11ShaderResourceView* ovlSrv = icons::srvOverlayOf(*it, &ow, &oh);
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
// ---------------------------------------------------------------- 面板 SQLite 异步查询与分页缓存
// 装备列表筛选/排序全部由后台只读 SQLite 线程执行（不常驻 1500 万行文本、渲染线程 0 阻塞）：
//   条件/版本变化 → 通知后台线程（必要时 sqlite3_interrupt 打断旧查）→ 返回有序匹配 id 列表
//   可视区列表 → ImGuiListClipper + 256 行滑动窗口页缓存（每帧只画可见 ~25 行）
//   右侧详情栏 → 选中 + 固定最多 2 槽按 id 点查 item_detail（< 0.1ms）

static std::vector<std::string> g_types;        // 当前模式下的中文装备类型
static int g_typesMode = -1;                    // 类型表对应的模式（0=普通 1=专家）
static size_t g_modeCount = 0;                  // 当前模式的件数
static uint64_t g_lastDataVersion = 0;
static bool g_nonAvailLoaded = false;
static std::unordered_set<uint32_t> g_nonAvailIds;   // 本次会话 Queued / Returned 的装备 id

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
    bool textOnlyChanged(const FilterKey& o) const {
        return lmin == o.lmin && lmax == o.lmax && type == o.type && sort == o.sort && hc == o.hc &&
               socketedOnly == o.socketedOnly && ascendedOnly == o.ascendedOnly && pinnedId == o.pinnedId &&
               memcmp(rar, o.rar, sizeof(rar)) == 0 &&
               (smin != o.smin || smax != o.smax || memcmp(search, o.search, sizeof(search)) != 0 ||
                memcmp(stat, o.stat, sizeof(stat)) != 0);
    }
};

struct QueryWorkerState {
    std::mutex mu;
    std::condition_variable cv;
    bool started = false;
    uint64_t reqSeq = 0;
    uint64_t reqVer = 0;
    bool reqNeedTypes = false;
    DescQueryParams reqParams;

    uint64_t doneSeq = 0;
    uint64_t doneVer = 0;
    bool hasDone = false;
    bool doneHasTypes = false;
    int doneMode = -1;
    size_t doneModeCount = 0;
    double doneMs = 0.0;
    std::vector<std::string> doneTypes;
    std::vector<uint32_t> doneIds;
};
static QueryWorkerState g_qWorker;

static void ensureQueryWorkerStarted() {
    std::lock_guard<std::mutex> lk(g_qWorker.mu);
    if (g_qWorker.started) return;
    g_qWorker.started = true;
    std::thread([]() {
        uint64_t lastRunSeq = 0;
        for (;;) {
            uint64_t seq = 0;
            uint64_t ver = 0;
            bool needTypes = false;
            DescQueryParams params;
            {
                std::unique_lock<std::mutex> ul(g_qWorker.mu);
                g_qWorker.cv.wait(ul, [&]() { return g_qWorker.reqSeq != lastRunSeq; });
                seq = g_qWorker.reqSeq;
                ver = g_qWorker.reqVer;
                needTypes = g_qWorker.reqNeedTypes;
                params = g_qWorker.reqParams;
            }
            lastRunSeq = seq;
            const auto started = PerfClock::now();
            std::vector<std::string> types;
            size_t typesModeCount = 0;
            bool gotTypes = false;
            if (needTypes) gotTypes = descListTypes(params.hardcore, types, &typesModeCount);

            DescQueryIdsResult res;
            const bool ok = descQueryIds(params, res);
            if (!ok && res.interrupted) continue;   // 已被更新请求打断，立刻切下一轮

            const double ms = perfMs(PerfClock::now() - started);
            std::lock_guard<std::mutex> lk(g_qWorker.mu);
            if (seq != g_qWorker.reqSeq) continue;  // 已有更新请求排队，丢弃过时结果
            g_qWorker.doneSeq = seq;
            g_qWorker.doneVer = ver;
            g_qWorker.hasDone = true;
            g_qWorker.doneHasTypes = gotTypes;
            g_qWorker.doneMode = params.hardcore ? 1 : 0;
            g_qWorker.doneModeCount = ok ? res.modeCount : typesModeCount;
            g_qWorker.doneMs = ms;
            if (gotTypes) g_qWorker.doneTypes = std::move(types);
            if (ok) g_qWorker.doneIds = std::move(res.ids);
            else g_qWorker.doneIds.clear();
        }
    }).detach();
}

static void submitSqlQuery(const DescQueryParams& params, uint64_t ver, bool needTypes, uint64_t& outSeq) {
    ensureQueryWorkerStarted();
    {
        std::lock_guard<std::mutex> lk(g_qWorker.mu);
        outSeq = ++g_qWorker.reqSeq;
        g_qWorker.reqVer = ver;
        g_qWorker.reqNeedTypes = needTypes;
        g_qWorker.reqParams = params;
    }
    descInterruptQuery();   // 若后台正跑慢查询，立刻中断切到新条件
    g_qWorker.cv.notify_one();
}

// 面板侧查询与渲染缓存
static FilterKey g_lastFilter = {};
static bool g_hasLastFilter = false;
static bool g_debouncePending = false;
static uint64_t g_debounceDueMs = 0;
static uint64_t g_submittedSeq = 0;
static uint64_t g_appliedSeq = 0;
static uint64_t g_appliedVer = 0;
static std::vector<uint32_t> g_matchedIds;
static bool g_selectedInMatches = false;

// 列表滑动窗口页缓存（256 行）
struct ListPageCache {
    uint64_t seq = 0;
    uint64_t ver = 0;
    size_t startIdx = 0;
    std::vector<DescQueryRow> rows;
};
static ListPageCache g_pageCache;

static void invalidatePageCache() {
    g_pageCache.seq = 0;
    g_pageCache.ver = 0;
    g_pageCache.startIdx = 0;
    g_pageCache.rows.clear();
}

static const DescQueryRow* getListRow(size_t index, uint64_t seq, uint64_t ver, bool allowDbFetch) {
    if (index >= g_matchedIds.size()) return nullptr;
    if (g_pageCache.seq != seq || g_pageCache.ver != ver ||
        index < g_pageCache.startIdx || index >= g_pageCache.startIdx + g_pageCache.rows.size()) {
        if (!allowDbFetch) return nullptr;
        constexpr size_t kWindowSize = 256;
        const size_t start = (index > 64) ? (index - 64) : 0;
        const size_t end = std::min(g_matchedIds.size(), start + kWindowSize);
        std::vector<uint32_t> slice(g_matchedIds.begin() + start, g_matchedIds.begin() + end);
        g_pageCache.rows.clear();
        descFetchRows(slice, g_pageCache.rows);
        g_pageCache.seq = seq;
        g_pageCache.ver = ver;
        g_pageCache.startIdx = start;
    }
    const size_t offset = index - g_pageCache.startIdx;
    return (offset < g_pageCache.rows.size()) ? &g_pageCache.rows[offset] : nullptr;
}

// 详情栏 2 槽缓存（0=选中，1=固定）
struct DetailSlot {
    uint32_t id = 0;
    uint64_t ver = 0;
    bool valid = false;
    ItemRecord record;
};
static DetailSlot g_detailSlots[2];

static void invalidateDetailSlots() {
    g_detailSlots[0].valid = false;
    g_detailSlots[1].valid = false;
}

static const ItemRecord* loadDetailSlot(int slotIdx, uint32_t id, uint64_t ver, bool hardcore) {
    if (id == 0) return nullptr;
    DetailSlot& slot = g_detailSlots[slotIdx];
    if (slot.valid && slot.id == id && slot.ver == ver) {
        return (slot.record.hardcore == hardcore) ? &slot.record : nullptr;
    }
    ItemRecord rec;
    if (!lib::read(id, rec, false) || rec.hardcore != hardcore) {
        slot.valid = false;
        return nullptr;
    }
    descLoadLines(id, rec.lines);
    slot.id = id;
    slot.ver = ver;
    slot.record = std::move(rec);
    slot.valid = true;
    return &slot.record;
}

static std::string buildRowLabel(const DescQueryRow& row, bool pinned, bool nonAvailable) {
    std::string label;
    label.reserve(row.name.size() + 36);
    if (pinned) label += "[已固定] ";
    if (nonAvailable) label += "[已取回] ";
    char levelBuf[24];
    snprintf(levelBuf, sizeof(levelBuf), "Lv%-3u ", row.level);
    label += levelBuf;
    label += row.name;
    return label;
}

static void drawStoreConflict(bool busy) {
    const StoreConflictView conflict = storeConflictView();
    if (!conflict.active) return;

    ImGui::SameLine(0.0f, 16.0f);
    ImGui::BeginDisabled(busy || conflict.pending);
    if (ImGui::Button(conflict.pending ? "正在处理冲突..." : "处理存档冲突"))
        ImGui::OpenPopup("存档冲突处理");
    ImGui::EndDisabled();
    if (conflict.failed)
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.40f, 1.0f), "处理存档冲突失败，请检查日志或云存档状态。");

    if (ImGui::BeginPopup("存档冲突处理")) {
        ImGui::TextUnformatted("主存档（items.gsv）与预写日志（items.wal）不匹配，可能由多端云同步冲突或手工替换文件引起。");
        ImGui::TextUnformatted("已只读载入主存档并保留本机备份；执行恢复前会自动另存 *.conflict 备份。");
        ImGui::Text("冲突 WAL 包含：可抢救新增装备 %zu 件，待忽略删除记录 %zu 条。",
                    conflict.addCount, conflict.removeCount);
        ImGui::Separator();
        ImGui::BeginDisabled(busy || conflict.pending);
        if (ImGui::Button("抢救 WAL 新增装备并恢复使用（推荐）")) {
            requestStoreConflictResolution(true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("仅保留主存档，放弃冲突 WAL")) {
            requestStoreConflictResolution(false);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::EndPopup();
    }
}

static void drawStoreRescue(bool busy) {
    const StoreRescueView rescue = storeRescueView();
    if (!rescue.active) return;

    ImGui::SameLine(0.0f, 16.0f);
    ImGui::BeginDisabled(busy || rescue.pending);
    if (ImGui::Button(rescue.pending ? "正在发布抢救结果..." : "确认抢救结果"))
        ImGui::OpenPopup("存档损坏抢救确认");
    ImGui::EndDisabled();
    if (rescue.failed)
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.40f, 1.0f), "发布抢救结果失败，请检查日志或云存档状态。");

    if (ImGui::BeginPopup("存档损坏抢救确认")) {
        ImGui::TextUnformatted("检测到主存档（items.gsv）存在未能自动补齐的损坏，当前以只读模式展示抢救结果。");
        ImGui::Text("已抢救完好装备 %zu 件，隔离损坏位置 %d 处%s。",
                    rescue.rescuedCount, rescue.damagedFrames,
                    rescue.anchorUnverified ? "（文件头尾锚点未通过校验）" : "");
        ImGui::TextUnformatted("确认发布前会自动留存 *.corrupt 诊断副本；确认后将生成新一代主存档并恢复可写。");
        ImGui::Separator();
        ImGui::BeginDisabled(busy || rescue.pending);
        if (ImGui::Button("确认以此抢救结果发布新主存档")) {
            requestStoreRescueConfirm();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("取消（继续保持只读）")) ImGui::CloseCurrentPopup();
        ImGui::EndDisabled();
        ImGui::EndPopup();
    }
}

static void drawStoreLegacyGuard(bool busy) {
    const StoreLegacyGuardView guard = storeLegacyGuardView();
    if (!guard.active) return;

    const char* title = guard.kind == LegacyGuardKind::TombstoneMissing
                            ? "旧版 GDIA 云存档保护标记缺失（当前 GDIB 装备库完好）"
                            : "检测到旧版 GDIA 云存档发生变更（当前 GDIB 装备库完好）";
    ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.35f, 1.0f), "%s", title);
    ImGui::SameLine(0.0f, 16.0f);
    ImGui::BeginDisabled(busy || guard.pending);
    if (ImGui::Button(guard.pending ? "正在重锁旧云档..." : "核对并重锁旧云档"))
        ImGui::OpenPopup("旧版 GDIA 云档核对");
    ImGui::EndDisabled();
    if (guard.failed)
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.40f, 1.0f), "重锁失败或旧云档再次变化，请重新核对（见 gdib.log）。");

    if (ImGui::BeginPopup("旧版 GDIA 云档核对")) {
        ImGui::TextUnformatted("当前 GDIB 正式装备库（gdib/items.gsv）完全未受影响。");
        ImGui::TextUnformatted("旧版 GDIA 云存档（gdia/items.gsv）缺少保护墓碑或已被旧版客户端改写。");
        ImGui::TextUnformatted("请先退出其他电脑上的旧版 GDIA 并将其升级到 GDIB，再执行重锁。");
        if (guard.kind == LegacyGuardKind::LegacyChanged) {
            ImGui::Text("与当前 GDIB 库对比：旧档多出 %zu 件，缺少 %zu 件。", guard.addedCount, guard.missingCount);
        }
        if (!guard.backupPath.empty()) {
            ImGui::TextWrapped("已自动保全旧档副本：%s", guard.backupPath.c_str());
        }
        ImGui::Separator();
        ImGui::BeginDisabled(busy || guard.pending);
        if (ImGui::Button("确认已核对，重新写入 GDIB 保护墓碑")) {
            requestStoreLegacyRelock();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("稍后处理")) ImGui::CloseCurrentPopup();
        ImGui::EndDisabled();
        ImGui::EndPopup();
    }
}

static void drawGroundPickup(bool busy, bool libraryFull) {
    const PickupState state = groundPickupState();
    const bool available = groundPickupAvailable();
    const bool writable = !storeIssue();
    bool enabled = groundPickupEnabled();
    ImGui::BeginDisabled(!available || !writable || busy || state != PickupState::Ready);
    if (ImGui::Checkbox("捡起装备时自动存入 GDIB", &enabled)) setGroundPickupEnabled(enabled);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(available ? "单人游戏中，从地面成功拾取的未绑定装备自动入库。每次启动默认关闭。"
                                    : "当前游戏的地面拾取接口不可用。");
    }
    if (enabled && libraryFull) {
        ImGui::SameLine(0.0f, 16.0f);
        ImGui::TextColored(ImVec4(1.0f, 0.30f, 0.30f, 1.0f), "（装备数量已达到上限，暂停自动存入）");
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
        ImGui::TextDisabled("地面拾取的恢复文件无法读取。文件已保留，详情见 gdib.log。");
        break;
    case PickupState::Review:
        ImGui::SameLine(0.0f, 20.0f);
        ImGui::BeginDisabled(!writable || busy);
        if (ImGui::Button("核对上次拾取")) ImGui::OpenPopup("地面拾取待核对");
        ImGui::EndDisabled();
        break;
    }
    if (ImGui::BeginPopup("地面拾取待核对")) {
        ImGui::TextUnformatted("请根据 gdib.log 核对对应装备是否仍在原角色的背包或装备栏。");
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
    const uint64_t curVer = dataVersion();
    const bool hc = g_hardcore != 0;   // 普通 / 专家（HC）库存互不可见
    const int modeKey = hc ? 1 : 0;
    const bool busy = refreshBusy();   // 重建中：功能区整体禁用，只留进度条
    const char* issue = storeIssue();
    const DeleteStatus deletion = deleteStatus();
    const bool deleteBlocked = issue || deletion == DeleteStatus::Pending;

    const bool versionChanged = !g_nonAvailLoaded || curVer != g_lastDataVersion;
    if (versionChanged) {
        g_lastDataVersion = curVer;
        g_nonAvailLoaded = true;
        g_nonAvailIds.clear();
        for (uint32_t id : lib::nonAvailableIds()) g_nonAvailIds.insert(id);
        invalidatePageCache();
        invalidateDetailSlots();
        // 首次打开或版本变更时，立刻先用 O(N) 轻量计数更新模式件数，避免首帧闪 0
        size_t nNorm = 0, nHard = 0;
        lib::countByMode(nNorm, nHard);
        g_modeCount = hc ? nHard : nNorm;
    }

    // 拉取后台 SQLite 查询线程的最新完成结果（仅交换指针，耗时 < 0.05ms）
    {
        std::lock_guard<std::mutex> lk(g_qWorker.mu);
        if (g_qWorker.hasDone && g_qWorker.doneSeq != g_appliedSeq) {
            g_appliedSeq = g_qWorker.doneSeq;
            g_appliedVer = g_qWorker.doneVer;
            if (g_qWorker.doneHasTypes) {
                g_types = std::move(g_qWorker.doneTypes);
                g_typesMode = g_qWorker.doneMode;
            }
            g_modeCount = g_qWorker.doneModeCount;
            g_matchedIds = std::move(g_qWorker.doneIds);
            g_qWorker.hasDone = false;
            invalidatePageCache();

            g_selectedInMatches = false;
            if (g_selected > 0) {
                const uint32_t target = static_cast<uint32_t>(g_selected);
                for (uint32_t id : g_matchedIds) {
                    if (id == target) {
                        g_selectedInMatches = true;
                        break;
                    }
                }
            }
            if (!g_selectedInMatches && !g_matchedIds.empty()) {
                g_selected = static_cast<int>(g_matchedIds.front());
                g_selectedInMatches = true;
            }
            if (g_qWorker.doneMs >= 8.0 || versionChanged) {
                logf("PERF UI SQLite查询 v=%llu seq=%llu 匹配=%zu/%zu 用时=%.3fms",
                     (unsigned long long)g_appliedVer, (unsigned long long)g_appliedSeq,
                     g_matchedIds.size(), g_modeCount, g_qWorker.doneMs);
            }
        }
    }

    // 固定全屏：不要标题栏（不能拖动）、不可移动/缩放/折叠
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize, ImGuiCond_Always);
    ImGui::Begin("恐怖黎明装备盒子 (GDIB)", visible,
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

    const size_t totalCount = lib::count();
    const size_t maxCount = libraryMaxItems();
    const bool libraryFull = totalCount >= maxCount;
    const ImVec4 statusColor = libraryFull ? ImVec4(1.0f, 0.30f, 0.30f, 1.0f)
                                           : ImVec4(0.5f, 1.0f, 0.5f, 1.0f);
    if (totalCount == g_modeCount) {
        ImGui::TextColored(statusColor, "%s · 库存 %zu/%zu 件 · 本次取回 %ld 件",
                           hc ? "专家模式（HC）" : "普通模式", g_modeCount, maxCount, g_returned);
    } else {
        ImGui::TextColored(statusColor, "%s · 库存 %zu 件（总 %zu/%zu） · 本次取回 %ld 件",
                           hc ? "专家模式（HC）" : "普通模式", g_modeCount, totalCount, maxCount, g_returned);
    }
    if (refreshFailed() > 0) {
        ImGui::SameLine(0.0f, 16.0f);
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.40f, 1.0f), "上次重建 %ld 件失败（见 gdib.log）",
                           refreshFailed());
    }
    ImGui::SameLine(0.0f, 20.0f);
    ImGui::TextDisabled("引擎%s · 收货页 = 最后一页 · 取回后打开共享仓库，装备放入倒数第二页（只有一页就是这一页）",
                        g_engine ? "就绪" : "等待中");
    {
        const char* kQqGroup = "官方QQ群 992769284";
        const float prevRight = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
        const float qqWidth = ImGui::CalcTextSize(kQqGroup).x;
        const float qqX = ImGui::GetWindowContentRegionMax().x - qqWidth;
        if (qqX >= prevRight + ImGui::GetStyle().ItemSpacing.x)
            ImGui::SameLine(qqX);
        else
            ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), qqX));
        ImGui::TextUnformatted(kQqGroup);
    }
    if (libraryFull) {
        ImGui::TextColored(ImVec4(1.0f, 0.30f, 0.30f, 1.0f),
                           "装备数量已达到上限（%zu 件），已停止仓库末页与地面拾取自动存入，请先取回或删除部分装备后再继续存入。",
                           maxCount);
    }
    if (issue) {
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.40f, 1.0f), "%s", issue);
        drawStoreConflict(busy);
        drawStoreRescue(busy);
    }
    drawStoreLegacyGuard(busy);
    if (deletion == DeleteStatus::Failed)
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.40f, 1.0f), "删除装备失败，详情见 gdib.log。");
    drawGroundPickup(busy, libraryFull);
    ImGui::Separator();

    // 第 1 行：关键词 + 等级区间 + 排序 + 清除（重建期间整行禁用）
    if (busy) ImGui::BeginDisabled();
    ImGui::SetNextItemWidth(480.0f);
    ImGui::InputTextWithHint("##search", "关键词（空格分词，需全部命中：名称/词缀/属性/路径）", g_search,
                             sizeof(g_search));
    ImGui::SameLine();
    ImGui::TextUnformatted("等级");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f);
    ImGui::InputInt("##lmin", &g_levelMin, 0, 0);
    ImGui::SameLine();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f);
    ImGui::InputInt("##lmax", &g_levelMax, 0, 0);
    ImGui::SameLine(0.0f, 20.0f);
    ImGui::TextUnformatted("排序");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(170.0f);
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
        const float prevRight = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
        const float gap = ImGui::GetStyle().ItemSpacing.x;
        if (busy) {
            const float w = 360.0f;
            const long total = refreshTotal();
            const long done = refreshDone();
            char label[64];
            if (refreshWriting()) {
                snprintf(label, sizeof(label), "正在写入缓存数据库...");
            } else {
                snprintf(label, sizeof(label), "重建中 %ld/%ld", done, total);
            }
            const float barX = rightEdge - w;
            if (barX >= prevRight + gap)
                ImGui::SameLine(barX);
            else
                ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), barX));
            const float progress = refreshWriting() ? 1.0f : (total > 0 ? (float)done / (float)total : 0.0f);
            ImGui::ProgressBar(progress, ImVec2(w, 0.0f), label);
        } else {
            const char* kBtn = "刷新缓存";
            const float btnW = ImGui::CalcTextSize(kBtn).x + ImGui::GetStyle().FramePadding.x * 2.0f;
            const char* kHint = "游戏数据已更新";
            const bool showHint = dataChanged();
            const float hintW = showHint ? (ImGui::CalcTextSize(kHint).x + 16.0f) : 0.0f;
            const float blockX = rightEdge - btnW - hintW;
            if (blockX >= prevRight + gap)
                ImGui::SameLine(blockX);
            else
                ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), blockX));
            if (showHint) {
                ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.25f, 1.0f), "%s", kHint);
                ImGui::SameLine(rightEdge - btnW);
            }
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
    ImGui::SetNextItemWidth(210.0f);
    if (g_typeFilter >= (int)typeLabels.size()) g_typeFilter = 0;
    ImGui::Combo("##type", &g_typeFilter, typeLabels.data(), (int)typeLabels.size());
    ImGui::SameLine(0.0f, 24.0f);
    ImGui::Checkbox("镶嵌", &g_socketedOnly);
    ImGui::SameLine();
    ImGui::Checkbox("飞升", &g_ascendedOnly);

    // 第 3 行：属性数值门槛
    ImGui::TextUnformatted("属性含");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(225.0f);
    ImGui::InputTextWithHint("##stat", "如 物理伤害", g_statName, sizeof(g_statName));
    ImGui::SameLine();
    ImGui::TextUnformatted("数值");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.0f);
    if (ImGui::InputTextWithHint("##statmin", "下限", g_statMinText, sizeof(g_statMinText),
                                 ImGuiInputTextFlags_CharsDecimal))
        g_statMin = g_statMinText[0] ? atoi(g_statMinText) : kStatMinDefault;
    ImGui::SameLine();
    ImGui::TextUnformatted("~");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.0f);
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

    // 筛选条件：任何一项或数据版本变化时交由后台 SQLite 只读线程执行
    if (g_typesMode != modeKey) g_typeFilter = 0;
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

    const uint64_t nowMs = GetTickCount64();
    const bool filterChanged = !g_hasLastFilter || !(cur == g_lastFilter);
    if (!busy && (versionChanged || filterChanged)) {
        const bool textOnly = !versionChanged && g_hasLastFilter && cur.textOnlyChanged(g_lastFilter);
        g_lastFilter = cur;
        g_hasLastFilter = true;
        if (textOnly) {
            g_debouncePending = true;
            g_debounceDueMs = nowMs + 120;   // 连续打字 120ms 防抖，并立刻中断旧慢查询
            descInterruptQuery();
        } else {
            g_debouncePending = false;
            DescQueryParams params;
            params.search = g_search;
            params.statName = g_statName;
            params.statMin = g_statMin;
            params.statMax = g_statMax;
            if (g_typeFilter > 0 && static_cast<size_t>(g_typeFilter) <= g_types.size())
                params.typeLabel = g_types[static_cast<size_t>(g_typeFilter) - 1];
            for (int i = 0; i < 5; ++i) params.rar[i] = g_rar[i];
            params.socketedOnly = cur.socketedOnly;
            params.ascendedOnly = cur.ascendedOnly;
            params.pinnedId = cur.pinnedId;
            params.levelMin = g_levelMin;
            params.levelMax = g_levelMax;
            params.hardcore = hc;
            params.sort = g_sort;
            const bool needTypes = versionChanged || (g_typesMode != modeKey);
            submitSqlQuery(params, curVer, needTypes, g_submittedSeq);
        }
    } else if (!busy && g_debouncePending && nowMs >= g_debounceDueMs) {
        g_debouncePending = false;
        DescQueryParams params;
        params.search = g_search;
        params.statName = g_statName;
        params.statMin = g_statMin;
        params.statMax = g_statMax;
        if (g_typeFilter > 0 && static_cast<size_t>(g_typeFilter) <= g_types.size())
            params.typeLabel = g_types[static_cast<size_t>(g_typeFilter) - 1];
        for (int i = 0; i < 5; ++i) params.rar[i] = g_rar[i];
        params.socketedOnly = cur.socketedOnly;
        params.ascendedOnly = cur.ascendedOnly;
        params.pinnedId = cur.pinnedId;
        params.levelMin = g_levelMin;
        params.levelMax = g_levelMax;
        params.hardcore = hc;
        params.sort = g_sort;
        submitSqlQuery(params, curVer, g_typesMode != modeKey, g_submittedSeq);
    }

    const bool querying = !busy && (g_debouncePending || g_submittedSeq != g_appliedSeq);
    ImGui::SameLine(0.0f, 24.0f);
    if (querying)
        ImGui::TextDisabled("匹配 %zu / %zu（查询中...）", g_matchedIds.size(), g_modeCount);
    else
        ImGui::TextDisabled("匹配 %zu / %zu", g_matchedIds.size(), g_modeCount);
    ImGui::Separator();

    // 结果列表 + 详情：重建期间同样锁定
    if (busy) ImGui::BeginDisabled();

    // 选中件与固定件：各自只按 id 点查一次 item_detail（< 0.1ms），内存无需常驻全部属性行
    const uint32_t selId = (g_selected > 0 && g_selectedInMatches) ? static_cast<uint32_t>(g_selected) : 0;
    const ItemRecord* sel = (!busy && selId) ? loadDetailSlot(0, selId, curVer, hc) : nullptr;
    if (busy && g_detailSlots[0].valid && g_detailSlots[0].id == selId) sel = &g_detailSlots[0].record;

    const ItemRecord* pinned = nullptr;
    if (g_pinned > 0) {
        const uint32_t targetId = static_cast<uint32_t>(g_pinned);
        pinned = busy ? ((g_detailSlots[1].valid && g_detailSlots[1].id == targetId) ? &g_detailSlots[1].record : nullptr)
                      : loadDetailSlot(1, targetId, curVer, hc);
        if (!busy && !pinned) {   // 条目已删除或不在当前模式 → 清掉固定状态
            g_pinned = -1;
            g_pinnedSide = -1;
        }
    }
    if (pinned && g_pinnedSide < 0) g_pinnedSide = 0;

    // 左：结果列表（ImGuiListClipper 虚拟滚动 + 256 行页缓存，50 万件每帧也只画 ~25 行）
    const float imeBarH = ime::barHeight();
    const float childH = -(imeBarH + ImGui::GetStyle().ItemSpacing.y);
    const float listWidth = std::clamp(ImGui::GetContentRegionAvail().x * 0.30f, 420.0f, 630.0f);
    ImGui::BeginChild("list", ImVec2(listWidth, childH), true);
    if (g_matchedIds.empty()) {
        ImGui::TextDisabled(g_modeCount == 0 ? "（本模式还没有装备）把装备拖进共享仓库最后一页试试"
                                             : "（没有匹配的装备）");
    } else {
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(g_matchedIds.size()));
        while (clipper.Step()) {
            for (int rowIdx = clipper.DisplayStart; rowIdx < clipper.DisplayEnd; ++rowIdx) {
                const uint32_t id = g_matchedIds[static_cast<size_t>(rowIdx)];
                const DescQueryRow* row = getListRow(static_cast<size_t>(rowIdx), g_appliedSeq, g_appliedVer, !busy);
                ImGui::PushID(static_cast<int>(id));
                const bool isPinned = g_pinned == static_cast<int>(id);
                const ImVec2 labelPos = ImGui::GetCursorScreenPos();
                const float labelHeight = ImGui::GetTextLineHeight();
                if (ImGui::Selectable("##equipment", g_selected == static_cast<int>(id), 0, ImVec2(0.0f, labelHeight))) {
                    // 点中的是固定件 → 忽略（不会取消固定、也不切换另一栏）
                    if (!isPinned) {
                        g_selected = static_cast<int>(id);
                        g_selectedInMatches = true;
                    }
                }
                if (row && ImGui::IsItemVisible()) {
                    const bool nonAvail = g_nonAvailIds.find(id) != g_nonAvailIds.end();
                    const std::string label = buildRowLabel(*row, isPinned, nonAvail);
                    const ImVec4 base = colorForClass(row->rarityClass);
                    drawListText(label, base, labelPos);
                    if (ImGui::IsItemHovered() && ImGui::BeginTooltip()) {
                        drawGameText(label, base);
                        ImGui::EndTooltip();
                    }
                }
                ImGui::PopID();
            }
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
        ImGui::BeginChild("detailL", ImVec2(half, childH), true);
        drawDetailPane(leftIt, 0, deleteBlocked);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("detailR", ImVec2(0, childH), true);
        drawDetailPane(rightIt, 1, deleteBlocked);
        ImGui::EndChild();
    } else {
        ImGui::BeginChild("detail", ImVec2(0, childH), true);
        // 单栏时把 side 传固定件所在侧，勾选框状态才正确
        drawDetailPane(single, (pinned && g_pinnedSide >= 0) ? g_pinnedSide : 0, deleteBlocked);
        ImGui::EndChild();
    }
    if (busy) ImGui::EndDisabled();
    ime::drawBar(imeBarH);
    ImGui::End();
}


}  // namespace overlay
}  // namespace gdia
