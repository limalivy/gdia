#pragma once
// 游戏函数指针表（Vault-Only 极简版）：kSymbols 解析后填这里，全项目只此一份。
// 仅限 game/abi/ 与 game/ports/ 访问；业务编排层（bridge.cpp / app/）与 core/ / ui/ 不应直接解引用。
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
typedef void (*GiveItemToCharacterFn)(void* player, void* item, bool skipSound, bool flag);
typedef uint32_t (*GetObjectIdFn)(const void* obj);
typedef bool (*PassLootFilterFn)(const void* item, int ignoreMode);
typedef BOOL(WINAPI* PeekMessageAFn)(LPMSG, HWND, UINT, UINT, UINT);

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

    // ---- 物品主虚表定位锚点（可选降级：初始化阶段一次性求 GetUIDisplayText 槽位）
    void** vtableItemEquipment = nullptr;      // 数据导出：??_7ItemEquipment@GAME@@6BObject@1@@
    GetDisplayTextFn itemEquipDisplayText = nullptr;

    // ---- Mod 身份与单人地面拾取（2 钩子直存，零栈命令对象）
    void** engineInstance = nullptr;
    void* (*getGameInfo)(void*) = nullptr;
    GetModNameFn getModName = nullptr;
    bool (*isSinglePlayer)(const void*) = nullptr;
    void (*executePickup)(void*) = nullptr;
    GiveItemToCharacterFn giveItemToCharacter = nullptr;

    // ---- 核心钩子目标
    AddItemFn addItem = nullptr;
    AddItemDropFn addItemDrop = nullptr;
    UpdateFn update = nullptr;

    // ---- Engine.dll：ObjectManager 托管生命周期
    void* (*getObjectManager)() = nullptr;
    void (*destroyObjectEx)(void* objectManager, void* object, const char* file, int line) = nullptr;

    // ---- 有限功能地面装备过滤（可选降级：2 符号）
    GetObjectIdFn getObjectId = nullptr;
    PassLootFilterFn passLootFilter = nullptr;

    // ---- 输入
    PeekMessageAFn peekMessageA = nullptr;
};

inline Api& api() {
    static Api a;   // 常量初始化，无动态初始化顺序问题
    return a;
}

}  // namespace game
}  // namespace gdia
