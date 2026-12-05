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
typedef void (*GetReplicaFn)(void* item, void* outReplica);
typedef void* (*CreateItemFn)(void* replica);
typedef void (*AddItemAndReturnPointFn)(void* sack, void* item);
typedef void* (*GetPlayerTransferFn)(void* engine);
typedef uint32_t (*GetItemLevelFn)(void* item);
typedef void (*UpdateFn)(void* engine, int unk);
typedef bool (*IsTransferOpenFn)(const void* engine);
typedef bool (*GetCloudStorageFn)(const void* engine);
typedef bool (*FindNextPositionFn)(void* sack, const void* item, void* rect, bool checkReserved);
typedef const void* (*GetSackInventoryFn)(const void* sack);
typedef void (*SetTransferOpenFn)(void* engine, bool open);
typedef void* (*GetMainPlayerFn)(void* engine);
typedef bool (*IsHardcoreFn)(const void* player);   // Player::IsHardcore()
typedef void (*GetBitmapNameFn)(void* item, void* outStdString);
typedef void* (*GtGetTextureFn)(const void* gt, int frame);   // -> RenderTexture const*
typedef bool (*GtReadyFn)(const void* gt);
typedef void (*PauseGameTimeFn)();
typedef void (*UnpauseGameTimeFn)();
typedef bool (*IsGameTimePausedFn)();
typedef void (*SoundUpdateFn)(void* self, int a, const void* frustum);
typedef void (*SoundPauseFn)(void* self);
typedef BOOL(WINAPI* PeekMessageAFn)(LPMSG, HWND, UINT, UINT, UINT);
typedef SHORT(WINAPI* GetAsyncKeyStateFn)(int);

namespace game {

struct Api {
    // ---- 捕获 / 取回
    GetReplicaFn getReplica = nullptr;
    CreateItemFn createItem = nullptr;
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

    // ---- 输入
    PeekMessageAFn peekMessageA = nullptr;
    GetAsyncKeyStateFn getAsyncKeyState = nullptr;
};

inline Api& api() {
    static Api a;   // 常量初始化，无动态初始化顺序问题
    return a;
}

}  // namespace game
}  // namespace gdia
