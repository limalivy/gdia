#include "game/ports/stash_port.h"

#include "game/api.h"

namespace gdia::game::ports {
namespace {
AddItemCallback g_addItem = nullptr;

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
}  // namespace

AddItemCallback bindOriginalAddItem(AddItemCallback fn) {
    const auto previous = g_addItem;
    g_addItem = fn;
    return previous;
}

bool callOriginalAddItem(void* sack, const void* pos, void* item, bool skipSound) {
    return g_addItem && g_addItem(sack, pos, item, skipSound);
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

}  // namespace gdia::game::ports
