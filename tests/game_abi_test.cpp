// 游戏本地符号 / Hook / ABI 契约离线测试（Vault-Only 零偏移版）：不依赖真实游戏进程。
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

#include "game/abi/msvc_abi.h"
#include "game/api.h"
#include "game/hook_plan.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/stash_port.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"
#include "gdia.h"
#include "platform/arz.h"

// symbols.cpp 与 stash_port.cpp 使用 gdia::logf / overlay::showAlertToast；测试中记录告警次数。
namespace gdia {
static int g_testAlertToastCount = 0;
void logf(const char*, ...) {}
namespace overlay {
void showAlertToast(const char*, const char*, unsigned long long) { ++g_testAlertToastCount; }
}  // namespace overlay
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

// api.h 关键函数指针契约（防误改参数个数或类型）
static_assert(std::is_same<gdia::GetModNameFn, const void* (*)(const void*)>::value,
              "GetModNameFn 应接收 const GameInfo* 并返回 const std::string*");
static_assert(std::is_same<gdia::GetReplicaFn, void (*)(const void*, gdia::Replica*)>::value,
              "GetReplicaFn 签名不匹配");
static_assert(std::is_same<gdia::CreateItemFn, void* (*)(const gdia::Replica*)>::value,
              "CreateItemFn 签名不匹配");
static_assert(std::is_same<gdia::GetPlayerTransferFn, gdia::MsvcVectorView<void*>* (*)(void*)>::value,
              "GetPlayerTransferFn 签名不匹配");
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
    std::is_same<gdia::GetDisplayTextFn, void (*)(const void*, const void*, gdia::MsvcGameTextVector*, bool)>::value,
    "GetDisplayTextFn 签名不匹配");
static_assert(
    std::is_same<gdia::GiveItemToCharacterFn, void (*)(void*, void*, bool, bool)>::value,
    "GiveItemToCharacterFn 签名不匹配");
static_assert(std::is_same<gdia::GetObjectIdFn, uint32_t (*)(const void*)>::value,
              "GetObjectIdFn 签名不匹配");
static_assert(std::is_same<gdia::PassLootFilterFn, bool (*)(const void*, int)>::value,
              "PassLootFilterFn 签名不匹配");

// ---- 2) MSVC SSO、分配器与 GuardedReplica 哨兵测试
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

    // 2.4 脏数据保护与严格读写契约（G07）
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

    // 不可读野指针保护：读与释放均绝不解引用或误 free
    MsvcString wildStr = {};
    wildStr.cap = 31;
    wildStr.size = 8;
    wildStr.ptr = reinterpret_cast<char*>(uintptr_t(0x12345));
    CHECK(!tryReadMsvcString(wildStr, strictOut));
    freeMsvcString(wildStr);
    CHECK(wildStr.size == 0 && wildStr.cap == 15);

    MsvcWString wildWStr = {};
    wildWStr.cap = 31;
    wildWStr.size = 4;
    wildWStr.ptr = reinterpret_cast<wchar_t*>(uintptr_t(0x12345));
    CHECK(!tryReadMsvcWString(wildWStr, strictOut));
    freeMsvcWString(wildWStr);
    CHECK(wildWStr.size == 0 && wildWStr.cap == 7);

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
    wsShrunk.cap = 31;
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
    constexpr size_t kLines = 80;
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

    // 2.9 生产 tryBuildItemReplica 往返校验（含 var1 / enchantmentLevel / 重铸次数物理映射）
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
    rec.stackSize = 99u;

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

// ---- 3) kSymbols 精简符号表、主虚表初始化求槽与能力位图校验
void testSymbolTableInvariants() {
    using namespace gdia::game;

    size_t count = 0;
    const SymDef* table = symbolTable(&count);
    CHECK(table != nullptr);
    CHECK(count == 26);  // 极简 Vault-Only + 2 符号有限过滤：25 游戏/引擎 + 1 user32 = 26

    std::set<std::pair<std::string, std::string>> seenNames;
    std::set<void**> seenSlots;
    size_t requiredCount = 0;
    size_t dataCount = 0;
    bool hasIeVtable = false;
    bool hasGiveItemToChar = false;
    bool hasGetObjectId = false;
    bool hasPassLootFilter = false;

    for (size_t i = 0; i < count; ++i) {
        const SymDef& s = table[i];
        CHECK(s.module != nullptr && s.module[0] != '\0');
        CHECK(s.name != nullptr && s.name[0] != '\0');
        CHECK(s.slot != nullptr);
        CHECK(s.rva == 0);

        const bool uniqueName = seenNames.insert({s.module, s.name}).second;
        CHECK(uniqueName);
        const bool uniqueSlot = seenSlots.insert(s.slot).second;
        CHECK(uniqueSlot);

        if (std::strcmp(s.module, "Game.dll") == 0 || std::strcmp(s.module, "Engine.dll") == 0) {
            CHECK(s.name[0] == '?');
        }
        if (s.required) ++requiredCount;
        if (s.data) ++dataCount;

        // 确认已移除的高维护成本/过滤/RTTI/音频/栈命令对象/本地化管理器接口不再出现在符号表
        CHECK(std::strcmp(s.name, "?GetStaticClassInfo@ItemEquipment@GAME@@SAAEBVRTTI_ClassInfo@2@XZ") != 0);
        CHECK(std::strcmp(s.name, "?GetBitmapName@ItemEquipment@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z") != 0);
        CHECK(std::strcmp(s.name, "?GetLocalizationPath@LocalizationManager@GAME@@QEBA?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ") != 0);
        CHECK(std::strcmp(s.name, "?PassLootFilter@Item@GAME@@UEBA_NW4LootFilterType@2@@Z") != 0);
        CHECK(std::strcmp(s.name, "?Update@SoundManager@GAME@@QEAAXHPEBVWorldFrustum@2@@Z") != 0);
        CHECK(std::strcmp(s.name, "??0RemoveInventoryItemConfigCmd@GAME@@QEAA@II@Z") != 0);
        CHECK(std::strcmp(s.name, "?IsSoulboundInDBR@Item@GAME@@QEBA?B_NXZ") != 0);
        CHECK(std::strcmp(s.name, "?DestroyPendingObjects@ObjectManager@GAME@@QEAAXI@Z") != 0);
        CHECK(std::strcmp(s.name, "?PauseGameTime@GAME@@YAXXZ") != 0);
        CHECK(std::strcmp(s.name, "?UnpauseGameTime@GAME@@YAXXZ") != 0);
        CHECK(std::strcmp(s.name, "?IsGameTimePaused@GAME@@YA_NXZ") != 0);
        CHECK(std::strcmp(s.name, "GetAsyncKeyState") != 0);

        if (std::strcmp(s.name, "??_7ItemEquipment@GAME@@6BObject@1@@") == 0) {
            hasIeVtable = true;
            CHECK(s.data && !s.required);  // 展示文本锚点已降级为可选能力，不阻断核心仓库启动
        }
        if (std::strcmp(s.name, "?GiveItemToCharacter@Player@GAME@@UEAAXPEAVItem@2@_N1@Z") == 0) {
            hasGiveItemToChar = true;
        }
        if (std::strcmp(s.name, "?GetObjectId@Object@GAME@@QEBAIXZ") == 0) {
            hasGetObjectId = true;
            CHECK(std::strcmp(s.module, "Engine.dll") == 0 && !s.required && !s.data);
        }
        if (std::strcmp(s.name, "?PassLootFilter@Item@GAME@@QEBA_NW4ItemIgnore@InGameUIActorCapture@2@@Z") == 0) {
            hasPassLootFilter = true;
            CHECK(std::strcmp(s.module, "Game.dll") == 0 && !s.required && !s.data);
        }
    }
    CHECK(hasIeVtable && hasGiveItemToChar && hasGetObjectId && hasPassLootFilter);
    CHECK(requiredCount == 12);  // 11 Game.dll 核心 + 1 user32（Engine.dll 全部可选降级）
    CHECK(dataCount == 2);  // gEngine + vtableItemEquipment

    // findUniqueSlotInVtable：唯一命中、ICF 多槽碰撞拒绝、越界与空指针保护
    void* fakeVt[16] = {};
    void* fnA = reinterpret_cast<void*>(0x11110000);
    void* fnB = reinterpret_cast<void*>(0x22220000);
    fakeVt[5] = fnA;
    fakeVt[9] = fnB;
    CHECK(findUniqueSlotInVtable(fakeVt, 16, fnA) == 5);
    CHECK(findUniqueSlotInVtable(fakeVt, 16, fnB) == 9);
    CHECK(findUniqueSlotInVtable(fakeVt, 5, fnA) == -1);
    fakeVt[12] = fnA;
    CHECK(findUniqueSlotInVtable(fakeVt, 16, fnA) == -1);
    CHECK(findUniqueSlotInVtable(nullptr, 16, fnA) == -1);
    CHECK(findUniqueSlotInVtable(fakeVt, 16, nullptr) == -1);

    // 能力位图测试降级开关
    setDisabledCapabilitiesForTest(0);
    const uint32_t baseCaps = capabilities();
    setDisabledCapabilitiesForTest(abi::CapGroundPickup | abi::CapDisplayText);
    CHECK(!hasCapability(abi::CapGroundPickup));
    CHECK(!hasCapability(abi::CapDisplayText));
    setDisabledCapabilitiesForTest(0);
    CHECK(capabilities() == baseCaps);
}

// ---- 4) groundPickupSymbolsReady 完备性测试：新 2 钩子链仅需 8 个符号，缺任意一个即降级关闭
void testGroundPickupReadiness() {
    using namespace gdia::game;
    Api saved = api();
    api() = Api{};
    CHECK(!groundPickupSymbolsReady());

    auto sentinel = [](uintptr_t n) { return reinterpret_cast<void*>(0x10000 + n * 0x10); };
    void** slots[8] = {
        (void**)&api().isSoulbound,
        (void**)&api().engineInstance,
        (void**)&api().getGameInfo,
        (void**)&api().isSinglePlayer,
        (void**)&api().executePickup,
        (void**)&api().giveItemToCharacter,
        (void**)&api().getObjectManager,
        (void**)&api().destroyObjectEx,
    };
    for (size_t i = 0; i < 8; ++i) *slots[i] = sentinel(i + 1);
    CHECK(groundPickupSymbolsReady());

    for (size_t i = 0; i < 8; ++i) {
        void* orig = *slots[i];
        *slots[i] = nullptr;
        CHECK(!groundPickupSymbolsReady());
        *slots[i] = orig;
        CHECK(groundPickupSymbolsReady());
    }

    api() = saved;
}

// ---- 5) GuardedReplica 128B 哨兵越界保护 + ARZ 离线装备分类 + 共享仓库页选择
void testZeroOffsetEquipmentAndReplicaGuard() {
    using namespace gdia;
    using namespace gdia::game;

    // 5.1 离线 ARZ Class 装备准入判定（零 RTTI 偏移）
    CHECK(arz::isEquipmentClass("ArmorProtective_Head"));
    CHECK(arz::isEquipmentClass("ArmorProtective_Chest"));
    CHECK(arz::isEquipmentClass("ArmorJewelry_Ring"));
    CHECK(arz::isEquipmentClass("ArmorJewelry_Medal"));
    CHECK(arz::isEquipmentClass("WeaponMelee_Sword"));
    CHECK(arz::isEquipmentClass("WeaponMelee_Axe2h"));
    CHECK(arz::isEquipmentClass("WeaponHunting_Ranged1h"));
    CHECK(arz::isEquipmentClass("WeaponArmor_Shield"));
    CHECK(arz::isEquipmentClass("WeaponArmor_Offhand"));
    CHECK(arz::isEquipmentClass("ItemArtifact"));
    CHECK(!arz::isEquipmentClass(""));
    CHECK(!arz::isEquipmentClass("ItemRelic"));
    CHECK(!arz::isEquipmentClass("ItemEnchantment"));
    CHECK(!arz::isEquipmentClass("ItemArtifactFormula"));
    CHECK(!arz::isEquipmentClass("OneShot_PotionHealth"));
    CHECK(!arz::isEquipmentClass("QuestItem"));
    CHECK(!arz::isEquipmentClass("ItemNote"));

    // 5.2 GuardedReplica 128B 运行期越界哨兵检测与熔断锁存（测尾部最后一个 qword）
    Api saved = api();
    ports::resetReplicaLayoutMismatchForTest();
    static int dummyItem = 1;
    api().getReplica = [](const void*, Replica* out) {
        writeMsvcString(out->baseRecord, "records/items/test/ok_sword.dbr");
        out->stackSize = 1;
        out->gameAffixRerolls = 3;
        out->gameSeedRerolls = 7;
    };
    ItemRecord okRec;
    CHECK(ports::readItemReplica(&dummyItem, okRec));
    CHECK(!ports::replicaLayoutMismatch());
    CHECK(okRec.baseRecord == "records/items/test/ok_sword.dbr");
    CHECK(okRec.seedRerolls == 3 && okRec.affixRerolls == 7);

    // 模拟未来大资料片扩容 ItemReplicaInfo 多达 120 字节，向 Replica 尾部 +120 写 8 字节
    api().getReplica = [](const void*, Replica* out) {
        writeMsvcString(out->baseRecord, "records/items/test/future_sword.dbr");
        out->stackSize = 1;
        auto* tail = reinterpret_cast<uint64_t*>(reinterpret_cast<uint8_t*>(out) + sizeof(Replica) + 120);
        *tail = 0x1122334455667788ULL;  // 覆写 GuardedReplica::canary[15]
    };
    ItemRecord badRec;
    CHECK(!ports::readItemReplica(&dummyItem, badRec));
    CHECK(ports::replicaLayoutMismatch());

    // 熔断后即使换成正常 getReplica 也持续拒绝，直到进程重启（或测试重置）
    api().getReplica = [](const void*, Replica* out) {
        writeMsvcString(out->baseRecord, "records/items/test/ok_sword.dbr");
        out->stackSize = 1;
    };
    CHECK(!ports::readItemReplica(&dummyItem, badRec));
    ports::resetReplicaLayoutMismatchForTest();
    CHECK(!ports::replicaLayoutMismatch());

    // 5.2b 模拟结构体中间插字段导致某个 MsvcString 读到野指针：不崩溃且立即触发只读熔断
    api().getReplica = [](const void*, Replica* out) {
        writeMsvcString(out->baseRecord, "records/items/test/mid_shift.dbr");
        out->prefixRecord.cap = 64;
        out->prefixRecord.size = 12;
        out->prefixRecord.ptr = reinterpret_cast<char*>(uintptr_t(0x23456));
        out->stackSize = 1;
    };
    CHECK(!ports::readItemReplica(&dummyItem, badRec));
    CHECK(ports::replicaLayoutMismatch());
    ports::resetReplicaLayoutMismatchForTest();

    // 5.2c GameTextLineW 布局异常自动熔断降级（不崩溃、不释放损坏指针）
    ports::resetDisplayTextLayoutMismatchForTest();
    CHECK(!ports::displayTextLayoutMismatch());
    static void* fakeDtVtable[4] = {};
    static auto fakeBadDisplayText = [](const void*, const void*, MsvcGameTextVector* outVec, bool) {
        static GameTextLineW fakeLine = {};
        fakeLine.textClass = 3;
        fakeLine.text.cap = 31;
        fakeLine.text.size = 5;
        fakeLine.text.ptr = reinterpret_cast<wchar_t*>(uintptr_t(0x34567));  // 不可读野宽串指针
        outVec->begin = &fakeLine;
        outVec->end = &fakeLine + 1;
        outVec->capEnd = &fakeLine + 1;
    };
    fakeDtVtable[1] = reinterpret_cast<void*>(+fakeBadDisplayText);
    struct FakeItemWithVt { void** vtbl; } fakeDtItem{fakeDtVtable};
    api().getMainPlayer = [](const void*) -> void* { return &dummyItem; };
    api().vtableItemEquipment = fakeDtVtable;
    api().itemEquipDisplayText = +fakeBadDisplayText;
    // 通过直接测试：若 displayTextSlot 未解析（-1），先确认不会误触发熔断；随后用自定义回调测向量跨度保护
    ItemRecord dtRec;
    ports::fillDisplayText(&dummyItem, &fakeDtItem, dtRec, true);
    CHECK(!ports::displayTextLayoutMismatch());
    // 进一步直接验证 tryReadMsvcWString 拒绝非法布局
    GameTextLineW badLine = {};
    badLine.text.cap = 31;
    badLine.text.size = 5;
    badLine.text.ptr = reinterpret_cast<wchar_t*>(uintptr_t(0x34567));
    std::string outUtf8;
    CHECK(!tryReadMsvcWString(badLine.text, outUtf8));
    ports::resetDisplayTextLayoutMismatchForTest();

    // 5.3 共享仓库页选择：末页入库，严格倒数第二页取回
    static void* fakeSacks[4] = {
        reinterpret_cast<void*>(0x101), reinterpret_cast<void*>(0x102),
        reinterpret_cast<void*>(0x103), reinterpret_cast<void*>(0x104),
    };
    static MsvcVectorView<void*> sackVec{fakeSacks, fakeSacks + 4, fakeSacks + 4};
    api().getPlayerTransfer = [](void*) -> MsvcVectorView<void*>* { return &sackVec; };
    size_t pageOut = 0, pagesOut = 0;
    CHECK(ports::transferSackCount(&dummyItem) == 4);
    CHECK(ports::intakeSack(&dummyItem) == fakeSacks[3]);
    CHECK(ports::returnTargetSack(&dummyItem, &pageOut, &pagesOut) == fakeSacks[2]);
    CHECK(pageOut == 3 && pagesOut == 4);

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

    // 7.2 场景 B：批量启用在可选钩子 optB[1] 失败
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
    CHECK(g_mh.find(ptr(5)) == nullptr);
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

    // 7.3 场景 C：批量启用在必需钩子 reqC[2] 失败 -> 全量回滚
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

    // 7.4 场景 D：原子地面拾取组第 2 个钩子启用失败 -> 整组 3 个钩子全部回滚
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

    // 原子组在创建阶段中途失败也会释放已创建的跳板
    g_mh = {};
    g_mh.failCreateTarget = ptr(7);
    const auto partial = runHookInstallPlan(ops, reqA, 3, optA, 2, grpA, 3);
    CHECK(partial.requiredOk && !partial.atomicGroupEnabled && !origs[5] && !g_mh.find(ptr(6)));
}

// ---- 8) 进世界活体自检探针测试（正例 + 8 类异常均锁只读并告警，且所有临时探针零泄漏）
void testStartupCanarySelfTest() {
    using namespace gdia;
    using namespace gdia::game;
    using namespace gdia::game::ports;

    struct FakeItem {
        void** vtable = nullptr;
        uint32_t objId = 0;
        std::string base, prefix, enchant;
        uint32_t seed = 0, enchantSeed = 0, stackSize = 1;
        bool soulbound = false;
    };

    static struct ProbeEnv {
        uint32_t nextId = 100;
        int created = 0;
        int destroyed = 0;
        int failCreateAt = 0;         // 第 N 次 CreateItem 返回 nullptr
        bool overflowCanary = false;  // 覆写 GuardedReplica 尾部哨兵
        bool invertSoulbound = false; // IsSoulbound 语义反转
        bool ignoreEnchantBind = false; // 附魔未置 soulbound=true
        bool ignoreAffixText = false; // 带词缀/附魔不产生展示文本差异（模拟中间偏移平移自己抄自己）
        bool corruptTextVec = false;  // GameTextLine 向量步长非法
        bool emptyText = false;       // GetUIDisplayText 返回 0 行
        int notifyCount = 0;
    } env;

    static void* fakeVtable[8] = {};
    static auto fakeGetDisplayText = [](const void* itemPtr, const void*, MsvcGameTextVector* vec, bool) {
        const auto* it = static_cast<const FakeItem*>(itemPtr);
        if (env.corruptTextVec) {
            vec->begin = reinterpret_cast<GameTextLineW*>(0x10000);
            vec->end = reinterpret_cast<GameTextLineW*>(0x10001);  // 非 64B 整数倍
            vec->capEnd = vec->end;
            return;
        }
        if (env.emptyText) return;
        std::wstring title = L"Bag of Salt";
        if (!env.ignoreAffixText) {
            if (!it->prefix.empty()) title = L"Explorer's " + title;
            if (!it->enchant.empty()) title += L" [Enchanted]";
        }
        void* mem = msvcAllocate(sizeof(GameTextLineW));
        auto* line = static_cast<GameTextLineW*>(mem);
        std::memset(line, 0, sizeof(GameTextLineW));
        line->textClass = 3;
        line->text.cap = 7;
        const size_t len = title.size();
        if (len < 8) {
            std::memcpy(line->text.buf, title.c_str(), (len + 1) * sizeof(wchar_t));
            line->text.size = len;
            line->text.cap = 7;
        } else {
            const size_t cap = (len + 8) | 7u;
            auto* buf = static_cast<wchar_t*>(msvcAllocate((cap + 1) * sizeof(wchar_t)));
            std::memcpy(buf, title.c_str(), (len + 1) * sizeof(wchar_t));
            line->text.ptr = buf;
            line->text.size = len;
            line->text.cap = cap;
        }
        vec->begin = line;
        vec->end = line + 1;
        vec->capEnd = line + 1;
    };
    fakeVtable[3] = reinterpret_cast<void*>(+fakeGetDisplayText);

    Api savedApi = api();
    const int savedSlot = displayTextSlot();

    auto resetEnv = [&]() {
        env = {};
        g_testAlertToastCount = 0;
        resetAbiGuardsForTest();
        api() = Api{};
        static int dummyEngine = 1, dummyPlayer = 2, dummyObjMgr = 3;
        (void)dummyEngine;
        api().getMainPlayer = [](const void*) -> void* { return &dummyPlayer; };
        api().getObjectManager = []() -> void* { return &dummyObjMgr; };
        api().destroyObjectEx = [](void*, void* obj, const char*, int) {
            ++env.destroyed;
            delete static_cast<FakeItem*>(obj);
        };
        api().createItem = [](const Replica* rep) -> void* {
            ++env.created;
            if (env.failCreateAt > 0 && env.created == env.failCreateAt) return nullptr;
            auto* it = new FakeItem{};
            it->vtable = fakeVtable;
            it->objId = ++env.nextId;
            tryReadMsvcString(rep->baseRecord, it->base);
            tryReadMsvcString(rep->prefixRecord, it->prefix);
            tryReadMsvcString(rep->enchantmentRecord, it->enchant);
            it->seed = rep->seed;
            it->enchantSeed = rep->enchantmentSeed;
            it->stackSize = rep->stackSize ? rep->stackSize : 1;
            it->soulbound = (!it->enchant.empty() && !env.ignoreEnchantBind);
            if (env.invertSoulbound) it->soulbound = !it->soulbound;
            return it;
        };
        api().getReplica = [](const void* itemPtr, Replica* out) {
            const auto* it = static_cast<const FakeItem*>(itemPtr);
            out->id = it->objId;
            writeMsvcString(out->baseRecord, it->base);
            writeMsvcString(out->prefixRecord, it->prefix);
            writeMsvcString(out->enchantmentRecord, it->enchant);
            out->seed = it->seed;
            out->enchantmentSeed = it->enchantSeed;
            out->stackSize = it->stackSize;
            out->unknownFoa1 = 0;
            out->unknownFoa2 = 0;
            if (env.overflowCanary) {
                auto* bytes = reinterpret_cast<uint8_t*>(out);
                bytes[sizeof(Replica) + 120] = 0x55;
            }
        };
        api().isSoulbound = [](const void* itemPtr) -> bool {
            return static_cast<const FakeItem*>(itemPtr)->soulbound;
        };
        setDisplayTextSlotForTest(3);
        setIncompatibleNotifier([](const char*, const char*) { ++env.notifyCount; });
    };

    arz::SelfTestSamples samples;
    samples.baseItem = "records/items/gearaccessories/necklaces/a00_necklace.dbr";
    samples.prefixRecord = "records/items/lootaffixes/prefix/aa002a_exp_01.dbr";
    samples.amuletEnchant = "records/items/enchants/a09a_enchant.dbr";
    static int engineTok = 7;

    // 8.1 正例：盐袋 + 前缀 + 适用附魔全链路通过，2 个临时探针均被完整回收，无只读锁定
    resetEnv();
    {
        const SelfTestResult r = runStartupSelfTest(&engineTok, samples);
        CHECK(r.ok && !r.skipped && !abiReadOnlyLock());
        CHECK(env.created == 2 && env.destroyed == 2);
        CHECK(g_testAlertToastCount == 0 && env.notifyCount == 0);
    }

    // 8.2 反例：GetUIDisplayText 主虚表槽位未定位 -> 立即切只读并告警
    resetEnv();
    setDisplayTextSlotForTest(-1);
    {
        const SelfTestResult r = runStartupSelfTest(&engineTok, samples);
        CHECK(!r.ok && !r.skipped && abiReadOnlyLock() && selfTestFailed());
        CHECK(g_testAlertToastCount >= 1 && env.notifyCount >= 1);
    }

    // 8.3 反例：CreateItem 失败 -> 只读并告警
    resetEnv();
    env.failCreateAt = 1;
    {
        const SelfTestResult r = runStartupSelfTest(&engineTok, samples);
        CHECK(!r.ok && abiReadOnlyLock() && env.destroyed == 0);
        CHECK(g_testAlertToastCount >= 1 && env.notifyCount >= 1);
    }

    // 8.4 反例：ItemReplicaInfo 128B 哨兵越界 -> 只读并告警，且临时探针仍被销毁无泄漏
    resetEnv();
    env.overflowCanary = true;
    {
        const SelfTestResult r = runStartupSelfTest(&engineTok, samples);
        CHECK(!r.ok && abiReadOnlyLock() && replicaLayoutMismatch());
        CHECK(env.created == 1 && env.destroyed == 1);
        CHECK(g_testAlertToastCount >= 1 && env.notifyCount >= 1);
    }

    // 8.5 反例：IsSoulbound 语义反转（白板盐袋被判为 soulbound=true）-> 只读并告警
    resetEnv();
    env.invertSoulbound = true;
    {
        const SelfTestResult r = runStartupSelfTest(&engineTok, samples);
        CHECK(!r.ok && abiReadOnlyLock() && selfTestFailed());
        CHECK(env.created == 1 && env.destroyed == 1);
    }

    // 8.6 反例：附魔探针未触发 IsSoulbound=true（enchantmentRecord 偏移漂移）-> 只读并告警
    resetEnv();
    env.ignoreEnchantBind = true;
    {
        const SelfTestResult r = runStartupSelfTest(&engineTok, samples);
        CHECK(!r.ok && abiReadOnlyLock() && selfTestFailed());
        CHECK(env.created == 2 && env.destroyed == 2);
    }

    // 8.7 反例：词缀/附魔未改变展示文本（破除 operator= 自己抄自己假阳性）-> 只读并告警
    resetEnv();
    env.ignoreAffixText = true;
    {
        const SelfTestResult r = runStartupSelfTest(&engineTok, samples);
        CHECK(!r.ok && abiReadOnlyLock() && selfTestFailed());
        CHECK(env.created == 2 && env.destroyed == 2);
    }

    // 8.8 反例：GameTextLine 向量步长非法 -> 只读并告警
    resetEnv();
    env.corruptTextVec = true;
    {
        const SelfTestResult r = runStartupSelfTest(&engineTok, samples);
        CHECK(!r.ok && abiReadOnlyLock() && displayTextLayoutMismatch());
        CHECK(env.created == 1 && env.destroyed == 1);
        CHECK(g_testAlertToastCount >= 1 && env.notifyCount >= 1);
    }

    // 8.9 反例：GetUIDisplayText 返回 0 行 -> 只读并告警
    resetEnv();
    env.emptyText = true;
    {
        const SelfTestResult r = runStartupSelfTest(&engineTok, samples);
        CHECK(!r.ok && abiReadOnlyLock() && selfTestFailed());
        CHECK(env.created == 1 && env.destroyed == 1);
    }

    // 8.10 R03 回归：超过 400 行且第 401 行宽串布局异常时锁存 LayoutMismatch 且放弃释放
    resetEnv();
    {
        static GameTextLineW tailBadLines[402];
        for (auto& l : tailBadLines) {
            std::memset(&l, 0, sizeof(l));
            l.textClass = 19;
            l.text.cap = 7;
            l.text.size = 1;
            l.text.buf[0] = L'x';
        }
        // 第 401 行（索引 400）写入非法堆指针与超限 cap，若未校验即进入 free 会异常
        tailBadLines[400].text.ptr = reinterpret_cast<wchar_t*>(0x1234);
        tailBadLines[400].text.size = 10;
        tailBadLines[400].text.cap = 32;

        static GetDisplayTextFn tailBadFn = [](const void*, const void*, MsvcGameTextVector* vec, bool) {
            vec->begin = tailBadLines;
            vec->end = tailBadLines + 402;
            vec->capEnd = tailBadLines + 402;
        };
        void* badVt[1] = {reinterpret_cast<void*>(tailBadFn)};
        struct { void** vt; } fakeObj{badVt};
        setDisplayTextSlotForTest(0);
        setGameTextLineStrideForTest(64, true);
        ItemRecord rec{};
        MsvcGameTextVector scratch{};
        const auto st = fillDisplayText(&engineTok, &fakeObj, rec, true, &scratch);
        CHECK(st == DisplayTextStatus::LayoutMismatch && displayTextLayoutMismatch() && abiReadOnlyLock());
        CHECK(scratch.begin == nullptr && scratch.end == nullptr && scratch.capEnd == nullptr);
        CHECK(!canCreateManagedItem());  // R01：ABI 只读锁存后禁止继续造物
    }

    // 8.11 R03 回归：GuardedReplica 布局校验失败时 disarm()，析构不按旧布局释放伪指针
    resetEnv();
    {
        api().getReplica = [](const void*, Replica* out) {
            out->baseRecord.ptr = reinterpret_cast<char*>(0x20000);
            out->baseRecord.size = 100;
            out->baseRecord.cap = 200;  // 不可读页指针 → strOk 失败并 disarm()
        };
        ItemRecord outRec{};
        CHECK(!readItemReplica(&engineTok, outRec) && replicaLayoutMismatch() && abiReadOnlyLock());
    }

    setIncompatibleNotifier(nullptr);
    resetAbiGuardsForTest();
    setDisplayTextSlotForTest(savedSlot);
    api() = savedApi;
}

// ---- 9) 有限地面装备过滤：符号就绪判定、CapLootFilter 独立降级与端口空指针保护
void testLootFilterReadinessAndPorts() {
    using namespace gdia::game;
    Api saved = api();
    api() = Api{};
    CHECK(!lootFilterSymbolsReady());
    CHECK(!hasCapability(abi::CapLootFilter));

    auto sentinel = [](uintptr_t n) { return reinterpret_cast<void*>(0x20000 + n * 0x10); };
    void** slots[4] = {
        (void**)&api().getObjectId,
        (void**)&api().passLootFilter,
        (void**)&api().getReplica,
        (void**)&api().isSoulbound,
    };
    for (size_t i = 0; i < 4; ++i) *slots[i] = sentinel(i + 1);
    CHECK(lootFilterSymbolsReady());
    CHECK(hasCapability(abi::CapLootFilter));

    for (size_t i = 0; i < 4; ++i) {
        void* orig = *slots[i];
        *slots[i] = nullptr;
        CHECK(!lootFilterSymbolsReady());
        CHECK(!hasCapability(abi::CapLootFilter));
        *slots[i] = orig;
    }

    setDisabledCapabilitiesForTest(abi::CapLootFilter);
    CHECK(!hasCapability(abi::CapLootFilter));
    setDisabledCapabilitiesForTest(0);
    CHECK(hasCapability(abi::CapLootFilter));

    // objectIdOf 与 isItemSoulbound 门面校验
    api().getObjectId = nullptr;
    api().isSoulbound = nullptr;
    int fakeItem = 7;
    CHECK(ports::objectIdOf(&fakeItem) == 0);
    CHECK(ports::objectIdOf(nullptr) == 0);
    CHECK(!ports::isItemSoulbound(&fakeItem));
    api().getObjectId = [](const void* obj) -> uint32_t { return obj ? 0x123456u : 0u; };
    api().isSoulbound = [](const void* obj) -> bool { return obj != nullptr; };
    CHECK(ports::objectIdOf(&fakeItem) == 0x123456u);
    CHECK(ports::objectIdOf(nullptr) == 0u);
    CHECK(ports::isItemSoulbound(&fakeItem));
    CHECK(!ports::isItemSoulbound(nullptr));

    api() = saved;
}

// ---- 10) GameTextLine 自动步长探测（40..128B 多步长、真约数/倍步长陷阱、前插反例与端到端闭环）
void testGameTextLineAutoStrideProbing() {
    using namespace gdia;
    using namespace gdia::game;
    using namespace gdia::game::ports;

    auto writeRawWString = [](MsvcWString& dst, const std::wstring& s) {
        std::memset(&dst, 0, sizeof(dst));
        if (s.size() < 8) {
            if (!s.empty()) std::memcpy(dst.buf, s.c_str(), (s.size() + 1) * sizeof(wchar_t));
            dst.size = s.size();
            dst.cap = 7;
        } else {
            const size_t cap = (s.size() + 8) | 7u;
            auto* buf = static_cast<wchar_t*>(msvcAllocate((cap + 1) * sizeof(wchar_t)));
            std::memcpy(buf, s.c_str(), (s.size() + 1) * sizeof(wchar_t));
            dst.ptr = buf;
            dst.size = s.size();
            dst.cap = cap;
        }
    };

    auto makeSyntheticVec = [&](size_t stride, size_t capElems,
                                const std::vector<std::pair<uint32_t, std::wstring>>& lines,
                                size_t textOffsetOverride = offsetof(GameTextLineW, text)) {
        MsvcGameTextVector v{};
        const size_t n = lines.size();
        const size_t allocCap = (capElems >= n) ? capElems : n;
        auto* raw = static_cast<uint8_t*>(msvcAllocate(allocCap * stride));
        std::memset(raw, 0, allocCap * stride);
        for (size_t i = 0; i < n; ++i) {
            uint8_t* elem = raw + i * stride;
            const uint32_t cls = lines[i].first;
            std::memcpy(elem, &cls, sizeof(cls));
            auto* ws = reinterpret_cast<MsvcWString*>(elem + textOffsetOverride);
            writeRawWString(*ws, lines[i].second);
            // 仅在 text 之后填充典型尾部字段（避免 textOffsetOverride=0x10 时覆盖 ws->cap）
            const size_t afterText = textOffsetOverride + sizeof(MsvcWString);
            if (afterText <= 0x28 && stride >= 48) elem[0x28] = 1;
            if (afterText <= 0x30 && stride >= 56) {
                const uintptr_t fakeIcon = 0x7FF712340000ULL + i * 16;
                std::memcpy(elem + 0x30, &fakeIcon, sizeof(fakeIcon));
            }
            if (afterText <= 0x38 && stride >= 64) {
                const float scale = 1.25f;
                std::memcpy(elem + 0x38, &scale, sizeof(scale));
            }
            if (afterText <= 0x40 && stride >= 72) {
                const uint64_t extra = 0xDEADBEEF00000001ULL + i;
                std::memcpy(elem + 0x40, &extra, sizeof(extra));
            }
        }
        v.begin = reinterpret_cast<GameTextLineW*>(raw);
        v.end = reinterpret_cast<GameTextLineW*>(raw + n * stride);
        v.capEnd = reinterpret_cast<GameTextLineW*>(raw + allocCap * stride);
        return v;
    };

    const std::vector<std::pair<uint32_t, std::wstring>> sampleA = {
        {3, L"Bag of Salt"},                     // 堆长串
        {17, L"Amulet"},                         // SSO 短串
        {18, L""},                               // 空分隔行（SSO size=0, cap=7）
        {19, L"+10% All Damage & Resistance"},   // 堆长串（共 4 行：专门检验偶数行不误选 2x 步长！）
    };
    const std::vector<std::pair<uint32_t, std::wstring>> sampleB = {
        {5, L"Explorer's Bag of Salt"},
        {17, L"Amulet"},
        {19, L"+12% Experience Gained"},
        {19, L"+25% Pierce Resistance"},
        {43, L"Soulbound Augment"},
        {20, L"Required Level: 1"},
    };

    // 10.1 覆盖全部典型历史与未来步长（含 80B 防真约数 40B 误判、64B 偶数行防 128B 误判）
    const size_t strides[] = {40, 48, 56, 64, 72, 80, 96, 112, 128};
    for (size_t s : strides) {
        MsvcGameTextVector vA = makeSyntheticVec(s, 8, sampleA);
        MsvcGameTextVector vB = makeSyntheticVec(s, 8, sampleB);
        MsvcGameTextVector pair[2] = {vA, vB};
        CHECK(probeGameTextLineStride(&vA, 1) == s);
        CHECK(probeGameTextLineStride(pair, 2) == s);
        freeGameTextVector(vA, s);
        freeGameTextVector(vB, s);
        CHECK(vA.begin == nullptr && vB.begin == nullptr);
    }

    // 10.2 反例：text 字段前插 8B（偏移从 +0x08 变 +0x10）必须探测失败返回 0（且先确认移位后的宽串本身有效）
    {
        MsvcGameTextVector shifted = makeSyntheticVec(72, 4, sampleA, 0x10);
        for (size_t i = 0; i < sampleA.size(); ++i) {
            auto* ws = reinterpret_cast<MsvcWString*>(reinterpret_cast<uint8_t*>(shifted.begin) + i * 72 + 0x10);
            std::string decoded;
            CHECK(tryReadMsvcWString(*ws, decoded));
        }
        CHECK(probeGameTextLineStride(&shifted, 1) == 0);
        // 测试中手动释放堆宽串，避免测试进程内存泄漏
        for (size_t i = 0; i < sampleA.size(); ++i) {
            auto* ws = reinterpret_cast<MsvcWString*>(reinterpret_cast<uint8_t*>(shifted.begin) + i * 72 + 0x10);
            freeMsvcWString(*ws);
        }
        msvcDeallocate(shifted.begin, 4 * 72);
    }

    // 10.3 反例：全零填充、空向量、非 8B 对齐跨度、损坏 cap 均必须拒绝
    {
        MsvcGameTextVector empty{};
        CHECK(probeGameTextLineStride(&empty, 1) == 0);
        CHECK(probeGameTextLineStride(nullptr, 1) == 0);

        uint8_t zeroBuf[128] = {};
        MsvcGameTextVector zeroVec{reinterpret_cast<GameTextLineW*>(zeroBuf),
                                   reinterpret_cast<GameTextLineW*>(zeroBuf + 128),
                                   reinterpret_cast<GameTextLineW*>(zeroBuf + 128)};
        CHECK(probeGameTextLineStride(&zeroVec, 1) == 0);

        MsvcGameTextVector unaligned{reinterpret_cast<GameTextLineW*>(zeroBuf),
                                     reinterpret_cast<GameTextLineW*>(zeroBuf + 60),
                                     reinterpret_cast<GameTextLineW*>(zeroBuf + 60)};
        CHECK(probeGameTextLineStride(&unaligned, 1) == 0);
    }

    // 10.3b P1-1 回归：偶数行 64B 向量仅损坏其中一行（size=8, cap=7），绝不能被 128B 步长跳过而通过！
    {
        const std::vector<std::pair<uint32_t, std::wstring>> twoLines = {
            {3, L"Bag of Salt"},
            {17, L"Amulet"},
        };
        MsvcGameTextVector vA = makeSyntheticVec(64, 4, twoLines);
        MsvcGameTextVector vB = makeSyntheticVec(64, 4, sampleA);  // 4 行，cap=4
        // 仅破坏 vA 的第二行（下标 1）：SSO cap=7 但 size=8
        gameTextElementWString(gameTextElementBytes(vA, 64, 1)).size = 8;
        MsvcGameTextVector pair[2] = {vA, vB};
        CHECK(probeGameTextLineStride(&vA, 1) == 0);
        CHECK(probeGameTextLineStride(pair, 2) == 0);
        gameTextElementWString(gameTextElementBytes(vA, 64, 1)).size = 6;  // 复原以便干净释放
        freeGameTextVector(vA, 64);
        freeGameTextVector(vB, 64);
    }

    // 10.3c P2-1 回归：全空向量拒绝、合法前置空首行+正文通过、损坏首行拒绝
    {
        const std::vector<std::pair<uint32_t, std::wstring>> allEmpty = {{18, L""}, {18, L""}};
        MsvcGameTextVector vEmpty = makeSyntheticVec(64, 2, allEmpty);
        CHECK(probeGameTextLineStride(&vEmpty, 1) == 0);
        freeGameTextVector(vEmpty, 64);

        const std::vector<std::pair<uint32_t, std::wstring>> leadingEmpty = {
            {18, L""},
            {3, L"Bag of Salt"},
            {17, L"Amulet"},
        };
        MsvcGameTextVector vLead = makeSyntheticVec(64, 4, leadingEmpty);
        CHECK(probeGameTextLineStride(&vLead, 1) == 64);
        // 损坏首行（size=8, cap=7）必须拒绝
        gameTextElementWString(gameTextElementBytes(vLead, 64, 0)).size = 8;
        CHECK(probeGameTextLineStride(&vLead, 1) == 0);
        gameTextElementWString(gameTextElementBytes(vLead, 64, 0)).size = 0;
        freeGameTextVector(vLead, 64);
    }

    // 10.3d P2-2 回归：三指针完整性（非空缺 capEnd、仅 capEnd 非空、capEnd < end、capEnd 错位均拒绝）
    {
        MsvcGameTextVector vOk = makeSyntheticVec(64, 4, sampleA);
        size_t nOut = 0;
        CHECK(validGameTextVector(vOk, 64, 4096, nOut) && nOut == 4);

        MsvcGameTextVector noCap{vOk.begin, vOk.end, nullptr};
        CHECK(!validGameTextVector(noCap, 64, 4096, nOut));
        CHECK(probeGameTextLineStride(&noCap, 1) == 0);

        MsvcGameTextVector onlyCap{nullptr, nullptr, vOk.capEnd};
        CHECK(!validGameTextVector(onlyCap, 64, 4096, nOut));
        CHECK(probeGameTextLineStride(&onlyCap, 1) == 0);

        MsvcGameTextVector shortCap{vOk.begin, vOk.end, vOk.begin + 2};
        CHECK(!validGameTextVector(shortCap, 64, 4096, nOut));
        CHECK(probeGameTextLineStride(&shortCap, 1) == 0);

        MsvcGameTextVector misalignCap{vOk.begin, vOk.end,
                                       reinterpret_cast<GameTextLineW*>(reinterpret_cast<uint8_t*>(vOk.end) + 8)};
        CHECK(!validGameTextVector(misalignCap, 64, 4096, nOut));
        CHECK(probeGameTextLineStride(&misalignCap, 1) == 0);

        freeGameTextVector(vOk, 64);
    }

    // 10.4 端到端闭环：模拟 56B（旧版）与 72B / 80B（未来扩容版）走 runStartupSelfTest + fillDisplayText
    struct DynItem {
        void** vtable = nullptr;
        uint32_t id = 0;
        std::string base, prefix, enchant;
        uint32_t seed = 0, enchantSeed = 0;
    };
    static struct {
        size_t stride = 64;
        size_t textOff = offsetof(GameTextLineW, text);
        int destroyed = 0;
    } dynEnv;

    static void* dynVt[8] = {};
    static auto dynGetDisplay = [](const void* itemPtr, const void*, MsvcGameTextVector* vec, bool) {
        const auto* it = static_cast<const DynItem*>(itemPtr);
        const size_t s = dynEnv.stride;
        const size_t n = it->prefix.empty() ? 2 : 3;
        const size_t cap = 4;
        auto* raw = static_cast<uint8_t*>(msvcAllocate(cap * s));
        std::memset(raw, 0, cap * s);
        std::wstring titles[3] = {
            it->prefix.empty() ? L"Bag of Salt" : L"Explorer's Bag of Salt",
            L"Amulet",
            L"+25% Pierce Resistance [Enchanted]",
        };
        uint32_t clss[3] = {3, 17, 43};
        for (size_t i = 0; i < n; ++i) {
            uint8_t* elem = raw + i * s;
            std::memcpy(elem, &clss[i], sizeof(uint32_t));
            auto* ws = reinterpret_cast<MsvcWString*>(elem + dynEnv.textOff);
            const std::wstring& str = titles[i];
            if (str.size() < 8) {
                std::memcpy(ws->buf, str.c_str(), (str.size() + 1) * sizeof(wchar_t));
                ws->size = str.size();
                ws->cap = 7;
            } else {
                const size_t wcap = (str.size() + 8) | 7u;
                auto* buf = static_cast<wchar_t*>(msvcAllocate((wcap + 1) * sizeof(wchar_t)));
                std::memcpy(buf, str.c_str(), (str.size() + 1) * sizeof(wchar_t));
                ws->ptr = buf;
                ws->size = str.size();
                ws->cap = wcap;
            }
            if (s >= 72) {
                const uint64_t tail = 0x1122334455667788ULL;
                std::memcpy(elem + 0x40, &tail, sizeof(tail));
            }
        }
        vec->begin = reinterpret_cast<GameTextLineW*>(raw);
        vec->end = reinterpret_cast<GameTextLineW*>(raw + n * s);
        vec->capEnd = reinterpret_cast<GameTextLineW*>(raw + cap * s);
    };
    dynVt[3] = reinterpret_cast<void*>(+dynGetDisplay);

    Api savedApi = api();
    const int savedSlot = displayTextSlot();
    static int engTok = 1, plyTok = 2, omTok = 3;
    gdia::arz::SelfTestSamples samples;
    samples.baseItem = "records/items/gearaccessories/necklaces/a00_necklace.dbr";
    samples.prefixRecord = "records/items/lootaffixes/prefix/aa002a_exp_01.dbr";
    samples.amuletEnchant = "records/items/enchants/a09a_enchant.dbr";

    auto setupDynApi = [&]() {
        resetAbiGuardsForTest();
        api() = Api{};
        api().getMainPlayer = [](const void*) -> void* { return &plyTok; };
        api().getObjectManager = []() -> void* { return &omTok; };
        api().destroyObjectEx = [](void*, void* obj, const char*, int) {
            ++dynEnv.destroyed;
            delete static_cast<DynItem*>(obj);
        };
        api().createItem = [](const Replica* rep) -> void* {
            auto* it = new DynItem{};
            it->vtable = dynVt;
            it->id = 9001;
            it->base = readMsvcString(rep->baseRecord);
            it->prefix = readMsvcString(rep->prefixRecord);
            it->enchant = readMsvcString(rep->enchantmentRecord);
            it->seed = rep->seed;
            it->enchantSeed = rep->enchantmentSeed;
            return it;
        };
        api().getReplica = [](const void* obj, Replica* out) {
            const auto* it = static_cast<const DynItem*>(obj);
            out->id = it->id;
            out->seed = it->seed;
            out->enchantmentSeed = it->enchantSeed;
            out->stackSize = 1;
            out->unknownFoa1 = 0;
            out->unknownFoa2 = 0;
            writeMsvcString(out->baseRecord, it->base);
            writeMsvcString(out->prefixRecord, it->prefix);
            writeMsvcString(out->enchantmentRecord, it->enchant);
        };
        api().isSoulbound = [](const void* obj) -> bool {
            return !static_cast<const DynItem*>(obj)->enchant.empty();
        };
        setDisplayTextSlotForTest(3);
    };

    for (size_t testStride : {size_t(56), size_t(72), size_t(80)}) {
        dynEnv = {testStride, offsetof(GameTextLineW, text), 0};
        setupDynApi();
        const SelfTestResult r = runStartupSelfTest(&engTok, samples);
        CHECK(r.ok && !abiReadOnlyLock());
        CHECK(gameTextLineStrideProbed() && gameTextLineStride() == testStride);
        CHECK(dynEnv.destroyed == 2);

        // 验证自检锁存步长后，正常 fillDisplayText（含独立缓冲与 scratchVec 复用）均按新步长正确解析与释放
        DynItem liveItem{dynVt, 9002, samples.baseItem, samples.prefixRecord, samples.amuletEnchant, 1, 2};
        ItemRecord rec1{};
        CHECK(fillDisplayText(&engTok, &liveItem, rec1, true) == DisplayTextStatus::Ok);
        CHECK(rec1.lines.size() == 3 && rec1.lines[0].text == "Explorer's Bag of Salt");
        CHECK(rec1.lines[2].cls == 43 && rec1.lines[2].text == "+25% Pierce Resistance [Enchanted]");

        MsvcGameTextVector scratch{};
        ItemRecord rec2{};
        CHECK(fillDisplayText(&engTok, &liveItem, rec2, true, &scratch) == DisplayTextStatus::Ok);
        CHECK(rec2.lines.size() == 3 && scratch.begin != nullptr && scratch.end == scratch.begin);
        freeGameTextVector(scratch, gameTextLineStride());
        CHECK(scratch.begin == nullptr);
    }

    // 10.5 端到端反例：text 偏移前插移位 → 自检自动探测失败并锁存只读保护
    dynEnv = {72, 0x10, 0};
    setupDynApi();
    {
        const SelfTestResult r = runStartupSelfTest(&engTok, samples);
        CHECK(!r.ok && displayTextLayoutMismatch() && abiReadOnlyLock());
        CHECK(!gameTextLineStrideProbed());
    }

    // 10.6 P2-3 回归：72B 布局下先因缺样本跳过自检，调用 fillDisplayText 必须返回 Unavailable 而不误锁只读，
    // 补齐样本后重跑自检应正常锁存 72B 且常规解析成功。
    dynEnv = {72, offsetof(GameTextLineW, text), 0};
    setupDynApi();
    {
        gdia::arz::SelfTestSamples emptySamples{};
        const SelfTestResult skipped = runStartupSelfTest(&engTok, emptySamples);
        CHECK(skipped.skipped && !skipped.ok && !abiReadOnlyLock() && !gameTextLineStrideProbed());

        DynItem liveItem{dynVt, 9003, samples.baseItem, samples.prefixRecord, samples.amuletEnchant, 1, 2};
        ItemRecord beforeProbe{};
        CHECK(fillDisplayText(&engTok, &liveItem, beforeProbe, true) == DisplayTextStatus::Unavailable);
        CHECK(!displayTextLayoutMismatch() && !abiReadOnlyLock());

        const SelfTestResult okAfter = runStartupSelfTest(&engTok, samples);
        CHECK(okAfter.ok && !abiReadOnlyLock() && gameTextLineStrideProbed() && gameTextLineStride() == 72);
        ItemRecord afterProbe{};
        CHECK(fillDisplayText(&engTok, &liveItem, afterProbe, true) == DisplayTextStatus::Ok);
        CHECK(afterProbe.lines.size() == 3);
    }

    resetAbiGuardsForTest();
    setDisplayTextSlotForTest(savedSlot);
    api() = savedApi;
}

// ---- 11) GuardedReplica 平移不变 8B-SSO 哨兵 + ScopedReplica 输入尾区 + 双色写足迹
void testReplicaSsoCanaryAndTailFootprint() {
    using namespace gdia;
    using namespace gdia::game;
    using namespace gdia::game::ports;

    // 模拟真实 MSVC std::string::assign：若目标槽位 cap >= 16 会试图释放旧堆指针（野指针立即崩溃）。
    auto simulateMsvcStringAssign = [](MsvcString& dst, const std::string& val) {
        CHECK(dst.cap < 16);  // 必须落入合法 SSO，绝不能把哨兵当成堆指针
        if (dst.cap >= 16) freeMsvcString(dst);
        writeMsvcString(dst, val);
    };

    // 11.1 验证平移不变 SSO 哨兵：在 [0x190..0x1F0] 全部 13 个 8B 对齐偏移均构成合法 SSO（size=15, cap=15）
    {
        GuardedReplica g;
        CHECK(g.canaryIntact() && g.highestCanaryMutationOffset() == 0);
        auto* base = reinterpret_cast<uint8_t*>(&g.rep);
        for (size_t off = sizeof(Replica); off + sizeof(MsvcString) <= sizeof(Replica) + sizeof(g.canary); off += 8) {
            const auto* s = reinterpret_cast<const MsvcString*>(base + off);
            CHECK(s->cap == 15 && s->size == 15 && s->buf[0] == 0x0F && s->buf[15] == '\0');
        }
    }

    // 11.1b P1-2 输入端保护：ScopedReplica 尾部 128B 全零，任意 8B 偏移对 CreateItem 均为合法空 SSO 与 0 标量
    {
        ScopedReplica sr;
        const auto* base = reinterpret_cast<const uint8_t*>(&sr.rep);
        for (size_t off = sizeof(Replica); off + sizeof(MsvcString) <= sizeof(Replica) + sizeof(sr.safeInputTail); off += 8) {
            const auto* s = reinterpret_cast<const MsvcString*>(base + off);
            std::string decoded;
            CHECK(s->cap == 0 && s->size == 0 && s->buf[0] == '\0' && tryReadMsvcString(*s, decoded) && decoded.empty());
        }
    }

    // 11.2 P1-2 混合扩容（+0x190 8B 标量 + +0x198 std::string，及全部 8B 对齐偏移）：均走安全 SSO 且 100% 检出
    for (size_t off = sizeof(Replica); off + sizeof(MsvcString) <= sizeof(Replica) + sizeof(GuardedReplica::canary); off += 8) {
        {
            GuardedReplica g;
            auto* dst = reinterpret_cast<MsvcString*>(reinterpret_cast<uint8_t*>(&g.rep) + off);
            simulateMsvcStringAssign(*dst, "");
            CHECK(!g.canaryIntact());
            CHECK(g.highestCanaryMutationOffset() >= off);
        }
        {
            GuardedReplica g;
            auto* dst = reinterpret_cast<MsvcString*>(reinterpret_cast<uint8_t*>(&g.rep) + off);
            simulateMsvcStringAssign(*dst, "records/items/lootaffixes/ascended/mixed_offset_string_test.dbr");
            CHECK(!g.canaryIntact());
            CHECK(g.highestCanaryMutationOffset() >= off);
            freeMsvcString(*dst);  // 测试内显式回收模拟分配的堆串
        }
    }

    // 11.3 尾部新增标量写入 0（bool=false / u32=0 / u64=0）同样 100% 检出
    {
        GuardedReplica g1, g2, g3;
        auto* p1 = reinterpret_cast<uint8_t*>(&g1.canary[0]);
        *p1 = 0;  // bool = false
        CHECK(!g1.canaryIntact() && g1.highestCanaryMutationOffset() == sizeof(Replica));

        uint32_t zero32 = 0;
        std::memcpy(&g2.canary[0], &zero32, sizeof(zero32));
        CHECK(!g2.canaryIntact() && g2.highestCanaryMutationOffset() == sizeof(Replica));

        uint64_t zero64 = 0;
        std::memcpy(&g3.canary[15], &zero64, sizeof(zero64));
        CHECK(!g3.canaryIntact() && g3.highestCanaryMutationOffset() == sizeof(Replica) + 15 * sizeof(uint64_t));
    }

    // 11.4 纯双色涂抹写足迹分析：正常、缩容、+0x18C 尾洞写入、尾部扩容
    {
        GuardedReplica aa, f5;
        aa.paintScalarTail(0xAAu);
        f5.paintScalarTail(0x55u);
        auto fillNormalTail = [](Replica& r) {
            r.var1 = 0;
            r.owner = 0;
            r.unknownDropData = 0;
            r.stackSize = 1;
            r.gameAffixRerolls = 0;
            r.gameSeedRerolls = 0;
            r.unknownFoa1 = 0;
            r.unknownFoa2 = 0;
        };
        fillNormalTail(aa.rep);
        fillNormalTail(f5.rep);
        const auto okFp = analyzeReplicaTailFootprint(aa, f5);
        CHECK(okFp.ok && !okFp.canaryOverflow && !okFp.tailShrink && !okFp.paddingHoleWritten);
        CHECK(okFp.maxWrittenOffset == 0x18Bu);

        // 反例：+0x18C 尾对齐空洞塞入新 uint32_t（即便写入 0，总大小仍是 0x190，128B 哨兵完好）
        uint32_t holeVal = 0;
        std::memcpy(reinterpret_cast<uint8_t*>(&aa.rep) + 0x18C, &holeVal, sizeof(holeVal));
        std::memcpy(reinterpret_cast<uint8_t*>(&f5.rep) + 0x18C, &holeVal, sizeof(holeVal));
        const auto holeFp = analyzeReplicaTailFootprint(aa, f5);
        CHECK(!holeFp.ok && !holeFp.canaryOverflow && !holeFp.tailShrink && holeFp.paddingHoleWritten);
        CHECK(holeFp.maxWrittenOffset == 0x18Fu);

        // 反例：缩容（+0x188 unknownFoa2 未被写入）
        GuardedReplica shAA, sh55;
        shAA.paintScalarTail(0xAAu);
        sh55.paintScalarTail(0x55u);
        shAA.rep.unknownFoa1 = 0;
        sh55.rep.unknownFoa1 = 0;
        const auto shrinkFp = analyzeReplicaTailFootprint(shAA, sh55);
        CHECK(!shrinkFp.ok && !shrinkFp.canaryOverflow && shrinkFp.tailShrink && !shrinkFp.paddingHoleWritten);
        CHECK(shrinkFp.maxWrittenOffset == 0x187u);
    }

    // 11.5 端到端 runStartupSelfTest 反例：缩容 / +0x18C 尾洞新字段 / +0x190 新增空 std::string
    struct FpItem {
        void** vtable = nullptr;
        uint32_t id = 1;
        std::string base, prefix, enchant;
        uint32_t seed = 0, enchantSeed = 0;
    };
    enum class FpFault { None, TailShrink, PaddingHoleZero, TailNewEmptyString };
    static FpFault s_fpFault = FpFault::None;
    static void* fpVt[8] = {};
    static auto fpDisplay = [](const void* itemPtr, const void*, MsvcGameTextVector* vec, bool) {
        const auto* it = static_cast<const FpItem*>(itemPtr);
        void* mem = msvcAllocate(sizeof(GameTextLineW));
        auto* line = static_cast<GameTextLineW*>(mem);
        std::memset(line, 0, sizeof(GameTextLineW));
        line->textClass = 3;
        const std::wstring s = it->prefix.empty() ? L"Salt" : L"Prefix";
        std::memcpy(line->text.buf, s.c_str(), (s.size() + 1) * sizeof(wchar_t));
        line->text.size = s.size();
        line->text.cap = 7;
        vec->begin = line;
        vec->end = line + 1;
        vec->capEnd = line + 1;
    };
    fpVt[3] = reinterpret_cast<void*>(+fpDisplay);

    Api savedApi = api();
    const int savedSlot = displayTextSlot();
    static int engTok = 11, plyTok = 12, omTok = 13;
    gdia::arz::SelfTestSamples samples;
    samples.baseItem = "records/items/gearaccessories/necklaces/a00_necklace.dbr";
    samples.prefixRecord = "records/items/lootaffixes/prefix/aa002a_exp_01.dbr";
    samples.amuletEnchant = "records/items/enchants/a09a_enchant.dbr";

    auto runWithFault = [&](FpFault fault) -> SelfTestResult {
        s_fpFault = fault;
        resetAbiGuardsForTest();
        api() = Api{};
        api().getMainPlayer = [](const void*) -> void* { return &plyTok; };
        api().getObjectManager = []() -> void* { return &omTok; };
        api().destroyObjectEx = [](void*, void* obj, const char*, int) { delete static_cast<FpItem*>(obj); };
        api().createItem = [](const Replica* rep) -> void* {
            auto* it = new FpItem{};
            it->vtable = fpVt;
            it->id = 777;
            it->base = readMsvcString(rep->baseRecord);
            it->prefix = readMsvcString(rep->prefixRecord);
            it->enchant = readMsvcString(rep->enchantmentRecord);
            it->seed = rep->seed;
            it->enchantSeed = rep->enchantmentSeed;
            return it;
        };
        api().getReplica = [](const void* obj, Replica* out) {
            const auto* it = static_cast<const FpItem*>(obj);
            out->id = it->id;
            out->seed = it->seed;
            out->enchantmentSeed = it->enchantSeed;
            out->stackSize = 1;
            out->unknownFoa1 = 0;
            if (s_fpFault != FpFault::TailShrink) out->unknownFoa2 = 0;
            writeMsvcString(out->baseRecord, it->base);
            writeMsvcString(out->prefixRecord, it->prefix);
            writeMsvcString(out->enchantmentRecord, it->enchant);
            if (s_fpFault == FpFault::PaddingHoleZero) {
                uint32_t hole = 0;
                std::memcpy(reinterpret_cast<uint8_t*>(out) + 0x18C, &hole, sizeof(hole));
            } else if (s_fpFault == FpFault::TailNewEmptyString) {
                auto* newStr = reinterpret_cast<MsvcString*>(reinterpret_cast<uint8_t*>(out) + sizeof(Replica));
                CHECK(newStr->cap == 15);  // SSO 安全哨兵保障 assign 不崩溃
                writeMsvcString(*newStr, "");
            }
        };
        api().isSoulbound = [](const void* obj) -> bool {
            return !static_cast<const FpItem*>(obj)->enchant.empty();
        };
        setDisplayTextSlotForTest(3);
        return runStartupSelfTest(&engTok, samples);
    };

    CHECK(runWithFault(FpFault::None).ok && !abiReadOnlyLock() && abiLockCode() == nullptr);
    CHECK(!runWithFault(FpFault::TailShrink).ok && replicaLayoutMismatch() && abiReadOnlyLock() &&
          abiLockCode() != nullptr && std::string(abiLockCode()) == "E121");
    CHECK(!runWithFault(FpFault::PaddingHoleZero).ok && replicaLayoutMismatch() && abiReadOnlyLock() &&
          abiLockCode() != nullptr && std::string(abiLockCode()) == "E120");
    CHECK(!runWithFault(FpFault::TailNewEmptyString).ok && replicaLayoutMismatch() && abiReadOnlyLock() &&
          abiLockCode() != nullptr &&
          (std::string(abiLockCode()) == "E106" || std::string(abiLockCode()) == "E119"));

    resetAbiGuardsForTest();
    setDisplayTextSlotForTest(savedSlot);
    api() = savedApi;
}

}  // namespace

int main() {
    testMsvcStringSsoAndAlloc();
    testSymbolTableInvariants();
    testGroundPickupReadiness();
    testZeroOffsetEquipmentAndReplicaGuard();
    testDxgiPresent1Forwarding();
    testHookInstallPlanRecoveryAndRollback();
    testStartupCanarySelfTest();
    testLootFilterReadinessAndPorts();
    testGameTextLineAutoStrideProbing();
    testReplicaSsoCanaryAndTailFootprint();

    std::printf("游戏 ABI 离线测试完成：通过 %d 项，失败 %d 项\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
