// 符号表 + 预检 + vtable 探测。改游戏版本时，这个文件和 replica.h 是主要落点。
#include "game/symbols.h"

#include <cstring>
#include <string>
#include <vector>

#include "gdia.h"
#include "game/api.h"

namespace gdia {
namespace game {
namespace {

// 游戏自己的 RTTI_ClassInfo：父类指针位于 +0x10，由版本预检守住这份布局。
struct RttiClassInfo {
    uint8_t reserved[0x10];
    const RttiClassInfo* parent;
};
using GetStaticClassInfoFn = const RttiClassInfo* (*)();
GetStaticClassInfoFn g_equipmentClassInfo = nullptr;
GetStaticClassInfoFn g_artifactClassInfo = nullptr;
GetStaticClassInfoFn g_shieldClassInfo = nullptr;

// 19 个 GetUIDisplayText 实现（同一签名）。运行时在活对象的 vtable 里匹配，
// 不硬编码槽号、也不依赖 vftable 导出——游戏更新后只要导出名还在就继续工作。
const char* kDisplayTextExports[] = {
    "?GetUIDisplayText@Item@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemArtifact@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemArtifactFormula@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemAttributeReset@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemDevotionReset@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemDifficultyUnlock@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemEnchantment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemEquipment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemFactionBooster@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemFactionWarrant@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemNote@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemRelic@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemTransmuter@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@ItemTransmuterSet@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@OneShot_Dye@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@OneShot_Potion@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@OneShot_Scroll@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@OneShot_SkillUnlock@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
    "?GetUIDisplayText@QuestItem@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
};
// GetBitmap / GetBitmapName 同样是虚函数：基类实现在 MSVC /OPT:ICF 下分别与
// 74 个 `return nullptr`（含更靠前的槽 125）和 1574 个空 `ret` 合并，绝不能放进
// 探测表，否则会误命中无关槽位。这里只列非平凡子类覆写。
const char* kBitmapExports[] = {
    "?GetBitmap@ItemArtifact@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemArtifactFormula@GAME@@MEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemAttributeReset@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemDevotionReset@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemDifficultyUnlock@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemEnchantment@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemEquipment@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemFactionBooster@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemNote@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemRelic@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemTransmuter@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@ItemTransmuterSet@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@OneShot@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
    "?GetBitmap@QuestItem@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
};
// GetBitmapName 同理：只列非平凡子类覆写，避免命中被 ICF 折叠的空 `ret` 槽位。
const char* kBitmapNameExports[] = {
    "?GetBitmapName@ItemArtifact@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@ItemAttributeReset@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@ItemDevotionReset@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@ItemDifficultyUnlock@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@ItemEnchantment@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@ItemEquipment@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@ItemFactionBooster@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@ItemNote@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@ItemRelic@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@ItemTransmuter@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@ItemTransmuterSet@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
    "?GetBitmapName@OneShot@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
};
void* g_bitmapAddrs[32];
std::string g_bitmapNames[32];
int g_bitmapCount = 0;

void* g_bitmapNameAddrs[32];
int g_bitmapNameCount = 0;

void* g_displayTextAddrs[32];
int g_displayTextCount = 0;

// 从修饰名里抠出类名：?GetBitmap@ItemEquipment@GAME@@...
std::string classNameOf(const char* mangled) {
    const char* at = strchr(mangled, '@');
    if (!at) return std::string();
    const char* end = strchr(at + 1, '@');
    if (!end) return std::string();
    return std::string(at + 1, end - at - 1);
}

// 在活对象的 vtable 里找出哪一个槽位命中给定的实现地址集合。
// 若某个地址在同张 vtable 中出现超过一次（MSVC /OPT:ICF 把空函数折叠到多个无关槽位），直接跳过。
int findVtableSlot(void* obj, void** addrs, int count) {
    if (!obj || count <= 0) return -1;
    void** vt = *(void***)obj;
    if (!vt) return -1;
    for (int i = 0; i < 256; ++i) {
        void* fn = vt[i];
        if (!fn) continue;
        bool matched = false;
        for (int k = 0; k < count; ++k) {
            if (fn == addrs[k]) {
                matched = true;
                break;
            }
        }
        if (!matched) continue;
        int occurrences = 0;
        for (int j = 0; j < 256; ++j)
            if (vt[j] == fn) ++occurrences;
        if (occurrences == 1) return i;
    }
    return -1;
}

void resolveBitmapAddrs(HMODULE game) {
    g_bitmapCount = 0;
    for (const char* name : kBitmapExports) {
        if (void* p = (void*)GetProcAddress(game, name)) {
            if (g_bitmapCount < 32) {
                g_bitmapAddrs[g_bitmapCount] = p;
                g_bitmapNames[g_bitmapCount] = classNameOf(name);
                ++g_bitmapCount;
            }
        }
    }
    logf("icon: 解析到 %d 个 GetBitmap 实现", g_bitmapCount);
}

void resolveBitmapNameAddrs(HMODULE game) {
    g_bitmapNameCount = 0;
    for (const char* name : kBitmapNameExports) {
        if (void* p = (void*)GetProcAddress(game, name)) {
            if (g_bitmapNameCount < 32) g_bitmapNameAddrs[g_bitmapNameCount++] = p;
        }
    }
    logf("icon: 解析到 %d 个 GetBitmapName 实现", g_bitmapNameCount);
}

void resolveDisplayTextAddrs(HMODULE game) {
    g_displayTextCount = 0;
    for (const char* name : kDisplayTextExports) {
        if (void* p = (void*)GetProcAddress(game, name)) {
            if (g_displayTextCount < 32) g_displayTextAddrs[g_displayTextCount++] = p;
        }
    }
    logf("display-text: 解析到 %d 个 GetUIDisplayText 实现", g_displayTextCount);
}

}  // namespace

// 符号表。slot 是 void**：GetProcAddress 本身就返回 void*，C++ 不允许 void* 隐式转成
// 函数指针，所以统一按地址写回（Win64 上函数指针与数据指针同宽）。
// rva 保持 0（严禁硬编码跨版本过期的 RVA 兜底）；required = 缺了就不注入。
static const SymDef kSymbols[] = {
    // ---- 捕获 / 取回：整条链少一环功能就废，全部必需
    {"Game.dll", "?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z",
     0, true, (void**)&api().getReplica},
    {"Game.dll", "?CreateItem@Item@GAME@@SAPEAV12@AEBUItemReplicaInfo@2@@Z",
     0, true, (void**)&api().createItem},
    {"Game.dll", "?SetCraftingDisplay@Item@GAME@@QEAAX_N@Z",
     0, false, (void**)&api().setCraftingDisplay},
    {"Game.dll", "?AddItemAndReturnPoint@InventorySack@GAME@@QEAA?AVVec2@2@PEAVItem@2@@Z",
     0, true, (void**)&api().addItemAtPoint},
    {"Game.dll",
     "?GetPlayerTransfer@GameEngine@GAME@@QEAAAEAV?$vector@PEAVInventorySack@GAME@@@mem@@XZ",
     0, true, (void**)&api().getPlayerTransfer},
    {"Game.dll", "?IsTransferOpen@GameEngine@GAME@@QEBA_NXZ", 0, true,
     (void**)&api().isTransferOpen},
    {"Game.dll", "?FindNextPosition@InventorySack@GAME@@IEBA_NPEBVItem@2@AEAVRect@2@_N@Z",
     0, true, (void**)&api().findNextPosition},
    {"Game.dll", "?GetInventory@InventorySack@GAME@@QEBAAEBV?$map@IVRect@GAME@@@mem@@XZ",
     0, false, (void**)&api().getSackInventory},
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

    {"Engine.dll", "?gEngine@GAME@@3PEAVEngine@1@EA", 0, false, (void**)&api().engineInstance, true},
    {"Engine.dll", "?GetGameInfo@Engine@GAME@@QEAAPEAVGameInfo@2@XZ", 0, false, (void**)&api().getGameInfo},
    {"Engine.dll", "?GetModName@GameInfo@GAME@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ",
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

    // ---- 钩子目标（AddItem 两个重载 + 每帧 Update + 仓库开关）
    {"Game.dll", "?AddItem@InventorySack@GAME@@QEAA_NAEBVVec2@2@PEAVItem@2@_N@Z",
     0, true, (void**)&api().addItem},
    {"Game.dll", "?AddItem@InventorySack@GAME@@QEAA_NPEAVItem@2@_N1@Z",
     0, true, (void**)&api().addItemDrop},
    {"Game.dll", "?Update@GameEngine@GAME@@QEAAXH@Z", 0, true, (void**)&api().update},
    {"Game.dll", "?SetTransferOpen@GameEngine@GAME@@QEAAX_N@Z", 0, true,
     (void**)&api().setTransferOpen},

    // ---- 图标：缺了只是没图（还有 ARZ 兜底），不影响存取 —— 所以不设 required
    {"Game.dll",
     "?GetBitmapName@Item@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
     0, false, (void**)&api().getBitmapName},
    // 这两个在 Engine.dll，不在 Game.dll（1.3.1.1 x64 实测；放错模块会一直是空指针）
    {"Engine.dll", "?GetTexture@GraphicsTexture@GAME@@QEBAPEBVRenderTexture@2@XZ", 0, false,
     (void**)&api().gtGetTexture},
    {"Engine.dll", "?GetIsReadyToUse@GraphicsTexture@GAME@@QEBA_NXZ", 0, false,
     (void**)&api().gtReady},

    // ---- Engine.dll：ObjectManager 托管生命周期（谁托管、谁回收；可选，缺了自动降级）
    {"Engine.dll", "?Get@?$Singleton@VObjectManager@GAME@@@GAME@@SAPEAVObjectManager@2@XZ", 0, false,
     (void**)&api().getObjectManager},
    {"Engine.dll", "?DestroyObjectEx@ObjectManager@GAME@@QEAAXPEAVObject@2@PEBDH@Z", 0, false,
     (void**)&api().destroyObjectEx},
    {"Engine.dll", "?DestroyPendingObjects@ObjectManager@GAME@@QEAAXI@Z", 0, false,
     (void**)&api().destroyPendingObjects},
    {"Engine.dll", "?GetNumDeletedObjects@ObjectManager@GAME@@QEBAIXZ", 0, false,
     (void**)&api().getNumDeletedObjects},

    // ---- Engine.dll：暂停 + 音频（暂停是面板能安全停留的前提）
    {"Engine.dll", "?PauseGameTime@GAME@@YAXXZ", 0, true, (void**)&api().pauseGameTime},
    {"Engine.dll", "?UnpauseGameTime@GAME@@YAXXZ", 0, true, (void**)&api().unpauseGameTime},
    {"Engine.dll", "?IsGameTimePaused@GAME@@YA_NXZ", 0, true, (void**)&api().isGameTimePaused},
    {"Engine.dll", "?Update@SoundManager@GAME@@QEAAXHPEBVWorldFrustum@2@@Z", 0, false,
     (void**)&api().soundUpdate},
    {"Engine.dll", "?Pause@SoundManager@GAME@@QEAAXXZ", 0, false, (void**)&api().soundPause},
    {"Engine.dll", "?UnPause@SoundManager@GAME@@QEAAXXZ", 0, false, (void**)&api().soundUnPause},

    // ---- Engine.dll：实时本地化语言（可选，主线程读取快照，缺失时回退到 options.txt）
    {"Engine.dll", "?Instance@LocalizationManager@GAME@@SAAEAV12@XZ", 0, false,
     (void**)&api().locManagerInstance},
    {"Engine.dll",
     "?GetLanguage@LocalizationManager@GAME@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ",
     0, false, (void**)&api().locGetLanguage},
    {"Engine.dll",
     "?GetLocalizationPath@LocalizationManager@GAME@@QEBA?AV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ",
     0, false, (void**)&api().locGetLocalizationPath},

    // ---- 输入：和游戏版本无关，但要确认能挂
    {"user32.dll", "PeekMessageA", 0, true, (void**)&api().peekMessageA},
    {"user32.dll", "GetAsyncKeyState", 0, true, (void**)&api().getAsyncKeyState},

    // ---- 装备过滤钩子与跨语言属性读取（全部可选，缺失时自动降级关闭过滤，不影响仓库本体）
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
    {"Game.dll", "?GetDropClassification@Item@GAME@@QEBA?AW4ItemClassification@2@XZ",
     0, false, (void**)&api().getDropClassification},
    {"Game.dll", "?GetPrefixClassification@Item@GAME@@QEBA?AW4ItemClassification@2@XZ",
     0, false, (void**)&api().getPrefixClassification},
    {"Game.dll", "?GetSuffixClassification@Item@GAME@@QEBA?AW4ItemClassification@2@XZ",
     0, false, (void**)&api().getSuffixClassification},
    {"Game.dll", "?GetLevelRequirement@ItemEquipment@GAME@@UEBAIXZ", 0, false, (void**)&api().getLevelRequirement},
    {"Game.dll", "?GetItemSetName@ItemEquipment@GAME@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ",
     0, false, (void**)&api().getItemSetName},
    {"Game.dll", "?HasAscendantBonus@ItemEquipment@GAME@@UEBA_NXZ", 0, false, (void**)&api().hasAscendantBonus},
    {"Game.dll", "?HasPetBonus@ItemEquipment@GAME@@UEBA_NXZ", 0, false, (void**)&api().hasPetBonus},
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

bool groundPickupSymbolsReady() {
    const auto& a = api();
    return a.isSoulbound && a.isSoulboundInDbr && a.engineInstance && a.getGameInfo && a.isSinglePlayer &&
           a.isInWorld && a.getObjectId && a.characterHasItem && a.executePickup && a.removeWorldEntity &&
           a.giveItemToPlayer && a.constructRemoveItem && a.executeRemoveItem && a.destructRemoveItem;
}

bool isSinglePlayer() {
    const auto& a = api();
    if (!a.engineInstance || !*a.engineInstance || !a.getGameInfo || !a.isSinglePlayer) return false;
    const void* info = a.getGameInfo(*a.engineInstance);
    return info && a.isSinglePlayer(info);
}

void removeCharacterItem(uint32_t characterId, uint32_t itemId) {
    // 已适配版本的 SendRemoveItemFromInventory 为命令分配 0x18 字节。
    // 在单人游戏线程同步执行同一原版命令，避免请求排队后物品已换了归属。
    alignas(void*) unsigned char command[0x18] = {};
    const auto& a = api();
    a.constructRemoveItem(command, characterId, itemId);
    a.executeRemoveItem(command);
    a.destructRemoveItem(command);   // 只析构栈上的命令，物品由原版处理
}

bool isEquipment(const void* item) {
    if (!item || !g_equipmentClassInfo || !g_artifactClassInfo) return false;
    const auto* equipment = g_equipmentClassInfo();
    const auto* artifact = g_artifactClassInfo();  // 可装备的遗物
    using GetItemClassInfoFn = const RttiClassInfo* (*)(const void*);
    const auto* vtable = *static_cast<const GetItemClassInfoFn* const*>(item);
    // Item 主虚表第 0 槽是 GetRTTIClassInfo，沿父类识别武器、防具、首饰等子类。
    for (const auto* type = vtable[0](item); type; type = type->parent) {
        if (type == equipment || type == artifact) return true;
    }
    return false;
}

bool isItemEquipment(const void* item) {
    if (!item || !g_equipmentClassInfo) return false;
    const auto* equipment = g_equipmentClassInfo();
    using GetItemClassInfoFn = const RttiClassInfo* (*)(const void*);
    const auto* vtable = *static_cast<const GetItemClassInfoFn* const*>(item);
    if (!vtable || !vtable[0]) return false;
    for (const auto* type = vtable[0](item); type; type = type->parent) {
        if (type == equipment) return true;
    }
    return false;
}

bool isWeaponShield(const void* item) {
    if (!item || !g_shieldClassInfo) return false;
    const auto* shield = g_shieldClassInfo();
    using GetItemClassInfoFn = const RttiClassInfo* (*)(const void*);
    const auto* vtable = *static_cast<const GetItemClassInfoFn* const*>(item);
    if (!vtable || !vtable[0]) return false;
    for (const auto* type = vtable[0](item); type; type = type->parent) {
        if (type == shield) return true;
    }
    return false;
}

bool lootFilterSymbolsReady() {
    const auto& a = api();
    return g_equipmentClassInfo && a.passLootFilter && a.createBeamLoop && a.createBeamEnd &&
           a.toggleLootBeam && a.appendDetailMapData && a.playDropSound && a.onPickup &&
           a.getItemClassification && a.getDropClassification && a.getPrefixClassification &&
           a.getSuffixClassification && a.getLevelRequirement && a.getReplica && a.getObjectId;
}

int displayTextSlot(void* item) {
    static int cached = -1;
    if (cached >= 0) return cached;
    const int slot = findVtableSlot(item, g_displayTextAddrs, g_displayTextCount);
    if (slot >= 0) {
        cached = slot;
        logf("display-text: vtable 槽位 = %d", slot);
    }
    return slot;
}

int bitmapSlot(void* item) {
    static int cached = -1;
    if (cached >= 0) return cached;
    const int slot = findVtableSlot(item, g_bitmapAddrs, g_bitmapCount);
    if (slot < 0) {
        logf("icon: vtable 里没找到 GetBitmap 槽位");
        return -1;
    }
    cached = slot;
    void** vt = *(void***)item;
    const char* cls = "(?)";
    for (int k = 0; k < g_bitmapCount; ++k)
        if (vt[slot] == g_bitmapAddrs[k]) cls = g_bitmapNames[k].c_str();
    logf("icon: GetBitmap vtable 槽位 = %d（实现来自 %s::GetBitmap）", slot, cls);
    return slot;
}

int bitmapNameSlot(void* item) {
    static int cached = -1;
    if (cached >= 0) return cached;
    const int slot = findVtableSlot(item, g_bitmapNameAddrs, g_bitmapNameCount);
    if (slot < 0) {
        logf("icon: vtable 里没找到 GetBitmapName 槽位");
        return -1;
    }
    cached = slot;
    logf("icon: GetBitmapName vtable 槽位 = %d", slot);
    return slot;
}

// ---------------------------------------------------------------- 解析 / 预检
// 先按导出名取，取不到才回退表里写的 RVA（没写 RVA 的不猜——猜错就是崩）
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
        if (!fn && s.rva) {
            fn = reinterpret_cast<uint8_t*>(mod) + s.rva;
            logf("WARN 符号缺失 %s!%s，回退 RVA 0x%05X -> %p", s.module, s.name, s.rva, fn);
        }
        if (fn && s.slot) *s.slot = fn;
    }
    resolveDisplayTextAddrs(game);
    resolveBitmapAddrs(game);
    resolveBitmapNameAddrs(game);
    logf("symbols ok: replica=%p create=%p addAtPoint=%p transfer=%p", (void*)api().getReplica,
         (void*)api().createItem, (void*)api().addItemAtPoint, (void*)api().getPlayerTransfer);
    logf("object-manager: get=%p destroy=%p drain=%p pending=%p（%s）",
         (void*)api().getObjectManager, (void*)api().destroyObjectEx,
         (void*)api().destroyPendingObjects, (void*)api().getNumDeletedObjects,
         (api().getObjectManager && api().destroyObjectEx) ? "托管回收就绪" : "符号缺失，降级保留临时对象");
    return api().getReplica && api().createItem && api().addItemAtPoint && api().getPlayerTransfer;
}

// 游戏更新后符号/布局一旦对不上，就"不注入"：宁可没有面板，也不要拿着过期地址去调游戏函数把游戏搞崩。
// 游戏更新后需要同步改这里的指纹（文件大小 + PE 链接时间戳）和符号表。
namespace {

struct KnownModule {
    const char* name;
    unsigned long long size;
    DWORD stamp;
};

// 已适配版本：1.3.1.2（x64，Steam build 26655545）
const KnownModule kKnownModules[] = {
    {"Game.dll", 11383296ULL, 0x6AF774A6},
    {"Engine.dll", 4486656ULL, 0x6AF7742E},
};

bool readPeStamp(HMODULE mod, unsigned long long* size, DWORD* stamp) {
    char path[MAX_PATH] = {};
    if (!mod || !GetModuleFileNameA(mod, path, MAX_PATH)) return false;
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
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

// 地址必须落在该模块里、可执行、且不像填充/空洞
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

}  // namespace

bool preflight() {
    int fails = 0;
    int optionalMissing = 0;

    // 1) 版本指纹：不是已适配的构建就直接放弃
    for (const KnownModule& km : kKnownModules) {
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

    // 2) 符号：走 resolveSymbols 用的同一张表——必需的全在，且地址看起来是函数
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
        if (!addressSane(mod, p, s.name, s.data)) ++fails;
    }

    // 3) 物品文本实现（本地化文本全靠它）
    HMODULE game = GetModuleHandleA("Game.dll");
    int textImpls = 0;
    for (const char* n : kDisplayTextExports)
        if (game && GetProcAddress(game, n)) ++textImpls;
    if (textImpls <= 0) {
        logf("预检失败：GetUIDisplayText 实现一个都没解析到");
        ++fails;
    }

    if (fails) {
        logf("预检失败 %d 项（可选缺失 %d）→ 不装钩子、不建 overlay，游戏不受影响", fails, optionalMissing);
        return false;
    }
    logf("预检通过：版本指纹匹配，必需符号齐全，可选缺失 %d", optionalMissing);
    return true;
}

const SymDef* symbolTable(size_t* countOut) {
    if (countOut) *countOut = sizeof(kSymbols) / sizeof(kSymbols[0]);
    return kSymbols;
}

const char* const* displayTextExports(size_t* countOut) {
    if (countOut) *countOut = sizeof(kDisplayTextExports) / sizeof(kDisplayTextExports[0]);
    return kDisplayTextExports;
}

const char* const* bitmapExports(size_t* countOut) {
    if (countOut) *countOut = sizeof(kBitmapExports) / sizeof(kBitmapExports[0]);
    return kBitmapExports;
}

const char* const* bitmapNameExports(size_t* countOut) {
    if (countOut) *countOut = sizeof(kBitmapNameExports) / sizeof(kBitmapNameExports[0]);
    return kBitmapNameExports;
}

}  // namespace game
}  // namespace gdia
