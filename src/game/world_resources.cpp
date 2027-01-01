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
#include "game/ports/abi_guard.h"
#include "game/ports/abi_self_test.h"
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

    bool reloadDatabase = true;  // 游戏线程
    uint64_t iconsEpoch = 0;     // 渲染线程
    std::atomic<bool> retryArc{false};
    bool selfTestPassedOnce = false;
    std::string selfTestPassedMod;

    void reset() {
        {
            std::lock_guard<std::mutex> lk(modMu);
            modKnown = false;
            activeMod.clear();
        }
        epoch.fetch_add(1, std::memory_order_release);
        reloadDatabase = true;
        iconsEpoch = 0;
        retryArc.store(false);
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
        if (ok && g_res.activeMod != mod) {
            g_res.activeMod = mod;
            g_res.reloadDatabase = true;
        }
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


bool isEquipmentRecord(const std::string& baseRecord) {
    return arz::isEquipmentClass(arz::classOf(baseRecord));
}

bool isSoulboundRecord(const std::string& baseRecord) {
    return arz::isSoulboundInDbr(baseRecord);
}

std::string itemClassification(const std::string& baseRecord) {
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

std::optional<text::Color> textStyleColor(uint32_t cls) {
    return arz::textStyleColor(cls);
}

static void loadDatabase(const std::string& mod) {
    if (!g_res.reloadDatabase && arz::isOpen()) return;
    const auto& root = platform::gameRoot();
    if (root.empty()) return;
    const auto started = PerfClock::now();
    if (arz::openAll(root, mod)) {
        g_res.reloadDatabase = false;
        logf("ARZ 已打开（%zu 条记录，mod=%s）", arz::recordCount(), mod.c_str());
    } else {
        arz::close();
        logf("ARZ 新来源加载失败，已停用旧来源并等待重试");
    }
    bumpEpoch();
    logPerfMem("initStore.arzOpenAll", perfMs(PerfClock::now() - started));
}

std::string initForStartup() {
    std::string mod;
    if (!refreshActiveMod(&mod)) mod = game::ports::activeModName();
    loadDatabase(mod);
    descSetTypeResolver(itemTypeLabel);
    return mod;
}

void syncActiveMod() {
    std::string mod;
    if (!refreshActiveMod(&mod)) return;
    loadDatabase(mod);
    if (!arc::isOpen()) g_res.retryArc.store(true);
}

void pumpIconsForDevice(ID3D11Device* device) {
    if (!device) return;
    const auto epoch = resourceEpoch();
    const bool retry = g_res.retryArc.exchange(false);
    if (g_res.iconsEpoch != epoch || retry) {
        const auto started = PerfClock::now();
        const auto mod = activeMod();
        const bool ready = arc::openAll(platform::gameRoot(), mod);
        icons::shutdown();
        icons::prepare(device);
        g_res.iconsEpoch = epoch;
        logf("ARC %s（%zu 个条目，mod=%s）", ready ? "已打开" : "打开失败", arc::entryCount(), mod.c_str());
        logPerfMem("overlay.arcOpenAll", perfMs(PerfClock::now() - started));
    }
    icons::pump(device);
}

void runStartupSelfTestIfNeeded() {
    void* const engine = runtime::gameEngine();
    if (!engine || !runtime::worldAlive()) return;
    if (game::ports::abiReadOnlyLock()) return;
    if (!arz::isOpen()) return;
    const std::string curMod = activeMod();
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
