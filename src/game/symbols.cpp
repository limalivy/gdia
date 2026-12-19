// 符号表 + 预检 + ItemEquipment 主虚表初始化定位 + 单次有界 RTTI 分类。
// 版本指纹、结构体尺寸与仅存偏移常量统一声明于 src/game/abi/version_spec.h。
#include "game/symbols.h"

#include <atomic>
#include <cstring>

#include "gdia.h"
#include "game/abi/version_spec.h"
#include "game/api.h"

namespace gdia {
namespace game {
namespace {

// 游戏自己的 RTTI_ClassInfo：父类指针位于 abi::GameLayout::kRttiParent (+0x10)。
struct RttiClassInfo {
    uint8_t reserved[abi::GameLayout::kRttiParent];
    const RttiClassInfo* parent;
};
static_assert(offsetof(RttiClassInfo, parent) == abi::GameLayout::kRttiParent,
              "RttiClassInfo::parent 偏移与 version_spec.h 不一致");

using GetStaticClassInfoFn = const RttiClassInfo* (*)();
GetStaticClassInfoFn g_equipmentClassInfo = nullptr;
GetStaticClassInfoFn g_artifactClassInfo = nullptr;
GetStaticClassInfoFn g_shieldClassInfo = nullptr;

std::atomic<int> g_displayTextSlot{-1};
std::atomic<int> g_bitmapNameSlot{-1};
std::atomic<uint32_t> g_disabledCapsForTest{0};

bool addressSane(HMODULE mod, const void* p, const char* what, bool data) {
    if (!mod || !p) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || mbi.AllocationBase != (void*)mod) {
        logf("预检：%s 地址不在模块内（%p）", what, p);
        return false;
    }
    const DWORD prot = mbi.Protect & 0xFF;
    if (data) {
        if (!(mbi.Protect & PAGE_GUARD) && (prot == PAGE_READONLY || prot == PAGE_READWRITE ||
                                           prot == PAGE_WRITECOPY)) return true;
        logf("预检：%s 不在可读数据页（prot=0x%lX）", what, (unsigned long)mbi.Protect);
        return false;
    }
    if (prot != PAGE_EXECUTE && prot != PAGE_EXECUTE_READ && prot != PAGE_EXECUTE_READWRITE &&
        prot != PAGE_EXECUTE_WRITECOPY) {
        logf("预检：%s 不在可执行页（prot=0x%lX）", what, (unsigned long)mbi.Protect);
        return false;
    }
    const unsigned char b = *(const unsigned char*)p;
    if (b == 0xCC || b == 0x00) {
        logf("预检：%s 首字节 0x%02X，疑似指错位置", what, b);
        return false;
    }
    return true;
}

bool readPeStamp(HMODULE mod, unsigned long long* size, DWORD* stamp) {
    wchar_t path[MAX_PATH * 2] = {};
    const DWORD n = mod ? GetModuleFileNameW(mod, path, MAX_PATH * 2) : 0;
    if (n == 0 || n >= MAX_PATH * 2) return false;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    IMAGE_DOS_HEADER dos = {};
    DWORD got = 0;
    bool ok = false;
    if (ReadFile(h, &dos, sizeof(dos), &got, nullptr) && got == sizeof(dos) &&
        dos.e_magic == IMAGE_DOS_SIGNATURE) {
        LARGE_INTEGER off = {};
        off.QuadPart = dos.e_lfanew;
        if (SetFilePointerEx(h, off, nullptr, FILE_BEGIN)) {
            DWORD sig = 0;
            if (ReadFile(h, &sig, sizeof(sig), &got, nullptr) && got == sizeof(sig) &&
                sig == IMAGE_NT_SIGNATURE) {
                IMAGE_FILE_HEADER fh = {};
                if (ReadFile(h, &fh, sizeof(fh), &got, nullptr) && got == sizeof(fh)) {
                    LARGE_INTEGER sz = {};
                    GetFileSizeEx(h, &sz);
                    *size = (unsigned long long)sz.QuadPart;
                    *stamp = fh.TimeDateStamp;
                    ok = true;
                }
            }
        }
    }
    CloseHandle(h);
    return ok;
}

// 校验 vtable 在指定窗口内完全位于同一模块的可读数据页，避免越界访问
bool vtableRangeReadable(HMODULE mod, const void* vt, int slots) {
    if (!mod || !vt || slots <= 0) return false;
    const size_t bytes = static_cast<size_t>(slots) * sizeof(void*);
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(vt, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || mbi.AllocationBase != (void*)mod) return false;
    const DWORD prot = mbi.Protect & 0xFF;
    if ((mbi.Protect & PAGE_GUARD) != 0 ||
        (prot != PAGE_READONLY && prot != PAGE_READWRITE && prot != PAGE_WRITECOPY)) {
        return false;
    }
    const uintptr_t start = reinterpret_cast<uintptr_t>(vt);
    const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return start <= regionEnd && (regionEnd - start) >= bytes;
}

}  // namespace

// 符号表：rva 恒为 0（严禁硬编码跨版本过期 RVA 兜底）；required = 缺了就不注入。
// 运行期虚表定位仅使用 ItemEquipment Object 主虚表 + 2 个非平凡锚定方法，替代旧版 45 项运行期探测清单。
static const SymDef kSymbols[] = {
    // ---- 捕获 / 取回：整条链少一环功能就废，全部必需
    {"Game.dll", "?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z",
     0, true, (void**)&api().getReplica},
    {"Game.dll", "?CreateItem@Item@GAME@@SAPEAV12@AEBUItemReplicaInfo@2@@Z",
     0, true, (void**)&api().createItem},
    {"Game.dll",
     "?GetPlayerTransfer@GameEngine@GAME@@QEAAAEAV?$vector@PEAVInventorySack@GAME@@@mem@@XZ",
     0, true, (void**)&api().getPlayerTransfer},
    {"Game.dll", "?IsTransferOpen@GameEngine@GAME@@QEBA_NXZ", 0, true,
     (void**)&api().isTransferOpen},
    {"Game.dll", "?FindNextPosition@InventorySack@GAME@@IEBA_NPEBVItem@2@AEAVRect@2@_N@Z",
     0, true, (void**)&api().findNextPosition},
    {"Game.dll", "?GetMainPlayer@GameEngine@GAME@@QEBAPEAVPlayer@2@XZ", 0, true,
     (void**)&api().getMainPlayer},
    // 普通 / 专家（HC）库存必须分开，拿不到模式就不入库
    {"Game.dll", "?IsHardcore@Player@GAME@@QEBA_NXZ", 0, true, (void**)&api().isHardcore},
    {"Game.dll", "?GetItemLevel@Item@GAME@@QEBAIXZ", 0, true, (void**)&api().getItemLevel},
    {"Game.dll", "?GetCloudStorage@GameEngine@GAME@@QEBA_NXZ", 0, false, (void**)&api().getCloudStorage},
    {"Game.dll", "?GetStaticClassInfo@ItemEquipment@GAME@@SAAEBVRTTI_ClassInfo@2@XZ",
     0, false, (void**)&g_equipmentClassInfo},
    {"Game.dll", "?GetStaticClassInfo@ItemArtifact@GAME@@SAAEBVRTTI_ClassInfo@2@XZ",
     0, false, (void**)&g_artifactClassInfo},
    {"Game.dll", "?IsSoulbound@Item@GAME@@QEBA?B_NXZ", 0, false, (void**)&api().isSoulbound},
    {"Game.dll", "?IsSoulboundInDBR@Item@GAME@@QEBA?B_NXZ", 0, false, (void**)&api().isSoulboundInDbr},

    // ---- 主虚表锚点（启动阶段一次性求得 GetUIDisplayText / GetBitmapName 槽号，运行期按具体物品虚表分派）
    {"Game.dll", "??_7ItemEquipment@GAME@@6BObject@1@@", 0, true,
     (void**)&api().vtableItemEquipment, true},
    {"Game.dll",
     "?GetUIDisplayText@ItemEquipment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
     0, true, (void**)&api().itemEquipDisplayText},
    {"Game.dll",
     "?GetBitmapName@ItemEquipment@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
     0, false, (void**)&api().itemEquipBitmapName},

    // ---- 地面拾取与 Mod 身份（单人游戏 + Mod 隔离/Mod 资源包）
    {"Engine.dll", "?gEngine@GAME@@3PEAVEngine@1@EA", 0, false, (void**)&api().engineInstance, true},
    {"Engine.dll", "?GetGameInfo@Engine@GAME@@QEAAPEAVGameInfo@2@XZ", 0, false, (void**)&api().getGameInfo},
    {"Engine.dll",
     "?GetModName@GameInfo@GAME@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ",
     0, false, (void**)&api().getModName},
    {"Engine.dll", "?GetIsSinglePlayer@GameInfo@GAME@@QEBA_NXZ", 0, false, (void**)&api().isSinglePlayer},
    {"Engine.dll", "?IsInWorld@Entity@GAME@@UEBA_NXZ", 0, false, (void**)&api().isInWorld},
    {"Engine.dll", "?GetObjectId@Object@GAME@@QEBAIXZ", 0, false, (void**)&api().getObjectId},
    {"Game.dll", "?HasItem@Character@GAME@@QEBA_NI@Z", 0, false, (void**)&api().characterHasItem},
    {"Game.dll", "?Execute@CharPickUpConfigCmd@GAME@@UEAAXXZ", 0, false, (void**)&api().executePickup},
    {"Engine.dll", "?RemoveEntity@World@GAME@@QEAAXPEAVEntity@2@_N@Z",
     0, false, (void**)&api().removeWorldEntity},
    {"Game.dll", "?GiveItemToPlayer@ControllerPlayer@GAME@@QEAA_NI_N@Z", 0, false, (void**)&api().giveItemToPlayer},
    {"Game.dll", "??0RemoveInventoryItemConfigCmd@GAME@@QEAA@II@Z", 0, false, (void**)&api().constructRemoveItem},
    {"Game.dll", "?Execute@RemoveInventoryItemConfigCmd@GAME@@UEAAXXZ", 0, false, (void**)&api().executeRemoveItem},
    {"Game.dll", "??1RemoveInventoryItemConfigCmd@GAME@@UEAA@XZ", 0, false, (void**)&api().destructRemoveItem},

    // ---- 核心钩子目标（AddItem 两个重载 + 每帧 Update）
    {"Game.dll", "?AddItem@InventorySack@GAME@@QEAA_NAEBVVec2@2@PEAVItem@2@_N@Z",
     0, true, (void**)&api().addItem},
    {"Game.dll", "?AddItem@InventorySack@GAME@@QEAA_NPEAVItem@2@_N1@Z",
     0, true, (void**)&api().addItemDrop},
    {"Game.dll", "?Update@GameEngine@GAME@@QEAAXH@Z", 0, true, (void**)&api().update},

    // ---- Engine.dll：ObjectManager 托管生命周期 + 具名 Actor::Detach（替代手取虚表 +0x3A0）
    {"Engine.dll", "?Get@?$Singleton@VObjectManager@GAME@@@GAME@@SAPEAVObjectManager@2@XZ", 0, false,
     (void**)&api().getObjectManager},
    {"Engine.dll", "?DestroyObjectEx@ObjectManager@GAME@@QEAAXPEAVObject@2@PEBDH@Z", 0, false,
     (void**)&api().destroyObjectEx},
    {"Engine.dll", "?DestroyPendingObjects@ObjectManager@GAME@@QEAAXI@Z", 0, false,
     (void**)&api().destroyPendingObjects},
    {"Engine.dll", "?GetNumDeletedObjects@ObjectManager@GAME@@QEBAIXZ", 0, false,
     (void**)&api().getNumDeletedObjects},
    {"Engine.dll", "?Detach@Actor@GAME@@UEAAXPEAVEntity@2@@Z", 0, false,
     (void**)&api().actorDetach},

    // ---- Engine.dll：暂停 + 音频（暂停是面板能安全停留的前提）
    {"Engine.dll", "?PauseGameTime@GAME@@YAXXZ", 0, true, (void**)&api().pauseGameTime},
    {"Engine.dll", "?UnpauseGameTime@GAME@@YAXXZ", 0, true, (void**)&api().unpauseGameTime},
    {"Engine.dll", "?IsGameTimePaused@GAME@@YA_NXZ", 0, true, (void**)&api().isGameTimePaused},
    {"Engine.dll", "?Update@SoundManager@GAME@@QEAAXHPEBVWorldFrustum@2@@Z", 0, false,
     (void**)&api().soundUpdate},
    {"Engine.dll", "?Pause@SoundManager@GAME@@QEAAXXZ", 0, false, (void**)&api().soundPause},
    {"Engine.dll", "?UnPause@SoundManager@GAME@@QEAAXXZ", 0, false, (void**)&api().soundUnPause},

    // ---- Engine.dll：实时本地化语言（可选，主线程快照，缺失时回退到 options.txt）
    {"Engine.dll", "?Instance@LocalizationManager@GAME@@SAAEAV12@XZ", 0, false,
     (void**)&api().locManagerInstance},
    {"Engine.dll",
     "?GetLanguage@LocalizationManager@GAME@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ",
     0, false, (void**)&api().locGetLanguage},
    {"Engine.dll",
     "?GetLocalizationPath@LocalizationManager@GAME@@QEBA?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ",
     0, false, (void**)&api().locGetLocalizationPath},

    // ---- 输入：与游戏版本无关，但需确认可挂钩
    {"user32.dll", "PeekMessageA", 0, true, (void**)&api().peekMessageA},
    {"user32.dll", "GetAsyncKeyState", 0, true, (void**)&api().getAsyncKeyState},

    // ---- 装备过滤钩子与跨语言属性读取（按能力位独立降级，不影响仓库本体）
    {"Game.dll", "?PassLootFilter@Item@GAME@@QEBA_NW4ItemIgnore@InGameUIActorCapture@2@@Z",
     0, false, (void**)&api().passLootFilter},
    {"Game.dll", "?CreateBeamLoop@Item@GAME@@IEAAXXZ", 0, false, (void**)&api().createBeamLoop},
    {"Game.dll", "?CreateBeamEnd@Item@GAME@@IEAAXXZ", 0, false, (void**)&api().createBeamEnd},
    {"Game.dll", "?ToggleLootBeam@Item@GAME@@QEAAX_N@Z", 0, false, (void**)&api().toggleLootBeam},
    {"Game.dll", "?AppendDetailMapData@Item@GAME@@UEAAXAEAV?$vector@UMinimapGameNugget@GAME@@@mem@@@Z",
     0, false, (void**)&api().appendDetailMapData},
    {"Game.dll", "?PlayDropSound@Item@GAME@@UEAAXXZ", 0, false, (void**)&api().playDropSound},
    {"Game.dll", "?OnPickup@Item@GAME@@UEAAXPEAVCharacter@2@@Z", 0, false, (void**)&api().onPickup},

    {"Game.dll", "?GetItemClassification@Item@GAME@@UEBA?AW4ItemClassification@2@_N@Z",
     0, false, (void**)&api().getItemClassification},
    {"Game.dll", "?GetPrefixClassification@Item@GAME@@QEBA?AW4ItemClassification@2@XZ",
     0, false, (void**)&api().getPrefixClassification},
    {"Game.dll", "?GetSuffixClassification@Item@GAME@@QEBA?AW4ItemClassification@2@XZ",
     0, false, (void**)&api().getSuffixClassification},
    {"Game.dll", "?GetLevelRequirement@ItemEquipment@GAME@@UEBAIXZ", 0, false, (void**)&api().getLevelRequirement},
    {"Game.dll", "?GetItemSetName@ItemEquipment@GAME@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ",
     0, false, (void**)&api().getItemSetName},
    {"Game.dll", "?HasAscendantBonus@ItemEquipment@GAME@@UEBA_NXZ", 0, false, (void**)&api().hasAscendantBonus},
    {"Game.dll", "?HasPetBonus@ItemEquipment@GAME@@UEBA_NXZ", 0, false, (void**)&api().hasPetBonus},
    {"Game.dll", "?HasRelic@ItemEquipment@GAME@@QEBA_NXZ", 0, false, (void**)&api().hasRelic},
    {"Game.dll", "?HasEnchantment@ItemEquipment@GAME@@QEBA_NXZ", 0, false, (void**)&api().hasEnchantment},
    {"Game.dll",
     "?ContributeRacialBonusDamage@ItemEquipment@GAME@@UEBAXAEBV?$vector@V?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@mem@@AEAURacialBonus_Damage@2@M@Z",
     0, false, (void**)&api().contributeRacialBonusDamage},
    {"Game.dll", "?GetStaticClassInfo@WeaponArmor_Shield@GAME@@SAAEBVRTTI_ClassInfo@2@XZ",
     0, false, (void**)&g_shieldClassInfo},

    {"Game.dll", "?GetCharAttributes@ItemEquipment@GAME@@UEBAXAEAVCharAttributeAccumulator@2@@Z",
     0, false, (void**)&api().getCharAttributes},
    {"Game.dll", "?GetOffensiveDamageAttributes@ItemEquipment@GAME@@UEBAXAEAVCombatAttributeAccumulator@2@M@Z",
     0, false, (void**)&api().getOffensiveDamageAttributes},
    {"Game.dll", "?GetOffensiveModifierAttributes@ItemEquipment@GAME@@UEBAXAEAVCombatAttributeAccumulator@2@@Z",
     0, false, (void**)&api().getOffensiveModifierAttributes},
    {"Game.dll", "?GetDefenseAttributes@ItemEquipment@GAME@@UEBAXAEAVCombatAttributeAccumulator@2@@Z",
     0, false, (void**)&api().getDefenseAttributes},
    {"Game.dll", "?GetRetaliationAttributes@ItemEquipment@GAME@@UEBAXAEAVCombatAttributeAccumulator@2@M@Z",
     0, false, (void**)&api().getRetaliationAttributes},
    {"Game.dll", "?GetRetaliationModifierAttributes@ItemEquipment@GAME@@UEBAXAEAVCombatAttributeAccumulator@2@@Z",
     0, false, (void**)&api().getRetaliationModifierAttributes},
    {"Game.dll", "?GetSkillAttributes@ItemEquipment@GAME@@UEBAXAEAVSkillAttributeAccumulator@2@@Z",
     0, false, (void**)&api().getSkillAttributes},
    {"Game.dll", "?GetConversionAttributes@ItemEquipment@GAME@@UEBAXAEAVConversionAttributeAccumulator@2@@Z",
     0, false, (void**)&api().getConversionAttributes},

    {"Game.dll", "??0CharAttributeAccumulator@GAME@@QEAA@XZ", 0, false, (void**)&api().ctorCharAcc},
    {"Game.dll", "??1CharAttributeAccumulator@GAME@@QEAA@XZ", 0, false, (void**)&api().dtorCharAcc},
    {"Game.dll", "?GetValue@CharAttributeAccumulator@GAME@@QEBAMW4CharAttributeType@2@@Z",
     0, false, (void**)&api().charAccGetValue},
    {"Game.dll", "?GetModifier@CharAttributeAccumulator@GAME@@QEBAMW4CharAttributeType@2@@Z",
     0, false, (void**)&api().charAccGetModifier},
    {"Game.dll", "?GetMultiplier@CharAttributeAccumulator@GAME@@QEBAMW4CharAttributeType@2@@Z",
     0, false, (void**)&api().charAccGetMultiplier},

    {"Game.dll", "??0CombatAttributeAccumulator@GAME@@QEAA@XZ", 0, false, (void**)&api().ctorCombatAcc},
    {"Game.dll", "??1CombatAttributeAccumulator@GAME@@UEAA@XZ", 0, false, (void**)&api().dtorCombatAcc},
    {"Game.dll", "?GetTotalDamageModifierType@CombatAttributeAccumulator@GAME@@QEAAMPEAVCharacter@2@W4CombatAttributeType@2@W4DamageType@CombatAttribute@2@@Z",
     0, false, (void**)&api().combatAccGetTotalDamageMod},
    {"Game.dll", "?GetTotalDurationModifierType@CombatAttributeAccumulator@GAME@@QEAAMPEAVCharacter@2@W4CombatAttributeType@2@@Z",
     0, false, (void**)&api().combatAccGetTotalDurMod},
    {"Game.dll", "?GetMinMaxDamage@CombatAttributeAccumulator@GAME@@QEBAXAEAM0W4CombatAttributeType@2@MW4DamageType@CombatAttribute@2@@Z",
     0, false, (void**)&api().combatAccGetMinMaxDamage},
    {"Game.dll", "?GetTotalDefenseType@CombatAttributeAccumulator@GAME@@QEAAMW4CombatAttributeType@2@@Z",
     0, false, (void**)&api().combatAccGetTotalDefense},
    {"Game.dll", "?GetTotalDefenseModifierType@CombatAttributeAccumulator@GAME@@QEAAMW4CombatAttributeType@2@@Z",
     0, false, (void**)&api().combatAccGetTotalDefenseMod},
    {"Game.dll", "?GetDefense@CombatAttributeAccumulator@GAME@@QEBAAEBV?$vector@PEAVCombatAttribute@GAME@@@mem@@XZ",
     0, false, (void**)&api().combatAccGetDefenseVec},
    {"Game.dll", "?GetDefenseMod@CombatAttributeAccumulator@GAME@@QEBAAEBV?$vector@PEAVCombatAttribute@GAME@@@mem@@XZ",
     0, false, (void**)&api().combatAccGetDefenseModVec},
    {"Game.dll", "??_7CombatAttributeDefenseCap@GAME@@6B@", 0, false, (void**)&api().vtableDefenseCap, true},

    {"Game.dll", "??0SkillAttributeAccumulator@GAME@@QEAA@XZ", 0, false, (void**)&api().ctorSkillAcc},
    {"Game.dll", "??1SkillAttributeAccumulator@GAME@@UEAA@XZ", 0, false, (void**)&api().dtorSkillAcc},
    {"Game.dll", "?GetValue@SkillAttributeAccumulator@GAME@@QEBAMW4SkillAttributeType@2@_N@Z",
     0, false, (void**)&api().skillAccGetValue},

    {"Game.dll", "??0ConversionAttributeAccumulator@GAME@@QEAA@XZ", 0, false, (void**)&api().ctorConvAcc},
    {"Game.dll", "??1ConversionAttributeAccumulator@GAME@@QEAA@XZ", 0, false, (void**)&api().dtorConvAcc},

    {"Game.dll", "?GetShieldBlockChance@WeaponArmor_Shield@GAME@@QEBAMXZ",
     0, false, (void**)&api().getShieldBlockChance},
    {"Game.dll", "?GetShieldDefense@WeaponArmor_Shield@GAME@@QEBAMXZ",
     0, false, (void**)&api().getShieldDefense},
    {"Game.dll", "?GetShieldAbsorption@WeaponArmor_Shield@GAME@@QEBAMXZ",
     0, false, (void**)&api().getShieldAbsorption},
    {"Game.dll", "?GetShieldRecoveryTime@WeaponArmor_Shield@GAME@@QEBAHXZ",
     0, false, (void**)&api().getShieldRecoveryTime},
};

int findUniqueSlotInVtable(void* const* vtable, int maxSlots, const void* targetFn) {
    if (!vtable || !targetFn || maxSlots <= 0) return -1;
    int found = -1;
    int occurrences = 0;
    for (int i = 0; i < maxSlots; ++i) {
        if (vtable[i] == targetFn) {
            found = i;
            ++occurrences;
        }
    }
    return (occurrences == 1) ? found : -1;
}

int displayTextSlot() { return g_displayTextSlot.load(std::memory_order_acquire); }
int bitmapNameSlot() { return g_bitmapNameSlot.load(std::memory_order_acquire); }

ItemTypeInfo classifyItem(const void* item) {
    ItemTypeInfo out{};
    if (!item || !g_equipmentClassInfo) return out;
    using GetItemClassInfoFn = const RttiClassInfo* (*)(const void*);
    const auto* vtable = *static_cast<const GetItemClassInfoFn* const*>(item);
    if (!vtable || !vtable[0]) return out;
    const RttiClassInfo* type = vtable[0](item);
    if (!type) return out;

    const RttiClassInfo* equipment = g_equipmentClassInfo();
    const RttiClassInfo* artifact = g_artifactClassInfo ? g_artifactClassInfo() : nullptr;
    const RttiClassInfo* shield = g_shieldClassInfo ? g_shieldClassInfo() : nullptr;
    if (!equipment) return out;

    out.known = true;
    for (int depth = 0; type && depth < 32; ++depth, type = type->parent) {
        if (type == equipment) out.isEquipment = true;
        if (artifact && type == artifact) out.isArtifact = true;
        if (shield && type == shield) out.isShield = true;
    }
    return out;
}

bool isEquipment(const void* item) {
    if (!g_equipmentClassInfo || !g_artifactClassInfo) return false;
    const ItemTypeInfo info = classifyItem(item);
    return info.known && (info.isEquipment || info.isArtifact);
}

bool isItemEquipment(const void* item) {
    const ItemTypeInfo info = classifyItem(item);
    return info.known && info.isEquipment;
}

bool isWeaponShield(const void* item) {
    if (!g_shieldClassInfo) return false;
    const ItemTypeInfo info = classifyItem(item);
    return info.known && info.isShield;
}

bool groundPickupSymbolsReady() {
    const auto& a = api();
    return a.isSoulbound && a.isSoulboundInDbr && a.engineInstance && a.getGameInfo && a.isSinglePlayer &&
           a.isInWorld && a.getObjectId && a.characterHasItem && a.executePickup && a.removeWorldEntity &&
           a.giveItemToPlayer && a.constructRemoveItem && a.executeRemoveItem && a.destructRemoveItem;
}

bool lootFilterSymbolsReady() {
    const auto& a = api();
    return g_equipmentClassInfo && a.passLootFilter && a.createBeamLoop && a.createBeamEnd &&
           a.toggleLootBeam && a.appendDetailMapData && a.playDropSound && a.onPickup &&
           a.getItemClassification && a.getPrefixClassification &&
           a.getSuffixClassification && a.getLevelRequirement && a.getReplica && a.getObjectId;
}

uint32_t capabilities() {
    const auto& a = api();
    uint32_t caps = abi::CapNone;
    if (a.getReplica && a.createItem && a.getPlayerTransfer && a.isTransferOpen &&
        a.findNextPosition && a.getMainPlayer && a.isHardcore && a.addItem && a.addItemDrop && a.update) {
        caps |= abi::CapCoreVault;
    }
    if (displayTextSlot() >= 0) caps |= abi::CapDisplayText;
    if (bitmapNameSlot() >= 0) caps |= abi::CapBitmapName;
    if (a.getObjectManager && a.destroyObjectEx) caps |= abi::CapObjectLifecycle;
    if (a.soundUpdate && a.soundPause && a.soundUnPause) caps |= abi::CapPauseAudio;
    if (a.locManagerInstance && a.locGetLanguage) caps |= abi::CapLiveLanguage;
    if (groundPickupSymbolsReady()) caps |= abi::CapGroundPickup;
    if (lootFilterSymbolsReady()) {
        caps |= abi::CapFilterL0;
        if (a.ctorCharAcc && a.dtorCharAcc && a.ctorCombatAcc && a.dtorCombatAcc) {
            caps |= abi::CapFilterStatsFunc;
            caps |= abi::CapFilterStatsLayout;
        }
        if (a.getItemClassification && a.getPrefixClassification && a.getSuffixClassification) {
            caps |= abi::CapFilterVisualOverride;
        }
    }
    caps &= ~g_disabledCapsForTest.load(std::memory_order_acquire);
    return caps;
}

bool hasCapability(uint32_t capMask) {
    return (capabilities() & capMask) == capMask;
}

void setDisabledCapabilitiesForTest(uint32_t mask) {
    g_disabledCapsForTest.store(mask, std::memory_order_release);
}

bool isSinglePlayer() {
    const auto& a = api();
    if (!a.engineInstance || !*a.engineInstance || !a.getGameInfo || !a.isSinglePlayer) return false;
    const void* info = a.getGameInfo(*a.engineInstance);
    return info && a.isSinglePlayer(info);
}

void removeCharacterItem(uint32_t characterId, uint32_t itemId) {
    alignas(void*) unsigned char command[abi::GameLayout::kRemoveCmdSize] = {};
    const auto& a = api();
    a.constructRemoveItem(command, characterId, itemId);
    a.executeRemoveItem(command);
    a.destructRemoveItem(command);   // 只析构栈上的命令，物品由原版处理
}

// ---------------------------------------------------------------- 解析 / 预检
bool resolveSymbols() {
    HMODULE game = GetModuleHandleA("Game.dll");
    if (!game) {
        logf("FATAL 加载不到 Game.dll");
        return false;
    }
    logf("Game.dll base = %p", (void*)game);
    for (const SymDef& s : kSymbols) {
        HMODULE mod = GetModuleHandleA(s.module);
        if (!mod) continue;
        void* fn = reinterpret_cast<void*>(GetProcAddress(mod, s.name));
        // 仅在地址通过节区/模块合法性校验后写入槽位，严禁回退硬编码 RVA
        if (fn && s.slot && addressSane(mod, fn, s.name, s.data)) *s.slot = fn;
    }

    int dtSlot = -1;
    int bmpNameSlot = -1;
    const auto& a = api();
    if (a.vtableItemEquipment &&
        vtableRangeReadable(game, a.vtableItemEquipment, abi::GameLayout::kItemVtableProbeMax)) {
        dtSlot = findUniqueSlotInVtable(a.vtableItemEquipment, abi::GameLayout::kItemVtableProbeMax,
                                        reinterpret_cast<const void*>(a.itemEquipDisplayText));
        bmpNameSlot = findUniqueSlotInVtable(a.vtableItemEquipment, abi::GameLayout::kItemVtableProbeMax,
                                             reinterpret_cast<const void*>(a.itemEquipBitmapName));
    }
    g_displayTextSlot.store(dtSlot, std::memory_order_release);
    g_bitmapNameSlot.store(bmpNameSlot, std::memory_order_release);

    logf("vtable-anchor: ItemEquipment=%p displayTextSlot=%d bitmapNameSlot=%d",
         (void*)a.vtableItemEquipment, dtSlot, bmpNameSlot);
    logf("symbols ok: replica=%p create=%p transfer=%p caps=0x%03X", (void*)a.getReplica,
         (void*)a.createItem, (void*)a.getPlayerTransfer, capabilities());
    logf("object-manager: get=%p destroy=%p drain=%p pending=%p detach=%p（%s）",
         (void*)a.getObjectManager, (void*)a.destroyObjectEx,
         (void*)a.destroyPendingObjects, (void*)a.getNumDeletedObjects, (void*)a.actorDetach,
         (a.getObjectManager && a.destroyObjectEx) ? "托管回收就绪" : "符号缺失，降级保留临时对象");
    return a.getReplica && a.createItem && a.getPlayerTransfer && dtSlot >= 0;
}

bool preflight() {
    int fails = 0;
    int optionalMissing = 0;

    // 1) 版本指纹：统一读取 abi::kKnownModules，不是已适配构建即放弃注入
    for (const abi::KnownModule& km : abi::kKnownModules) {
        unsigned long long size = 0;
        DWORD stamp = 0;
        if (!readPeStamp(GetModuleHandleA(km.name), &size, &stamp)) {
            logf("预检失败：读不到 %s", km.name);
            ++fails;
            continue;
        }
        if (size != km.size || stamp != km.stamp) {
            logf("预检失败：%s 不是已适配版本（size %llu，期望 %llu；stamp 0x%08lX，期望 0x%08lX）", km.name,
                 size, km.size, (unsigned long)stamp, (unsigned long)km.stamp);
            ++fails;
        }
    }

    // 2) 符号：按统一符号表检查存在性与节区属性
    for (const SymDef& s : kSymbols) {
        HMODULE mod = GetModuleHandleA(s.module);
        void* p = mod ? (void*)GetProcAddress(mod, s.name) : nullptr;
        if (!p) {
            if (s.required) {
                logf("预检失败：缺符号 %s!%s", s.module, s.name);
                ++fails;
            } else {
                ++optionalMissing;
            }
            continue;
        }
        if (!addressSane(mod, p, s.name, s.data)) {
            if (s.required) {
                ++fails;
            } else {
                logf("WARN 可选符号地址校验未通过，将自动降级：%s!%s", s.module, s.name);
                ++optionalMissing;
            }
        }
    }

    // 3) ItemEquipment 主虚表槽位唯一性核验（GetUIDisplayText 必需，GetBitmapName 可降级 ARZ）
    HMODULE game = GetModuleHandleA("Game.dll");
    void** vt = game ? reinterpret_cast<void**>(GetProcAddress(game, "??_7ItemEquipment@GAME@@6BObject@1@@"))
                     : nullptr;
    void* dtFn = game ? reinterpret_cast<void*>(GetProcAddress(
                            game,
                            "?GetUIDisplayText@ItemEquipment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z"))
                      : nullptr;
    if (!vt || !dtFn || !vtableRangeReadable(game, vt, abi::GameLayout::kItemVtableProbeMax) ||
        findUniqueSlotInVtable(vt, abi::GameLayout::kItemVtableProbeMax, dtFn) < 0) {
        logf("预检失败：ItemEquipment 主虚表无法唯一确定 GetUIDisplayText 槽位");
        ++fails;
    }

    if (fails) {
        logf("预检失败 %d 项（可选缺失 %d）→ 不装钩子、不建 overlay，游戏不受影响", fails, optionalMissing);
        return false;
    }
    logf("预检通过：版本指纹匹配，必需符号与主虚表锚点齐全，可选缺失 %d", optionalMissing);
    return true;
}

const SymDef* symbolTable(size_t* countOut) {
    if (countOut) *countOut = sizeof(kSymbols) / sizeof(kSymbols[0]);
    return kSymbols;
}

}  // namespace game
}  // namespace gdia
