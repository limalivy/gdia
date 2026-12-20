#include "game/ports/stash_port.h"

#include <cstring>

#include "gdia.h"
#include "game/api.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"

namespace gdia::game::ports {

StashSacksView transferSacks(void* engine) {
    StashSacksView out{};
    const auto& a = game::api();
    if (!engine || !a.getPlayerTransfer) return out;
    const auto* vec = static_cast<const MsvcVectorView<void*>*>(a.getPlayerTransfer(engine));
    if (!vec) return out;
    size_t n = 0;
    if (!vec->valid(64, n) || n == 0) return out;
    out.data = vec->begin;
    out.count = n;
    return out;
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

bool canArchiveItem(const void* item) {
    const auto& a = game::api();
    if (!item || !a.isSoulbound || !a.isSoulboundInDbr) return false;
    const game::ItemTypeInfo info = game::classifyItem(item);
    if (!info.known || (!info.isEquipment && !info.isArtifact)) return false;
    return !a.isSoulbound(item) && !a.isSoulboundInDbr(item);
}

bool readItemReplica(const void* item, ItemRecord& r) {
    const auto& a = game::api();
    if (!item || !a.getReplica) return false;
    ScopedReplica scoped;
    Replica& rep = scoped.rep;
    a.getReplica(item, &rep);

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
    if (!strOk || r.baseRecord.empty()) return false;

    r.itemId = rep.id;
    r.level = a.getItemLevel ? a.getItemLevel(item) : 0;
    r.seed = rep.seed;
    r.relicSeed = rep.relicSeed;
    r.enchantmentLevel = rep.enchantmentLevel;
    r.enchantmentSeed = rep.enchantmentSeed;
    r.var1 = rep.var1;
    memcpy(r.velocity, rep.velocity, sizeof(r.velocity));
    r.owner = rep.owner;
    r.unknownDropData = rep.unknownDropData;
    r.stackSize = rep.stackSize;
    r.seedRerolls = rep.seedRerolls;
    r.affixRerolls = rep.affixRerolls;
    r.unknownFoa1 = rep.unknownFoa1;
    r.unknownFoa2 = rep.unknownFoa2;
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

std::string readBitmapName(void* item) {
    if (!item) return {};
    const int slot = game::bitmapNameSlot();
    if (slot < 0) return {};
    void** vt = *static_cast<void***>(item);
    if (!vt || !vt[slot]) return {};
    MsvcString nm;
    initMsvcString(nm);
    using NameFn = void (*)(void*, MsvcString*);
    reinterpret_cast<NameFn>(vt[slot])(item, &nm);
    std::string out;
    const bool ok = tryReadMsvcString(nm, out);
    freeMsvcString(nm);
    return ok ? out : std::string();
}

void fillDisplayText(void* engine, void* item, ItemRecord& r, bool quiet,
                     MsvcGameTextVector* scratchVec) {
    void* character = mainPlayer(engine);
    if (!item || !character) {
        if (!quiet) logf("display-text: 没有角色/引擎，跳过");
        return;
    }
    const int slot = game::displayTextSlot();
    if (slot < 0) {
        if (!quiet) logf("display-text: 未解析到 GetUIDisplayText 主虚表槽位");
        return;
    }
    void** vt = *static_cast<void***>(item);
    if (!vt || !vt[slot]) return;

    MsvcGameTextVector localVec = {};
    MsvcGameTextVector* vec = scratchVec ? scratchVec : &localVec;
    clearGameTextVector(*vec);

    using DisplayFn = void (*)(void*, void*, void*, bool);
    reinterpret_cast<DisplayFn>(vt[slot])(item, character, vec, true);

    size_t n = 0;
    if (!vec->valid(4096, n) || n == 0) {
        if (scratchVec) clearGameTextVector(*vec);
        else freeGameTextVector(*vec);
        if (!quiet) logf("display-text: 游戏返回 0 行");
        return;
    }
    if (n > 400) n = 400;
    for (size_t i = 0; i < n; ++i) {
        const GameTextLineW* line = vec->begin + i;
        std::string text = toUtf8(line->text);
        if (!text.empty()) r.lines.push_back({line->textClass, std::move(text)});
    }
    if (scratchVec) clearGameTextVector(*vec);
    else freeGameTextVector(*vec);
    if (!quiet) logf("display-text: 生成 %zu 行", r.lines.size());
}

}  // namespace gdia::game::ports
