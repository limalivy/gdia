#include "game/ports/stash_port.h"

#include <atomic>
#include <cstdio>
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
std::atomic<const char*> g_abiLockCode{nullptr};
std::atomic<size_t> g_gameTextLineStride{kDefaultGameTextLineStride};
std::atomic<bool> g_gameTextLineStrideProbed{false};

void recordAbiLockCode(const char* code) {
    const char* expected = nullptr;
    g_abiLockCode.compare_exchange_strong(expected, code, std::memory_order_acq_rel);
}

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

void latchSelfTestFailure(const char* code, const char* reason) {
    const char* text = (reason && reason[0]) ? reason : "接口自检失败";
    const char* effCode = (code && code[0]) ? code : "E105";
    if (!g_selfTestFailed.exchange(true, std::memory_order_acq_rel)) {
        recordAbiLockCode(effCode);
        const char* activeCode = g_abiLockCode.load(std::memory_order_acquire);
        if (!activeCode || !activeCode[0]) activeCode = effCode;
        logf("FATAL 进世界接口活体自检未通过（%s），仓库已自动切换为只读保护模式 [%s]", text, activeCode);
        char toastTitle[96] = {};
        std::snprintf(toastTitle, sizeof(toastTitle), "游戏版本不兼容，盒子已切换只读保护 [%s]", activeCode);
        overlay::showAlertToast(
            toastTitle,
            "仍可查看和搜索已有装备，暂不能存入或取出，请更新盒子。", 10000);
        char trayTitle[96] = {};
        std::snprintf(trayTitle, sizeof(trayTitle), "装备盒子已切换只读保护 [%s]", activeCode);
        notifyIncompatibleAlert(
            trayTitle,
            "检测到当前游戏版本暂未适配，盒子已自动锁定只读以保护存档，请更新盒子。");
    }
}

}  // namespace

bool replicaLayoutMismatch() {
    return g_replicaLayoutMismatch.load(std::memory_order_acquire);
}

void resetReplicaLayoutMismatchForTest() {
    g_replicaLayoutMismatch.store(false, std::memory_order_release);
    if (!abiReadOnlyLock()) g_abiLockCode.store(nullptr, std::memory_order_release);
}

bool displayTextLayoutMismatch() {
    return g_displayTextLayoutMismatch.load(std::memory_order_acquire);
}

void resetDisplayTextLayoutMismatchForTest() {
    g_displayTextLayoutMismatch.store(false, std::memory_order_release);
    if (!abiReadOnlyLock()) g_abiLockCode.store(nullptr, std::memory_order_release);
}

size_t gameTextLineStride() {
    return g_gameTextLineStride.load(std::memory_order_acquire);
}

bool gameTextLineStrideProbed() {
    return g_gameTextLineStrideProbed.load(std::memory_order_acquire);
}

void setGameTextLineStrideForTest(size_t stride, bool probed) {
    g_gameTextLineStride.store(isValidGameTextLineStride(stride) ? stride : kDefaultGameTextLineStride,
                               std::memory_order_release);
    g_gameTextLineStrideProbed.store(probed, std::memory_order_release);
}

bool selfTestFailed() {
    return g_selfTestFailed.load(std::memory_order_acquire);
}

bool abiReadOnlyLock() {
    return replicaLayoutMismatch() || displayTextLayoutMismatch() || selfTestFailed();
}

const char* abiLockCode() {
    if (!abiReadOnlyLock()) return nullptr;
    const char* code = g_abiLockCode.load(std::memory_order_acquire);
    return code ? code : "E132";
}

void resetAbiGuardsForTest() {
    g_replicaLayoutMismatch.store(false, std::memory_order_release);
    g_displayTextLayoutMismatch.store(false, std::memory_order_release);
    g_selfTestFailed.store(false, std::memory_order_release);
    g_abiLockCode.store(nullptr, std::memory_order_release);
    g_gameTextLineStride.store(kDefaultGameTextLineStride, std::memory_order_release);
    g_gameTextLineStrideProbed.store(false, std::memory_order_release);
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
        const size_t mutOff = guarded.highestCanaryMutationOffset();
        guarded.disarm();
        if (!g_replicaLayoutMismatch.exchange(true, std::memory_order_acq_rel)) {
            recordAbiLockCode("E106");
            logf("FATAL 检测到游戏 ItemReplicaInfo 结构扩容（128B SSO 尾部哨兵在 +0x%zX 被覆写），已自动切换只读保护模式 [E106]",
                 mutOff);
            overlay::showAlertToast("游戏版本不兼容，盒子已切换只读保护 [E106]",
                                    "仍可查看和搜索已有装备，暂不能存入或取出，请更新盒子。", 8000);
            notifyIncompatibleAlert(
                "装备盒子已切换只读保护 [E106]",
                "检测到当前游戏版本装备数据变化，盒子已自动锁定只读以保护存档，请更新盒子。");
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
            recordAbiLockCode("E107");
            logf("FATAL 检测到 ItemReplicaInfo 字段布局异常（字符串指针/容量校验失败），已自动切换只读保护模式 [E107]");
            overlay::showAlertToast("游戏版本不兼容，盒子已切换只读保护 [E107]",
                                    "仍可查看和搜索已有装备，暂不能存入或取出，请更新盒子。", 8000);
            notifyIncompatibleAlert(
                "装备盒子已切换只读保护 [E107]",
                "检测到当前游戏版本装备数据异常，盒子已自动锁定只读以保护存档，请更新盒子。");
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
    if (!gameTextLineStrideProbed()) {
        if (!quiet) logf("display-text: 尚未完成启动步长自检，暂不按默认步长解析");
        return DisplayTextStatus::Unavailable;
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

    const size_t stride = gameTextLineStride();
    MsvcGameTextVector localVec = {};
    MsvcGameTextVector* vec = scratchVec ? scratchVec : &localVec;
    clearGameTextVector(*vec, stride);

    reinterpret_cast<GetDisplayTextFn>(vt[slot])(item, character, vec, true);

    size_t n = 0;
    const bool rangeOk = validGameTextVector(*vec, stride, 4096, n) &&
                         (n == 0 || isReadableMemoryRange(vec->begin, n * stride));
    if (!rangeOk) {
        // 向量跨度非法（疑似 GameTextLine 步长变化）：绝不调用 free，直接放弃释放并切只读保护
        *vec = {};
        if (!g_displayTextLayoutMismatch.exchange(true, std::memory_order_acq_rel)) {
            recordAbiLockCode("E108");
            logf("FATAL 检测到 GameTextLine 布局异常（向量跨度非法，当前步长=%zu），仓库已自动切换为只读保护模式 [E108]", stride);
            overlay::showAlertToast("游戏版本不兼容，盒子已切换只读保护 [E108]",
                                    "仍可查看和搜索已有装备，暂不能存入或取出，请更新盒子。", 8000);
            notifyIncompatibleAlert(
                "装备盒子已切换只读保护 [E108]",
                "检测到当前游戏版本属性文本格式变化，盒子已自动锁定只读以保护存档，请更新盒子。");
        }
        return DisplayTextStatus::LayoutMismatch;
    }
    if (n == 0) {
        if (scratchVec) clearGameTextVector(*vec, stride);
        else freeGameTextVector(*vec, stride);
        if (!quiet) logf("display-text: 游戏返回 0 行");
        return DisplayTextStatus::Ok;
    }
    const size_t limit = (n > 400) ? 400 : n;
    decltype(r.lines) parsed;
    parsed.reserve(limit);
    for (size_t i = 0; i < limit; ++i) {
        const uint8_t* elem = gameTextElementBytes(*vec, stride, i);
        std::string text;
        if (!tryReadMsvcWString(gameTextElementWString(elem), text)) {
            // 行内宽串布局损坏（疑似 GameTextLine 步长或字段偏移变化）：禁止 free，立刻切只读保护
            *vec = {};
            if (!g_displayTextLayoutMismatch.exchange(true, std::memory_order_acq_rel)) {
                recordAbiLockCode("E109");
                logf("FATAL 检测到 GameTextLine 行 #%zu 宽串布局异常（步长=%zu），仓库已自动切换为只读保护模式 [E109]", i, stride);
                overlay::showAlertToast("游戏版本不兼容，盒子已切换只读保护 [E109]",
                                        "仍可查看和搜索已有装备，暂不能存入或取出，请更新盒子。", 8000);
                notifyIncompatibleAlert(
                    "装备盒子已切换只读保护 [E109]",
                    "检测到当前游戏版本属性文本格式异常，盒子已自动锁定只读以保护存档，请更新盒子。");
            }
            return DisplayTextStatus::LayoutMismatch;
        }
        if (!text.empty()) parsed.push_back({gameTextElementClass(elem), std::move(text)});
    }
    // R03：释放前同样校验超出展示上限 [limit, n) 的尾部元素布局，避免未验证尾部进入 free
    for (size_t i = limit; i < n; ++i) {
        const uint8_t* elem = gameTextElementBytes(*vec, stride, i);
        if (!isValidMsvcWStringLayout(gameTextElementWString(elem))) {
            *vec = {};
            if (!g_displayTextLayoutMismatch.exchange(true, std::memory_order_acq_rel)) {
                recordAbiLockCode("E110");
                logf("FATAL 检测到 GameTextLine 尾部行 #%zu 宽串布局异常（步长=%zu），仓库已自动切换为只读保护模式 [E110]", i, stride);
                overlay::showAlertToast("游戏版本不兼容，盒子已切换只读保护 [E110]",
                                        "仍可查看和搜索已有装备，暂不能存入或取出，请更新盒子。", 8000);
                notifyIncompatibleAlert(
                    "装备盒子已切换只读保护 [E110]",
                    "检测到当前游戏版本属性文本格式异常，盒子已自动锁定只读以保护存档，请更新盒子。");
            }
            return DisplayTextStatus::LayoutMismatch;
        }
    }
    for (auto& pl : parsed) r.lines.push_back(std::move(pl));
    if (scratchVec) clearGameTextVector(*vec, stride);
    else freeGameTextVector(*vec, stride);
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
    auto fail = [&](const char* code, const char* reason) {
        res.ok = false;
        res.failReason = reason ? reason : "接口自检失败";
        latchSelfTestFailure(code, res.failReason.c_str());
        return res;
    };

    const int dtSlot = game::displayTextSlot();
    if (!game::hasCapability(abi::CapDisplayText) || dtSlot < 0) {
        return fail("E105", "ItemEquipment::GetUIDisplayText 主虚表槽位未定位");
    }

    auto callRawDisplayText = [&](void* item, MsvcGameTextVector& outVec) -> bool {
        outVec = {};
        if (!item) return false;
        void** vt = *static_cast<void***>(item);
        if (!vt || !isReadableMemoryRange(vt + dtSlot, sizeof(void*)) || !vt[dtSlot]) return false;
        reinterpret_cast<GetDisplayTextFn>(vt[dtSlot])(item, player, &outVec, true);
        return true;
    };

    auto decodeProbeVec = [](const MsvcGameTextVector& vec, size_t stride, std::vector<TextLine>& out) -> bool {
        out.clear();
        size_t n = 0;
        if (!validGameTextVector(vec, stride, 4096, n) || n == 0) return false;
        const size_t limit = (n > 400) ? 400 : n;
        out.reserve(limit);
        for (size_t i = 0; i < limit; ++i) {
            const uint8_t* elem = gameTextElementBytes(vec, stride, i);
            std::string text;
            if (!tryReadMsvcWString(gameTextElementWString(elem), text)) return false;
            if (!text.empty()) out.push_back({gameTextElementClass(elem), std::move(text)});
        }
        return !out.empty() && !out[0].text.empty();
    };

    // 探针 A：纯净基础装备（原版优先盐袋 a00_necklace.dbr，长度 > 15 同时验证堆串 SSO/释放规则）
    ItemRecord expA;
    expA.baseRecord = samples.baseItem;
    expA.seed = 0x13572468u;
    expA.stackSize = 1;

    ManagedItem itemA = createTempItem(expA);
    if (!itemA) return fail("E115", "CreateItem 无法构建基础探针装备");

    ItemRecord gotA;
    if (!readItemReplica(itemA.get(), gotA)) return fail("E116", "GetItemReplicaInfo 读取基础探针失败或布局异常");
    if (gotA.itemId == 0 || gotA.baseRecord != expA.baseRecord ||
        gotA.seed != expA.seed || gotA.stackSize > 1) {
        return fail("E117", "ItemReplicaInfo 基础探针回环字段不一致");
    }
    if (a.isSoulbound(itemA.get())) {
        return fail("E118", "Item::IsSoulbound 对非绑定基础探针误返回 true");
    }

    // 双色涂抹写足迹校验（仅在基础回环校验通过后运行，绝不触碰前 10 个 MsvcString 槽位）：
    // 精确感知 ItemReplicaInfo 扩容、缩容（末字段 +0x188 未被写）以及 +0x18C 尾对齐空洞新塞字段。
    {
        GuardedReplica paintAA;
        GuardedReplica paint55;
        paintAA.paintScalarTail(0xAAu);
        paint55.paintScalarTail(0x55u);
        a.getReplica(itemA.get(), &paintAA.rep);
        a.getReplica(itemA.get(), &paint55.rep);
        const ReplicaTailFootprint fp = analyzeReplicaTailFootprint(paintAA, paint55);
        if (!fp.ok) {
            paintAA.disarm();
            paint55.disarm();
            g_replicaLayoutMismatch.store(true, std::memory_order_release);
            if (fp.canaryOverflow) {
                logf("FATAL SELFTEST 写足迹检测到 ItemReplicaInfo 扩容（最高写入偏移=+0x%zX）[E119]",
                     fp.maxWrittenOffset);
                return fail("E119", "ItemReplicaInfo 写足迹检测到尾部扩容");
            }
            if (fp.paddingHoleWritten) {
                logf("FATAL SELFTEST 写足迹检测到 +0x18C..+0x18F 尾对齐空洞被写入（最高写入偏移=+0x%zX）[E120]",
                     fp.maxWrittenOffset);
                return fail("E120", "ItemReplicaInfo 尾对齐空洞疑似新增字段");
            }
            logf("FATAL SELFTEST 写足迹检测到末字段 +0x188..+0x18B 未被写入（最高写入偏移=+0x%zX，疑似结构缩容）[E121]",
                 fp.maxWrittenOffset);
            return fail("E121", "ItemReplicaInfo 写足迹检测到结构缩容或尾偏移变化");
        }
    }

    // 步长自动探测专用探针向量（仅启动自检运行一次，按“宁漏不崩”原则不主动析构，约 3~6KB）
    MsvcGameTextVector probeVecs[2] = {};
    size_t probeCount = 0;
    if (!callRawDisplayText(itemA.get(), probeVecs[0])) {
        return fail("E122", "GetUIDisplayText 基础探针主虚表调用失败");
    }
    if (probeGameTextLineStride(&probeVecs[0], 1) == 0) {
        g_displayTextLayoutMismatch.store(true, std::memory_order_release);
        return fail("E123", "GetUIDisplayText 或 GameTextLine 基础探针步长探测失败（布局异常或返回空）");
    }
    probeCount = 1;

    // 探针 B：语义验证（同基础装备 + 前缀 / 适用项链附魔），破除 operator= 自己抄自己假阳性，
    // 同时提供第二组不同行数的 mem::vector<GameTextLine> 联合约束步长探测。
    const bool hasPrefix = !samples.prefixRecord.empty();
    const bool hasEnchant = !samples.amuletEnchant.empty();
    if (hasPrefix || hasEnchant) {
        ItemRecord expB = expA;
        expB.prefixRecord = samples.prefixRecord;
        expB.enchantmentRecord = samples.amuletEnchant;
        if (hasEnchant) expB.enchantmentSeed = 0x24681357u;

        ManagedItem itemB = createTempItem(expB);
        if (!itemB) return fail("E124", "CreateItem 无法构建词缀/附魔探针装备");
        if (!verifyReconstructedItem(itemB.get(), expB)) {
            return fail("E125", "ItemReplicaInfo 词缀/附魔探针回环字段不一致");
        }
        if (hasEnchant && !a.isSoulbound(itemB.get())) {
            return fail("E126", "附魔探针未触发 Item::IsSoulbound=true（疑似 enchantmentRecord 偏移或绑定接口变化）");
        }
        if (!callRawDisplayText(itemB.get(), probeVecs[1])) {
            return fail("E127", "GetUIDisplayText 词缀/附魔探针主虚表调用失败");
        }
        probeCount = 2;
    }

    const size_t probedStride = probeGameTextLineStride(probeVecs, probeCount);
    if (probedStride == 0) {
        g_displayTextLayoutMismatch.store(true, std::memory_order_release);
        return fail("E128", "GetUIDisplayText 或 GameTextLine 步长自动探测失败（布局异常或返回空）");
    }

    if (!decodeProbeVec(probeVecs[0], probedStride, gotA.lines)) {
        g_displayTextLayoutMismatch.store(true, std::memory_order_release);
        return fail("E129", "GetUIDisplayText 或 GameTextLine 基础探针输出异常");
    }
    if (probeCount == 2) {
        std::vector<TextLine> linesB;
        if (!decodeProbeVec(probeVecs[1], probedStride, linesB)) {
            g_displayTextLayoutMismatch.store(true, std::memory_order_release);
            return fail("E130", "GetUIDisplayText 词缀/附魔探针输出异常");
        }
        if (sameTextLines(gotA.lines, linesB)) {
            return fail("E131", "词缀/附魔探针未产生任何展示文本变化（疑似 ItemReplicaInfo 偏移漂移）");
        }
    }

    // 全部探针布局与语义校验通过后，再正式发布探测步长并安全回收探针缓冲（避免反复切换 Mod 累积泄漏）；
    // 任一失败路径均保留“放弃释放”原则，防止在未知布局上误 free。
    g_gameTextLineStride.store(probedStride, std::memory_order_release);
    g_gameTextLineStrideProbed.store(true, std::memory_order_release);
    if (probedStride != kDefaultGameTextLineStride) {
        logf("WARN SELFTEST GameTextLine 步长已自适应调整：%zu → %zu 字节",
             kDefaultGameTextLineStride, probedStride);
    }
    for (size_t i = 0; i < probeCount; ++i) {
        freeGameTextVector(probeVecs[i], probedStride);
    }

    res.ok = true;
    logf("SELFTEST 通过：base=%s prefix=%s enchant=%s linesA=%zu textStride=%zu",
         samples.baseItem.c_str(),
         hasPrefix ? samples.prefixRecord.c_str() : "(无)",
         hasEnchant ? samples.amuletEnchant.c_str() : "(无)",
         gotA.lines.size(),
         probedStride);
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
