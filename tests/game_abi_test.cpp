// 游戏本地符号 / Hook / ABI 契约离线测试：不依赖真实游戏进程。
// 由 build.ps1 -Test 编译并运行（退出码非 0 即失败）。
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dxgi1_2.h>

#include "game/api.h"
#include "game/hook_plan.h"
#include "game/replica.h"
#include "game/symbols.h"

// symbols.cpp 使用 gdia::logf；测试中提供空实现避免拖入平台日志模块。
namespace gdia {
void logf(const char*, ...) {}
}  // namespace gdia

namespace {

int g_fail = 0;
int g_pass = 0;

void check(bool cond, const char* expr, int line) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("FAIL  行 %d：%s\n", line, expr);
    }
}

#define CHECK(cond) check((cond), #cond, __LINE__)

// ---- 1) 编译期结构体布局与 DXGI COM 契约校验

// 与 version_spec.h 中 kRttiParent 一致
struct TestRttiClassInfo {
    uint8_t reserved[0x10];
    const TestRttiClassInfo* parent;
};
static_assert(offsetof(TestRttiClassInfo, parent) == gdia::game::abi::GameLayout::kRttiParent,
              "RTTI_ClassInfo::parent 应与 version_spec.h::kRttiParent 一致");

static_assert(sizeof(gdia::RacialBonusDamageOut) >= 8, "RacialBonusDamageOut 尺寸应至少 8 字节");
static_assert(offsetof(gdia::RacialBonusDamageOut, absolute) == 0, "RacialBonusDamageOut::absolute");
static_assert(offsetof(gdia::RacialBonusDamageOut, percent) == 4, "RacialBonusDamageOut::percent");

// DXGI 槽位与 Present1 4 参数契约（编译期防回归）
static_assert(
    std::is_same<decltype(&IDXGISwapChain::Present),
                 HRESULT (STDMETHODCALLTYPE IDXGISwapChain::*)(UINT, UINT)>::value,
    "IDXGISwapChain::Present 签名不匹配");
static_assert(
    std::is_same<decltype(&IDXGISwapChain::ResizeBuffers),
                 HRESULT (STDMETHODCALLTYPE IDXGISwapChain::*)(UINT, UINT, UINT, DXGI_FORMAT, UINT)>::value,
    "IDXGISwapChain::ResizeBuffers 签名不匹配");
static_assert(
    std::is_same<decltype(&IDXGISwapChain1::Present1),
                 HRESULT (STDMETHODCALLTYPE IDXGISwapChain1::*)(UINT, UINT, const DXGI_PRESENT_PARAMETERS*)>::value,
    "IDXGISwapChain1::Present1 必须包含 UINT SyncInterval + UINT PresentFlags + const DXGI_PRESENT_PARAMETERS*");

// api.h 关键函数指针契约（防误改参数个数或隐式 sret 丢失）
static_assert(std::is_same_v<gdia::GetReplicaFn, void (*)(const void*, gdia::Replica*)>,
              "GetItemReplicaInfo 必须写入完整的原生副本");
static_assert(std::is_same_v<gdia::CreateItemFn, void* (*)(const gdia::Replica*)>,
              "CreateItem 是静态方法，首参为只读副本");
static_assert(std::is_same_v<gdia::GetPlayerTransferFn, gdia::MsvcVectorView<void*>* (*)(void*)>,
              "GetPlayerTransfer 返回仓库页指针向量的引用");
static_assert(std::is_same<gdia::GetModNameFn, const void* (*)(const void*)>::value,
              "GetModNameFn 应接收 const GameInfo* 并返回 const std::string*");
static_assert(std::is_same<gdia::LocMgrInstanceFn, void* (*)()>::value,
              "LocMgrInstanceFn 应为 0 参静态函数返回 LocalizationManager*");
static_assert(std::is_same<gdia::LocMgrGetLanguageFn, const void* (*)(const void*)>::value,
              "LocMgrGetLanguageFn 应接收 const LocalizationManager* 并返回 const std::string*");
static_assert(std::is_same<gdia::LocMgrGetPathFn, void* (*)(const void*, void*)>::value,
              "LocMgrGetPathFn 必须携带 MSVC x64 隐式 sret 指针 (locMgr, outStdString)");
static_assert(std::is_same<gdia::PassLootFilterFn, bool (*)(const void*, int)>::value,
              "PassLootFilterFn 签名不匹配");
static_assert(std::is_same<gdia::ToggleLootBeamFn, void (*)(void*, bool)>::value,
              "ToggleLootBeamFn 签名不匹配");
static_assert(std::is_same<gdia::AppendDetailMapFn, void (*)(void*, void*)>::value,
              "AppendDetailMapFn 签名不匹配");
static_assert(
    std::is_same<gdia::FindNextPositionFn, bool (*)(const void*, const void*, void*, bool)>::value,
    "FindNextPositionFn 签名不匹配");
static_assert(
    std::is_same<gdia::AddItemFn, bool (*)(void*, const void*, void*, bool)>::value,
    "AddItemFn 签名不匹配");
static_assert(
    std::is_same<gdia::AddItemDropFn, bool (*)(void*, void*, bool, bool)>::value,
    "AddItemDropFn 签名不匹配");
static_assert(
    std::is_same<gdia::ContributeRacialDmgFn, void (*)(const void*, const void*, void*, float)>::value,
    "ContributeRacialDmgFn 签名不匹配");
static_assert(
    std::is_same<gdia::ActorDetachFn, void (*)(void*, void*)>::value,
    "ActorDetachFn 签名不匹配");
static_assert(
    std::is_same<gdia::GetDisplayTextFn, void (*)(const void*, const void*, gdia::MsvcGameTextVector*, bool)>::value,
    "GetDisplayTextFn 签名不匹配");
static_assert(
    std::is_same<gdia::GetBitmapNameFn, void (*)(const void*, gdia::MsvcString*)>::value,
    "GetBitmapNameFn 签名不匹配");

// ---- 2) MSVC SSO 与分配器测试（含长串改短串回归测试）
void testMsvcStringSsoAndAlloc() {
    using namespace gdia;

    // 2.1 短串（cap == 15，走内联 buf）
    MsvcString s;
    initMsvcString(s);
    CHECK(s.size == 0);
    CHECK(s.cap == 15);
    CHECK(readMsvcString(s).empty());

    writeMsvcString(s, "short_15_bytes!");
    CHECK(s.size == 15);
    CHECK(s.cap == 15);
    CHECK(readMsvcString(s) == "short_15_bytes!");
    freeMsvcString(s);
    CHECK(s.size == 0 && s.cap == 15);

    // 2.2 长串（cap >= 16，走堆指针）
    const std::string longPath = "records/items/gearweapons/swords1h/d001_synthetic_sword.dbr";
    writeMsvcString(s, longPath);
    CHECK(s.size == longPath.size());
    CHECK(s.cap >= 16);
    CHECK(s.ptr != nullptr);
    CHECK(readMsvcString(s) == longPath);

    // 2.3 关键回归：长串原地缩成短串（cap 仍 >= 16，内容仍在 s.ptr 而非 s.buf！）
    std::memcpy(s.ptr, "abc", 4);
    s.size = 3;
    CHECK(readMsvcString(s) == "abc");
    freeMsvcString(s);
    CHECK(s.size == 0 && s.cap == 15);

    // 2.4 脏数据保护与严格读写契约（G07）：inline cap < 16 但 size > 15、堆串 ptr==nullptr、超限均拒绝
    MsvcString badInline = {};
    badInline.cap = 15;
    badInline.size = 32;
    CHECK(readMsvcString(badInline).empty());
    std::string strictOut = "keep";
    CHECK(!tryReadMsvcString(badInline, strictOut));

    MsvcString badHeap = {};
    badHeap.cap = 31;
    badHeap.size = 4;
    badHeap.ptr = nullptr;
    CHECK(!tryReadMsvcString(badHeap, strictOut));

    MsvcString tooLong = {};
    initMsvcString(tooLong);
    CHECK(!tryWriteMsvcString(tooLong, std::string(16385, 'a')));
    CHECK(tooLong.size == 0 && tooLong.cap == 15);

    // MsvcVectorView 边界守卫
    int arr[4] = {10, 20, 30, 40};
    size_t vCount = 99;
    MsvcVectorView<int> goodVec{arr, arr + 4, arr + 4};
    CHECK(goodVec.valid(16, vCount) && vCount == 4 && !goodVec.empty());
    MsvcVectorView<int> emptyVec{nullptr, nullptr, nullptr};
    CHECK(emptyVec.valid(16, vCount) && vCount == 0 && emptyVec.empty());
    MsvcVectorView<int> badOrder{arr + 2, arr, arr + 4};
    CHECK(!badOrder.valid(16, vCount));
    auto* fakeBase = reinterpret_cast<int*>(uintptr_t(0x100000));
    auto* fakeFarEnd = reinterpret_cast<int*>(uintptr_t(0x100000) + 100000u * sizeof(int));
    MsvcVectorView<int> badCount{fakeBase, fakeFarEnd, fakeFarEnd};
    CHECK(!badCount.valid(1024, vCount));

    // 2.5 MsvcWString：短宽串 + 堆宽串缩成短宽串（cap >= 8，size <= 7）
    MsvcWString ws = {};
    ws.cap = 7;
    const wchar_t shortW[] = L"测试剑";
    std::memcpy(ws.buf, shortW, sizeof(shortW));
    ws.size = 3;
    CHECK(toUtf8(ws) == "测试剑");

    wchar_t* heapW = static_cast<wchar_t*>(msvcAllocate(32 * sizeof(wchar_t)));
    CHECK(heapW != nullptr);
    const wchar_t shrunkW[] = L"短词";
    std::memcpy(heapW, shrunkW, sizeof(shrunkW));
    MsvcWString wsShrunk = {};
    wsShrunk.ptr = heapW;
    wsShrunk.size = 2;
    wsShrunk.cap = 31;  // cap >= 8，但 size == 2 <= 7
    CHECK(toUtf8(wsShrunk) == "短词");
    freeMsvcWString(wsShrunk);
    CHECK(wsShrunk.size == 0 && wsShrunk.cap == 7);

    // 2.6 >= 4096 字节大块分配：32 字节对齐并在 [ptr - 8] 保存原始指针
    void* big = msvcAllocate(4096);
    CHECK(big != nullptr);
    CHECK((reinterpret_cast<uintptr_t>(big) & 0x1Fu) == 0);
    msvcDeallocate(big, 4096);

    void* big2 = msvcAllocate(8192);
    CHECK(big2 != nullptr);
    CHECK((reinterpret_cast<uintptr_t>(big2) & 0x1Fu) == 0);
    msvcDeallocate(big2, 8192);

    // 2.7 Replica 全部 10 个字符串完整 round-trip + freeReplica
    Replica rep;
    initReplica(rep);
    CHECK(rep.baseRecord.cap == 15 && rep.ascendant2.cap == 15);
    writeMsvcString(rep.baseRecord, longPath);
    writeMsvcString(rep.prefixRecord, "records/items/lootaffixes/prefix/p01_test_long_record.dbr");
    writeMsvcString(rep.suffixRecord, "records/items/lootaffixes/suffix/s01_test_long_record.dbr");
    writeMsvcString(rep.modifierRecord, "mod_short");
    writeMsvcString(rep.materiaRecord, "records/items/materia/comp_test_long_record.dbr");
    writeMsvcString(rep.relicBonus, "records/items/lootaffixes/completion/c01_test_long.dbr");
    writeMsvcString(rep.enchantmentRecord, "records/items/enchantments/e01_test_long_record.dbr");
    writeMsvcString(rep.transmuteRecord, "records/items/transmute/t01_test_long_record.dbr");
    writeMsvcString(rep.ascendant1, "records/items/ascendant/a01_test_long_record.dbr");
    writeMsvcString(rep.ascendant2, "records/items/ascendant/a02_test_long_record.dbr");
    CHECK(readMsvcString(rep.baseRecord) == longPath);
    CHECK(readMsvcString(rep.modifierRecord) == "mod_short");
    CHECK(readMsvcString(rep.ascendant2) == "records/items/ascendant/a02_test_long_record.dbr");
    freeReplica(rep);
    CHECK(rep.baseRecord.size == 0 && rep.baseRecord.cap == 15);
    CHECK(rep.ascendant2.size == 0 && rep.ascendant2.cap == 15);

    // 2.8 MsvcGameTextVector 批量释放（大块 >= 4096 字节 + 内嵌堆宽串）
    constexpr size_t kLines = 80;  // 80 * 64 = 5120 >= 4096，命中 32 字节对齐释放路径
    MsvcGameTextVector vec = {};
    vec.begin = static_cast<GameTextLineW*>(msvcAllocate(kLines * sizeof(GameTextLineW)));
    CHECK(vec.begin != nullptr);
    std::memset(vec.begin, 0, kLines * sizeof(GameTextLineW));
    vec.end = vec.begin + kLines;
    vec.capEnd = vec.begin + kLines;
    for (size_t i = 0; i < kLines; ++i) {
        vec.begin[i].textClass = 3;
        if (i % 2 == 0) {
            wchar_t* p = static_cast<wchar_t*>(msvcAllocate(32 * sizeof(wchar_t)));
            std::memcpy(p, L"长属性文本测试内容", 10 * sizeof(wchar_t));
            vec.begin[i].text.ptr = p;
            vec.begin[i].text.size = 9;
            vec.begin[i].text.cap = 31;
        } else {
            vec.begin[i].text.cap = 7;
            std::memcpy(vec.begin[i].text.buf, L"短行", 3 * sizeof(wchar_t));
            vec.begin[i].text.size = 2;
        }
    }
    CHECK(toUtf8(vec.begin[0].text) == "长属性文本测试内容");
    CHECK(toUtf8(vec.begin[1].text) == "短行");
    // 2.9 生产 buildItemReplica 往返校验（含 var1 镶嵌物完成度与 enchantmentLevel）
    ItemRecord rec;
    rec.baseRecord = longPath;
    rec.prefixRecord = "records/items/lootaffixes/prefix/p01_test_long_record.dbr";
    rec.suffixRecord = "records/items/lootaffixes/suffix/s01_test_long_record.dbr";
    rec.modifierRecord = "mod_short";
    rec.materiaRecord = "records/items/materia/comp_test_long_record.dbr";
    rec.relicBonus = "records/items/lootaffixes/completion/c01_test_long.dbr";
    rec.enchantmentRecord = "records/items/enchantments/e01_test_long_record.dbr";
    rec.transmuteRecord = "records/items/transmute/t01_test_long_record.dbr";
    rec.ascendant1 = "records/items/ascendant/a01_test_long_record.dbr";
    rec.ascendant2 = "records/items/ascendant/a02_test_long_record.dbr";
    rec.seed = 0x12345678u;
    rec.relicSeed = 0x22334455u;
    rec.enchantmentLevel = 3u;
    rec.enchantmentSeed = 0x66778899u;
    rec.var1 = 4u;
    rec.seedRerolls = 2u;
    rec.affixRerolls = 5u;
    rec.stackSize = 99u;  // 生产 buildItemReplica 必须强制置 1

    Replica built = {};
    CHECK(tryBuildItemReplica(rec, built));
    CHECK(built.id == 0u);
    CHECK(built.stackSize == 1u);
    CHECK(built.seed == 0x12345678u);
    CHECK(built.relicSeed == 0x22334455u);
    CHECK(built.enchantmentLevel == 3u);
    CHECK(built.enchantmentSeed == 0x66778899u);
    CHECK(built.var1 == 4u);
    CHECK(built.gameAffixRerolls == 2u);
    CHECK(built.gameSeedRerolls == 5u);
    CHECK(readMsvcString(built.baseRecord) == longPath);
    CHECK(readMsvcString(built.materiaRecord) == rec.materiaRecord);
    CHECK(readMsvcString(built.enchantmentRecord) == rec.enchantmentRecord);
    CHECK(readMsvcString(built.ascendant1) == rec.ascendant1);
    CHECK(readMsvcString(built.ascendant2) == rec.ascendant2);
    freeReplica(built);
    CHECK(built.baseRecord.size == 0 && built.baseRecord.cap == 15);

    // G07：空 baseRecord 或超长字段构造副本必须返回 false 并释放已分配内存
    ItemRecord badRec = rec;
    badRec.baseRecord.clear();
    CHECK(!tryBuildItemReplica(badRec, built));
    CHECK(built.prefixRecord.size == 0 && built.prefixRecord.cap == 15);
    badRec.baseRecord = longPath;
    badRec.suffixRecord.assign(16385, 'x');
    CHECK(!tryBuildItemReplica(badRec, built));
    CHECK(built.baseRecord.size == 0 && built.baseRecord.cap == 15);
    freeGameTextVector(vec);
}

// ---- 3) kSymbols 符号表、主虚表初始化求槽与能力位图校验
void testSymbolTableInvariants() {
    using namespace gdia::game;

    size_t count = 0;
    const SymDef* table = symbolTable(&count);
    CHECK(table != nullptr);
    CHECK(count >= 80);

    std::set<std::pair<std::string, std::string>> seenNames;
    std::set<void**> seenSlots;
    size_t requiredCount = 0;
    size_t dataCount = 0;
    bool hasIeVtable = false;
    bool hasRacialContrib = false;
    bool hasActorDetach = false;
    bool hasHasRelic = false;
    bool hasHasEnchant = false;

    for (size_t i = 0; i < count; ++i) {
        const SymDef& s = table[i];
        CHECK(s.module != nullptr && s.module[0] != '\0');
        CHECK(s.name != nullptr && s.name[0] != '\0');
        CHECK(s.slot != nullptr);
        // 严禁残留硬编码回退 RVA（跨版本一定过时且可能跳错地址）
        CHECK(s.rva == 0);

        const bool uniqueName = seenNames.insert({s.module, s.name}).second;
        CHECK(uniqueName);
        const bool uniqueSlot = seenSlots.insert(s.slot).second;
        CHECK(uniqueSlot);

        if (std::strcmp(s.module, "Game.dll") == 0 || std::strcmp(s.module, "Engine.dll") == 0) {
            CHECK(s.name[0] == '?');  // MSVC 修饰名必须以 '?' 开头
        }
        if (s.required) ++requiredCount;
        if (s.data) ++dataCount;

        // 确认已淘汰的 8 个高风险/死接口不再出现在符号表
        CHECK(std::strcmp(s.name, "?GetInventory@InventorySack@GAME@@QEBAAEBV?$map@IVRect@GAME@@U?$less@I@std@@V?$allocator@U?$pair@$$CBIVRect@GAME@@@std@@@4@@std@@XZ") != 0);
        CHECK(std::strcmp(s.name, "?SetTransferOpen@Player@GAME@@QEAAX_N@Z") != 0);
        CHECK(std::strcmp(s.name, "?GetTexture@GraphicsTexture@GAME@@QEBAPEBVRenderTexture@2@XZ") != 0);
        CHECK(std::strcmp(s.name, "?SetCraftingDisplay@Item@GAME@@QEAAX_N@Z") != 0);
        CHECK(std::strcmp(s.name, "?AddItemAndReturnPoint@InventorySack@GAME@@QEAA?AVVector2@2@PEAVItem@2@@Z") != 0);

        if (std::strcmp(s.name, "??_7ItemEquipment@GAME@@6BObject@1@@") == 0) {
            hasIeVtable = true;
            CHECK(s.data && s.required);
        }
        if (std::strcmp(s.name, "?ContributeRacialBonusDamage@ItemEquipment@GAME@@UEBAXAEBV?$vector@V?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@mem@@AEAURacialBonus_Damage@2@M@Z") == 0)
            hasRacialContrib = true;
        if (std::strcmp(s.name, "?Detach@Actor@GAME@@UEAAXPEAVEntity@2@@Z") == 0) {
            hasActorDetach = true;
            CHECK(std::strcmp(s.module, "Engine.dll") == 0);
        }
        if (std::strcmp(s.name, "?HasRelic@ItemEquipment@GAME@@QEBA_NXZ") == 0) hasHasRelic = true;
        if (std::strcmp(s.name, "?HasEnchantment@ItemEquipment@GAME@@QEBA_NXZ") == 0) hasHasEnchant = true;
    }
    CHECK(hasIeVtable && hasRacialContrib && hasActorDetach && hasHasRelic && hasHasEnchant);
    CHECK(requiredCount >= 14);
    CHECK(dataCount == 3);  // gEngine + vtableDefenseCap + vtableItemEquipment

    // findUniqueSlotInVtable：唯一命中、ICF 多槽碰撞拒绝、越界与空指针保护
    void* fakeVt[16] = {};
    void* fnA = reinterpret_cast<void*>(0x11110000);
    void* fnB = reinterpret_cast<void*>(0x22220000);
    fakeVt[5] = fnA;
    fakeVt[9] = fnB;
    CHECK(findUniqueSlotInVtable(fakeVt, 16, fnA) == 5);
    CHECK(findUniqueSlotInVtable(fakeVt, 16, fnB) == 9);
    CHECK(findUniqueSlotInVtable(fakeVt, 5, fnA) == -1);
    fakeVt[12] = fnA;  // ICF 碰撞：两槽同址必须拒绝返回 -1
    CHECK(findUniqueSlotInVtable(fakeVt, 16, fnA) == -1);
    CHECK(findUniqueSlotInVtable(nullptr, 16, fnA) == -1);
    CHECK(findUniqueSlotInVtable(fakeVt, 16, nullptr) == -1);

    // 能力位图测试降级开关（setDisabledCapabilitiesForTest）
    setDisabledCapabilitiesForTest(0);
    const uint32_t baseCaps = capabilities();
    setDisabledCapabilitiesForTest(abi::CapFilterVisualOverride | abi::CapFilterStatsLayout);
    CHECK(!hasCapability(abi::CapFilterVisualOverride));
    CHECK(!hasCapability(abi::CapFilterStatsLayout));
    setDisabledCapabilitiesForTest(0);
    CHECK(capabilities() == baseCaps);
}

// ---- 4) groundPickupSymbolsReady 完备性测试：缺任意一个符号都必须返回 false
void testGroundPickupReadiness() {
    using namespace gdia::game;
    Api saved = api();
    api() = Api{};
    CHECK(!groundPickupSymbolsReady());

    // 用非空哨兵地址逐个填充 14 个地面拾取依赖指针
    auto sentinel = [](uintptr_t n) { return reinterpret_cast<void*>(0x10000 + n * 0x10); };
    void** slots[14] = {
        (void**)&api().isSoulbound,
        (void**)&api().isSoulboundInDbr,
        (void**)&api().engineInstance,
        (void**)&api().getGameInfo,
        (void**)&api().isSinglePlayer,
        (void**)&api().isInWorld,
        (void**)&api().getObjectId,
        (void**)&api().characterHasItem,
        (void**)&api().executePickup,
        (void**)&api().removeWorldEntity,
        (void**)&api().giveItemToPlayer,
        (void**)&api().constructRemoveItem,
        (void**)&api().executeRemoveItem,
        (void**)&api().destructRemoveItem,
    };
    for (size_t i = 0; i < 14; ++i) *slots[i] = sentinel(i + 1);
    CHECK(groundPickupSymbolsReady());

    // 逐个置空，确认少任何 1 个都立刻降级关闭
    for (size_t i = 0; i < 14; ++i) {
        void* orig = *slots[i];
        *slots[i] = nullptr;
        CHECK(!groundPickupSymbolsReady());
        *slots[i] = orig;
        CHECK(groundPickupSymbolsReady());
    }

    api() = saved;
}

// ---- 5) 模拟游戏对象 RTTI 继承链与 isEquipment 判定、RemoveInventoryItemConfigCmd 栈命令 ABI、sret ABI
TestRttiClassInfo g_rttiItem = {{}, nullptr};
TestRttiClassInfo g_rttiEquipment = {{}, &g_rttiItem};
TestRttiClassInfo g_rttiSword = {{}, &g_rttiEquipment};
TestRttiClassInfo g_rttiShield = {{}, &g_rttiEquipment};
TestRttiClassInfo g_rttiArtifact = {{}, &g_rttiItem};
TestRttiClassInfo g_rttiOneShot = {{}, &g_rttiItem};
TestRttiClassInfo g_rttiPotion = {{}, &g_rttiOneShot};

const TestRttiClassInfo* fakeEquipStaticInfo() { return &g_rttiEquipment; }
const TestRttiClassInfo* fakeArtifactStaticInfo() { return &g_rttiArtifact; }
const TestRttiClassInfo* fakeShieldStaticInfo() { return &g_rttiShield; }

struct FakeGameObject {
    const void* const* vtable;
    const TestRttiClassInfo* rtti;
};

const TestRttiClassInfo* fakeGetRttiClassInfo(const void* obj) {
    return static_cast<const FakeGameObject*>(obj)->rtti;
}

struct FakeRemoveCmd {
    void* vtbl;
    uint32_t charId;
    uint8_t flag;
    uint8_t pad[3];
    uint32_t itemId;
    uint32_t pad2;
};
static_assert(sizeof(FakeRemoveCmd) == 0x18, "RemoveInventoryItemConfigCmd 尺寸应为 0x18");

uint32_t g_cmdCharId = 0;
uint32_t g_cmdItemId = 0;
int g_cmdSteps = 0;

void* fakeConstructRemoveCmd(void* self, uint32_t charId, uint32_t itemId) {
    auto* cmd = static_cast<FakeRemoveCmd*>(self);
    cmd->vtbl = reinterpret_cast<void*>(0xDEAD0001);
    cmd->charId = charId;
    cmd->flag = 1;
    cmd->itemId = itemId;
    g_cmdSteps = 1;
    return self;
}
void fakeExecuteRemoveCmd(void* self) {
    auto* cmd = static_cast<FakeRemoveCmd*>(self);
    if (g_cmdSteps == 1) {
        g_cmdCharId = cmd->charId;
        g_cmdItemId = cmd->itemId;
        g_cmdSteps = 2;
    }
}
void fakeDestructRemoveCmd(void* self) {
    auto* cmd = static_cast<FakeRemoveCmd*>(self);
    if (g_cmdSteps == 2 && cmd->charId == g_cmdCharId && cmd->itemId == g_cmdItemId) g_cmdSteps = 3;
}

void* fakeLocMgrGetPath(const void* locMgr, void* outStdString) {
    auto* s = static_cast<gdia::MsvcString*>(outStdString);
    gdia::initMsvcString(*s);
    if (locMgr != nullptr) gdia::writeMsvcString(*s, "localization/synthetic_pack.zip");
    return outStdString;
}

void testMockGameAbiCalls() {
    using namespace gdia::game;

    // 5.1 通过 symbolTable 绑定静态 RTTI 槽位，测试单次 classifyItem() 与派生态函数
    size_t count = 0;
    const SymDef* table = symbolTable(&count);
    void** eqSlot = nullptr;
    void** artSlot = nullptr;
    void** shSlot = nullptr;
    for (size_t i = 0; i < count; ++i) {
        if (std::strcmp(table[i].name, "?GetStaticClassInfo@ItemEquipment@GAME@@SAAEBVRTTI_ClassInfo@2@XZ") == 0)
            eqSlot = table[i].slot;
        if (std::strcmp(table[i].name, "?GetStaticClassInfo@ItemArtifact@GAME@@SAAEBVRTTI_ClassInfo@2@XZ") == 0)
            artSlot = table[i].slot;
        if (std::strcmp(table[i].name, "?GetStaticClassInfo@WeaponArmor_Shield@GAME@@SAAEBVRTTI_ClassInfo@2@XZ") == 0)
            shSlot = table[i].slot;
    }
    CHECK(eqSlot != nullptr && artSlot != nullptr && shSlot != nullptr);

    void* savedEq = *eqSlot;
    void* savedArt = *artSlot;
    void* savedSh = *shSlot;
    *eqSlot = reinterpret_cast<void*>(&fakeEquipStaticInfo);
    *artSlot = reinterpret_cast<void*>(&fakeArtifactStaticInfo);
    *shSlot = reinterpret_cast<void*>(&fakeShieldStaticInfo);

    static const void* kFakeVtable[1] = {reinterpret_cast<const void*>(&fakeGetRttiClassInfo)};
    FakeGameObject sword{kFakeVtable, &g_rttiSword};
    FakeGameObject shield{kFakeVtable, &g_rttiShield};
    FakeGameObject artifact{kFakeVtable, &g_rttiArtifact};
    FakeGameObject potion{kFakeVtable, &g_rttiPotion};
    FakeGameObject baseItem{kFakeVtable, &g_rttiItem};

    const ItemTypeInfo tiSword = classifyItem(&sword);
    CHECK(tiSword.known && tiSword.isEquipment && !tiSword.isArtifact && !tiSword.isShield);
    const ItemTypeInfo tiShield = classifyItem(&shield);
    CHECK(tiShield.known && tiShield.isEquipment && !tiShield.isArtifact && tiShield.isShield);
    const ItemTypeInfo tiArt = classifyItem(&artifact);
    CHECK(tiArt.known && !tiArt.isEquipment && tiArt.isArtifact && !tiArt.isShield);
    const ItemTypeInfo tiNull = classifyItem(nullptr);
    CHECK(!tiNull.known);

    CHECK(isEquipment(&sword));
    CHECK(isEquipment(&shield));
    CHECK(isEquipment(&artifact));
    CHECK(!isEquipment(&potion));
    CHECK(!isEquipment(&baseItem));

    // 装备过滤仅作用于 ItemEquipment，不碰 ItemArtifact（遗物）
    CHECK(isItemEquipment(&sword));
    CHECK(isWeaponShield(&shield));
    CHECK(!isWeaponShield(&sword));
    CHECK(!isItemEquipment(&artifact));
    CHECK(!isItemEquipment(&potion));

    *eqSlot = savedEq;
    *artSlot = savedArt;
    *shSlot = savedSh;

    // 5.2 removeCharacterItem 栈上 0x18 字节命令构造 → 执行 → 析构顺序
    Api saved = api();
    api().constructRemoveItem = &fakeConstructRemoveCmd;
    api().executeRemoveItem = &fakeExecuteRemoveCmd;
    api().destructRemoveItem = &fakeDestructRemoveCmd;
    g_cmdCharId = 0;
    g_cmdItemId = 0;
    g_cmdSteps = 0;
    removeCharacterItem(0x11223344u, 0x55667788u);
    CHECK(g_cmdSteps == 3);
    CHECK(g_cmdCharId == 0x11223344u);
    CHECK(g_cmdItemId == 0x55667788u);

    // 5.3 LocMgrGetPathFn 隐式 sret 参数传递验证
    api().locGetLocalizationPath = &fakeLocMgrGetPath;
    gdia::MsvcString outPath = {};
    int dummyLocMgr = 1;
    void* ret = api().locGetLocalizationPath(&dummyLocMgr, &outPath);
    CHECK(ret == &outPath);
    CHECK(gdia::readMsvcString(outPath) == "localization/synthetic_pack.zip");
    gdia::freeMsvcString(outPath);

    api() = saved;
}

// ---- 6) 受控 DXGI IDXGISwapChain1::Present1 4 参数转发契约测试
struct FakePresent1Log {
    IDXGISwapChain1* sc = nullptr;
    UINT sync = 0;
    UINT flags = 0;
    const DXGI_PRESENT_PARAMETERS* params = nullptr;
    UINT dirtyCount = 0;
    int calls = 0;
};
FakePresent1Log g_p1Log;
using TestPresent1Fn = HRESULT(WINAPI*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
TestPresent1Fn g_p1Orig = nullptr;

HRESULT WINAPI fakeOrigPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                const DXGI_PRESENT_PARAMETERS* params) {
    g_p1Log.sc = sc;
    g_p1Log.sync = sync;
    g_p1Log.flags = flags;
    g_p1Log.params = params;
    g_p1Log.dirtyCount = params ? params->DirtyRectsCount : 0;
    ++g_p1Log.calls;
    return S_OK;
}

HRESULT WINAPI fakeDetourPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags,
                                  const DXGI_PRESENT_PARAMETERS* params) {
    return g_p1Orig(sc, sync, flags, params);
}

void testDxgiPresent1Forwarding() {
    g_p1Log = {};
    g_p1Orig = &fakeOrigPresent1;
    // 通过真实 IDXGISwapChain1 COM 接口槽位 22 调用，确认 4 参数完整到达原函数
    void* vtbl[29] = {};
    vtbl[22] = reinterpret_cast<void*>(&fakeDetourPresent1);
    void* vptrStorage = vtbl;
    void* volatile opaque = &vptrStorage;
    IDXGISwapChain1* sc = static_cast<IDXGISwapChain1*>(opaque);

    RECT dirtyRect{1, 2, 30, 40};
    DXGI_PRESENT_PARAMETERS params = {};
    params.DirtyRectsCount = 1;
    params.pDirtyRects = &dirtyRect;

    const HRESULT hr = sc->Present1(1u, DXGI_PRESENT_TEST, &params);
    CHECK(hr == S_OK);
    CHECK(g_p1Log.calls == 1);
    CHECK(g_p1Log.sc == sc);
    CHECK(g_p1Log.sync == 1u);
    CHECK(g_p1Log.flags == DXGI_PRESENT_TEST);
    CHECK(g_p1Log.params == &params);
    CHECK(g_p1Log.dirtyCount == 1u);
}

// ---- 7) MinHook 批量部分启用恢复与必需组失败全量回滚测试
struct FakeMhState {
    struct Entry {
        void* target = nullptr;
        bool enabled = false;
    };
    bool initialized = false;
    int uninitCalls = 0;
    void* failCreateTarget = nullptr;
    void* failEnableTarget = nullptr;
    void* failRemoveTarget = nullptr;
    std::vector<Entry> hooks;

    Entry* find(void* t) {
        for (auto& e : hooks)
            if (e.target == t) return &e;
        return nullptr;
    }
};
FakeMhState g_mh;

constexpr int kMhOk = 0;
constexpr int kMhErrEnabled = 4;
constexpr int kMhErrFail = 9;

int fakeMhInit() {
    g_mh.initialized = true;
    return kMhOk;
}
int fakeMhUninit() {
    g_mh.initialized = false;
    ++g_mh.uninitCalls;
    return kMhOk;
}
int fakeMhCreate(void* target, void*, void** orig) {
    if (target == g_mh.failCreateTarget) return kMhErrFail;
    if (orig) *orig = target;
    g_mh.hooks.push_back({target, false});
    return kMhOk;
}
int fakeMhEnable(void* target) {
    if (target == nullptr) {
        // 复现 MinHook EnableAllHooksLL 真实行为：顺序启用，遇错立刻停止，前面已启用的保持 enabled=true
        for (auto& e : g_mh.hooks) {
            if (!e.enabled) {
                if (e.target == g_mh.failEnableTarget) return kMhErrFail;
                e.enabled = true;
            }
        }
        return kMhOk;
    }
    auto* e = g_mh.find(target);
    if (!e) return kMhErrFail;
    if (e->enabled) return kMhErrEnabled;
    if (e->target == g_mh.failEnableTarget) return kMhErrFail;
    e->enabled = true;
    return kMhOk;
}
int fakeMhDisable(void* target) {
    if (target == nullptr) {
        for (auto& e : g_mh.hooks) e.enabled = false;
        return kMhOk;
    }
    if (auto* e = g_mh.find(target)) e->enabled = false;
    return kMhOk;
}
int fakeMhRemove(void* target) {
    if (target == g_mh.failRemoveTarget) return kMhErrFail;
    for (auto it = g_mh.hooks.begin(); it != g_mh.hooks.end(); ++it) {
        if (it->target == target) {
            g_mh.hooks.erase(it);
            return kMhOk;
        }
    }
    return kMhErrFail;
}

void testHookInstallPlanRecoveryAndRollback() {
    using namespace gdia::game;
    const HookOps ops{
        fakeMhInit, fakeMhUninit, fakeMhCreate, fakeMhEnable, fakeMhDisable, fakeMhRemove,
        nullptr,    kMhOk,        kMhErrEnabled,
    };

    auto ptr = [](uintptr_t n) { return reinterpret_cast<void*>(0x20000 + n * 0x10); };
    void* origs[8] = {};

    // 7.1 场景 A：批量启用全部成功
    g_mh = {};
    HookSpec reqA[3] = {{"AddItem", ptr(1), ptr(101), &origs[0]},
                        {"AddItemDrop", ptr(2), ptr(102), &origs[1]},
                        {"Update", ptr(3), ptr(103), &origs[2]}};
    HookSpec optA[2] = {{"Unpause", ptr(4), ptr(104), &origs[3]},
                        {"PeekMsg", ptr(5), ptr(105), &origs[4]}};
    HookSpec grpA[3] = {{"ExecPickup", ptr(6), ptr(106), &origs[5]},
                        {"RemEnt", ptr(7), ptr(107), &origs[6]},
                        {"GiveItem", ptr(8), ptr(108), &origs[7]}};
    HookInstallReport rA = runHookInstallPlan(ops, reqA, 3, optA, 2, grpA, 3);
    CHECK(rA.requiredOk && rA.batchEnableOk && rA.atomicGroupEnabled && !rA.rolledBack);
    CHECK(g_mh.hooks.size() == 8);

    // 7.2 场景 B：批量启用在可选钩子 optB[1] 失败，此时 reqB[0..2] 和 optB[0] 已生效（重试返回 MH_ERROR_ENABLED）
    // 预期：必需组全部恢复成功，失败的可选钩子被移除，原子拾取组全部启用，不发生整体回滚。
    g_mh = {};
    g_mh.failEnableTarget = ptr(5);
    HookSpec reqB[3] = {{"AddItem", ptr(1), ptr(101), &origs[0]},
                        {"AddItemDrop", ptr(2), ptr(102), &origs[1]},
                        {"Update", ptr(3), ptr(103), &origs[2]}};
    HookSpec optB[2] = {{"Unpause", ptr(4), ptr(104), &origs[3]},
                        {"PeekMsg", ptr(5), ptr(105), &origs[4]}};
    HookSpec grpB[3] = {{"ExecPickup", ptr(6), ptr(106), &origs[5]},
                        {"RemEnt", ptr(7), ptr(107), &origs[6]},
                        {"GiveItem", ptr(8), ptr(108), &origs[7]}};
    HookInstallReport rB = runHookInstallPlan(ops, reqB, 3, optB, 2, grpB, 3);
    CHECK(rB.requiredOk && !rB.batchEnableOk && !rB.rolledBack);
    CHECK(reqB[0].enabled && reqB[1].enabled && reqB[2].enabled);
    CHECK(optB[0].enabled && !optB[1].enabled && !optB[1].created);
    CHECK(origs[3] == ptr(4) && !origs[4]);
    CHECK(rB.atomicGroupEnabled);
    CHECK(g_mh.find(ptr(5)) == nullptr);  // 失败可选钩子已清理
    CHECK(g_mh.hooks.size() == 7);

    // H01 恢复暂停时不得再调用已移除的跳板。移除失败须停止安装并回滚。
    g_mh = {};
    g_mh.failEnableTarget = ptr(4);
    const auto unpause = runHookInstallPlan(ops, reqB, 3, optB, 2, nullptr, 0);
    CHECK(unpause.requiredOk && !origs[3] && origs[4] == ptr(5));
    g_mh = {};
    g_mh.failEnableTarget = g_mh.failRemoveTarget = ptr(4);
    const auto failedRemove = runHookInstallPlan(ops, reqB, 3, optB, 2, nullptr, 0);
    CHECK(!failedRemove.requiredOk && failedRemove.rolledBack && !g_mh.initialized && !origs[3]);

    // 7.3 场景 C：批量启用在必需钩子 reqC[2] 失败，reqC[0..1] 此前已启用
    // 预期：全量回滚（禁用并移除全部钩子 + MH_Uninitialize），不留任何半启用钩子！
    g_mh = {};
    g_mh.failEnableTarget = ptr(3);
    HookSpec reqC[3] = {{"AddItem", ptr(1), ptr(101), &origs[0]},
                        {"AddItemDrop", ptr(2), ptr(102), &origs[1]},
                        {"Update", ptr(3), ptr(103), &origs[2]}};
    HookSpec optC[2] = {{"Unpause", ptr(4), ptr(104), &origs[3]},
                        {"PeekMsg", ptr(5), ptr(105), &origs[4]}};
    HookSpec grpC[3] = {{"ExecPickup", ptr(6), ptr(106), &origs[5]},
                        {"RemEnt", ptr(7), ptr(107), &origs[6]},
                        {"GiveItem", ptr(8), ptr(108), &origs[7]}};
    HookInstallReport rC = runHookInstallPlan(ops, reqC, 3, optC, 2, grpC, 3);
    CHECK(!rC.requiredOk && rC.rolledBack && !rC.atomicGroupEnabled);
    CHECK(!g_mh.initialized && g_mh.uninitCalls == 1);
    CHECK(g_mh.hooks.empty());
    for (auto* original : origs) CHECK(!original);

    // 7.4 场景 D：原子地面拾取组第 2 个钩子启用失败
    // 预期：整组 3 个钩子全部禁用并移除，必需组保持正常启用。
    g_mh = {};
    g_mh.failEnableTarget = ptr(7);
    HookSpec reqD[3] = {{"AddItem", ptr(1), ptr(101), &origs[0]},
                        {"AddItemDrop", ptr(2), ptr(102), &origs[1]},
                        {"Update", ptr(3), ptr(103), &origs[2]}};
    HookSpec optD[1] = {{"Unpause", ptr(4), ptr(104), &origs[3]}};
    HookSpec grpD[3] = {{"ExecPickup", ptr(6), ptr(106), &origs[5]},
                        {"RemEnt", ptr(7), ptr(107), &origs[6]},
                        {"GiveItem", ptr(8), ptr(108), &origs[7]}};
    HookInstallReport rD = runHookInstallPlan(ops, reqD, 3, optD, 1, grpD, 3);
    CHECK(rD.requiredOk && !rD.rolledBack && !rD.atomicGroupEnabled);
    CHECK(g_mh.find(ptr(6)) == nullptr && g_mh.find(ptr(7)) == nullptr && g_mh.find(ptr(8)) == nullptr);
    CHECK(g_mh.hooks.size() == 4);
    CHECK(!origs[5] && !origs[6] && !origs[7]);

    // 7.5 场景 E：第 2 原子组（战利品过滤 7 钩子）中途启用失败 -> 整组 2 原子回滚，不影响必需组与组 1
    g_mh = {};
    g_mh.failEnableTarget = ptr(11);
    void* origsE[12] = {};
    HookSpec reqE[2] = {{"AddItem", ptr(1), ptr(101), &origsE[0]},
                        {"Update", ptr(2), ptr(102), &origsE[1]}};
    HookSpec optE[1] = {{"Unpause", ptr(3), ptr(103), &origsE[2]}};
    HookSpec grp1E[2] = {{"ExecPickup", ptr(4), ptr(104), &origsE[3]},
                         {"GiveItem", ptr(5), ptr(105), &origsE[4]}};
    HookSpec grp2E[3] = {{"PassFilter", ptr(10), ptr(110), &origsE[5]},
                         {"BeamLoop", ptr(11), ptr(111), &origsE[6]},
                         {"PlayDrop", ptr(12), ptr(112), &origsE[7]}};
    HookInstallReport rE = runHookInstallPlan(ops, reqE, 2, optE, 1, grp1E, 2, grp2E, 3);
    CHECK(rE.requiredOk && !rE.rolledBack && rE.atomicGroupEnabled && !rE.atomicGroup2Enabled);
    CHECK(g_mh.find(ptr(10)) == nullptr && g_mh.find(ptr(11)) == nullptr && g_mh.find(ptr(12)) == nullptr);
    CHECK(g_mh.hooks.size() == 5);
    CHECK(!origsE[5] && !origsE[6] && !origsE[7]);

    // 原子组在创建阶段中途失败也会释放已创建的跳板。
    g_mh = {};
    g_mh.failCreateTarget = ptr(7);
    const auto partial = runHookInstallPlan(ops, reqA, 3, optA, 2, grpA, 3);
    CHECK(partial.requiredOk && !partial.atomicGroupEnabled && !origs[5] && !g_mh.find(ptr(6)));
}

}  // namespace

int main() {
    testMsvcStringSsoAndAlloc();
    testSymbolTableInvariants();
    testGroundPickupReadiness();
    testMockGameAbiCalls();
    testDxgiPresent1Forwarding();
    testHookInstallPlanRecoveryAndRollback();

    std::printf("游戏 ABI 离线测试完成：通过 %d 项，失败 %d 项\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
