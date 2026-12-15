#pragma once
// 游戏函数指针表：kSymbols 解析后填这里，全项目只此一份。
// 这是“游戏适配层”对外的唯一接口：core/ui 拿不到这些指针，只有 game/ 和 app/ 能碰。
// 不做虚接口（本项目无 RTTI/异常，且只有一个实现），需要测试替身时直接换这张表。
#include <cstdint>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace gdia {

// ---- 签名（x64 __fastcall；成员函数 RCX=this）
typedef bool (*AddItemFn)(void* sack, const void* pos, void* item, bool skipSound);
typedef bool (*AddItemDropFn)(void* sack, void* item, bool findPosition, bool skipSound);
typedef void (*GetReplicaFn)(const void* item, void* outReplica);
typedef void* (*CreateItemFn)(const void* replica);
typedef void (*SetCraftingDisplayFn)(void* item, bool enabled);
typedef const void* (*GetModNameFn)(const void* info);
// MSVC x64 按值返回非平凡类 GAME::Vec2：RDX 为隐式 sret 输出指针，R8 才是 Item*，RAX 返回 outVec2。
typedef void* (*AddItemAndReturnPointFn)(void* sack, void* outVec2, void* item);
typedef void* (*GetPlayerTransferFn)(void* engine);
typedef uint32_t (*GetItemLevelFn)(const void* item);
typedef void (*UpdateFn)(void* engine, int deltaTimeMs);
typedef bool (*IsTransferOpenFn)(const void* engine);
typedef bool (*GetCloudStorageFn)(const void* engine);
typedef bool (*FindNextPositionFn)(const void* sack, const void* item, void* rect, bool checkReserved);
typedef const void* (*GetSackInventoryFn)(const void* sack);
typedef void (*SetTransferOpenFn)(void* engine, bool open);
typedef void* (*GetMainPlayerFn)(const void* engine);
typedef bool (*IsHardcoreFn)(const void* player);   // Player::IsHardcore()
typedef void (*GetBitmapNameFn)(const void* item, void* outStdString);
typedef const void* (*GtGetTextureFn)(const void* gt);   // -> RenderTexture const*（无参数，帧号由引擎内部计算）
typedef bool (*GtReadyFn)(const void* gt);
typedef void (*PauseGameTimeFn)();
typedef void (*UnpauseGameTimeFn)();
typedef bool (*IsGameTimePausedFn)();
typedef void (*SoundUpdateFn)(void* self, int a, const void* frustum);
typedef void (*SoundPauseFn)(void* self);
typedef void* (*LocMgrInstanceFn)();
typedef const void* (*LocMgrGetLanguageFn)(const void* locMgr);
// MSVC x64 按值返回非平凡 std::string：RDX 为隐式 sret 输出指针，RAX 返回 outStdString。
typedef void* (*LocMgrGetPathFn)(const void* locMgr, void* outStdString);
typedef BOOL(WINAPI* PeekMessageAFn)(LPMSG, HWND, UINT, UINT, UINT);
typedef SHORT(WINAPI* GetAsyncKeyStateFn)(int);

// ---- 装备过滤与结构化属性读取（均按导出修饰名解析，rva=0，缺失时降级）
typedef bool (*PassLootFilterFn)(const void* item, int ignoreMode);
typedef void (*ItemVoidFn)(void* item);
typedef void (*ToggleLootBeamFn)(void* item, bool show);
typedef void (*AppendDetailMapFn)(void* item, void* outMinimapVec);
typedef void (*OnPickupFn)(void* item, void* character);
typedef int32_t (*GetItemClassFn)(const void* item, bool includeAffixes);
typedef int32_t (*GetItemClass0Fn)(const void* item);
typedef uint32_t (*GetLevelReqFn)(const void* item);
typedef const void* (*GetItemSetNameFn)(const void* item);
typedef bool (*ItemBoolFn)(const void* item);
typedef void* (*AccCtorFn)(void* acc);
typedef void (*AccDtorFn)(void* acc);
typedef void (*GetAccFn)(const void* item, void* acc);
typedef void (*GetAccScaleFn)(const void* item, void* acc, float scale);
typedef float (*CharAccGetFn)(const void* acc, int32_t attrType);
typedef float (*CombatAccDmgModFn)(void* acc, void* character, int32_t combatType, int32_t dmgType);
typedef float (*CombatAccDurModFn)(void* acc, void* character, int32_t combatType);
typedef void (*CombatAccMinMaxFn)(const void* acc, float* outMin, float* outMax, int32_t combatType, float scale, int32_t dmgType);
typedef float (*CombatAccDefFn)(void* acc, int32_t combatType);
typedef const void* (*CombatAccVecFn)(const void* acc);
typedef float (*SkillAccGetFn)(const void* acc, int32_t skillAttrType, bool isMod);
typedef float (*ShieldFloatFn)(const void* shield);
typedef int32_t (*ShieldIntFn)(const void* shield);

namespace game {

struct Api {
    // ---- 捕获 / 取回
    GetReplicaFn getReplica = nullptr;
    CreateItemFn createItem = nullptr;
    SetCraftingDisplayFn setCraftingDisplay = nullptr;
    AddItemAndReturnPointFn addItemAtPoint = nullptr;
    GetPlayerTransferFn getPlayerTransfer = nullptr;
    IsTransferOpenFn isTransferOpen = nullptr;
    GetCloudStorageFn getCloudStorage = nullptr;
    FindNextPositionFn findNextPosition = nullptr;
    GetSackInventoryFn getSackInventory = nullptr;
    GetMainPlayerFn getMainPlayer = nullptr;
    IsHardcoreFn isHardcore = nullptr;
    GetItemLevelFn getItemLevel = nullptr;
    bool (*isSoulbound)(const void*) = nullptr;
    bool (*isSoulboundInDbr)(const void*) = nullptr;

    // ---- 地面拾取（仅在单人游戏使用）
    void** engineInstance = nullptr;
    void* (*getGameInfo)(void*) = nullptr;
    GetModNameFn getModName = nullptr;
    bool (*isSinglePlayer)(const void*) = nullptr;
    bool (*isInWorld)(const void*) = nullptr;
    uint32_t (*getObjectId)(const void*) = nullptr;
    bool (*characterHasItem)(const void*, uint32_t) = nullptr;
    void (*executePickup)(void*) = nullptr;
    void (*removeWorldEntity)(void*, void*, bool) = nullptr;
    bool (*giveItemToPlayer)(void*, uint32_t, bool) = nullptr;
    void* (*constructRemoveItem)(void*, uint32_t, uint32_t) = nullptr;
    void (*executeRemoveItem)(void*) = nullptr;
    void (*destructRemoveItem)(void*) = nullptr;

    // ---- 钩子目标
    AddItemFn addItem = nullptr;
    AddItemDropFn addItemDrop = nullptr;
    UpdateFn update = nullptr;
    SetTransferOpenFn setTransferOpen = nullptr;

    // ---- 图标（可选）
    GetBitmapNameFn getBitmapName = nullptr;
    GtGetTextureFn gtGetTexture = nullptr;
    GtReadyFn gtReady = nullptr;

    // ---- Engine.dll：ObjectManager 托管生命周期（谁托管、谁回收；缺了则自动降级）
    void* (*getObjectManager)() = nullptr;
    void (*destroyObjectEx)(void* objectManager, void* object, const char* file, int line) = nullptr;
    void (*destroyPendingObjects)(void* objectManager, uint32_t maxCount) = nullptr;
    uint32_t (*getNumDeletedObjects)(const void* objectManager) = nullptr;

    // ---- Engine.dll：暂停 + 音频
    PauseGameTimeFn pauseGameTime = nullptr;
    UnpauseGameTimeFn unpauseGameTime = nullptr;
    IsGameTimePausedFn isGameTimePaused = nullptr;
    void* soundUpdate = nullptr;   // 成员函数，只取地址不解引用
    SoundPauseFn soundPause = nullptr;
    SoundPauseFn soundUnPause = nullptr;

    // ---- Engine.dll：实时本地化语言状态（可选，缺失时回退到 options.txt）
    LocMgrInstanceFn locManagerInstance = nullptr;
    LocMgrGetLanguageFn locGetLanguage = nullptr;
    LocMgrGetPathFn locGetLocalizationPath = nullptr;

    // ---- 输入
    PeekMessageAFn peekMessageA = nullptr;
    GetAsyncKeyStateFn getAsyncKeyState = nullptr;

    // ---- 装备过滤钩子与原生属性累加器（全部可选，缺失时自动降级关闭过滤）
    PassLootFilterFn passLootFilter = nullptr;
    ItemVoidFn createBeamLoop = nullptr;
    ItemVoidFn createBeamEnd = nullptr;
    ToggleLootBeamFn toggleLootBeam = nullptr;
    AppendDetailMapFn appendDetailMapData = nullptr;
    ItemVoidFn playDropSound = nullptr;
    OnPickupFn onPickup = nullptr;

    GetItemClassFn getItemClassification = nullptr;
    GetItemClass0Fn getDropClassification = nullptr;
    GetItemClass0Fn getPrefixClassification = nullptr;
    GetItemClass0Fn getSuffixClassification = nullptr;
    GetLevelReqFn getLevelRequirement = nullptr;
    GetItemSetNameFn getItemSetName = nullptr;
    ItemBoolFn hasAscendantBonus = nullptr;
    ItemBoolFn hasPetBonus = nullptr;

    GetAccFn getCharAttributes = nullptr;
    GetAccScaleFn getOffensiveDamageAttributes = nullptr;
    GetAccFn getOffensiveModifierAttributes = nullptr;
    GetAccFn getDefenseAttributes = nullptr;
    GetAccScaleFn getRetaliationAttributes = nullptr;
    GetAccFn getRetaliationModifierAttributes = nullptr;
    GetAccFn getSkillAttributes = nullptr;
    GetAccFn getConversionAttributes = nullptr;

    AccCtorFn ctorCharAcc = nullptr;
    AccDtorFn dtorCharAcc = nullptr;
    CharAccGetFn charAccGetValue = nullptr;
    CharAccGetFn charAccGetModifier = nullptr;
    CharAccGetFn charAccGetMultiplier = nullptr;

    AccCtorFn ctorCombatAcc = nullptr;
    AccDtorFn dtorCombatAcc = nullptr;
    CombatAccDmgModFn combatAccGetTotalDamageMod = nullptr;
    CombatAccDurModFn combatAccGetTotalDurMod = nullptr;
    CombatAccMinMaxFn combatAccGetMinMaxDamage = nullptr;
    CombatAccDefFn combatAccGetTotalDefense = nullptr;
    CombatAccDefFn combatAccGetTotalDefenseMod = nullptr;
    CombatAccVecFn combatAccGetDefenseVec = nullptr;
    CombatAccVecFn combatAccGetDefenseModVec = nullptr;
    void** vtableDefenseCap = nullptr;  // 数据导出：??_7CombatAttributeDefenseCap@GAME@@6B@

    AccCtorFn ctorSkillAcc = nullptr;
    AccDtorFn dtorSkillAcc = nullptr;
    SkillAccGetFn skillAccGetValue = nullptr;

    AccCtorFn ctorConvAcc = nullptr;
    AccDtorFn dtorConvAcc = nullptr;

    ShieldFloatFn getShieldBlockChance = nullptr;
    ShieldFloatFn getShieldDefense = nullptr;
    ShieldFloatFn getShieldAbsorption = nullptr;
    ShieldIntFn getShieldRecoveryTime = nullptr;
};

inline Api& api() {
    static Api a;   // 常量初始化，无动态初始化顺序问题
    return a;
}

}  // namespace game
}  // namespace gdia
