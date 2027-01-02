#include "game/ports/item_port.h"

#include "game/ports/abi_guard.h"
#include "game/api.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"
#include "platform/arz.h"
#include "platform/log.h"

namespace gdia {
// 严格构建 ItemReplicaInfo：任一身份字符串写入失败即全量释放并返回 false（G07）。
bool tryBuildItemReplica(const ItemRecord& r, Replica& rep) {
    initReplica(rep);
    if (r.baseRecord.empty()) return false;
    rep.id = 0;
    rep.stackSize = 1;
    rep.seed = r.seed;
    rep.gameAffixRerolls = r.seedRerolls;
    rep.gameSeedRerolls = r.affixRerolls;
    rep.relicSeed = r.relicSeed;
    rep.enchantmentLevel = r.enchantmentLevel;
    rep.enchantmentSeed = r.enchantmentSeed;
    rep.var1 = r.var1;
    const bool ok =
        tryWriteMsvcString(rep.baseRecord, r.baseRecord) &&
        tryWriteMsvcString(rep.prefixRecord, r.prefixRecord) &&
        tryWriteMsvcString(rep.suffixRecord, r.suffixRecord) &&
        tryWriteMsvcString(rep.modifierRecord, r.modifierRecord) &&
        tryWriteMsvcString(rep.materiaRecord, r.materiaRecord) &&
        tryWriteMsvcString(rep.relicBonus, r.relicBonus) &&
        tryWriteMsvcString(rep.enchantmentRecord, r.enchantmentRecord) &&
        tryWriteMsvcString(rep.transmuteRecord, r.transmuteRecord) &&
        tryWriteMsvcString(rep.ascendant1, r.ascendant1) &&
        tryWriteMsvcString(rep.ascendant2, r.ascendant2);
    if (!ok) freeReplica(rep);
    return ok;
}
}  // namespace gdia

namespace gdia::game::ports {

struct DisplayTextBuffer::Storage { MsvcGameTextVector vec{}; };

DisplayTextBuffer::DisplayTextBuffer() : storage_(std::make_unique<Storage>()) {}
DisplayTextBuffer::~DisplayTextBuffer() { reset(); }
void DisplayTextBuffer::reset() { freeGameTextVector(storage_->vec, gameTextLineStride()); }
bool DisplayTextBuffer::allocated() const { return storage_->vec.begin != nullptr; }

bool readItemReplica(const void* item, ItemRecord& r) {
    const auto& a = game::api();
    if (!item || !a.getReplica || replicaLayoutMismatch()) return false;
    GuardedReplica guarded;
    Replica& rep = guarded.rep;
    a.getReplica(item, &rep);
    if (!guarded.canaryIntact()) {
        const size_t mutOff = guarded.highestCanaryMutationOffset();
        guarded.disarm();
        if (latchAbiFailure(AbiFailure::Replica, "E106")) {
            logf("FATAL 检测到游戏 ItemReplicaInfo 结构扩容（128B SSO 尾部哨兵在 +0x%zX 被覆写），已自动切换只读保护模式 [E106]",
                 mutOff);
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
        if (latchAbiFailure(AbiFailure::Replica, "E107")) {
            logf("FATAL 检测到 ItemReplicaInfo 字段布局异常（字符串指针/容量校验失败），已自动切换只读保护模式 [E107]");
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

bool displayTextAvailable() {
    return game::hasCapability(abi::CapCoreVault | abi::CapDisplayText) && gameTextLineStrideProbed() &&
           !displayTextLayoutMismatch() && !abiReadOnlyLock();
}

bool isItemSoulbound(const void* item) {
    const auto& a = game::api();
    return item && a.isSoulbound && a.isSoulbound(item);
}

bool readArchivableItem(const void* item, ItemRecord& probe, ArchiveCheckDetail* detailOut) {
    auto reject = [&](ArchiveRejectReason reason, std::string cls = {}) {
        if (detailOut) {
            detailOut->reason = reason;
            detailOut->recordClass = std::move(cls);
        }
        return false;
    };
    const auto& a = game::api();
    if (!item || !a.isSoulbound || !a.getReplica) return reject(ArchiveRejectReason::MissingApiOrItem);
    if (abiReadOnlyLock()) return reject(ArchiveRejectReason::AbiReadOnlyLock);
    if (!arz::isOpen()) return reject(ArchiveRejectReason::ArzNotOpen);
    if (a.isSoulbound(item)) {
        // 共享仓库路径传入 detailOut 时补读副本身份字段，便于在日志中精确定位绑定来源（附魔/专属装备等）
        if (detailOut) (void)readItemReplica(item, probe);
        return reject(ArchiveRejectReason::RuntimeSoulbound,
                      probe.baseRecord.empty() ? std::string{} : arz::classOf(probe.baseRecord));
    }
    if (!readItemReplica(item, probe)) return reject(ArchiveRejectReason::ReplicaReadFailed);
    if (probe.stackSize > 1) return reject(ArchiveRejectReason::Stacked, arz::classOf(probe.baseRecord));
    const std::string cls = arz::classOf(probe.baseRecord);
    if (arz::isSoulboundInDbr(probe.baseRecord)) return reject(ArchiveRejectReason::DbrSoulbound, cls);
    if (!arz::isEquipmentClass(cls)) return reject(ArchiveRejectReason::NotEquipmentClass, cls);
    if (detailOut) {
        detailOut->reason = ArchiveRejectReason::None;
        detailOut->recordClass = cls;
    }
    return true;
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
                                  DisplayTextBuffer* scratchVec) {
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
    MsvcGameTextVector* vec = scratchVec ? &scratchVec->storage_->vec : &localVec;
    clearGameTextVector(*vec, stride);

    reinterpret_cast<GetDisplayTextFn>(vt[slot])(item, character, vec, true);

    size_t n = 0;
    const bool rangeOk = validGameTextVector(*vec, stride, 4096, n) &&
                         (n == 0 || isReadableMemoryRange(vec->begin, n * stride));
    if (!rangeOk) {
        // 向量跨度非法（疑似 GameTextLine 步长变化）：绝不调用 free，直接放弃释放并切只读保护
        *vec = {};
        if (latchAbiFailure(AbiFailure::DisplayText, "E108")) {
            logf("WARN 检测到 GameTextLine 布局异常（向量跨度非法，当前步长=%zu），已降级停用属性文本生成，核心存取不受影响 [E108]", stride);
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
            if (latchAbiFailure(AbiFailure::DisplayText, "E109")) {
                logf("WARN 检测到 GameTextLine 行 #%zu 宽串布局异常（步长=%zu），已降级停用属性文本生成，核心存取不受影响 [E109]", i, stride);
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
            if (latchAbiFailure(AbiFailure::DisplayText, "E110")) {
                logf("WARN 检测到 GameTextLine 尾部行 #%zu 宽串布局异常（步长=%zu），已降级停用属性文本生成，核心存取不受影响 [E110]", i, stride);
            }
            return DisplayTextStatus::LayoutMismatch;
        }
    }
    for (auto& pl : parsed) r.lines.push_back(std::move(pl));
    if (scratchVec) clearGameTextVector(*vec, stride);
    else freeGameTextVector(*vec, stride);
    if (!quiet) GDIB_TRACE("ITEM", "display-text: 生成 %zu 行", r.lines.size());
    return DisplayTextStatus::Ok;
}

}  // namespace gdia::game::ports
