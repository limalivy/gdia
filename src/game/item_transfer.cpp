// 装备流转实现：共享仓库捕获 / 单人地面拾取进包前直存 / 共享仓库取回回填泵。
#include "game/item_transfer.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>
#include <string>

#include "core/notify.h"
#include "core/runtime_state.h"
#include "core/library.h"
#include "core/text.h"
#include "core/characters.h"
#include "game/desc_refresh.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/abi_guard.h"
#include "game/ports/item_port.h"
#include "game/ports/stash_port.h"
#include "game/ports/world_port.h"
#include "game/vault_session.h"
#include "game/world_resources.h"
#include "platform/log.h"
#include "platform/user_prefs.h"

namespace gdia {
namespace item_transfer_detail {

struct TransferState {
    bool inserting = false;                // 取回时抑制 AddItem 捕获
    uint64_t insertRetryAtMs = 0;          // 满仓 200ms 有界重试，其他失败 1000ms 退避
    uint64_t lastInsertSoundMs = 0;        // 连续回填音效去重（300ms 内只响一声）
    bool fullToastShown = false;           // 满页提示按开仓会话/队首/剩余件数去重
    uint32_t addRejectToastId = 0;         // AddItem 拒绝提示去重
    size_t fullToastPendingCount = 0;
    uint32_t fullToastFrontId = 0;
    uint32_t waitLogFrontId = 0;
    uint64_t lastInsertFailLogMs = 0;
    uint64_t lastFullLogMs = 0;

    void reset() {
        inserting = false;
        insertRetryAtMs = 0;
        lastInsertSoundMs = 0;
        fullToastShown = false;
        addRejectToastId = 0;
        fullToastPendingCount = 0;
        fullToastFrontId = 0;
        waitLogFrontId = 0;
        lastInsertFailLogMs = 0;
        lastFullLogMs = 0;
    }
};

TransferState g_xfer;

size_t transferSackCount() { return game::ports::transferSackCount(runtime::gameEngine()); }
void* intakeSack() { return game::ports::intakeSack(runtime::gameEngine()); }
void* returnSack(void* item, float pos[4], size_t* pageOut, size_t* pagesOut) {
    return game::ports::findReturnPosition(runtime::gameEngine(), item, pos, pageOut, pagesOut);
}
int currentMode() { return game::ports::currentMode(runtime::gameEngine()); }
const char* modeName(int m) { return m == 1 ? "专家" : (m == 0 ? "普通" : "未知"); }

uint64_t wallClockTimeMs() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
    return ticks > kEpochDiff100ns ? (ticks - kEpochDiff100ns) / 10000ULL : 0ULL;
}

void notifyLibraryFull(const char* source) {
    const uint64_t now = GetTickCount64();
    const size_t cur = lib::count();
    const size_t limit = lib::maxItems();
    if (now - g_xfer.lastFullLogMs >= 3000) {
        g_xfer.lastFullLogMs = now;
        logf("CAPTURE 跳过（%s）：装备数量已达到上限（%zu/%zu），物品留在游戏中", source, cur, limit);
    }
    char detail[192] = {};
    std::snprintf(detail, sizeof(detail),
                  "当前库存已达 %zu 件上限，本次装备已留在游戏中，请先取回或删除部分装备", limit);
    overlay::showWarnToast("装备数量已达到上限 [W101]", detail, 4500);
}

bool completeCaptureRecord(void* item, ItemRecord& r) {
#if GDIB_DEBUG_TRACE
    const auto started = PerfClock::now();
#endif
    r.timeMs = wallClockTimeMs();
    const int mode = currentMode();
    if (mode < 0) {
        logf("CAPTURE 跳过：拿不到当前模式（角色未加载），物品留在游戏里");
        return false;
    }
    r.hardcore = (mode == 1);
    if (!game::ports::queryActiveModName(r.mod)) {
        logf("CAPTURE 跳过：无法确认当前 Mod 身份，装备留在游戏中");
        return false;
    }

#if GDIB_DEBUG_TRACE
    const auto replicaRead = PerfClock::now();
#endif
    r.bitmapName = world_resources::offlineBitmapName(r);
#if GDIB_DEBUG_TRACE
    const auto bitmapRead = PerfClock::now();
#endif
    const auto dtStatus = game::ports::fillDisplayText(runtime::gameEngine(), item, r);
    (void)dtStatus;
    if (game::ports::abiReadOnlyLock()) {
        logf("CAPTURE 中止：操作中途触发核心 ABI 只读保护，装备留在游戏不提交也不回收");
        return false;
    }
    r.name = text::displayName(r);
#if GDIB_DEBUG_TRACE
    GDIB_DBG_LOG("PERF CAPTURE 读取 itemId=%u mod=\"%s\" 行=%zu 副本=%.3fms 贴图名=%.3fms 文本=%.3fms",
                 r.itemId, r.mod.empty() ? "(原版)" : r.mod.c_str(), r.lines.size(),
                 perfMs(replicaRead - started), perfMs(bitmapRead - replicaRead), perfMs(PerfClock::now() - bitmapRead));
#endif
    return true;
}

bool saveCapturedRecord(ItemRecord& r, const char* source) {
    desc_refresh::cancelIfRunning("存装备优先让路");
    return vault::depositItem(runtime::gameEngine(), /*isRefreshBusy=*/false, r, source);
}

const char* archiveRejectReasonText(game::ports::ArchiveRejectReason reason) {
    using R = game::ports::ArchiveRejectReason;
    switch (reason) {
        case R::None: return "无";
        case R::MissingApiOrItem: return "物品或接口为空";
        case R::AbiReadOnlyLock: return "ABI只读保护";
        case R::ArzNotOpen: return "ARZ未就绪";
        case R::RuntimeSoulbound: return "运行时灵魂绑定";
        case R::ReplicaReadFailed: return "Replica读取失败";
        case R::Stacked: return "堆叠物品";
        case R::DbrSoulbound: return "DBR灵魂绑定";
        case R::NotEquipmentClass: return "非装备类型";
    }
    return "未知原因";
}

bool prepareCapture(void* item, ItemRecord& record, const char* source, bool verboseStashLog,
                    std::string* recordClassOut = nullptr) {
    if (!game::ports::canCreateManagedItem()) {
        if (verboseStashLog) {
            logf("CAPTURE %s拒收：缺少对象托管能力或处于只读保护（abiReadOnly=%d）",
                 source, game::ports::abiReadOnlyLock() ? 1 : 0);
        } else {
            GDIB_TRACE("XFER", "prepareCapture(%s) 拒绝：canCreateManagedItem=0 abiReadOnly=%d",
                       source, game::ports::abiReadOnlyLock() ? 1 : 0);
        }
        return false;
    }
    game::ports::ArchiveCheckDetail detail;
    if (!game::ports::readArchivableItem(item, record, verboseStashLog ? &detail : nullptr)) {
        if (verboseStashLog) {
            logf("CAPTURE %s拒收：原因=%s class=\"%s\" itemId=%u stack=%u base=\"%s\" prefix=\"%s\" suffix=\"%s\" enchant=\"%s\"",
                 source, archiveRejectReasonText(detail.reason), detail.recordClass.c_str(),
                 record.itemId, record.stackSize, record.baseRecord.c_str(),
                 record.prefixRecord.c_str(), record.suffixRecord.c_str(), record.enchantmentRecord.c_str());
        } else {
            GDIB_TRACE("XFER", "prepareCapture(%s) 拒收：非可存装备/灵魂绑定/堆叠或 ARZ 未就绪 base=\"%s\" stack=%u",
                       source, record.baseRecord.c_str(), record.stackSize);
        }
        return false;
    }
    if (recordClassOut) *recordClassOut = std::move(detail.recordClass);
    if (lib::isFull()) {
        notifyLibraryFull(source);
        return false;
    }
    return completeCaptureRecord(item, record);
}

bool captureItem(void* item) {
#if GDIB_DEBUG_TRACE
    const auto started = PerfClock::now();
#endif
    ItemRecord r;
    std::string recordClass;
    if (!prepareCapture(item, r, "共享仓库", /*verboseStashLog=*/true, &recordClass)) return false;

    if (!saveCapturedRecord(r, "共享仓库")) {
        logf("CAPTURE 共享仓库失败：存储写入失败，物品留在仓库 [E501] itemId=%u class=\"%s\" base=\"%s\"",
             r.itemId, recordClass.c_str(), r.baseRecord.c_str());
        overlay::showAlertToast("装备存入盒子失败 [E501]",
                                "本次装备已留在共享仓库中，请检查磁盘空间或 Steam 同步状态后重试", 4500);
        return false;
    }
    const bool recycled = game::ports::recycleObject(item);
#if GDIB_DEBUG_TRACE
    GDIB_DBG_LOG("PERF CAPTURE 共享仓库 id=%u 贴图名=\"%s\" 回收对象=%d 总计=%.3fms", r.id,
                 r.bitmapName.empty() ? "(空)" : r.bitmapName.c_str(), recycled ? 1 : 0,
                 perfMs(PerfClock::now() - started));
#endif
    runtime::incrementCaptured();
    // 共享仓库路径无论 Release 还是 Debug 均保留详细入库字段，便于定位用户无法存入或装备识别异常问题。
    logf("CAPTURE 共享仓库成功 id=%u itemId=%u lv=%u mode=%s mod=\"%s\" class=\"%s\" lines=%zu recycled=%d "
         "base=%s prefix=%s suffix=%s modifier=%s materia=%s enchant=%s transmute=%s asc1=%s asc2=%s seed=%u var1=%u",
         r.id, r.itemId, r.level, r.hardcore ? "专家" : "普通",
         r.mod.empty() ? "(原版)" : r.mod.c_str(), recordClass.c_str(), r.lines.size(), recycled ? 1 : 0,
         r.baseRecord.c_str(), r.prefixRecord.c_str(), r.suffixRecord.c_str(), r.modifierRecord.c_str(),
         r.materiaRecord.c_str(), r.enchantmentRecord.c_str(), r.transmuteRecord.c_str(),
         r.ascendant1.c_str(), r.ascendant2.c_str(), r.seed, r.var1);
    return true;
}

std::string shortenUtf8ModLabel(std::string_view mod, size_t maxChars = 32) {
    if (mod.empty()) return "(原版)";
    size_t i = 0;
    size_t chars = 0;
    while (i < mod.size() && chars < maxChars) {
        const unsigned char c = static_cast<unsigned char>(mod[i]);
        const size_t step = text::utf8Length(c);
        if (i + step > mod.size()) break;
        i += step;
        ++chars;
    }
    if (i >= mod.size()) return std::string(mod);
    return std::string(mod.substr(0, i)) + "...";
}

}  // namespace item_transfer_detail

namespace item_transfer {

bool canObserveGroundPickup() {
    if (runtime::mainThreadId() != GetCurrentThreadId()) return false;
    void* const engine = runtime::gameEngine();
    return runtime::captureReady() && runtime::groundPickupAvailable() &&
           platform::user_prefs::interaction().groundPickup &&
           engine && runtime::worldAlive() && game::ports::isSinglePlayer() &&
           vault::canDeposit(engine, /*isRefreshBusy=*/false);
}

bool tryCaptureGroundPickup(void* player, void* item) {
    using namespace item_transfer_detail;
    if (!canObserveGroundPickup()) return false;
    if (!player || !item || player != game::ports::mainPlayer(runtime::gameEngine())) return false;

    ItemRecord record;
    if (!prepareCapture(item, record, "地面拾取", /*verboseStashLog=*/false)) return false;
    if (!saveCapturedRecord(record, "地面拾取")) {
        logf("CAPTURE 地面拾取：存储写入失败，装备退回角色背包 [E502]");
        overlay::showAlertToast("地面自动入库失败 [E502]",
                                "本次装备已改回角色背包，请检查磁盘空间或 Steam 同步状态后重试", 4500);
        return false;
    }
    runtime::incrementCaptured();
    logf("CAPTURE 地面拾取 id=%u itemId=%u mode=%s mod=\"%s\" base=%s", record.id, record.itemId,
         record.hardcore ? "专家" : "普通", record.mod.empty() ? "(原版)" : record.mod.c_str(),
         record.baseRecord.c_str());
    return true;
}

bool tryCapture(void* sack, void* item) {
    using namespace item_transfer_detail;
    if (g_xfer.inserting || !item || !sack) return false;
    const uint32_t mainTid = runtime::mainThreadId();
    if (mainTid != 0 && mainTid != GetCurrentThreadId()) return false;
    void* const engine = runtime::gameEngine();
    if (!runtime::worldAlive() || !game::ports::isTransferOpen(engine)) return false;
    if (sack != intakeSack()) return false;
    if (!runtime::captureReady() || !vault::canDeposit(engine, /*isRefreshBusy=*/false)) {
        logf("CAPTURE 共享仓库拦截：前置条件未就绪（captureReady=%d abiReadOnly=%d pendingRemoval=%d canDeposit=%d）",
             runtime::captureReady() ? 1 : 0, game::ports::abiReadOnlyLock() ? 1 : 0,
             vault::hasPendingRemoval() ? 1 : 0, vault::canDeposit(engine, false) ? 1 : 0);
        return false;
    }
    return captureItem(item);
}

size_t sackCount() { return item_transfer_detail::transferSackCount(); }

void processInserts(bool isRefreshBusy, uint64_t now) {
    using namespace item_transfer_detail;
    void* const engine = runtime::gameEngine();
    if (!engine) return;
    if (vault::hasPendingRemoval()) desc_refresh::cancelIfRunning("取回补删优先让路");
    if (vault::retryPendingRemoval(engine, /*isRefreshBusy=*/false, now)) return;
    if (!vault::canProcessInserts(engine, /*isRefreshBusy=*/false)) return;
    if (!runtime::stashOpen()) {
        g_xfer.insertRetryAtMs = 0;
        g_xfer.fullToastShown = false;
        g_xfer.addRejectToastId = 0;
        uint32_t id = 0;
        if (lib::pendingFront(id)) {
            if (id != g_xfer.waitLogFrontId) {
                g_xfer.waitLogFrontId = id;
                GDIB_TRACE("XFER", "INSERT 等待：共享仓库未打开（队首 id=%u 队列=%zu）",
                           id, lib::pendingCount());
            }
        } else {
            g_xfer.waitLogFrontId = 0;
        }
        return;
    }
    g_xfer.waitLogFrontId = 0;
    void* curPlayer = game::ports::mainPlayer(engine);
    if (!curPlayer || !runtime::worldAlive()) return;
    if (now < g_xfer.insertRetryAtMs) return;

    constexpr auto kInsertFrameBudget = std::chrono::milliseconds(10);
    constexpr int kMaxItemsPerFrame = 8;
    const auto frameStarted = PerfClock::now();
    int insertedThisFrame = 0;
    int processedThisFrame = 0;
    int rejectedModeCount = 0;
    bool firstRejectedItemHc = false;
    int rejectedModCount = 0;
    std::string firstRejectedItemMod;
    std::string firstRejectedCurMod;

    while (processedThisFrame < kMaxItemsPerFrame) {
        if (!runtime::stashOpen() || !vault::canProcessInserts(engine, /*isRefreshBusy=*/false)) break;

        uint32_t id = 0;
        if (!lib::pendingFront(id)) {
            g_xfer.fullToastShown = false;
            break;
        }
        desc_refresh::cancelIfRunning("取装备优先让路");

        ItemRecord r;
        if (!lib::read(id, r) || r.returnState == ReturnState::Returned) {
            lib::pendingDrop(id);
            ++processedThisFrame;
            if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
            continue;
        }
        const uint64_t itemSig = vault::itemContentSignature(r);
        uint64_t curVaultId = 0;
        const auto preCheck = vault::checkWithdraw(engine, id, &curVaultId);
        if (preCheck == vault::WithdrawCheck::Pause) {
            g_xfer.insertRetryAtMs = now + 1000;
            break;
        }
        if (preCheck == vault::WithdrawCheck::StaleItem) {
            lib::pendingDrop(id);
            ++processedThisFrame;
            if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
            continue;
        }

        const int mode = currentMode();
        if (mode < 0) {
            if (now - g_xfer.lastInsertFailLogMs > 10000) {
                g_xfer.lastInsertFailLogMs = now;
                logf("INSERT 暂停：拿不到当前模式（角色未加载）");
            }
            g_xfer.insertRetryAtMs = now + 1000;
            break;
        }
        if (r.hardcore != (mode == 1)) {
            lib::pendingDrop(id);
            logf("INSERT 丢弃 id=%u：这件属于%s模式，当前是%s模式", id, r.hardcore ? "专家" : "普通",
                 modeName(mode));
            if (rejectedModeCount == 0) firstRejectedItemHc = r.hardcore;
            ++rejectedModeCount;
            ++processedThisFrame;
            if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
            continue;
        }
        std::string curMod;
        if (!game::ports::queryActiveModName(curMod)) {
            g_xfer.insertRetryAtMs = now + 1000;
            break;
        }
        if (!sameModName(r.mod, curMod)) {
            lib::pendingDrop(id);
            const std::string itemMod = normalizeModName(r.mod);
            logf("INSERT 丢弃 id=%u：装备来源 Mod=\"%s\" 与当前世界 Mod=\"%s\" 不一致", id,
                 itemMod.empty() ? "(原版)" : itemMod.c_str(),
                 curMod.empty() ? "(原版)" : curMod.c_str());
            if (rejectedModCount == 0) {
                firstRejectedItemMod = itemMod;
                firstRejectedCurMod = curMod;
            }
            ++rejectedModCount;
            ++processedThisFrame;
            if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
            continue;
        }

#if GDIB_DEBUG_TRACE
        const auto itemT0 = PerfClock::now();
        GDIB_TRACE("XFER", "INSERT[1/4] 开始 id=%u base=%s stackSize=1", id, r.baseRecord.c_str());
#endif
        game::ports::ManagedItem created = game::ports::createItemForWithdraw(r);
#if GDIB_DEBUG_TRACE
        const auto itemT1 = PerfClock::now();
        GDIB_TRACE("XFER", "INSERT[2/4] CreateItem -> %p (%.3fms)", created.get(), perfMs(itemT1 - itemT0));
#endif
        if (!created) {
            logf("INSERT 失败：CreateItem 返回空或 Replica 构造失败 [E503]");
            lib::pendingDrop(id);
            overlay::showAlertToast("装备取出失败 [E503]",
                                    "当前世界无法重建该装备（可能缺少对应 Mod 或资料片），装备仍安全留在盒子中", 5000);
            g_xfer.insertRetryAtMs = now + 1000;
            break;
        }
        if (!game::ports::verifyReconstructedItem(created.get(), r)) {
            logf("INSERT 失败：重建物品回读校验不一致 id=%u，已回收并保留库存记录 [E504]", id);
            lib::pendingDrop(id);
            overlay::showAlertToast("装备校验未通过，已取消取出 [E504]",
                                    "为防止装备属性残缺已拦截本次取出，装备仍安全留在盒子中", 5000);
            g_xfer.insertRetryAtMs = now + 1000;
            break;
        }
#if GDIB_DEBUG_TRACE
        const auto itemT2 = PerfClock::now();
#endif
        void* item = created.get();

        float pos[4] = {0, 0, 0, 0};
        size_t page = 0, pages = 0;
        void* sack = returnSack(item, pos, &page, &pages);
#if GDIB_DEBUG_TRACE
        const auto itemT3 = PerfClock::now();
        GDIB_TRACE("XFER", "INSERT[3/4] FindNextPosition -> %d page=%zu/%zu pos=(%.2f,%.2f) (%.3fms)",
                   sack ? 1 : 0, page, pages, pos[0], pos[1], perfMs(itemT3 - itemT2));
#endif
        if (sack && pages == 1)
            GDIB_TRACE("XFER", "INSERT 回填：共享仓库只有 1 页，直接放该页");
        if (!sack) {
            if (now - g_xfer.lastInsertFailLogMs > 10000) {
                g_xfer.lastInsertFailLogMs = now;
                if (pages <= 1)
                    logf("INSERT 暂停：共享仓库唯一一页已满，物品留在库里等待腾空（200ms 有界重试）");
                else
                    logf("INSERT 暂停：共享仓库倒数第二页（第 %zu/%zu 页）已满，物品留在库里等待腾空（200ms 有界重试）",
                         pages - 1, pages);
            }
            const size_t remain = lib::pendingCount();
            const bool shouldToast =
                !g_xfer.fullToastShown || remain != g_xfer.fullToastPendingCount || id != g_xfer.fullToastFrontId;
            if (shouldToast) {
                g_xfer.fullToastShown = true;
                g_xfer.fullToastPendingCount = remain;
                g_xfer.fullToastFrontId = id;
                char detail[192] = {};
                if (pages <= 1) {
                    std::snprintf(detail, sizeof(detail),
                                  "共享仓库空间不足，剩余 %zu 件待取回装备仍在盒子中，请清理空间后自动继续", remain);
                } else {
                    std::snprintf(detail, sizeof(detail),
                                  "倒数第二页（第 %zu 页）空间不足，剩余 %zu 件待取回装备仍在盒子中，请清理该页后自动继续",
                                  pages - 1, remain);
                }
                overlay::showWarnToast("共享仓库取货页已满 [W102]", detail, 4000);
            }
            g_xfer.insertRetryAtMs = now + 200;
            break;
        }

        const auto commitCheck = vault::checkWithdraw(engine, id, &curVaultId);
        if (commitCheck == vault::WithdrawCheck::Pause) {
            g_xfer.insertRetryAtMs = now + 1000;
            break;
        }
        if (commitCheck == vault::WithdrawCheck::StaleItem) {
            lib::pendingDrop(id);
            ++processedThisFrame;
            if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
            continue;
        }

#if GDIB_DEBUG_TRACE
        const auto itemT4 = PerfClock::now();
#endif
        const bool skipSound = (now - g_xfer.lastInsertSoundMs) < 300;
        g_xfer.inserting = true;
        const bool added = game::ports::callOriginalAddItem(sack, pos, item, skipSound);
        g_xfer.inserting = false;
#if GDIB_DEBUG_TRACE
        const auto itemT5 = PerfClock::now();
        GDIB_TRACE("XFER", "INSERT[4/4] AddItem -> %d (skipSound=%d %.3fms)", added ? 1 : 0,
                   skipSound ? 1 : 0, perfMs(itemT5 - itemT4));
#endif
        if (!added) {
            if (now - g_xfer.lastInsertFailLogMs > 10000) {
                g_xfer.lastInsertFailLogMs = now;
                logf("INSERT 失败：AddItem 拒绝，物品留在库里（临时对象当帧已回收，未修改存档）[E511]");
            }
            if (g_xfer.addRejectToastId != id) {
                g_xfer.addRejectToastId = id;
                overlay::showAlertToast("共享仓库暂未接收该装备 [E511]",
                                        "装备仍安全留在盒子中，请确认取货页空间正常或重开共享仓库后再试", 4500);
            }
            g_xfer.insertRetryAtMs = now + 1000;
            break;
        }
        g_xfer.addRejectToastId = 0;
        if (!skipSound) g_xfer.lastInsertSoundMs = now;

        created.release();
        runtime::incrementReturned();
        if (!vault::commitWithdraw(id, curVaultId, itemSig)) {
            break;
        }
        g_xfer.fullToastShown = false;
        logf("INSERT 成功 id=%u page=%zu/%zu base=%s", id, page, pages, r.baseRecord.c_str());
#if GDIB_DEBUG_TRACE
        const auto itemT6 = PerfClock::now();
        GDIB_DBG_LOG("XFER INSERT ok id=%u base=%s total=%.3fms (create=%.2f verify=%.2f find=%.2f add=%.2f commit=%.2f)",
                     id, r.baseRecord.c_str(), perfMs(itemT6 - itemT0),
                     perfMs(itemT1 - itemT0), perfMs(itemT2 - itemT1), perfMs(itemT3 - itemT2),
                     perfMs(itemT5 - itemT4), perfMs(itemT6 - itemT5));
#endif
        ++insertedThisFrame;
        ++processedThisFrame;

        if ((PerfClock::now() - frameStarted) >= kInsertFrameBudget) break;
    }

    if (rejectedModeCount > 0 || rejectedModCount > 0) {
        const int totalRejected = rejectedModeCount + rejectedModCount;
        if (rejectedModeCount > 0 && rejectedModCount > 0) {
            const std::string detail = "本批跳过 " + std::to_string(totalRejected) +
                                       " 件不匹配装备（跨模式 " + std::to_string(rejectedModeCount) +
                                       " 件，跨 Mod " + std::to_string(rejectedModCount) + " 件），装备仍留在盒子中";
            overlay::showWarnToast("部分装备与当前世界不匹配，已跳过 [W105]", detail.c_str(), 5000);
        } else if (rejectedModeCount > 0) {
            std::string detail;
            if (rejectedModeCount == 1) {
                detail = firstRejectedItemHc ? "该装备属于专家模式，当前为普通模式角色（装备仍留在盒子中）"
                                             : "该装备属于普通模式，当前为专家模式角色（装备仍留在盒子中）";
            } else {
                detail = "本批共跳过 " + std::to_string(rejectedModeCount) +
                         " 件与当前普通/专家模式不匹配的装备，装备仍保留在盒子中";
            }
            overlay::showWarnToast("装备模式不匹配，无法取回 [W103]", detail.c_str(), 5000);
        } else {
            const std::string srcLabel = shortenUtf8ModLabel(firstRejectedItemMod);
            const std::string curLabel = shortenUtf8ModLabel(firstRejectedCurMod);
            std::string detail;
            if (rejectedModCount == 1) {
                detail = "装备来源 Mod=\"" + srcLabel + "\" 与当前世界 Mod=\"" + curLabel + "\" 不一致，装备仍留在盒子中";
            } else {
                detail = "本批共跳过 " + std::to_string(rejectedModCount) +
                         " 件跨 Mod 装备（首件来源 Mod=\"" + srcLabel + "\"，当前世界 Mod=\"" + curLabel +
                         "\"），装备仍留在盒子中";
            }
            overlay::showWarnToast("跨 Mod 装备无法在此世界取回 [W104]", detail.c_str(), 5000);
        }
    }

    if (insertedThisFrame > 1) {
        GDIB_DBG_LOG("PERF INSERT 本帧批量回填 %d 件，剩余队列 %zu 件，用时=%.3fms",
                     insertedThisFrame, lib::pendingCount(), perfMs(PerfClock::now() - frameStarted));
    }
}

void requestInsert(uint32_t id) {
    if (vault::hasBlockingIssue() || vault::isDeletePendingFor(id)) return;
    if (!lib::enqueueInsert(id)) return;
    GDIB_TRACE("XFER", "请求取回 id=%u（队列 %zu）", id, lib::pendingCount());
}

void cancelPendingInserts() {
    if (item_transfer_detail::g_xfer.inserting) return;
    lib::cancelAllQueued();
    logf("已清空待入仓取回队列");
}

void resetForTest() {
    item_transfer_detail::g_xfer.reset();
}

}  // namespace item_transfer

}  // namespace gdia
