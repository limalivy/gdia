#pragma once
// 游戏函数指针表：kSymbols 解析后填这里，全项目只此一份。
// 仅限 game/abi/ 与 game/ports/ 访问；业务编排层（bridge.cpp / filter_runtime.cpp / app/）
// 与 core/ / ui/ 不应直接解引用这些原始指针。
#include <cstdint>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "game/abi/msvc_abi.h"

namespace gdia {

// ---- 签名（x64 __fastcall；成员函数 RCX=this）
typedef bool (*AddItemFn)(void* sack, const void* pos, void* item, bool skipSound);
typedef bool (*AddItemDropFn)(void* sack, void* item, bool findPosition, bool skipSound);
typedef void (*GetReplicaFn)(const void* item, Replica* outReplica);
typedef void* (*CreateItemFn)(const Replica* replica);
typedef const void* (*GetModNameFn)(const void* info);
typedef MsvcVectorView<void*>* (*GetPlayerTransferFn)(void* engine);
typedef uint32_t (*GetItemLevelFn)(const void* item);
typedef void (*UpdateFn)(void* engine, int deltaTimeMs);
typedef bool (*IsTransferOpenFn)(const void* engine);
typedef bool (*GetCloudStorageFn)(const void* engine);
typedef bool (*FindNextPositionFn)(const void* sack, const void* item, void* rect, bool checkReserved);
typedef void* (*GetMainPlayerFn)(const void* engine);
typedef bool (*IsHardcoreFn)(const void* player);
typedef void (*GetDisplayTextFn)(const void* item, const void* character, MsvcGameTextVector* outVec, bool flag);
typedef void (*GetBitmapNameFn)(const void* item, MsvcString* outStdString);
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

// ---- 装备过滤与结构化属性读取（均按导出修饰名解析，rva=0，缺失时按能力降级）
typedef bool (*PassLootFilterFn)(const void* item, int ignoreMode);
typedef void (*ItemVoidFn)(void* item);
typedef void (*ToggleLootBeamFn)(void* item, bool show);
typedef void (*AppendDetailMapFn)(void* item, void* outMinimapVec);
typedef void (*OnPickupFn)(void* item, void* character);
typedef void (*ActorDetachFn)(void* actor, void* childEntity);
typedef int32_t (*GetItemClassFn)(const void* item, bool includeAffixes);
typedef int32_t (*GetItemClass0Fn)(const void* item);
typedef uint32_t (*GetLevelReqFn)(const void* item);
typedef const void* (*GetItemSetNameFn)(const void* item);
typedef bool (*ItemBoolFn)(const void* item);
typedef void (*ContributeRacialDmgFn)(const void* item, const void* raceVec, void* outRacialDmg, float scale);
typedef void* (*AccCtorFn)(void* acc);
typedef void (*AccDtorFn)(void* acc);
typedef void (*GetAccFn)(const void* item, void* acc);
typedef void (*GetAccScaleFn)(const void* item, void* acc, float scale);
typedef float (*CharAccGetFn)(const void* acc, int32_t attrType);
typedef float (*CombatAccDmgModFn)(void* acc, void* character, int32_t combatType, int32_t dmgType);
typedef float (*CombatAccDurModFn)(void* acc, void* character, int32_t combatType);
typedef void (*CombatAccMinMaxFn)(const void* acc, float* outMin, float* outMax, int32_t combatType, float scale, int32_t dmgType);
typedef float (*CombatAccDefFn)(const void* acc, int32_t combatType);
typedef const void* (*CombatAccVecFn)(const void* acc);
typedef float (*SkillAccGetFn)(const void* acc, int32_t skillAttrType, bool isMod);
typedef float (*ShieldFloatFn)(const void* shield);
typedef int32_t (*ShieldIntFn)(const void* shield);

namespace game {

struct Api {
    // ---- 捕获 / 取回
    GetReplicaFn getReplica = nullptr;
    CreateItemFn createItem = nullptr;
    GetPlayerTransferFn getPlayerTransfer = nullptr;
    IsTransferOpenFn isTransferOpen = nullptr;
    GetCloudStorageFn getCloudStorage = nullptr;
    FindNextPositionFn findNextPosition = nullptr;
    GetMainPlayerFn getMainPlayer = nullptr;
    IsHardcoreFn isHardcore = nullptr;
    GetItemLevelFn getItemLevel = nullptr;
    bool (*isSoulbound)(const void*) = nullptr;
    bool (*isSoulboundInDbr)(const void*) = nullptr;

    // ---- 物品主虚表定位锚点（初始化阶段一次性求槽，替代 45 个运行期探测导出）
    void** vtableItemEquipment = nullptr;      // 数据导出：??_7ItemEquipment@GAME@@6BObject@1@@
    GetDisplayTextFn itemEquipDisplayText = nullptr;
    GetBitmapNameFn itemEquipBitmapName = nullptr;

    // ---- 地面拾取与 Mod 身份（单人游戏 / Mod 隔离）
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

    // ---- Engine.dll：ObjectManager 托管生命周期与 Actor::Detach
    void* (*getObjectManager)() = nullptr;
    void (*destroyObjectEx)(void* objectManager, void* object, const char* file, int line) = nullptr;
    void (*destroyPendingObjects)(void* objectManager, uint32_t maxCount) = nullptr;
    uint32_t (*getNumDeletedObjects)(const void* objectManager) = nullptr;
    ActorDetachFn actorDetach = nullptr;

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

    // ---- 装备过滤钩子与原生属性累加器（按能力位独立降级，不影响仓库本体）
    PassLootFilterFn passLootFilter = nullptr;
    ItemVoidFn createBeamLoop = nullptr;
    ItemVoidFn createBeamEnd = nullptr;
    ToggleLootBeamFn toggleLootBeam = nullptr;
    AppendDetailMapFn appendDetailMapData = nullptr;
    ItemVoidFn playDropSound = nullptr;
    OnPickupFn onPickup = nullptr;

    GetItemClassFn getItemClassification = nullptr;
    GetItemClass0Fn getPrefixClassification = nullptr;
    GetItemClass0Fn getSuffixClassification = nullptr;
    GetLevelReqFn getLevelRequirement = nullptr;
    GetItemSetNameFn getItemSetName = nullptr;
    ItemBoolFn hasAscendantBonus = nullptr;
    ItemBoolFn hasPetBonus = nullptr;
    ItemBoolFn hasRelic = nullptr;
    ItemBoolFn hasEnchantment = nullptr;
    ContributeRacialDmgFn contributeRacialBonusDamage = nullptr;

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
