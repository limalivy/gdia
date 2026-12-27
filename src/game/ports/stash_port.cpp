#include "game/ports/stash_port.h"

#include <atomic>
#include <cstring>

#include "gdia.h"
#include "game/api.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"
#include "platform/arz.h"

namespace gdia::game::ports {
namespace {

std::atomic<bool> g_replicaLayoutMismatch{false};
std::atomic<bool> g_displayTextLayoutMismatch{false};
std::atomic<bool> g_selfTestFailed{false};

struct StashSacksView {
    void* const* data = nullptr;
    size_t count = 0;
};

StashSacksView transferSacks(void* engine) {
    StashSacksView out{};
    const auto& a = game::api();
    if (!engine || !a.getPlayerTransfer) return out;
    const auto* vec = a.getPlayerTransfer(engine);
    if (!vec) return out;
    size_t n = 0;
    if (!vec->valid(64, n) || n == 0) return out;
    out.data = vec->begin;
    out.count = n;
    return out;
}

bool sameTextLines(const std::vector<TextLine>& a, const std::vector<TextLine>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].cls != b[i].cls || a[i].text != b[i].text) return false;
    }
    return true;
}

void latchSelfTestFailure(const char* reason) {
    const char* text = (reason && reason[0]) ? reason : "接口自检失败";
    if (!g_selfTestFailed.exchange(true, std::memory_order_acq_rel)) {
        logf("FATAL 进世界接口活体自检未通过（%s），仓库已自动切换为只读保护模式", text);
        overlay::showAlertToast(
            "检测到新版游戏接口不兼容",
            "装备结构或展示文本自检未通过，仓库已切换为只读保护模式（仍可浏览与搜索，请更新盒子）", 10000);
        notifyIncompatibleAlert(
            "GDIB 接口自检未通过（已切换只读）",
            "检测到当前游戏版本的装备结构或展示接口已变更，仓库已自动锁定只读以保护存档（请更新 GDIB，详情见 %TEMP%\\gdib.log）。");
    }
}

}  // namespace

bool replicaLayoutMismatch() {
    return g_replicaLayoutMismatch.load(std::memory_order_acquire);
}

void resetReplicaLayoutMismatchForTest() {
    g_replicaLayoutMismatch.store(false, std::memory_order_release);
}

bool displayTextLayoutMismatch() {
    return g_displayTextLayoutMismatch.load(std::memory_order_acquire);
}

void resetDisplayTextLayoutMismatchForTest() {
    g_displayTextLayoutMismatch.store(false, std::memory_order_release);
}

bool selfTestFailed() {
    return g_selfTestFailed.load(std::memory_order_acquire);
}

bool abiReadOnlyLock() {
    return replicaLayoutMismatch() || displayTextLayoutMismatch() || selfTestFailed();
}

void resetAbiGuardsForTest() {
    g_replicaLayoutMismatch.store(false, std::memory_order_release);
    g_displayTextLayoutMismatch.store(false, std::memory_order_release);
    g_selfTestFailed.store(false, std::memory_order_release);
}

size_t transferSackCount(void* engine) {
    return transferSacks(engine).count;
}

void* intakeSack(void* engine) {
    const StashSacksView v = transferSacks(engine);
    return (v.count > 0) ? v.data[v.count - 1] : nullptr;
}

void* returnTargetSack(void* engine, size_t* pageOut, size_t* pagesOut) {
    const StashSacksView v = transferSacks(engine);
    if (pageOut) *pageOut = 0;
    if (pagesOut) *pagesOut = v.count;
    if (v.count == 0) return nullptr;
    const size_t idx = (v.count == 1) ? 0 : (v.count - 2);
    if (pageOut) *pageOut = idx + 1;
    return v.data[idx];
}

void* findReturnPosition(void* engine, void* item, float outRect[4],
                         size_t* pageOut, size_t* pagesOut) {
    size_t targetPage = 0;
    void* sack = returnTargetSack(engine, &targetPage, pagesOut);
    if (pageOut) *pageOut = 0;
    if (!sack || !item) return nullptr;
    const auto& a = game::api();
    // checkReserved 必须传 false（与原版 InventorySack::AddItem 一致，避免取走末件后原位锁死）
    if (a.findNextPosition && a.findNextPosition(sack, item, outRect, false)) {
        if (pageOut) *pageOut = targetPage;
        return sack;
    }
    return nullptr;
}

bool readItemReplica(const void* item, ItemRecord& r) {
    const auto& a = game::api();
    if (!item || !a.getReplica || replicaLayoutMismatch()) return false;
    GuardedReplica guarded;
    Replica& rep = guarded.rep;
    a.getReplica(item, &rep);
    if (!guarded.canaryIntact()) {
        guarded.disarm();
        if (!g_replicaLayoutMismatch.exchange(true, std::memory_order_acq_rel)) {
            logf("FATAL 检测到游戏 ItemReplicaInfo 结构扩容（128B 尾部哨兵被覆写），已自动切换只读保护模式");
            overlay::showAlertToast("检测到新版游戏装备结构变化",
                                    "仓库已自动切换为只读保护模式（仍可浏览与搜索，请升级盒子）", 8000);
            notifyIncompatibleAlert(
                "GDIB 检测到装备结构变化（已切换只读）",
                "检测到游戏 ItemReplicaInfo 结构已扩容，仓库已自动锁定只读以保护存档（请更新 GDIB）。");
        }
        return false;
    }

    const bool strOk =
        tryReadMsvcString(rep.baseRecord, r.baseRecord) &&
        tryReadMsvcString(rep.prefixRecord, r.prefixRecord) &&
        tryReadMsvcString(rep.suffixRecord, r.suffixRecord) &&
        tryReadMsvcString(rep.modifierRecord, r.modifierRecord) &&
        tryReadMsvcString(rep.materiaRecord, r.materiaRecord) &&
        tryReadMsvcString(rep.relicBonus, r.relicBonus) &&
        tryReadMsvcString(rep.enchantmentRecord, r.enchantmentRecord) &&
        tryReadMsvcString(rep.transmuteRecord, r.transmuteRecord) &&
        tryReadMsvcString(rep.ascendant1, r.ascendant1) &&
        tryReadMsvcString(rep.ascendant2, r.ascendant2);
    if (!strOk) {
        guarded.disarm();
        if (!g_replicaLayoutMismatch.exchange(true, std::memory_order_acq_rel)) {
            logf("FATAL 检测到 ItemReplicaInfo 字段布局异常（字符串指针/容量校验失败），已自动切换只读保护模式");
            overlay::showAlertToast("检测到新版游戏装备结构异常",
                                    "仓库已自动切换为只读保护模式（仍可浏览与搜索，请升级盒子）", 8000);
            notifyIncompatibleAlert(
                "GDIB 检测到装备结构异常（已切换只读）",
                "检测到游戏 ItemReplicaInfo 字段布局不兼容，仓库已自动锁定只读以保护存档（请更新 GDIB）。");
        }
        return false;
    }
    if (r.baseRecord.empty()) return false;

    r.itemId = rep.id;
    r.level = a.getItemLevel ? a.getItemLevel(item) : 0;
    r.seed = rep.seed;
    r.relicSeed = rep.relicSeed;
    r.enchantmentLevel = rep.enchantmentLevel;
    r.enchantmentSeed = rep.enchantmentSeed;
    r.var1 = rep.var1;
    r.stackSize = rep.stackSize;
    // 与 tryBuildItemReplica 对称，保持既有 GSV / IAGD 的物理字段顺序。
    r.seedRerolls = rep.gameAffixRerolls;
    r.affixRerolls = rep.gameSeedRerolls;
    return true;
}

bool isItemSoulbound(const void* item) {
    const auto& a = game::api();
    return item && a.isSoulbound && a.isSoulbound(item);
}

bool canArchiveItem(const void* item) {
    const auto& a = game::api();
    if (!item || !a.isSoulbound || !a.getReplica) return false;
    if (abiReadOnlyLock() || !arz::isOpen()) return false;
    if (a.isSoulbound(item)) return false;
    ItemRecord probe;
    if (!readItemReplica(item, probe)) return false;
    if (probe.stackSize > 1) return false;
    if (arz::isSoulboundInDbr(probe.baseRecord)) return false;
    return arz::isEquipmentClass(arz::classOf(probe.baseRecord));
}

uint32_t readItemLevel(const void* item) {
    const auto& a = game::api();
    return (item && a.getItemLevel) ? a.getItemLevel(item) : 0;
}

bool verifyReconstructedItem(const void* item, const ItemRecord& expected) {
    if (expected.stackSize > 1) return false;
    ItemRecord actual;
    if (!readItemReplica(item, actual)) return false;
    return actual.stackSize <= 1 && actual.baseRecord == expected.baseRecord &&
           actual.prefixRecord == expected.prefixRecord &&
           actual.suffixRecord == expected.suffixRecord &&
           actual.modifierRecord == expected.modifierRecord &&
           actual.materiaRecord == expected.materiaRecord &&
           actual.relicBonus == expected.relicBonus &&
           actual.enchantmentRecord == expected.enchantmentRecord &&
           actual.transmuteRecord == expected.transmuteRecord &&
           actual.ascendant1 == expected.ascendant1 &&
           actual.ascendant2 == expected.ascendant2 &&
           actual.seed == expected.seed &&
           actual.relicSeed == expected.relicSeed &&
           actual.enchantmentLevel == expected.enchantmentLevel &&
           actual.enchantmentSeed == expected.enchantmentSeed &&
           actual.var1 == expected.var1 &&
           actual.seedRerolls == expected.seedRerolls &&
           actual.affixRerolls == expected.affixRerolls;
}

DisplayTextStatus fillDisplayText(void* engine, void* item, ItemRecord& r, bool quiet,
                                  MsvcGameTextVector* scratchVec) {
    void* character = mainPlayer(engine);
    if (!item || !character) {
        if (!quiet) logf("display-text: 没有角色/引擎，跳过");
        return DisplayTextStatus::Unavailable;
    }
    if (displayTextLayoutMismatch()) {
        if (!quiet) logf("display-text: 描述结构布局已锁存只读，跳过");
        return DisplayTextStatus::LayoutMismatch;
    }
    if (!game::hasCapability(abi::CapDisplayText)) {
        if (!quiet) logf("display-text: 展示文本能力已降级，跳过");
        return DisplayTextStatus::Unavailable;
    }
    const int slot = game::displayTextSlot();
    if (slot < 0) {
        if (!quiet) logf("display-text: 未解析到 GetUIDisplayText 主虚表槽位");
        return DisplayTextStatus::Unavailable;
    }
    void** vt = *static_cast<void***>(item);
    if (!vt || !isReadableMemoryRange(vt + slot, sizeof(void*)) || !vt[slot])
        return DisplayTextStatus::Unavailable;

    MsvcGameTextVector localVec = {};
    MsvcGameTextVector* vec = scratchVec ? scratchVec : &localVec;
    clearGameTextVector(*vec);

    reinterpret_cast<GetDisplayTextFn>(vt[slot])(item, character, vec, true);

    size_t n = 0;
    const bool rangeOk = vec->valid(4096, n) &&
                         (n == 0 || isReadableMemoryRange(vec->begin, n * sizeof(GameTextLineW)));
    if (!rangeOk) {
        // 向量跨度非法（疑似 GameTextLine 步长变化）：绝不调用 free，直接放弃释放并切只读保护
        *vec = {};
        if (!g_displayTextLayoutMismatch.exchange(true, std::memory_order_acq_rel)) {
            logf("FATAL 检测到 GameTextLine 布局异常（向量跨度非法），仓库已自动切换为只读保护模式");
            overlay::showAlertToast("检测到新版游戏描述结构变化",
                                    "仓库已自动切换为只读保护模式（仍可浏览与搜索，请升级盒子）", 8000);
            notifyIncompatibleAlert(
                "GDIB 检测到描述结构变化（已切换只读）",
                "检测到游戏 GameTextLine 展示结构已变更，仓库已自动锁定只读以保护存档（请更新 GDIB）。");
        }
        return DisplayTextStatus::LayoutMismatch;
    }
    if (n == 0) {
        if (scratchVec) clearGameTextVector(*vec);
        else freeGameTextVector(*vec);
        if (!quiet) logf("display-text: 游戏返回 0 行");
        return DisplayTextStatus::Ok;
    }
    const size_t limit = (n > 400) ? 400 : n;
    decltype(r.lines) parsed;
    parsed.reserve(limit);
    for (size_t i = 0; i < limit; ++i) {
        const GameTextLineW* line = vec->begin + i;
        std::string text;
        if (!tryReadMsvcWString(line->text, text)) {
            // 行内宽串布局损坏（疑似 GameTextLine 步长或字段偏移变化）：禁止 free，立刻切只读保护
            *vec = {};
            if (!g_displayTextLayoutMismatch.exchange(true, std::memory_order_acq_rel)) {
                logf("FATAL 检测到 GameTextLine 行 #%zu 宽串布局异常，仓库已自动切换为只读保护模式", i);
                overlay::showAlertToast("检测到新版游戏描述结构变化",
                                        "仓库已自动切换为只读保护模式（仍可浏览与搜索，请升级盒子）", 8000);
                notifyIncompatibleAlert(
                    "GDIB 检测到描述结构变化（已切换只读）",
                    "检测到游戏 GameTextLine 字段布局不兼容，仓库已自动锁定只读以保护存档（请更新 GDIB）。");
            }
            return DisplayTextStatus::LayoutMismatch;
        }
        if (!text.empty()) parsed.push_back({line->textClass, std::move(text)});
    }
    // R03：释放前同样校验超出展示上限 [limit, n) 的尾部元素布局，避免未验证尾部进入 free
    for (size_t i = limit; i < n; ++i) {
        if (!isValidMsvcWStringLayout(vec->begin[i].text)) {
            *vec = {};
            if (!g_displayTextLayoutMismatch.exchange(true, std::memory_order_acq_rel)) {
                logf("FATAL 检测到 GameTextLine 尾部行 #%zu 宽串布局异常，仓库已自动切换为只读保护模式", i);
                overlay::showAlertToast("检测到新版游戏描述结构变化",
                                        "仓库已自动切换为只读保护模式（仍可浏览与搜索，请升级盒子）", 8000);
                notifyIncompatibleAlert(
                    "GDIB 检测到描述结构变化（已切换只读）",
                    "检测到游戏 GameTextLine 字段布局不兼容，仓库已自动锁定只读以保护存档（请更新 GDIB）。");
            }
            return DisplayTextStatus::LayoutMismatch;
        }
    }
    for (auto& pl : parsed) r.lines.push_back(std::move(pl));
    if (scratchVec) clearGameTextVector(*vec);
    else freeGameTextVector(*vec);
    if (!quiet) logf("display-text: 生成 %zu 行", r.lines.size());
    return DisplayTextStatus::Ok;
}

SelfTestResult runStartupSelfTest(void* engine, const arz::SelfTestSamples& samples) {
    SelfTestResult res{};
    if (samples.baseItem.empty()) {
        res.skipped = true;
        return res;
    }
    const auto& a = game::api();
    void* player = mainPlayer(engine);
    if (!engine || !player || !canCreateManagedItem() || !a.getReplica || !a.isSoulbound) {
        res.skipped = true;
        return res;
    }
    if (abiReadOnlyLock()) {
        res.ok = false;
        res.failReason = "已处于 ABI 只读熔断状态";
        return res;
    }
    auto fail = [&](const char* reason) {
        res.ok = false;
        res.failReason = reason ? reason : "接口自检失败";
        latchSelfTestFailure(res.failReason.c_str());
        return res;
    };

    if (!game::hasCapability(abi::CapDisplayText) || game::displayTextSlot() < 0) {
        return fail("ItemEquipment::GetUIDisplayText 主虚表槽位未定位");
    }

    // 探针 A：纯净基础装备（原版优先盐袋 a00_necklace.dbr，长度 > 15 同时验证堆串 SSO/释放规则）
    ItemRecord expA;
    expA.baseRecord = samples.baseItem;
    expA.seed = 0x13572468u;
    expA.stackSize = 1;

    ManagedItem itemA = createTempItem(expA);
    if (!itemA) return fail("CreateItem 无法构建基础探针装备");

    ItemRecord gotA;
    if (!readItemReplica(itemA.get(), gotA)) return fail("GetItemReplicaInfo 读取基础探针失败或布局异常");
    if (gotA.itemId == 0 || gotA.baseRecord != expA.baseRecord ||
        gotA.seed != expA.seed || gotA.stackSize > 1) {
        return fail("ItemReplicaInfo 基础探针回环字段不一致");
    }
    if (a.isSoulbound(itemA.get())) {
        return fail("Item::IsSoulbound 对非绑定基础探针误返回 true");
    }

    fillDisplayText(engine, itemA.get(), gotA, true);
    if (displayTextLayoutMismatch() || gotA.lines.empty() || gotA.lines[0].text.empty()) {
        return fail("GetUIDisplayText 或 GameTextLine 基础探针输出异常");
    }

    // 探针 B：语义验证（同基础装备 + 前缀 / 适用项链附魔），破除 operator= 自己抄自己假阳性
    const bool hasPrefix = !samples.prefixRecord.empty();
    const bool hasEnchant = !samples.amuletEnchant.empty();
    if (hasPrefix || hasEnchant) {
        ItemRecord expB = expA;
        expB.prefixRecord = samples.prefixRecord;
        expB.enchantmentRecord = samples.amuletEnchant;
        if (hasEnchant) expB.enchantmentSeed = 0x24681357u;

        ManagedItem itemB = createTempItem(expB);
        if (!itemB) return fail("CreateItem 无法构建词缀/附魔探针装备");
        if (!verifyReconstructedItem(itemB.get(), expB)) {
            return fail("ItemReplicaInfo 词缀/附魔探针回环字段不一致");
        }
        if (hasEnchant && !a.isSoulbound(itemB.get())) {
            return fail("附魔探针未触发 Item::IsSoulbound=true（疑似 enchantmentRecord 偏移或绑定接口变化）");
        }

        ItemRecord gotB;
        fillDisplayText(engine, itemB.get(), gotB, true);
        if (displayTextLayoutMismatch() || gotB.lines.empty() || gotB.lines[0].text.empty()) {
            return fail("GetUIDisplayText 词缀/附魔探针输出异常");
        }
        if (sameTextLines(gotA.lines, gotB.lines)) {
            return fail("词缀/附魔探针未产生任何展示文本变化（疑似 ItemReplicaInfo 偏移漂移）");
        }
    }

    res.ok = true;
    logf("SELFTEST 通过：base=%s prefix=%s enchant=%s linesA=%zu",
         samples.baseItem.c_str(),
         hasPrefix ? samples.prefixRecord.c_str() : "(无)",
         hasEnchant ? samples.amuletEnchant.c_str() : "(无)",
         gotA.lines.size());
    return res;
}

SelfTestResult runStartupSelfTest(void* engine) {
    SelfTestResult res{};
    if (!arz::isOpen()) {
        res.skipped = true;
        return res;
    }
    arz::SelfTestSamples samples;
    if (!arz::findSelfTestSamples(samples)) {
        res.skipped = true;
        return res;
    }
    return runStartupSelfTest(engine, samples);
}

}  // namespace gdia::game::ports
