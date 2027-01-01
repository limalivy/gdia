// 真实的入库和取回流程，内存库存与模拟游戏结果。无需加载游戏、界面和钩子。
#include <windows.h>
#include <cstdio>

#include "memory_store.h"
#include "core/library.h"
#include "game/item_transfer.h"
#include "game/desc_refresh.h"
#include "game/vault_session.h"
#include "game/world_resources.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/item_port.h"
#include "game/ports/abi_guard.h"
#include "game/ports/world_port.h"
#include "game/ports/stash_port.h"
#include "platform/log.h"
#include "platform/user_prefs.h"
#include "app/runtime_state.h"
#include "app/notify.h"

namespace {
struct FakeGame {
    int engine, player, intake, output, item;
    int reads = 0, created = 0, delivered = 0, recycled = 0, deposits = 0;
    bool writable = true, eligible = true, space = true, accept = true, knownMod = true;
    bool refreshing = false, failText = false, singlePlayer = true, verify = true;
    std::string mod, warning;
} sim;

int passed = 0, failed = 0;
void check(bool ok, const char* label) {
    if (ok) ++passed;
    else { ++failed; std::printf("失败 %s\n", label); }
}
}  // namespace

namespace gdia {
void logf(const char*, ...) {}
namespace overlay {
void showWarnToast(const char*, const char* detail, unsigned long long) { sim.warning = detail; }
void showAlertToast(const char*, const char*, unsigned long long) {}
}
namespace desc_refresh { bool busy() { return sim.refreshing; } }
namespace world_resources { std::string offlineBitmapName(const ItemRecord&) { return {}; } }
namespace platform::user_prefs {
bool groundPickup() { return true; }
bool setGroundPickup(bool) { return true; }
}
namespace game::ports {
void* mainPlayer(void*) { return &sim.player; }
bool isSinglePlayer() { return sim.singlePlayer; }
int currentMode(void*) { return 0; }
bool isTransferOpen(void*, bool*) { return true; }
bool queryActiveModName(std::string& mod) { mod = normalizeModName(sim.mod); return sim.knownMod; }
bool abiReadOnlyLock() { return !sim.writable; }
bool canCreateManagedItem() { return sim.writable; }
bool readArchivableItem(const void*, ItemRecord& r) {
    ++sim.reads;
    r.baseRecord = "records/items/test.dbr";
    r.stackSize = 1;
    return sim.eligible;
}
DisplayTextStatus fillDisplayText(void*, void*, ItemRecord&, bool, DisplayTextBuffer*) {
    if (sim.failText) {
        sim.writable = false;
        return DisplayTextStatus::LayoutMismatch;
    }
    return DisplayTextStatus::Ok;
}
size_t transferSackCount(void*) { return 2; }
void* intakeSack(void*) { return &sim.intake; }
ManagedItem createTempItem(const ItemRecord&) { ++sim.created; return ManagedItem(&sim.item); }
bool recycleObject(void*) { ++sim.recycled; return true; }
bool verifyReconstructedItem(const void*, const ItemRecord&) { return sim.verify; }
void* findReturnPosition(void*, void*, float*, size_t* page, size_t* pages) {
    *page = 1;
    *pages = 2;
    return sim.space ? &sim.output : nullptr;
}
bool callOriginalAddItem(void* sack, const void*, void* item, bool) {
    ++sim.delivered;
    return sim.accept && sack == &sim.output && item == &sim.item;
}
}  // namespace game::ports

namespace vault {
bool hasBlockingIssue() { return !sim.writable; }
bool isDeletePendingFor(uint32_t) { return false; }
bool canDeposit(void*, bool busy) { return sim.writable && !busy; }
bool depositItem(void* engine, bool busy, ItemRecord& r, const char*) {
    ++sim.deposits;
    return canDeposit(engine, busy) && lib::add(r, "test");
}
std::string activeStorePath() { return {}; }
bool retryPendingRemoval(void*, bool) { return false; }
bool canProcessInserts(void*, bool busy) { return sim.writable && !busy; }
uint64_t itemContentSignature(const ItemRecord& r) { return r.id; }
WithdrawCheck checkWithdraw(void*, uint32_t, uint64_t* id) { *id = 1; return WithdrawCheck::Ready; }
bool commitWithdraw(uint32_t id, uint64_t, uint64_t) { return lib::remove(id); }
}  // namespace vault
}  // namespace gdia

int main() {
    using namespace gdia;
    using namespace gdia::item_transfer;
    runtime::setGameEngine(&sim.engine);
    runtime::setWorldAlive(true);
    runtime::setStashOpen(true);
    runtime::setMainThreadId(GetCurrentThreadId());
    runtime::setCaptureReady(true);
    runtime::setHookAvailability(true, false);
    initFromPrefs();
    auto capture = [] { return tryCapture(&sim.intake, &sim.item); };
    check(!tryCapture(&sim.output, &sim.item) && !sim.reads, "只从收货页接收");
    sim.writable = false;
    check(!capture() && !sim.reads, "只读时不读取装备");
    sim.writable = true;
    sim.eligible = false;
    check(!capture() && !sim.deposits, "拒收不合要求的装备");
    sim.eligible = true;
    sim.knownMod = false;
    check(!capture() && !sim.deposits, "Mod 未知时不入库");
    sim.knownMod = true;
    sim.failText = true;
    check(!capture() && !sim.deposits && !sim.recycled, "读取描述触发保护时不写库也不回收");
    sim.writable = true;
    sim.failText = false;
    sim.mod = "survivalmode";
    const int reads = sim.reads;
    check(capture() && sim.reads == reads + 1 && sim.recycled == 1 && lib::count() == 1,
          "入库只读取一次装备，成功后回收");
    check(g_fakeStored.size() == 1 && g_fakeStored.front().mod.empty(), "试炼场按原版保存");
    lib::setMaxItemsForTest(1);
    check(!capture() && sim.recycled == 1 && sim.deposits == 1, "库存已满时留在游戏");
    lib::setMaxItemsForTest(0);
    requestInsert(1);
    sim.writable = false;
    processInserts(false, 10000);
    sim.writable = true;
    processInserts(true, 10000);
    check(!sim.created && lib::pendingContains(1), "只读或刷新中保留队首且不造物");
    sim.space = false;
    processInserts(false, 10000);
    check(sim.created == 1 && !sim.delivered && sim.recycled == 2 && lib::pendingContains(1),
          "满页时回收临时对象，保留队首");
    sim.space = true;
    sim.accept = false;
    processInserts(false, 10199);
    check(sim.created == 1, "满页后 200 毫秒内不重试");
    processInserts(false, 10200);
    check(sim.delivered == 1 && sim.recycled == 3 && lib::contains(1) && lib::pendingContains(1),
          "游戏拒收时保留装备并回收副本");
    sim.accept = true;
    processInserts(false, 11199);
    check(sim.delivered == 1, "拒收后 1 秒内不重试");
    processInserts(false, 11200);
    check(sim.delivered == 2 && sim.recycled == 3 && !lib::count() && !lib::pendingCount(),
          "接收成功只删除一次，副本交给游戏");
    sim.singlePlayer = false;
    check(!tryCaptureGroundPickup(&sim.player, &sim.item), "多人不接收地面装备");
    sim.singlePlayer = true;
    check(tryCaptureGroundPickup(&sim.player, &sim.item) && sim.recycled == 3,
          "单人入库成功，原物品由拾取完成时回收");
    requestInsert(2);
    sim.verify = false;
    processInserts(false, 12000);
    check(!lib::pendingCount() && lib::contains(2) && sim.delivered == 2 && sim.recycled == 4,
          "核对失败时保留记录，不交给游戏");
    sim.verify = true;
    requestInsert(2);
    sim.mod = "x";
    for (int i = 0; i < 80; ++i) sim.mod += "测";
    processInserts(false, 13000);
    check(sim.warning.find("...") != std::string::npos &&
          MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, sim.warning.c_str(), -1, nullptr, 0) > 0,
          "跨 Mod 提示按完整中文字符截断");
    std::printf("独立装备流转测试 %d 通过，%d 失败\n", passed, failed);
    return failed ? 1 : 0;
}
