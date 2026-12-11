// GDIB × GDSF 只读 Provider 离线单测：
// 覆盖元数据自描述、未就绪保护、SC/HC 隔离、同底材 vs 同前后缀、Replica 全字段透传、短路遍历、版本增量刷新，
// 以及非游戏进程 LoadLibrary("GDIB.dll") 零副作用校验。
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "core/item.h"
#include "ext/gdsf_provider.h"

namespace gdia {
// 满足链接符号（测试通过 setProviderSourceForTest 注入假库存，不调用真实 bridge）
bool storeInitialized() { return false; }
void logf(const char*, ...) {}
namespace lib {
uint64_t version() { return 0; }
std::shared_ptr<const ItemList> snapshot(uint64_t* v) {
    if (v) *v = 0;
    return std::make_shared<const ItemList>();
}
}  // namespace lib
}  // namespace gdia

namespace {

int g_pass = 0;
int g_fail = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "[FAIL] %s (line %d)\n", msg, __LINE__);          \
            ++g_fail;                                                              \
        } else {                                                                   \
            ++g_pass;                                                              \
        }                                                                          \
    } while (0)

std::atomic<bool> g_mockReady{false};
std::atomic<uint64_t> g_mockVersion{1};
std::shared_ptr<const gdia::ItemList> g_mockList = std::make_shared<const gdia::ItemList>();

bool mockIsReady() { return g_mockReady.load(); }
uint64_t mockVersion() { return g_mockVersion.load(); }
std::shared_ptr<const gdia::ItemList> mockSnapshot(uint64_t* v) {
    if (v) *v = g_mockVersion.load();
    return g_mockList;
}

gdia::ItemPtr makeRecord(
    uint32_t id,
    bool hardcore,
    gdia::ReturnState state,
    const char* base,
    const char* prefix,
    const char* suffix,
    uint32_t seed) {
    auto r = std::make_shared<gdia::ItemRecord>();
    r->id = id;
    r->hardcore = hardcore;
    r->returnState = state;
    r->level = 94;
    r->baseRecord = base ? base : "";
    r->prefixRecord = prefix ? prefix : "";
    r->suffixRecord = suffix ? suffix : "";
    r->seed = seed;
    r->seedRerolls = 2;
    r->affixRerolls = 1;
    r->var1 = 3;
    r->ascendant1 = "records/items/lootaffixes/ascended/a01.dbr";
    return r;
}

GdsfExtValue makeI32(int32_t v) {
    GdsfExtValue x{};
    x.type = GDSF_VAL_INT32;
    x.i32 = v;
    return x;
}

struct VisitLog {
    std::vector<uint64_t> ids;
    std::vector<uint32_t> seeds;
    std::vector<std::string> asc1s;
    size_t stopAfter = 0;
};

int32_t testVisitor(const GdsfExtElemV1* elem, void* ctx) {
    auto* log = static_cast<VisitLog*>(ctx);
    if (!elem || !elem->replica || elem->structSize < sizeof(GdsfExtElemV1)) return 1;
    log->ids.push_back(elem->replica->stableElemId);
    log->seeds.push_back(elem->replica->seed);
    log->asc1s.push_back(elem->replica->ascendant1 ? elem->replica->ascendant1 : "");
    if (log->stopAfter > 0 && log->ids.size() >= log->stopAfter) return 1;
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const GdsfProviderDesc* desc = gdsf_export_provider();
    CHECK(desc != nullptr, "gdsf_export_provider non-null");
    CHECK(desc->structSize == sizeof(GdsfProviderDesc), "structSize matches");
    CHECK(desc->abiVersion == GDSF_EXT_ABI_VERSION, "abiVersion == 3");
    CHECK(std::strcmp(desc->providerId, "stash") == 0, "providerId == stash (standard GDSF stash contract)");
    CHECK(std::strcmp(desc->displayName, "GDIB 装备盒") == 0, "displayName == GDIB 装备盒");
    CHECK(desc->functionCount == 1 && desc->functions != nullptr, "1 scalar function");
    CHECK(desc->collectionCount == 1 && desc->collections != nullptr, "1 collection function");
    CHECK(std::strcmp(desc->functions[0].name, "count_same_base") == 0, "scalar name count_same_base");
    CHECK(desc->functions[0].argc == 2, "count_same_base has 2 args");
    CHECK(std::strcmp(desc->collections[0].name, "same_base") == 0, "collection name same_base");
    CHECK(desc->collections[0].argc == 2, "same_base has 2 args");

    gdia::ext::ProviderSourceHooks hooks{&mockIsReady, &mockVersion, &mockSnapshot};
    gdia::ext::setProviderSourceForTest(&hooks);

    // 1. 未就绪保护：返回 GDSF_EXT_UNAVAILABLE，getStateVersion 返回 0
    g_mockReady.store(false);
    CHECK(desc->getStateVersion(desc->userData) == 0, "version == 0 when store not ready");
    GdsfItemViewV1 queryItem{};
    queryItem.structSize = sizeof(GdsfItemViewV1);
    queryItem.isHardcore = 0;
    queryItem.baseRecord = "records/items/gearaccessories/necklaces/c053_necklace.dbr";
    queryItem.prefixRecord = "records/items/lootaffixes/prefix/p01.dbr";
    queryItem.suffixRecord = "records/items/lootaffixes/suffix/s01.dbr";
    GdsfExtValue args[2] = {makeI32(0), makeI32(0)};
    GdsfExtValue out{};
    CHECK(desc->functions[0].fn(&queryItem, args, 2, &out, desc->userData) == GDSF_EXT_UNAVAILABLE,
          "count returns UNAVAILABLE when not ready");

    // 2. 填充混合模式与不同状态的库存
    auto list1 = std::make_shared<gdia::ItemList>();
    list1->push_back(makeRecord(101, false, gdia::ReturnState::Available,
        "Records\\Items\\GearAccessories\\Necklaces\\C053_Necklace.dbr",
        "records/items/lootaffixes/prefix/p01.dbr", "records/items/lootaffixes/suffix/s01.dbr", 1111));
    list1->push_back(makeRecord(102, false, gdia::ReturnState::Available,
        "records/items/gearaccessories/necklaces/c053_necklace.dbr",
        "records/items/lootaffixes/prefix/p02.dbr", "records/items/lootaffixes/suffix/s02.dbr", 2222));
    list1->push_back(makeRecord(103, false, gdia::ReturnState::Returned,
        "records/items/gearaccessories/necklaces/c053_necklace.dbr",
        "records/items/lootaffixes/prefix/p01.dbr", "records/items/lootaffixes/suffix/s01.dbr", 3333));
    list1->push_back(makeRecord(104, true, gdia::ReturnState::Available,
        "records/items/gearaccessories/necklaces/c053_necklace.dbr",
        "records/items/lootaffixes/prefix/p01.dbr", "records/items/lootaffixes/suffix/s01.dbr", 4444));
    list1->push_back(makeRecord(105, false, gdia::ReturnState::Available,
        "records/items/gearhead/d001_head.dbr", "", "", 5555));
    g_mockList = list1;
    g_mockVersion.store(10);
    g_mockReady.store(true);

    CHECK(desc->getStateVersion(desc->userData) == 11, "version == lib::version + 1");

    // 2a. scope=0 (SC), match_mode=0 (同底材)：命中 101 + 102 = 2（排除 Returned 103 和 HC 104）
    args[0] = makeI32(0);
    args[1] = makeI32(0);
    CHECK(desc->functions[0].fn(&queryItem, args, 2, &out, desc->userData) == GDSF_EXT_OK, "count SC same_base OK");
    CHECK(out.type == GDSF_VAL_INT32 && out.i32 == 2, "count SC same_base == 2");

    // 2b. scope=1 (SC+HC), match_mode=0 (同底材)：命中 101 + 102 + 104 = 3
    args[0] = makeI32(1);
    args[1] = makeI32(0);
    CHECK(desc->functions[0].fn(&queryItem, args, 2, &out, desc->userData) == GDSF_EXT_OK, "count ALL same_base OK");
    CHECK(out.type == GDSF_VAL_INT32 && out.i32 == 3, "count ALL same_base == 3");

    // 2c. scope=0 (SC), match_mode=1 (同底材且同前后缀)：仅命中 101 = 1
    args[0] = makeI32(0);
    args[1] = makeI32(1);
    CHECK(desc->functions[0].fn(&queryItem, args, 2, &out, desc->userData) == GDSF_EXT_OK, "count SC exact affix OK");
    CHECK(out.type == GDSF_VAL_INT32 && out.i32 == 1, "count SC exact affix == 1");

    // 3. 集合迭代：透传完整 GdsfItemReplicaV1 + 支持短路终止
    VisitLog vlog;
    args[0] = makeI32(0);
    args[1] = makeI32(0);
    CHECK(desc->collections[0].iterateFn(&queryItem, args, 2, &testVisitor, &vlog, desc->userData) == GDSF_EXT_OK,
          "iterate SC same_base OK");
    CHECK(vlog.ids.size() == 2 && vlog.ids[0] == 101 && vlog.ids[1] == 102, "visited 101 & 102");
    CHECK(vlog.seeds.size() == 2 && vlog.seeds[0] == 1111 && vlog.seeds[1] == 2222, "replica seeds intact");
    CHECK(vlog.asc1s[0] == "records/items/lootaffixes/ascended/a01.dbr", "replica ascendant1 intact");

    VisitLog shortLog;
    shortLog.stopAfter = 1;
    CHECK(desc->collections[0].iterateFn(&queryItem, args, 2, &testVisitor, &shortLog, desc->userData) == GDSF_EXT_OK,
          "short-circuit iterate OK");
    CHECK(shortLog.ids.size() == 1, "visitor short-circuit respected");

    // 4. 库存变更后版本递增，索引自动刷新
    auto list2 = std::make_shared<gdia::ItemList>(*list1);
    list2->push_back(makeRecord(106, false, gdia::ReturnState::Available,
        "records/items/gearaccessories/necklaces/c053_necklace.dbr", "", "", 6666));
    g_mockList = list2;
    g_mockVersion.store(11);
    CHECK(desc->getStateVersion(desc->userData) == 12, "version updated to 12");
    CHECK(desc->functions[0].fn(&queryItem, args, 2, &out, desc->userData) == GDSF_EXT_OK && out.i32 == 3,
          "index refreshed -> count SC same_base == 3");

    // 5. 若传入编译好的 GDIB.dll 路径，校验非游戏进程加载零副作用并可导出 gdsf_export_provider
    if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
        HMODULE mod = LoadLibraryA(argv[1]);
        CHECK(mod != nullptr, "LoadLibrary(GDIB.dll) succeeded in non-game process");
        if (mod) {
            auto expFn = reinterpret_cast<GdsfExportProviderFn>(
                reinterpret_cast<void*>(GetProcAddress(mod, "gdsf_export_provider")));
            CHECK(expFn != nullptr, "GDIB.dll exports gdsf_export_provider");
            if (expFn) {
                const GdsfProviderDesc* dllDesc = expFn();
                CHECK(dllDesc != nullptr && std::strcmp(dllDesc->providerId, "stash") == 0 &&
                      std::strcmp(dllDesc->displayName, "GDIB 装备盒") == 0 &&
                      dllDesc->functionCount == 1 && dllDesc->collectionCount == 1,
                      "GDIB.dll exported descriptor matches standard stash contract");
            }
            FreeLibrary(mod);
        }
    }

    gdia::ext::setProviderSourceForTest(nullptr);
    std::printf("gdib_gdsf_provider_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
