// 游戏静态资源与活跃 Mod 协调器实现：收口 ARZ / ARC / 图标 / 数据指纹 / 活体自检。
#include "game/world_resources.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <mutex>

#include "app/runtime_state.h"
#include "core/query.h"
#include "core/store_port.h"
#include "game/ports/stash_port.h"
#include "game/ports/world_port.h"
#include "platform/arc.h"
#include "platform/arz.h"
#include "platform/icons.h"
#include "platform/log.h"
#include "platform/paths.h"

namespace gdia::world_resources {
namespace {

struct WorldResourcesState {
    std::mutex modMu;
    bool modKnown = false;
    std::string activeMod;
    std::atomic<uint64_t> epoch{1};

    bool iconsInitialized = false;
    bool selfTestPassedOnce = false;
    std::string selfTestPassedMod;

    void reset() {
        {
            std::lock_guard<std::mutex> lk(modMu);
            modKnown = false;
            activeMod.clear();
        }
        epoch.fetch_add(1, std::memory_order_release);
        iconsInitialized = false;
        selfTestPassedOnce = false;
        selfTestPassedMod.clear();
    }
};

WorldResourcesState g_res;

void bumpEpoch() {
    g_res.epoch.fetch_add(1, std::memory_order_release);
}

}  // namespace

bool refreshActiveMod(std::string* outMod) {
    std::string mod;
    const bool ok = game::ports::queryActiveModName(mod);
    {
        std::lock_guard<std::mutex> lk(g_res.modMu);
        g_res.modKnown = ok;
        if (ok) g_res.activeMod = mod;
    }
    if (outMod && ok) *outMod = std::move(mod);
    return ok;
}

bool activeModKnown() {
    std::lock_guard<std::mutex> lk(g_res.modMu);
    return g_res.modKnown;
}

std::string activeMod() {
    std::lock_guard<std::mutex> lk(g_res.modMu);
    return g_res.activeMod;
}

uint64_t resourceEpoch() {
    return g_res.epoch.load(std::memory_order_acquire);
}

bool gameDataLoaded() { return arz::isOpen(); }

std::string arzActiveMod() { return arz::activeMod(); }

bool isEquipmentRecord(const std::string& baseRecord) {
    return arz::isEquipmentClass(arz::classOf(baseRecord));
}

bool isSoulboundRecord(const std::string& baseRecord) {
    return arz::isSoulboundInDbr(baseRecord);
}

std::string_view itemClassification(const std::string& baseRecord) {
    return arz::classificationOf(baseRecord);
}

std::string_view itemTypeLabel(const ItemRecord& item) {
    return query::typeLabelOf(item, arz::classOf(item.baseRecord));
}

std::string offlineBitmapName(const ItemRecord& item) {
    if (!arz::isOpen()) return {};
    if (!item.transmuteRecord.empty()) {
        std::string bmp = arz::bitmapOf(item.transmuteRecord);
        if (!bmp.empty()) return bmp;
    }
    return arz::bitmapOf(item.baseRecord);
}

const text::Color* textStyleColor(uint32_t cls) {
    return arz::textStyleColor(cls);
}

std::string initForStartup() {
    std::string mod;
    if (!refreshActiveMod(&mod)) mod = game::ports::activeModName();
    if (!arz::isOpen() || arz::activeMod() != mod) {
        const std::string& root = platform::gameRoot();
        if (!root.empty()) {
            const auto tArz = PerfClock::now();
            if (arz::openAll(root, mod)) {
                bumpEpoch();
                logf("ARZ 已打开（%zu 条记录，含资料片库 mod=\"%s\"）",
                     arz::recordCount(), mod.empty() ? "(原版)" : mod.c_str());
            }
            logPerfMem("initStore.arzOpenAll", perfMs(PerfClock::now() - tArz));
        }
    }
    if (!mod.empty()) icons::requestModReload(mod);
    descSetTypeResolver(itemTypeLabel);
    return mod;
}

void syncActiveMod() {
    const std::string& root = platform::gameRoot();
    if (root.empty()) return;
    std::string mod;
    if (!refreshActiveMod(&mod)) return;
    if (!arz::isOpen() || arz::activeMod() != mod) {
        if (arz::openAll(root, mod)) {
            logf("ARZ 已随活跃 Mod 切换重载（mod=\"%s\" 记录=%zu）",
                 mod.empty() ? "(原版)" : mod.c_str(), arz::recordCount());
        } else if (arz::isOpen()) {
            // 切换失败时旧包仍完整，但不能拿上个世界的同路径记录解释当前装备。
            arz::close();
            logf("ARZ 新来源加载失败，已停用旧来源并等待重试");
        }
        bumpEpoch();
    }
    if (!arc::isOpen() || arc::activeMod() != mod) {
        icons::requestModReload(mod);
    }
}

void pumpIconsForDevice(ID3D11Device* device) {
    if (!device) return;
    if (!g_res.iconsInitialized) {
        g_res.iconsInitialized = true;
        const auto totalStarted = PerfClock::now();
        logPerfMem("overlay.loadIconsOnce.begin", 0.0);
        const std::string& gameDir = platform::gameRoot();
        const std::string curMod = arz::isOpen() ? arz::activeMod() : activeMod();

        const auto tArc = PerfClock::now();
        if (arc::openAll(gameDir, curMod))
            logf("ARC 已打开（%zu 个条目，含资料片包）", arc::entryCount());
        else
            logf("ARC 打开失败: %s", gameDir.c_str());
        {
            char extra[96] = {};
            std::snprintf(extra, sizeof(extra), "entries=%zu", arc::entryCount());
            logPerfMem("overlay.arcOpenAll", perfMs(PerfClock::now() - tArc), extra);
        }

        const auto tArz = PerfClock::now();
        if (!arz::isOpen()) {
            if (arz::openAll(gameDir, curMod)) {
                bumpEpoch();
                logf("ARZ 已打开（%zu 条记录，含资料片库）", arz::recordCount());
            } else {
                logf("ARZ 打开失败: %s", gameDir.c_str());
            }
        }
        {
            char extra[96] = {};
            std::snprintf(extra, sizeof(extra), "records=%zu", arz::recordCount());
            logPerfMem("overlay.arzOpenAll", perfMs(PerfClock::now() - tArz), extra);
        }

        const auto tPrepare = PerfClock::now();
        icons::prepare(device);
        logPerfMem("overlay.iconsPrepare", perfMs(PerfClock::now() - tPrepare));
        logPerfMem("overlay.loadIconsOnce.done", perfMs(PerfClock::now() - totalStarted));
    }
    icons::pump(device);
}

void runStartupSelfTestIfNeeded() {
    void* const engine = runtime::gameEngine();
    if (!engine || !runtime::worldAlive()) return;
    if (game::ports::abiReadOnlyLock()) return;
    if (!arz::isOpen()) return;
    const std::string& curMod = arz::activeMod();
    if (g_res.selfTestPassedOnce && g_res.selfTestPassedMod == curMod) return;

    const auto res = game::ports::runStartupSelfTest(engine);
    if (res.ok) {
        g_res.selfTestPassedOnce = true;
        g_res.selfTestPassedMod = curMod;
    }
}

std::string computeCurrentDataStamp() {
    std::string mod;
    if (!refreshActiveMod(&mod)) return {};
    return "mod|" + mod + "\n" + platform::buildDataStamp();
}

void resetForTest() {
    g_res.reset();
}

}  // namespace gdia::world_resources

namespace gdia {

void pumpGameIcons(ID3D11Device* device) {
    world_resources::pumpIconsForDevice(device);
}

}  // namespace gdia
