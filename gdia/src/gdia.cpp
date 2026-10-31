// GDIA 核心：符号解析、inline hook、物品捕获 / 回填、落盘。
//
// 关键点：ItemReplicaInfo（0x190）里带 std::string（MSVC 布局：16 字节内联缓冲 +
// size + capacity，32 字节/个）。长串（所有 records/... 路径）走堆指针，
// 所以不能整块 memcpy 存盘——必须把 10 个字符串单独序列化，回填时用自己分配的
// MSVC 兼容串重建结构体。布局来自 iagd 的 GrimTypes.h（GD 1.3.0.8）。
#include "gdia.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "MinHook.h"
#include <d3d11.h>

namespace gdia {

volatile long g_panelBlockInput = 0;
volatile long g_wantPause = 0;
volatile long g_worldAlive = 0;
volatile long g_panelVisible = 0;
volatile long g_requestClosePanel = 0;
RECT g_panelRect = {0, 0, 0, 0};

volatile long g_captured = 0;
volatile long g_returned = 0;
void* g_engine = nullptr;

// ---------------------------------------------------------------- 日志
static FILE* g_log = nullptr;
static CRITICAL_SECTION g_logLock;

void logInit() {
    InitializeCriticalSection(&g_logLock);
    char tmp[MAX_PATH] = {};
    if (!GetTempPathA(MAX_PATH, tmp)) return;
    char path[MAX_PATH] = {};
    snprintf(path, sizeof(path), "%sgdia.log", tmp);
    g_log = fopen(path, "w");
}

void logf(const char* fmt, ...) {
    if (!g_log) return;
    EnterCriticalSection(&g_logLock);
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_logLock);
}

// ---------------------------------------------------------------- 游戏函数
typedef bool (*AddItemFn)(void* sack, const void* pos, void* item, bool skipSound);
typedef void (*GetReplicaFn)(void* item, void* outReplica);
typedef void* (*CreateItemFn)(void* replica);
typedef void (*AddItemAndReturnPointFn)(void* sack, void* item);
typedef void* (*GetPlayerTransferFn)(void* engine);
typedef uint32_t (*GetItemLevelFn)(void* item);
typedef void (*UpdateFn)(void* engine, int unk);
typedef bool (*IsTransferOpenFn)(const void* engine);
typedef bool (*FindNextPositionFn)(void* sack, const void* item, void* rect, bool findPosition);
typedef bool (*AddItemDropFn)(void* sack, void* item, bool findPosition, bool skipSound);
typedef void (*SetTransferOpenFn)(void* engine, bool open);
typedef void* (*GetMainPlayerFn)(void* engine);
typedef void* (*GetBitmapFn)(void* item);                     // -> GraphicsTexture const*
typedef void (*GetBitmapNameFn)(void* item, void* outStdString);
typedef void* (*GtGetTextureFn)(const void* gt, int frame);   // -> RenderTexture const*
typedef bool (*GtReadyFn)(const void* gt);
typedef int (*GtIntFn)(const void* gt);
typedef void (*GtGetRectFn)(void* outRect, const void* gt);   // Rect 按值返回 16B → 隐藏返回指针在 RCX

static AddItemFn o_addItem = nullptr;
static AddItemDropFn o_addItemDrop = nullptr;
static UpdateFn o_update = nullptr;
static SetTransferOpenFn o_setTransferOpen = nullptr;
static GetReplicaFn p_getReplica = nullptr;
static CreateItemFn p_createItem = nullptr;
static AddItemAndReturnPointFn p_addItemAtPoint = nullptr;
static GetPlayerTransferFn p_getPlayerTransfer = nullptr;
static GetItemLevelFn p_getItemLevel = nullptr;
static FindNextPositionFn p_findNextPosition = nullptr;
static GetMainPlayerFn p_getMainPlayer = nullptr;
static IsTransferOpenFn p_isTransferOpen = nullptr;
static GetBitmapFn p_getBitmap = nullptr;
static GetBitmapNameFn p_getBitmapName = nullptr;
static GtGetTextureFn p_gtGetTexture = nullptr;
static GtReadyFn p_gtReady = nullptr;
static GtIntFn p_gtWidth = nullptr;
static GtIntFn p_gtHeight = nullptr;
static GtGetRectFn p_gtGetRect = nullptr;

static bool g_inserting = false;
static void updatePauseState();   // 前置声明（实现放在 installHooks 之前）
volatile long g_stashOpen = 0;   // 共享仓库是否打开，每帧用 IsTransferOpen() 刷新
static bool g_forceTest = false;            // autotest.txt 存在时为真：忽略"仓库打开"门槛
static bool g_iconProbe = false;            // icon_probe.txt 存在时：用合成物品验证图标路径
static bool g_refreshTest = false;          // refresh_test.txt 存在时：进世界后自动触发一次重建
static bool g_refreshTestFired = false;
static bool g_autoRequested = false;
static uint64_t g_startMs = 0;

// ---------------------------------------------------------------- replica 布局
#pragma pack(push, 8)
struct MsvcString {   // MSVC std::string = 32 字节
    union {
        char buf[16];
        char* ptr;
    };
    size_t size;
    size_t cap;
};
static_assert(sizeof(MsvcString) == 32, "MSVC std::string 应为 32 字节");

// 游戏生成的显示文本（本地化名称/属性/词缀都在这里，我们不维护任何语言表）
struct MsvcWString {   // MSVC std::wstring = 32 字节（8 个 wchar_t 内联缓冲）
    union {
        wchar_t buf[8];
        wchar_t* ptr;
    };
    size_t size;
    size_t cap;
};
static_assert(sizeof(MsvcWString) == 32);

struct GameTextLineW {   // sizeof == 64
    uint32_t textClass;
    uint32_t pad;
    MsvcWString text;
    bool needsProcessing;
    uint8_t pad2[7];
    void* leadingIcon;
    float iconScale;
};
static_assert(sizeof(GameTextLineW) == 64, "GameTextLine 布局不对");
static_assert(offsetof(GameTextLineW, text) == 8, "GameTextLine.text 偏移");
static_assert(offsetof(GameTextLineW, leadingIcon) == 48, "GameTextLine.leadingIcon 偏移");

static std::string toUtf8(const MsvcWString& s) {
    if (s.size == 0 || s.size > 8192) return std::string();
    const wchar_t* p = (s.size <= 7) ? s.buf : s.ptr;
    if (!p) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, p, (int)s.size, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, p, (int)s.size, &out[0], n, nullptr, nullptr);
    return out;
}

struct Replica {   // sizeof == 0x190
    uint32_t id;
    uint32_t pad0;
    MsvcString baseRecord;
    MsvcString prefixRecord;
    MsvcString suffixRecord;
    uint32_t seed;
    uint32_t pad1;
    MsvcString modifierRecord;
    MsvcString materiaRecord;
    MsvcString relicBonus;
    uint32_t relicSeed;
    uint32_t pad2;
    MsvcString enchantmentRecord;
    uint32_t enchantmentLevel;
    uint32_t enchantmentSeed;
    MsvcString transmuteRecord;
    MsvcString ascendant1;
    MsvcString ascendant2;
    uint32_t var1;
    float velocity[3];
    uint32_t owner;
    uint32_t unknownDropData;
    uint32_t stackSize;
    uint32_t seedRerolls;
    uint32_t affixRerolls;
    uint32_t unknownFoa1;
    uint32_t unknownFoa2;
};
#pragma pack(pop)
static_assert(sizeof(Replica) == 0x190, "ItemReplicaInfo 布局必须等于 0x190");
// 逐字段偏移校验（对齐 iagd GrimTypes.h / GD 1.3.0.8）
static_assert(offsetof(Replica, id) == 0x000, "offset id");
static_assert(offsetof(Replica, baseRecord) == 0x008, "offset baseRecord");
static_assert(offsetof(Replica, prefixRecord) == 0x028, "offset prefixRecord");
static_assert(offsetof(Replica, suffixRecord) == 0x048, "offset suffixRecord");
static_assert(offsetof(Replica, seed) == 0x068, "offset seed");
static_assert(offsetof(Replica, modifierRecord) == 0x070, "offset modifierRecord");
static_assert(offsetof(Replica, materiaRecord) == 0x090, "offset materiaRecord");
static_assert(offsetof(Replica, relicBonus) == 0x0B0, "offset relicBonus");
static_assert(offsetof(Replica, relicSeed) == 0x0D0, "offset relicSeed");
static_assert(offsetof(Replica, enchantmentRecord) == 0x0D8, "offset enchantmentRecord");
static_assert(offsetof(Replica, enchantmentLevel) == 0x0F8, "offset enchantmentLevel");
static_assert(offsetof(Replica, transmuteRecord) == 0x100, "offset transmuteRecord");
static_assert(offsetof(Replica, ascendant1) == 0x120, "offset ascendant1");
static_assert(offsetof(Replica, ascendant2) == 0x140, "offset ascendant2");
static_assert(offsetof(Replica, var1) == 0x160, "offset var1");
static_assert(offsetof(Replica, velocity) == 0x164, "offset velocity");
static_assert(offsetof(Replica, owner) == 0x170, "offset owner");
static_assert(offsetof(Replica, stackSize) == 0x178, "offset stackSize");
static_assert(offsetof(Replica, seedRerolls) == 0x17C, "offset seedRerolls");
static_assert(offsetof(Replica, unknownFoa2) == 0x188, "offset unknownFoa2");

static std::string readMsvcString(const MsvcString& s) {
    if (s.size == 0) return std::string();
    if (s.size > 512) return std::string();   // 防脏数据
    const char* p = (s.size <= 15) ? s.buf : s.ptr;
    if (!p) return std::string();
    return std::string(p, s.size);
}

static void writeMsvcString(MsvcString& dst, const std::string& v) {
    memset(&dst, 0, sizeof(dst));
    if (v.size() <= 15) {
        if (!v.empty()) memcpy(dst.buf, v.data(), v.size());
        dst.size = v.size();
        dst.cap = 15;
    } else {
        char* p = (char*)malloc(v.size() + 1);
        if (!p) return;
        memcpy(p, v.data(), v.size());
        p[v.size()] = 0;
        dst.ptr = p;
        dst.size = v.size();
        dst.cap = v.size();
    }
}

// 19 个 GetUIDisplayText 实现（同一签名）。运行时在活对象的 vtable 里匹配，
// 不硬编码槽号、也不依赖 vftable 导出——游戏更新后只要导出名还在就继续工作。
static const char* kDisplayTextExports[] = {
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
// GetBitmap 同样是虚函数：基类那份返回空，必须走对象自己的实现
static const char* kBitmapExports[] = {
    "?GetBitmap@Item@GAME@@UEBAPEBVGraphicsTexture@2@XZ",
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
static void* g_bitmapAddrs[32];
static const char* g_bitmapNames[32];
static int g_bitmapCount = 0;
static int g_bitmapSlot = -1;

static void* g_displayTextAddrs[32];
static int g_displayTextCount = 0;
static int g_displayTextSlot = -1;
static void resolveDisplayTextAddrs(HMODULE game);
static int findDisplayTextSlot(void* item);
static void resolveBitmapAddrs(HMODULE game);

static std::string baseName(const std::string& record);
// 显示名：基础物品 + 词缀位置，例如 "a12_sword2h001 +ao011c_acid_09 +a038d_off_dmg"
static std::string composeName(const ItemRecord& r) {
    std::string n = baseName(r.baseRecord);
    if (!r.prefixRecord.empty()) n += " +" + baseName(r.prefixRecord);
    if (!r.suffixRecord.empty()) n += " +" + baseName(r.suffixRecord);
    return n;
}

static std::string baseName(const std::string& record) {
    if (record.empty()) return std::string("(空)");
    size_t slash = record.find_last_of("/\\");
    std::string base = slash == std::string::npos ? record : record.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && dot > 0) base = base.substr(0, dot);
    return base;
}

// ---------------------------------------------------------------- 符号
static void* resolveSymbol(HMODULE game, const char* name, uint32_t rva) {
    void* fn = reinterpret_cast<void*>(GetProcAddress(game, name));
    if (!fn) {
        fn = reinterpret_cast<uint8_t*>(game) + rva;
        logf("WARN 符号缺失 %s，回退 RVA 0x%05X -> %p", name, rva, fn);
    }
    return fn;
}

// 可选符号：找不到就返回 nullptr（不按 RVA 猜——猜错就是崩）
static void* resolveExport(HMODULE mod, const char* name) {
    return reinterpret_cast<void*>(GetProcAddress(mod, name));
}

bool resolveSymbols() {
    HMODULE game = GetModuleHandleA("Game.dll");
    if (!game) {
        logf("FATAL 加载不到 Game.dll");
        return false;
    }
    logf("Game.dll base = %p", (void*)game);
    p_getReplica = (GetReplicaFn)resolveSymbol(
        game, "?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z", 0x3244D0);
    p_createItem = (CreateItemFn)resolveSymbol(
        game, "?CreateItem@Item@GAME@@SAPEAV12@AEBUItemReplicaInfo@2@@Z", 0x324120);
    p_addItemAtPoint = (AddItemAndReturnPointFn)resolveSymbol(
        game, "?AddItemAndReturnPoint@InventorySack@GAME@@QEAA?AVVec2@2@PEAVItem@2@@Z", 0x3215B0);
    p_getPlayerTransfer = (GetPlayerTransferFn)resolveSymbol(
        game,
        "?GetPlayerTransfer@GameEngine@GAME@@QEAAAEAV?$vector@PEAVInventorySack@GAME@@@mem@@XZ",
        0x2DF480);
    p_getItemLevel = (GetItemLevelFn)resolveSymbol(game, "?GetItemLevel@Item@GAME@@QEBAIXZ", 0x2633C0);
    p_isTransferOpen = (IsTransferOpenFn)resolveSymbol(
        game, "?IsTransferOpen@GameEngine@GAME@@QEBA_NXZ", 0x2F52B0);
    p_findNextPosition = (FindNextPositionFn)resolveSymbol(
        game, "?FindNextPosition@InventorySack@GAME@@IEBA_NPEBVItem@2@AEAVRect@2@_N@Z", 0x321D60);
    p_getMainPlayer =
        (GetMainPlayerFn)resolveSymbol(game, "?GetMainPlayer@GameEngine@GAME@@QEBAPEAVPlayer@2@XZ", 0x2EBB70);
    p_getBitmap =
        (GetBitmapFn)resolveExport(game, "?GetBitmap@Item@GAME@@UEBAPEBVGraphicsTexture@2@XZ");
    p_getBitmapName = (GetBitmapNameFn)resolveSymbol(
        game, "?GetBitmapName@Item@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z",
        0x15880);
    p_gtGetTexture = (GtGetTextureFn)resolveExport(
        game, "?GetTexture@GraphicsTexture@GAME@@QEBAPEBVRenderTexture@2@XZ");
    p_gtReady = (GtReadyFn)resolveExport(
        game, "?GetIsReadyToUse@GraphicsTexture@GAME@@QEBA_NXZ");
    p_gtWidth = (GtIntFn)resolveExport(game, "?GetWidth@GraphicsTexture@GAME@@QEBAHXZ");
    p_gtHeight = (GtIntFn)resolveExport(game, "?GetHeight@GraphicsTexture@GAME@@QEBAHXZ");
    p_gtGetRect =
        (GtGetRectFn)resolveExport(game, "?GetRect@GraphicsTexture@GAME@@QEBA?AVRect@2@XZ");
    resolveDisplayTextAddrs(game);
    resolveBitmapAddrs(game);
    logf("symbols ok: replica=%p create=%p addAtPoint=%p transfer=%p", (void*)p_getReplica,
         (void*)p_createItem, (void*)p_addItemAtPoint, (void*)p_getPlayerTransfer);
    return p_getReplica && p_createItem && p_addItemAtPoint && p_getPlayerTransfer;
}

// ---------------------------------------------------------------- 预检
// 游戏更新后符号/布局一旦对不上，就"不注入"：宁可没有面板，也不要拿着过期地址去调游戏函数把游戏搞崩。
// 游戏更新后需要同步改这里的指纹（文件大小 + PE 链接时间戳）和符号表。
namespace {

struct KnownModule {
    const char* name;
    unsigned long long size;
    DWORD stamp;
};

// 已适配版本：1.3.1.1（x64，2026-10-09 构建）
const KnownModule kKnownModules[] = {
    {"Game.dll", 11385856ULL, 0x6AC7F64B},
    {"Engine.dll", 4485632ULL, 0x6AC7F5F7},
};

struct SymCheck {
    const char* module;
    const char* name;
    bool required;
};

// required=true：缺了就不注入；false：缺了只是少个附加功能
const SymCheck kSymChecks[] = {
    {"Game.dll", "?GetItemReplicaInfo@Item@GAME@@UEBAXAEAUItemReplicaInfo@2@@Z", true},
    {"Game.dll", "?CreateItem@Item@GAME@@SAPEAV12@AEBUItemReplicaInfo@2@@Z", true},
    {"Game.dll", "?AddItemAndReturnPoint@InventorySack@GAME@@QEAA?AVVec2@2@PEAVItem@2@@Z", true},
    {"Game.dll", "?GetPlayerTransfer@GameEngine@GAME@@QEAAAEAV?$vector@PEAVInventorySack@GAME@@@mem@@XZ", true},
    {"Game.dll", "?GetItemLevel@Item@GAME@@QEBAIXZ", true},
    {"Game.dll", "?IsTransferOpen@GameEngine@GAME@@QEBA_NXZ", true},
    {"Game.dll", "?FindNextPosition@InventorySack@GAME@@IEBA_NPEBVItem@2@AEAVRect@2@_N@Z", true},
    {"Game.dll", "?GetMainPlayer@GameEngine@GAME@@QEBAPEAVPlayer@2@XZ", true},
    {"Game.dll", "?GetBitmapName@Item@GAME@@UEBAXAEAV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z", true},
    {"Game.dll", "?AddItem@InventorySack@GAME@@QEAA_NAEBVVec2@2@PEAVItem@2@_N@Z", true},
    {"Game.dll", "?AddItem@InventorySack@GAME@@QEAA_NPEAVItem@2@_N1@Z", true},
    {"Game.dll", "?Update@GameEngine@GAME@@QEAAXH@Z", true},
    {"Game.dll", "?SetTransferOpen@GameEngine@GAME@@QEAAX_N@Z", true},

    {"Engine.dll", "?PauseGameTime@GAME@@YAXXZ", true},
    {"Engine.dll", "?UnpauseGameTime@GAME@@YAXXZ", true},
    {"Engine.dll", "?IsGameTimePaused@GAME@@YA_NXZ", true},

    {"Game.dll", "?GetBitmap@Item@GAME@@UEBAPEBVGraphicsTexture@2@XZ", false},
    {"Game.dll", "?GetTexture@GraphicsTexture@GAME@@QEBAPEBVRenderTexture@2@XZ", false},
    {"Game.dll", "?GetIsReadyToUse@GraphicsTexture@GAME@@QEBA_NXZ", false},
    {"Game.dll", "?GetWidth@GraphicsTexture@GAME@@QEBAHXZ", false},
    {"Game.dll", "?GetHeight@GraphicsTexture@GAME@@QEBAHXZ", false},
    {"Game.dll", "?GetRect@GraphicsTexture@GAME@@QEBA?AVRect@2@XZ", false},

    {"Engine.dll", "?Update@SoundManager@GAME@@QEAAXHPEBVWorldFrustum@2@@Z", false},
    {"Engine.dll", "?Pause@SoundManager@GAME@@QEAAXXZ", false},
    {"Engine.dll", "?UnPause@SoundManager@GAME@@QEAAXXZ", false},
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
bool addressSane(HMODULE mod, const void* p, const char* what) {
    if (!mod || !p) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || mbi.AllocationBase != (void*)mod) {
        logf("预检：%s 地址不在模块内（%p）", what, p);
        return false;
    }
    const DWORD prot = mbi.Protect & 0xFF;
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

    // 2) 符号：必需的全都在，且地址看起来是函数
    for (const SymCheck& sc : kSymChecks) {
        HMODULE mod = GetModuleHandleA(sc.module);
        void* p = mod ? (void*)GetProcAddress(mod, sc.name) : nullptr;
        if (!p) {
            if (sc.required) {
                logf("预检失败：缺符号 %s!%s", sc.module, sc.name);
                ++fails;
            } else {
                ++optionalMissing;
            }
            continue;
        }
        if (!addressSane(mod, p, sc.name)) ++fails;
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

    // 4) 输入层（user32 导出，和游戏版本无关，但要确认能挂）
    HMODULE user32 = GetModuleHandleA("user32.dll");
    for (const char* n : {"PeekMessageA", "GetAsyncKeyState"}) {
        void* p = user32 ? (void*)GetProcAddress(user32, n) : nullptr;
        if (!p || !addressSane(user32, p, n)) {
            logf("预检失败：%s 不可用", n);
            ++fails;
        }
    }

    if (fails) {
        logf("预检失败 %d 项（可选缺失 %d）→ 不装钩子、不建 overlay，游戏不受影响", fails, optionalMissing);
        return false;
    }
    logf("预检通过：版本指纹匹配，必需符号齐全，可选缺失 %d", optionalMissing);
    return true;
}

// ---------------------------------------------------------------- 仓库页
static void** transferVector() {
    if (!g_engine || !p_getPlayerTransfer) return nullptr;
    return (void**)p_getPlayerTransfer(g_engine);
}

static size_t transferSackCount() {
    void** v = transferVector();
    if (!v || !v[0] || !v[1]) return 0;
    return (size_t)((uint8_t*)v[1] - (uint8_t*)v[0]) / sizeof(void*);
}

static void* intakeSack() {
    void** v = transferVector();
    size_t n = transferSackCount();
    if (!v || n == 0) return nullptr;
    return ((void**)v[0])[n - 1];
}

// ---------------------------------------------------------------- 存储
static std::string g_storeDir;
static std::vector<PendingIcon> g_pendingIcons;
static std::mutex g_iconMutex;
static std::mutex g_mutex;
static std::vector<ItemRecord> g_records;
static std::deque<uint32_t> g_pending;
static uint32_t g_nextId = 1;

static std::string itemPath(uint32_t id) {
    char buf[32];
    snprintf(buf, sizeof(buf), "\\items\\%05u.gdi", id);
    return g_storeDir + buf;
}

// 文件格式 v2：magic/version + 数值字段 + 10 个长度前缀字符串
static void putU32(std::vector<uint8_t>& v, uint32_t x) {
    v.insert(v.end(), (uint8_t*)&x, (uint8_t*)&x + 4);
}
static void putU64(std::vector<uint8_t>& v, uint64_t x) {
    v.insert(v.end(), (uint8_t*)&x, (uint8_t*)&x + 8);
}
static void putStr(std::vector<uint8_t>& v, const std::string& s) {
    uint16_t n = (uint16_t)std::min<size_t>(s.size(), 60000);
    v.insert(v.end(), (uint8_t*)&n, (uint8_t*)&n + 2);
    v.insert(v.end(), s.begin(), s.begin() + n);
}

struct Reader {
    const uint8_t* p;
    size_t left;
    bool ok = true;
    uint32_t u32() {
        if (left < 4) { ok = false; return 0; }
        uint32_t x;
        memcpy(&x, p, 4);
        p += 4;
        left -= 4;
        return x;
    }
    uint64_t u64() {
        if (left < 8) { ok = false; return 0; }
        uint64_t x;
        memcpy(&x, p, 8);
        p += 8;
        left -= 8;
        return x;
    }
    std::string str() {
        if (left < 2) { ok = false; return {}; }
        uint16_t n;
        memcpy(&n, p, 2);
        p += 2;
        left -= 2;
        if (left < n) { ok = false; return {}; }
        std::string s((const char*)p, n);
        p += n;
        left -= n;
        return s;
    }
};

static bool writeItemFile(const ItemRecord& r) {
    std::vector<uint8_t> v;
    const char magic[4] = {'G', 'D', 'I', 'A'};
    v.insert(v.end(), magic, magic + 4);
    putU32(v, 4);           // version（v4 追加 GetBitmapName 贴图名）
    putU32(v, r.id);
    putU32(v, r.level);
    putU64(v, r.timeMs);
    putU32(v, r.itemId);
    putU32(v, r.seed);
    putU32(v, r.relicSeed);
    putU32(v, r.enchantmentLevel);
    putU32(v, r.enchantmentSeed);
    putU32(v, r.var1);
    uint32_t vb[3];
    memcpy(vb, r.velocity, sizeof(vb));
    putU32(v, vb[0]);
    putU32(v, vb[1]);
    putU32(v, vb[2]);
    putU32(v, r.owner);
    putU32(v, r.unknownDropData);
    putU32(v, r.stackSize);
    putU32(v, r.seedRerolls);
    putU32(v, r.affixRerolls);
    putU32(v, r.unknownFoa1);
    putU32(v, r.unknownFoa2);
    putStr(v, r.baseRecord);
    putStr(v, r.prefixRecord);
    putStr(v, r.suffixRecord);
    putStr(v, r.modifierRecord);
    putStr(v, r.materiaRecord);
    putStr(v, r.relicBonus);
    putStr(v, r.enchantmentRecord);
    putStr(v, r.transmuteRecord);
    putStr(v, r.ascendant1);
    putStr(v, r.ascendant2);
    putU32(v, (uint32_t)r.lines.size());
    for (const auto& l : r.lines) {
        putU32(v, l.cls);
        putStr(v, l.text);
    }
    putStr(v, r.bitmapName);

    FILE* f = fopen(itemPath(r.id).c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(v.data(), 1, v.size(), f) == v.size();
    fclose(f);
    return ok;
}

static bool readItemFile(const std::string& path, ItemRecord& r) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    std::vector<uint8_t> v;
    uint8_t buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) v.insert(v.end(), buf, buf + n);
    fclose(f);
    if (v.size() < 16 || memcmp(v.data(), "GDIA", 4) != 0) return false;

    Reader rd{v.data() + 4, v.size() - 4};
    uint32_t version = rd.u32();
    if (version < 2 || version > 4) {
        logf("跳过未知版本文件（v%u）：%s", version, path.c_str());
        return false;
    }
    r.id = rd.u32();
    r.level = rd.u32();
    r.timeMs = rd.u64();
    r.itemId = rd.u32();
    r.seed = rd.u32();
    r.relicSeed = rd.u32();
    r.enchantmentLevel = rd.u32();
    r.enchantmentSeed = rd.u32();
    r.var1 = rd.u32();
    for (int i = 0; i < 3; ++i) {
        uint32_t bits = rd.u32();
        memcpy(&r.velocity[i], &bits, 4);
    }
    r.owner = rd.u32();
    r.unknownDropData = rd.u32();
    r.stackSize = rd.u32();
    r.seedRerolls = rd.u32();
    r.affixRerolls = rd.u32();
    r.unknownFoa1 = rd.u32();
    r.unknownFoa2 = rd.u32();
    r.baseRecord = rd.str();
    r.prefixRecord = rd.str();
    r.suffixRecord = rd.str();
    r.modifierRecord = rd.str();
    r.materiaRecord = rd.str();
    r.relicBonus = rd.str();
    r.enchantmentRecord = rd.str();
    r.transmuteRecord = rd.str();
    r.ascendant1 = rd.str();
    r.ascendant2 = rd.str();
    if (version >= 3) {
        uint32_t count = rd.u32();
        if (count > 400) count = 400;
        for (uint32_t i = 0; i < count; ++i) {
            TextLine l;
            l.cls = rd.u32();
            l.text = rd.str();
            r.lines.push_back(l);
        }
    }
    if (version >= 4) r.bitmapName = rd.str();
    r.name = composeName(r);
    for (const auto& l : r.lines) {   // 有游戏给的名称行就用它
        if ((l.cls >= 2 && l.cls <= 6) || l.cls == 9 || l.cls == 0xD) {
            r.name = l.text;
            break;
        }
    }
    return rd.ok;
}

// ---------------------------------------------------------------- 数据指纹
// 装备的数值来自 ARZ 里的 dbr，名称/属性行的文字来自 resources\Text_*.arc。
// 这两类文件被更新（游戏补丁、汉化包、Steam 校验重下）后，库里已捕获的文本就过期了。
// 这里只记「文件大小 + 最后写入时间」：约 30 个文件、几十微秒，不读任何文件内容。
struct StampFile {
    std::string rel;
    unsigned long long size;
    unsigned long long ftime;
};

static std::string g_gdRoot;             // 游戏根目录（x64 的上一级）
static std::string g_dataStampSaved;     // 库里的文本对应的指纹（data_stamp.txt 内容）
static volatile int g_dataChanged = 0;   // 磁盘数据 ≠ 库文本 → 面板提示「刷新缓存」

static std::string gameRootDir() {
    char buf[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (!n) return std::string();
    std::string exe(buf, n);
    size_t p = exe.find_last_of("\\/");
    if (p == std::string::npos) return std::string();
    exe.resize(p);   // ...\Grim Dawn\x64
    p = exe.find_last_of("\\/");
    if (p == std::string::npos) return std::string();
    exe.resize(p);   // ...\Grim Dawn
    return exe;
}

static void addStampFile(std::vector<StampFile>& out, const std::string& rel) {
    StampFile f;
    f.rel = rel;
    f.size = 0;
    f.ftime = 0;
    WIN32_FILE_ATTRIBUTE_DATA ad = {};
    if (GetFileAttributesExA((g_gdRoot + "\\" + rel).c_str(), GetFileExInfoStandard, &ad)) {
        f.size = ((unsigned long long)ad.nFileSizeHigh << 32) | ad.nFileSizeLow;
        f.ftime = ((unsigned long long)ad.ftLastWriteTime.dwHighDateTime << 32) |
                  ad.ftLastWriteTime.dwLowDateTime;
    }
    out.push_back(f);
}

// 通配一批文件：Text_*.arc 这样不写死语言，语言包增减也能覆盖到
static void addStampGlob(std::vector<StampFile>& out, const std::string& dirRel, const char* pattern) {
    const std::string dir = g_gdRoot + "\\" + dirRel;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((dir + "\\" + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        addStampFile(out, dirRel + "\\" + fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

// mods\<名字>\database\*.arz + resources\Text_*.arc（玩 mod 时属性来自这里）
static void addStampMods(std::vector<StampFile>& out) {
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((g_gdRoot + "\\mods\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.cFileName[0] == '.') continue;
        const std::string sub = std::string("mods\\") + fd.cFileName;
        addStampGlob(out, sub + "\\database", "*.arz");
        addStampGlob(out, sub + "\\resources", "Text_*.arc");
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

static std::string buildDataStamp() {
    std::vector<StampFile> v;
    // 本体 + 资料片 + 试炼场：物品 dbr、词缀 dbr、掉落表都在这些 ARZ 里
    static const char* kArz[] = {
        "database\\database.arz",           "gdx1\\database\\GDX1.arz",
        "gdx2\\database\\GDX2.arz",         "gdx3\\database\\GDX3.arz",
        "survivalmode1\\database\\SurvivalMode1.arz",
        "survivalmode2\\database\\SurvivalMode2.arz",
        "survivalmode3\\database\\SurvivalMode3.arz",
    };
    for (const char* rel : kArz) addStampFile(v, rel);
    addStampGlob(v, "resources", "Text_*.arc");
    addStampMods(v);
    // 版本也纳进来：Game.dll 一变就是整个游戏换版，文本同样要重建
    addStampFile(v, "x64\\Game.dll");
    addStampFile(v, "x64\\Engine.dll");

    std::sort(v.begin(), v.end(),
              [](const StampFile& a, const StampFile& b) { return a.rel < b.rel; });
    std::string s;
    char line[600];
    for (const auto& f : v) {
        snprintf(line, sizeof(line), "%s|%llu|%llu\n", f.rel.c_str(), f.size, f.ftime);
        s += line;
    }
    return s;
}

static std::string dataStampPath() { return g_storeDir + "\\data_stamp.txt"; }

static bool readWholeFile(const std::string& path, std::string& out) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    out.clear();
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

static bool writeWholeFile(const std::string& path, const std::string& data) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}

// 排查用：打印第一处不同的行（最多 6 行，不做完整 diff）
static void logStampDiff(const std::string& a, const std::string& b) {
    auto next = [](const std::string& s, size_t& p) {
        if (p >= s.size()) return std::string();
        size_t e = s.find('\n', p);
        if (e == std::string::npos) e = s.size();
        std::string r = s.substr(p, e - p);
        p = e + 1;
        return r;
    };
    size_t pa = 0, pb = 0;
    for (int shown = 0; shown < 6; ++shown) {
        const std::string x = next(a, pa);
        const std::string y = next(b, pb);
        if (x.empty() && y.empty()) return;
        if (x != y) logf("  数据变化：%s → %s", x.c_str(), y.c_str());
    }
}

// 每 2 秒对一次（游戏线程调用，纯文件属性查询，不碰游戏 API）
static unsigned long long g_stampNextMs = 0;
static void pollDataStamp() {
    if (g_gdRoot.empty() || refreshBusy()) return;
    const unsigned long long now = GetTickCount64();
    if (now < g_stampNextMs) return;
    g_stampNextMs = now + 2000;
    const std::string cur = buildDataStamp();
    const int changed = (cur != g_dataStampSaved) ? 1 : 0;
    if (changed != g_dataChanged) {
        g_dataChanged = changed;
        logf("数据指纹%s", changed ? "变化 → 面板提示刷新缓存" : "恢复（与库一致）");
        if (changed) logStampDiff(g_dataStampSaved, cur);
    }
}

static void ensureDir(const std::string& dir) { CreateDirectoryA(dir.c_str(), nullptr); }

void initStore() {
    const char* local = getenv("LOCALAPPDATA");
    if (!local) {
        logf("FATAL 取不到 LOCALAPPDATA");
        return;
    }
    g_storeDir = std::string(local) + "\\GDIA";
    ensureDir(g_storeDir);
    ensureDir(g_storeDir + "\\items");
    ensureDir(g_storeDir + "\\icons");

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((g_storeDir + "\\items\\*.gdi").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            ItemRecord r;
            if (readItemFile(g_storeDir + "\\items\\" + fd.cFileName, r)) {
                g_records.push_back(r);
                g_nextId = std::max(g_nextId, r.id + 1);
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    std::sort(g_records.begin(), g_records.end(),
              [](const ItemRecord& a, const ItemRecord& b) { return a.id < b.id; });
    g_startMs = GetTickCount64();
    g_forceTest =
        (GetFileAttributesA((g_storeDir + "\\autotest.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    g_iconProbe =
        (GetFileAttributesA((g_storeDir + "\\icon_probe.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    // refresh_test.txt：进世界 6 秒后自动触发一次「刷新缓存」，用于无人值守验证
    g_refreshTest =
        (GetFileAttributesA((g_storeDir + "\\refresh_test.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    if (g_forceTest) {
        ItemRecord probe;
        probe.id = 99999;
        probe.level = 84;
        probe.timeMs = GetTickCount64();
        probe.baseRecord = "records/items/selftest/base.dbr";
        probe.prefixRecord = "records/items/lootaffixes/prefix/selftest_a.dbr";
        probe.seed = 0x12345678u;
        probe.relicSeed = 7;
        probe.name = composeName(probe);
        bool wrote = writeItemFile(probe);
        ItemRecord back;
        bool read = readItemFile(itemPath(99999), back);
        DeleteFileA(itemPath(99999).c_str());
        bool same = read && back.seed == probe.seed && back.relicSeed == probe.relicSeed &&
                    back.level == probe.level && back.baseRecord == probe.baseRecord &&
                    back.prefixRecord == probe.prefixRecord && back.suffixRecord == probe.suffixRecord;
        logf("[自检] replica 字段序列化往返：写=%d 读=%d 一致=%d", wrote ? 1 : 0, read ? 1 : 0,
             same ? 1 : 0);
    }
    // 数据指纹：库里存的是捕获时的文本，判断它还对不对应当前游戏数据
    g_gdRoot = gameRootDir();
    if (g_gdRoot.empty()) {
        logf("WARN 取不到游戏根目录，跳过数据指纹");
    } else {
        const std::string cur = buildDataStamp();
        std::string saved;
        if (!g_records.empty() && readWholeFile(dataStampPath(), saved) && !saved.empty()) {
            g_dataStampSaved = saved;
            g_dataChanged = (saved != cur) ? 1 : 0;
            if (g_dataChanged) {
                logf("数据指纹与库不一致：游戏数据更新过，面板会提示「刷新缓存」");
                logStampDiff(saved, cur);
            } else {
                logf("数据指纹：与库一致（%zu 项）", std::count(cur.begin(), cur.end(), '\n'));
            }
        } else {
            // 首次运行或库为空：以当前数据为准，不打扰用户
            g_dataStampSaved = cur;
            g_dataChanged = 0;
            logf("数据指纹：已建立 %zu 字节", cur.size());
            writeWholeFile(dataStampPath(), cur);
        }
    }

    logf("store: %s，已载入 %zu 件，nextId=%u，自动测试=%s", g_storeDir.c_str(), g_records.size(),
         g_nextId, g_forceTest ? "开（忽略仓库打开门槛）" : "关");
}

// ---------------------------------------------------------------- 捕获
// 从修饰名里抠出类名：?GetBitmap@ItemEquipment@GAME@@...
static std::string classNameOf(const char* mangled) {
    const char* at = strchr(mangled, '@');
    if (!at) return std::string();
    const char* end = strchr(at + 1, '@');
    if (!end) return std::string();
    return std::string(at + 1, end - at - 1);
}

static void resolveBitmapAddrs(HMODULE game) {
    g_bitmapCount = 0;
    for (const char* name : kBitmapExports) {
        if (void* p = (void*)GetProcAddress(game, name)) {
            if (g_bitmapCount < 32) {
                g_bitmapAddrs[g_bitmapCount] = p;
                static std::vector<std::string> names;   // 保证字符串生命周期
                names.push_back(classNameOf(name));
                g_bitmapNames[g_bitmapCount] = names.back().c_str();
                ++g_bitmapCount;
            }
        }
    }
    logf("icon: 解析到 %d 个 GetBitmap 实现", g_bitmapCount);
}

// 在活对象的 vtable 里找出哪一个槽位命中给定的实现地址集合
static int findVtableSlot(void* obj, void** addrs, int count) {
    if (!obj || count <= 0) return -1;
    void** vt = *(void***)obj;
    if (!vt) return -1;
    for (int i = 0; i < 256; ++i)
        for (int k = 0; k < count; ++k)
            if (vt[i] == addrs[k]) return i;
    return -1;
}

static void resolveDisplayTextAddrs(HMODULE game) {
    g_displayTextCount = 0;
    for (const char* name : kDisplayTextExports) {
        if (void* p = (void*)GetProcAddress(game, name)) {
            if (g_displayTextCount < 32) g_displayTextAddrs[g_displayTextCount++] = p;
        }
    }
    logf("display-text: 解析到 %d 个 GetUIDisplayText 实现", g_displayTextCount);
}

static int findDisplayTextSlot(void* item) {
    return findVtableSlot(item, g_displayTextAddrs, g_displayTextCount);
}

static bool isNameClass(uint32_t cls) {
    return (cls >= 2 && cls <= 6) || cls == 9 || cls == 0xD;
}

// 调游戏自己的 GetUIDisplayText —— 名称/属性/词缀都是游戏按当前语言生成的，
// 我们只负责存字符串，不做任何语言表或资源映射。
// quiet：批量重建时上千件不能每件都写日志（logf 逐行 flush，会拖慢游戏线程）。
static void fillDisplayText(void* item, ItemRecord& r, bool quiet = false) {
    if (!p_getMainPlayer || !g_engine) {
        if (!quiet) logf("display-text: 没有角色/引擎，跳过");
        return;
    }
    int slot = g_displayTextSlot;
    if (slot < 0) {
        slot = findDisplayTextSlot(item);
        if (slot < 0) {
            if (!quiet) logf("display-text: vtable 里没找到 GetUIDisplayText 槽位");
            return;
        }
        g_displayTextSlot = slot;
        logf("display-text: vtable 槽位 = %d", slot);
    }
    void* character = p_getMainPlayer(g_engine);
    void* vec[3] = {nullptr, nullptr, nullptr};   // MSVC vector<GameTextLine>
    typedef void (*Fn)(void*, void*, void*, bool);
    void** vt = *(void***)item;
    ((Fn)vt[slot])(item, character, vec, true);

    const uint8_t* b = (const uint8_t*)vec[0];
    const uint8_t* e = (const uint8_t*)vec[1];
    if (!b || !e || e <= b) {
        if (!quiet) logf("display-text: 游戏返回 0 行");
        return;
    }
    size_t n = (size_t)(e - b) / sizeof(GameTextLineW);
    if (n > 400) n = 400;
    for (size_t i = 0; i < n; ++i) {
        const GameTextLineW* line = (const GameTextLineW*)(b + i * sizeof(GameTextLineW));
        std::string text = toUtf8(line->text);
        if (!text.empty()) r.lines.push_back({line->textClass, text});
    }
    if (!quiet) logf("display-text: 生成 %zu 行", r.lines.size());
}

// ---------------------------------------------------------------- 图标
// RenderTexture 没有导出访问器，但它包的 D3D11 视图一定是"vtable 落在 d3d11.dll 内"的 COM 对象。
// 于是按这个特征扫它前 0x100 字节，再用 QueryInterface 精确确认是 ShaderResourceView。
static bool inD3D11(const void* p) {
    if (!p) return false;
    HMODULE h = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)p, &h))
        return false;
    static HMODULE d3d11 = GetModuleHandleA("d3d11.dll");
    return d3d11 && h == d3d11;
}

static void* findSRV(void* renderTexture) {
    if (!renderTexture) return nullptr;
    for (int off = 0; off < 0x100; off += 8) {
        void* p = *(void**)((uint8_t*)renderTexture + off);
        if (!p || (uintptr_t)p < 0x10000) continue;
        void* vt = *(void**)p;
        if (!inD3D11(vt)) continue;
        ID3D11ShaderResourceView* srv = nullptr;
        if (SUCCEEDED(((IUnknown*)p)->QueryInterface(IID_ID3D11ShaderResourceView, (void**)&srv)) && srv) {
            logf("icon: 找到 SRV @ RenderTexture+0x%X", off);
            return (void*)srv;
        }
    }
    return nullptr;
}

// 拿图标：优先取游戏贴图对象里的 SRV；无论成功与否，都记下 GetBitmapName，
// 之后即使物品不在游戏里，也能按名字从 Items.arc 取图（iagd 的做法）。
static void grabIcon(void* item, uint32_t itemId) {
    char texName[256] = {};
    if (p_getBitmapName) {
        MsvcString nm = {};
        p_getBitmapName(item, &nm);
        std::string s = readMsvcString(nm);
        if (!s.empty()) snprintf(texName, sizeof(texName), "%s", s.c_str());
        logf("icon: GetBitmapName=\"%s\"", texName[0] ? texName : "(空)");
    }

    void* srv = nullptr;
    if (p_gtGetTexture && g_bitmapCount > 0) {
        int slot = g_bitmapSlot;
        if (slot < 0) {
            slot = findVtableSlot(item, g_bitmapAddrs, g_bitmapCount);
            if (slot < 0) {
                logf("icon: vtable 里没找到 GetBitmap 槽位");
            } else {
                g_bitmapSlot = slot;
                const char* cls = "(?)";
                void** vt = *(void***)item;
                for (int k = 0; k < g_bitmapCount; ++k)
                    if (vt[slot] == g_bitmapAddrs[k]) cls = g_bitmapNames[k];
                logf("icon: GetBitmap vtable 槽位 = %d（实现来自 %s::GetBitmap）", slot, cls);
            }
        }
        if (slot >= 0) {
            typedef void* (*BitmapFn)(void*);
            void** vt = *(void***)item;
            void* gt = ((BitmapFn)vt[slot])(item);
            if (gt) {
                bool ready = p_gtReady ? p_gtReady(gt) : true;
                void* rt = p_gtGetTexture(gt, 0);
                srv = ready ? findSRV(rt) : nullptr;
                logf("icon: gt=%p ready=%d rt=%p srv=%p", gt, ready ? 1 : 0, rt, srv);
            } else {
                logf("icon: GetBitmap 返回空");
            }
        }
    }

    if (!srv && !texName[0]) return;
    std::lock_guard<std::mutex> lock(g_iconMutex);
    PendingIcon pi;
    pi.itemId = itemId;
    pi.srv = srv;
    snprintf(pi.texName, sizeof(pi.texName), "%s", texName);
    g_pendingIcons.push_back(pi);
    logf("icon: 已入队 id=%u（srv=%p 贴图名=\"%s\"）", itemId, srv, pi.texName);
}
static bool captureItem(void* item) {
    Replica rep = {};
    p_getReplica(item, &rep);

    ItemRecord r;
    r.id = g_nextId++;
    r.itemId = rep.id;
    r.timeMs = GetTickCount64();
    r.level = p_getItemLevel ? p_getItemLevel(item) : 0;
    r.baseRecord = readMsvcString(rep.baseRecord);
    r.prefixRecord = readMsvcString(rep.prefixRecord);
    r.suffixRecord = readMsvcString(rep.suffixRecord);
    r.modifierRecord = readMsvcString(rep.modifierRecord);
    r.materiaRecord = readMsvcString(rep.materiaRecord);
    r.relicBonus = readMsvcString(rep.relicBonus);
    r.enchantmentRecord = readMsvcString(rep.enchantmentRecord);
    r.transmuteRecord = readMsvcString(rep.transmuteRecord);
    r.ascendant1 = readMsvcString(rep.ascendant1);
    r.ascendant2 = readMsvcString(rep.ascendant2);
    r.seed = rep.seed;
    r.relicSeed = rep.relicSeed;
    r.enchantmentLevel = rep.enchantmentLevel;
    r.enchantmentSeed = rep.enchantmentSeed;
    r.var1 = rep.var1;
    memcpy(r.velocity, rep.velocity, sizeof(r.velocity));
    r.owner = rep.owner;
    r.unknownDropData = rep.unknownDropData;
    r.stackSize = rep.stackSize;
    r.seedRerolls = rep.seedRerolls;
    r.affixRerolls = rep.affixRerolls;
    r.unknownFoa1 = rep.unknownFoa1;
    r.unknownFoa2 = rep.unknownFoa2;

    if (r.baseRecord.empty()) {
        logf("CAPTURE 跳过：baseRecord 为空（replica 不完整）");
        return false;
    }
    if (p_getBitmapName) {
        MsvcString nm = {};
        p_getBitmapName(item, &nm);
        r.bitmapName = readMsvcString(nm);
    }
    fillDisplayText(item, r);
    r.name = composeName(r);
    for (const auto& l : r.lines) {
        if (isNameClass(l.cls)) {
            r.name = l.text;
            break;
        }
    }

    bool written = writeItemFile(r);
    grabIcon(item, r.id);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_records.push_back(r);
    }
    InterlockedIncrement(&g_captured);
    logf("CAPTURE id=%u itemId=%u lv=%u base=%s", r.id, r.itemId, r.level, r.baseRecord.c_str());
    logf("       prefix=%s suffix=%s modifier=%s", r.prefixRecord.c_str(), r.suffixRecord.c_str(),
         r.modifierRecord.c_str());
    logf("       写盘=%s 文件=%s", written ? "ok" : "FAILED", itemPath(r.id).c_str());
    return true;
}

// ---------------------------------------------------------------- 钩子
static bool hkAddItem(void* sack, const void* pos, void* item, bool skipSound) {
    if (!g_inserting && item && sack && sack == intakeSack()) {
        if (captureItem(item)) return true;
    }
    return o_addItem(sack, pos, item, skipSound);
}

// 另一个重载：AddItem(Item*, bool findPosition, bool skipSound) —— 拖放/未指定坐标时走这里
static bool hkAddItemDrop(void* sack, void* item, bool findPosition, bool skipSound) {
    if (!g_inserting && item && sack && sack == intakeSack()) {
        if (captureItem(item)) return true;
    }
    return o_addItemDrop(sack, item, findPosition, skipSound);
}

static uint64_t g_lastInsertMs = 0;

static void dropPending(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_pending.empty() && g_pending.front() == id) g_pending.pop_front();
}

// 从 ItemRecord 重建 ItemReplicaInfo：只填 iagd 的 Deserialize 会填的字段，
// id 留 0、stackSize 强制 1（游戏自己的构造也置 1），其余清零。
static void buildReplica(const ItemRecord& r, Replica& rep) {
    rep = {};
    rep.id = 0;
    rep.stackSize = 1;
    rep.seed = r.seed;
    rep.seedRerolls = r.seedRerolls;
    rep.affixRerolls = r.affixRerolls;
    rep.relicSeed = r.relicSeed;
    rep.enchantmentSeed = r.enchantmentSeed;
    writeMsvcString(rep.baseRecord, r.baseRecord);
    writeMsvcString(rep.prefixRecord, r.prefixRecord);
    writeMsvcString(rep.suffixRecord, r.suffixRecord);
    writeMsvcString(rep.modifierRecord, r.modifierRecord);
    writeMsvcString(rep.materiaRecord, r.materiaRecord);
    writeMsvcString(rep.relicBonus, r.relicBonus);
    writeMsvcString(rep.enchantmentRecord, r.enchantmentRecord);
    writeMsvcString(rep.transmuteRecord, r.transmuteRecord);
    writeMsvcString(rep.ascendant1, r.ascendant1);
    writeMsvcString(rep.ascendant2, r.ascendant2);
}

static void processInserts() {
    if (!g_engine) return;
    if (refreshBusy()) return;   // 重建期间不取回：库和面板列表都在改写中
    if (!g_stashOpen && !g_forceTest) return;
    if (p_getMainPlayer && !p_getMainPlayer(g_engine)) return;
    uint64_t now = GetTickCount64();
    if (now - g_lastInsertMs < 1000) return;

    uint32_t id = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_pending.empty()) return;
        id = g_pending.front();
    }

    ItemRecord r;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& x : g_records) {
            if (x.id == id) { r = x; found = true; break; }
        }
    }
    if (!found) { dropPending(id); return; }

    void* sack = intakeSack();
    if (!sack) { logf("INSERT 跳过：拿不到仓库页指针"); return; }

    Replica rep = {};
    buildReplica(r, rep);

    logf("INSERT[1/4] 开始：id=%u base=%s stackSize=1", id, r.baseRecord.c_str());
    void* item = p_createItem(&rep);
    logf("INSERT[2/4] CreateItem -> %p", item);
    if (!item) {
        logf("INSERT 失败：CreateItem 返回空");
        dropPending(id);
        g_lastInsertMs = now;
        return;
    }

    float pos[4] = {0, 0, 0, 0};
    bool ok = p_findNextPosition && p_findNextPosition(sack, item, pos, true);
    logf("INSERT[3/4] FindNextPosition -> %d  pos=(%.2f,%.2f)", ok ? 1 : 0, pos[0], pos[1]);
    if (!ok) {
        logf("INSERT 暂停：仓库页放不下，物品留在库里等下次");
        g_lastInsertMs = now;
        return;
    }

    g_inserting = true;
    bool added = o_addItem(sack, pos, item, false);
    g_inserting = false;
    g_lastInsertMs = now;
    logf("INSERT[4/4] AddItem -> %d", added ? 1 : 0);
    if (!added) {
        logf("INSERT 失败：AddItem 拒绝，物品留在库里");
        return;
    }

    DeleteFileA(itemPath(id).c_str());
    DeleteFileA(iconPath(id).c_str());
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_records.erase(std::remove_if(g_records.begin(), g_records.end(),
                                       [id](const ItemRecord& x) { return x.id == id; }),
                        g_records.end());
        if (!g_pending.empty() && g_pending.front() == id) g_pending.pop_front();
    }
    InterlockedIncrement(&g_returned);
    logf("INSERT ok id=%u base=%s item=%p sack=%p", id, r.baseRecord.c_str(), item, sack);
}

// ---------------------------------------------------------------- 缓存重建
// 面板「刷新缓存」：按当前游戏数据重新生成每件装备的文本（名称 + 属性行）。
// 文本只能由游戏自己生成，所以必须把物品再造一次（CreateItem + GetUIDisplayText）；
// 造完立刻销毁，不留对象在内存里。
// 全流程在游戏线程分帧跑，每帧最多约 2ms：上千件也不会卡住画面。
static volatile long g_refreshReq = 0;
static volatile long g_refreshBusy = 0;
static volatile long g_refreshDone = 0;
static volatile long g_refreshTotal = 0;
static volatile long g_refreshFailed = 0;   // 本次失败件数
static long g_refreshFailedLast = 0;        // 上一次（给面板显示）
static unsigned long long g_refreshStartMs = 0;
static std::vector<uint32_t> g_refreshIds;
static size_t g_refreshIdx = 0;

// 销毁 CreateItem 造出来的临时物品：MSVC 虚表第 0 槽是 scalar deleting destructor
//（this + flags，flags=1 = 析构后连带释放内存）。先确认这个槽确实落在 Game.dll 里，
// 不是就宁可不删——泄漏一件，好过调错地址。
static void destroyItem(void* item) {
    if (!item) return;
    void** vt = *(void***)item;
    void* fn = vt ? vt[0] : nullptr;
    HMODULE game = GetModuleHandleA("Game.dll");
    HMODULE owner = nullptr;
    if (!fn || !game ||
        !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)fn, &owner) ||
        owner != game) {
        logf("REFRESH 警告：析构槽 %p 不在 Game.dll，跳过销毁（这件泄漏）", fn);
        return;
    }
    typedef void (*DelFn)(void*, unsigned int);
    ((DelFn)fn)(item, 1);
}

// 重建一件：保留原 id / timeMs（选中、固定、排序都不会乱），只换文本
static bool refreshOne(uint32_t id) {
    ItemRecord old;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        bool found = false;
        for (const auto& r : g_records)
            if (r.id == id) {
                old = r;
                found = true;
                break;
            }
        if (!found) return true;   // 刷新期间被取回 → 跳过，不算失败
    }

    Replica rep = {};
    buildReplica(old, rep);
    void* item = p_createItem(&rep);
    if (!item) {
        logf("REFRESH 失败 id=%u base=%s：CreateItem 返回空", id, old.baseRecord.c_str());
        return false;
    }
    ItemRecord nr = old;
    nr.lines.clear();
    fillDisplayText(item, nr, true);
    destroyItem(item);

    if (nr.lines.empty()) {
        logf("REFRESH 失败 id=%u base=%s：游戏没给文本", id, old.baseRecord.c_str());
        return false;
    }
    nr.name = composeName(nr);
    for (const auto& l : nr.lines)
        if (isNameClass(l.cls)) {
            nr.name = l.text;
            break;
        }
    writeItemFile(nr);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (auto& r : g_records)
            if (r.id == id) {
                r = nr;
                break;
            }
    }
    return true;
}

static void startRefresh() {
    if (!g_refreshReq || g_refreshBusy) return;
    g_refreshReq = 0;
    if (!p_createItem || !p_getMainPlayer || !g_engine || !p_getMainPlayer(g_engine)) {
        logf("REFRESH 跳过：还没进世界");
        return;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_records.empty()) {
        logf("REFRESH 跳过：库里没有装备");
        return;
    }
    g_refreshIds.clear();
    g_refreshIds.reserve(g_records.size());
    for (const auto& r : g_records) g_refreshIds.push_back(r.id);
    g_refreshIdx = 0;
    g_refreshDone = 0;
    g_refreshFailed = 0;
    g_refreshTotal = (long)g_refreshIds.size();
    g_refreshStartMs = GetTickCount64();
    g_refreshBusy = 1;
    logf("REFRESH 开始：%ld 件", g_refreshTotal);
}

static void stepRefresh() {
    if (!g_refreshBusy) return;
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    while (g_refreshIdx < g_refreshIds.size()) {
        if (!refreshOne(g_refreshIds[g_refreshIdx])) g_refreshFailed++;
        g_refreshIdx++;
        g_refreshDone++;
        QueryPerformanceCounter(&t1);
        const double us = (double)(t1.QuadPart - t0.QuadPart) * 1000000.0 / (double)freq.QuadPart;
        if (us >= 2000.0) break;   // 每帧最多 2ms，剩下的下一帧继续
    }
    if (g_refreshIdx < g_refreshIds.size()) return;

    g_refreshBusy = 0;
    g_refreshFailedLast = g_refreshFailed;
    if (g_refreshFailed == 0) {
        const std::string cur = buildDataStamp();
        g_dataStampSaved = cur;
        g_dataChanged = 0;
        writeWholeFile(dataStampPath(), cur);
    }
    logf("REFRESH 结束：%ld 件，失败 %ld，用时 %llu ms（%s）", g_refreshTotal, g_refreshFailed,
         GetTickCount64() - g_refreshStartMs,
         g_refreshFailed == 0 ? "指纹已更新" : "有失败，指纹不更新");
    g_refreshIds.clear();
    g_refreshIdx = 0;
}

// 图标自测：用 CreateItem 造一件临时物品，走真实的 GetBitmap→RenderTexture→SRV 路径。
// 全程在游戏线程，且不销毁临时物品（销毁接口的风险不值得为一根测试引入）。
static bool g_probeTriedMenu = false;
static bool g_probeTriedWorld = false;

static void runIconProbe() {
    if (!g_iconProbe || !g_engine || !p_createItem) return;
    bool alive = p_getMainPlayer && p_getMainPlayer(g_engine) != nullptr;
    if (alive ? g_probeTriedWorld : g_probeTriedMenu) return;
    if (alive)
        g_probeTriedWorld = true;
    else
        g_probeTriedMenu = true;
    logf("ICON 探测：引擎=%p 世界=%s（图标不需要角色，文字才需要）", g_engine, alive ? "已加载" : "未加载");

    ItemRecord r;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_records.empty()) {
            logf("ICON 探测：库里没有物品，跳过");
            return;
        }
        r = g_records.front();
    }
    Replica rep = {};
    buildReplica(r, rep);
    void* item = p_createItem(&rep);
    logf("ICON 探测：CreateItem -> %p (base=%s)", item, r.baseRecord.c_str());
    if (!item) return;
    grabIcon(item, r.id);   // 真实路径：GetBitmap → RenderTexture → SRV
    if (alive) {
        ItemRecord tmp = r;
        tmp.lines.clear();
        fillDisplayText(item, tmp);
        logf("ICON 探测：合成物品的文本 = %zu 行", tmp.lines.size());
    }
    logf("ICON 探测：完成（临时物品不销毁）");
}
static bool g_updateLogged = false;

static void hkUpdate(void* engine, int unk) {
    if (!g_engine) {
        g_engine = engine;
        logf("GameEngine = %p", engine);
    }
    if (!g_updateLogged) {
        g_updateLogged = true;
        logf("Update 钩子生效（engine=%p 仓库页数=%zu）", engine, transferSackCount());
    }
    // 仓库是否打开：用游戏自己的查询（权威），每帧刷新
    if (p_isTransferOpen) {
        const long open = p_isTransferOpen(engine) ? 1 : 0;
        if (open != g_stashOpen) {
            g_stashOpen = open;
            logf("共享仓库%s → 面板%s", open ? "已打开" : "已关闭", open ? "不可用" : "可用");
        }
    }

    // 世界是否已加载（选人/主菜单为 0）——面板只在世界里可用。
    // 加载过程中 GetMainPlayer 会短暂非空，必须防抖，否则会在加载中途暂停、把加载卡住。
    if (p_getMainPlayer) {
        static int aliveFrames = 0;
        static int deadFrames = 0;
        if (p_getMainPlayer(engine)) {
            if (aliveFrames < 1000) aliveFrames++;
            deadFrames = 0;
        } else {
            if (deadFrames < 1000) deadFrames++;
            aliveFrames = 0;
        }
        long alive = g_worldAlive;
        if (!alive && aliveFrames >= 30) alive = 1;        // 连续 30 帧（约 0.5s）
        else if (alive && deadFrames >= 30) alive = 0;
        if (alive != g_worldAlive) {
            g_worldAlive = alive;
            logf("世界%s → 面板%s", alive ? "已加载" : "已退出", alive ? "可用" : "不可用（自动收起）");
        }
    }

    static int frame = 0;
    if ((++frame % 1800) == 0)
        logf("tick frame=%d sacks=%zu captured=%ld pending=%zu", frame, transferSackCount(), g_captured,
             pendingInsertCount());
    if (g_forceTest && !g_autoRequested && (GetTickCount64() - g_startMs) > 6000) {
        g_autoRequested = true;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_records.empty()) {
            uint32_t firstId = g_records.front().id;
            logf("[自动测试] 直接请求取回 id=%u（不经过面板点击）", firstId);
            g_pending.push_back(firstId);
        } else {
            logf("[自动测试] 库里没有物品，跳过");
        }
    }
    updatePauseState();
    if (g_refreshTest && !g_refreshTestFired && g_worldAlive &&
        (GetTickCount64() - g_startMs) > 6000) {
        g_refreshTestFired = true;
        DeleteFileA((g_storeDir + "\\refresh_test.txt").c_str());
        logf("[自动测试] 触发「刷新缓存」");
        requestRefresh();
    }
    pollDataStamp();
    startRefresh();
    stepRefresh();
    runIconProbe();
    processInserts();
    o_update(engine, unk);
}

static void hkSetTransferOpen(void* engine, bool open) {
    // 状态以每帧的 IsTransferOpen() 查询为准，这里只留日志便于排查
    logf("SetTransferOpen(%s)", open ? "true" : "false");
    o_setTransferOpen(engine, open);
}

// 游戏通过轮询 GetAsyncKeyState 读鼠标按键（exe 和 Game.dll 都导入），
// 所以在窗口过程里吞消息不够，必须把轮询结果也改成"没按"。
typedef SHORT(WINAPI* GetAsyncKeyStateFn)(int);
static GetAsyncKeyStateFn o_getAsyncKeyState = nullptr;

static SHORT WINAPI hkGetAsyncKeyState(int vk) {
    // 面板开着时 ESC 也不让游戏看到（否则它会自己切暂停/弹菜单）
    if (g_panelVisible && vk == VK_ESCAPE) {
        g_requestClosePanel = 1;
        return 0;
    }
    if (g_panelBlockInput) {
        switch (vk) {
            case VK_LBUTTON:
            case VK_RBUTTON:
            case VK_MBUTTON:
            case VK_XBUTTON1:
            case VK_XBUTTON2:
                return 0;   // 面板上的点击不传给游戏
            default:
                break;
        }
    }
    return o_getAsyncKeyState(vk);
}

// 游戏的消息泵（Engine.dll 导入 PeekMessageA）直接从队列取消息，不走窗口过程。
// 所以在队列层过滤：面板上的鼠标消息从队列里吃掉，再手动喂给 ImGui。
typedef BOOL(WINAPI* PeekMessageAFn)(LPMSG, HWND, UINT, UINT, UINT);
static PeekMessageAFn o_peekMessageA = nullptr;

static bool isMouseMessage(UINT m) { return m >= WM_MOUSEFIRST && m <= WM_MOUSELAST; }

// 输入法正在组合（拼音阶段）。组合期间不要再代翻译，否则拼音按键会被额外转成拉丁字符，
// 和最终提交的汉字一起进输入框（这就是"偶发乱码/多出几个字母"的来源）。
// 带 10 秒超时：万一 WM_IME_ENDCOMPOSITION 没送到，也不会永久卡死键盘输入。
uint64_t g_imeComposeUntil = 0;
bool imeComposing() {
    return g_imeComposeUntil && GetTickCount64() < g_imeComposeUntil;
}


static BOOL WINAPI hkPeekMessageA(LPMSG msg, HWND hwnd, UINT min, UINT max, UINT remove) {
    for (int guard = 0; guard < 256; ++guard) {
        const BOOL got = o_peekMessageA(msg, hwnd, min, max, remove);
        if (!got) return got;
        if (!msg) return got;

        if (!g_panelBlockInput || !(remove & PM_REMOVE)) return got;
        // 面板开着时截获 ESC：请求收起面板，且不让游戏看到（避免弹出游戏菜单）
        if (g_panelVisible &&
            (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN || msg->message == WM_KEYUP ||
             msg->message == WM_SYSKEYUP) &&
            msg->wParam == VK_ESCAPE) {
            g_requestClosePanel = 1;
            continue;
        }
        // 面板开着时，键盘消息也走这里喂给 ImGui（窗口过程可能已被游戏换回，靠它收不到键盘），
        // 并且吞掉，避免在面板里打字触发游戏热键。


        if (g_panelVisible &&
            (msg->message == WM_CHAR || msg->message == WM_IME_CHAR /*0x0286*/ ||
             msg->message == WM_KEYDOWN || msg->message == WM_KEYUP || msg->message == WM_SYSKEYDOWN ||
             msg->message == WM_SYSKEYUP)) {
            // 游戏的消息泵不做 TranslateMessage，WM_KEYDOWN 不会变成 WM_CHAR，
            // 面板里就打不出字。这里自己补一次翻译，产生的 WM_CHAR 会在下一轮被我们捞到。
            if (msg->message == WM_IME_STARTCOMPOSITION) g_imeComposeUntil = GetTickCount64() + 10000;
            if (msg->message == WM_IME_ENDCOMPOSITION) g_imeComposeUntil = 0;
            // 始终翻译：输入法提交的字符要靠它变成 WM_CHAR（跳过会导致中文完全打不出来）
            if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) TranslateMessage(msg);
            if (msg->message == WM_IME_CHAR)
                overlay::feedMessage(msg->hwnd, WM_CHAR, msg->wParam, msg->lParam);
            overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
            continue;
        }
        if (!isMouseMessage(msg->message)) return got;

        // 面板区域的鼠标消息：喂给 ImGui，然后继续取（等于丢弃）
        overlay::feedMessage(msg->hwnd, msg->message, msg->wParam, msg->lParam);
        static int swallowed = 0;
        if ((++swallowed % 20) == 1) logf("PeekMessage 已吞掉面板鼠标消息 %d 条（msg=0x%04X）", swallowed, msg->message);
    }
    return o_peekMessageA(msg, hwnd, min, max, remove);
}

// 引擎自己的 DirectInput.dll 和 Widget.dll 走的是 GetCursorPos / GetKeyState / GetKeyboardState，
// 不是 GetAsyncKeyState。这三个必须一起封，否则"位置+按下"会从它们漏给游戏。
// ---- 面板打开时暂停游戏时间（和 ESC 菜单同一个机制：世界停住、不会自动存档）
typedef void (*PauseGameTimeFn)();
typedef void (*UnpauseGameTimeFn)();
typedef bool (*IsGameTimePausedFn)();

static PauseGameTimeFn p_pauseGameTime = nullptr;
static UnpauseGameTimeFn p_unpauseGameTime = nullptr;
static IsGameTimePausedFn p_isGameTimePaused = nullptr;
static bool g_pausedByUs = false;

// ---- 音频：SoundManager 是成员函数，先钩每帧调用的 Update 拿到实例
typedef void (*SoundUpdateFn)(void* self, int a, const void* frustum);
typedef void (*SoundPauseFn)(void* self);
static SoundUpdateFn o_soundUpdate = nullptr;
static void* g_soundUpdateFn = nullptr;
static SoundPauseFn p_soundPause = nullptr;
static SoundPauseFn p_soundUnPause = nullptr;
static SoundPauseFn o_soundUnPause = nullptr;   // UnPause 的跳板
static void* g_soundManager = nullptr;
static bool g_audioPausedByUs = false;

static void hkSoundUpdate(void* self, int a, const void* frustum) {
    g_soundManager = self;   // 每帧刷新，保持有效
    o_soundUpdate(self, a, frustum);
}

static void hkSoundUnPause(void* self) {
    if (g_wantPause) {
        static unsigned n = 0;
        if ((++n % 20) == 1) logf("拦下 SoundManager::UnPause（面板打开中，累计 %u 次）", n);
        return;
    }
    if (o_soundUnPause) o_soundUnPause(self);
}

static void applyAudioPause(bool pause) {
    if (!g_soundManager) return;
    if (pause) {
        if (!g_audioPausedByUs && p_soundPause) {
            p_soundPause(g_soundManager);
            g_audioPausedByUs = true;
            logf("面板打开 → 已暂停音频");
        }
    } else {
        if (g_audioPausedByUs) {
            if (o_soundUnPause)
                o_soundUnPause(g_soundManager);
            else if (p_soundUnPause)
                p_soundUnPause(g_soundManager);
            g_audioPausedByUs = false;
            logf("面板关闭 → 恢复音频");
        }
    }
}

// 面板打开期间，任何来源（切出切回、菜单、其它逻辑）对 UnpauseGameTime 的调用都吞掉
typedef void (*UnpauseGameTimeFn2)();
static UnpauseGameTimeFn2 o_unpauseGameTime = nullptr;
static void hkUnpauseGameTime();

static void updatePauseState() {
    if (!p_pauseGameTime || !p_unpauseGameTime) return;

    // 防抖：目标状态稳定 600ms 才执行，避免加载/切场景时反复暂停恢复
    static long pendingWant = -1;
    static uint64_t pendingSince = 0;
    const long target = (g_wantPause != 0) ? 1 : 0;
    const uint64_t now = GetTickCount64();
    if (target != pendingWant) {
        pendingWant = target;
        pendingSince = now;
        return;
    }
    if (now - pendingSince < 600) return;

    const bool want = (target != 0);

    if (want) {
        if (p_getMainPlayer && g_engine && !p_getMainPlayer(g_engine)) return;  // 没世界不碰
        if (p_isGameTimePaused && p_isGameTimePaused()) return;                // 已经暂停
        // 面板开着但世界没暂停 —— 不管是被谁恢复的，一律重新暂停（自愈）
        p_pauseGameTime();
        applyAudioPause(true);
        if (!g_pausedByUs) {
            g_pausedByUs = true;
            logf("面板打开 → 已暂停游戏时间（角色停止、不会自动存档）");
        } else {
            logf("检测到世界时间被恢复 → 重新暂停（面板仍打开）");
        }
    } else if (g_pausedByUs) {
        // 只有"是我们暂停的"才由我们恢复；且直接调原始函数，绕过下面的拦截钩子
        if (o_unpauseGameTime)
            o_unpauseGameTime();
        else
            p_unpauseGameTime();
        g_pausedByUs = false;
        applyAudioPause(false);
        logf("面板关闭 → 恢复游戏时间");
    }
}

static void hkUnpauseGameTime() {
    if (g_wantPause) {
        static unsigned swallowed = 0;
        if ((++swallowed % 20) == 1)
            logf("拦下 UnpauseGameTime（面板打开中，累计 %u 次）", swallowed);
        return;
    }
    if (o_unpauseGameTime) o_unpauseGameTime();
}
bool installHooks() {
    HMODULE engine = GetModuleHandleA("Engine.dll");
    if (engine) {
        p_pauseGameTime =
            (PauseGameTimeFn)resolveSymbol(engine, "?PauseGameTime@GAME@@YAXXZ", 0x1E9630);
        p_unpauseGameTime =
            (UnpauseGameTimeFn)resolveSymbol(engine, "?UnpauseGameTime@GAME@@YAXXZ", 0x1E9650);
        p_isGameTimePaused =
            (IsGameTimePausedFn)resolveSymbol(engine, "?IsGameTimePaused@GAME@@YA_NXZ", 0x1E9760);
        logf("暂停接口: pause=%p unpause=%p isPaused=%p", (void*)p_pauseGameTime,
             (void*)p_unpauseGameTime, (void*)p_isGameTimePaused);

        // 音频：SoundManager 在 Engine.dll
        void* soundUpdate = (void*)GetProcAddress(engine, "?Update@SoundManager@GAME@@QEAAXHPEBVWorldFrustum@2@@Z");
        g_soundUpdateFn = soundUpdate;
        p_soundPause = (SoundPauseFn)GetProcAddress(engine, "?Pause@SoundManager@GAME@@QEAAXXZ");
        p_soundUnPause = (SoundPauseFn)GetProcAddress(engine, "?UnPause@SoundManager@GAME@@QEAAXXZ");
        logf("音频接口: update=%p pause=%p unpause=%p", soundUpdate, (void*)p_soundPause,
             (void*)p_soundUnPause);
    } else {
        logf("WARN 找不到 Engine.dll，暂停功能不可用");
    }

    HMODULE game = GetModuleHandleA("Game.dll");
    if (!game) return false;
    if (MH_Initialize() != MH_OK) {
        logf("FATAL MinHook 初始化失败");
        return false;
    }
    void* addItem = resolveSymbol(
        game, "?AddItem@InventorySack@GAME@@QEAA_NAEBVVec2@2@PEAVItem@2@_N@Z", 0x31FED0);
    void* update = resolveSymbol(game, "?Update@GameEngine@GAME@@QEAAXH@Z", 0x2D54B0);

    MH_STATUS s1 = MH_CreateHook(addItem, (LPVOID)hkAddItem, (LPVOID*)&o_addItem);
    MH_STATUS s2 = MH_CreateHook(update, (LPVOID)hkUpdate, (LPVOID*)&o_update);
    logf("MH_CreateHook AddItem=%d Update=%d", (int)s1, (int)s2);
    if (s1 != MH_OK || s2 != MH_OK) return false;
    void* addItemDrop = resolveSymbol(
        game, "?AddItem@InventorySack@GAME@@QEAA_NPEAVItem@2@_N1@Z", 0x3216E0);
    MH_STATUS s4 = MH_CreateHook(addItemDrop, (LPVOID)hkAddItemDrop, (LPVOID*)&o_addItemDrop);
    // 面板打开期间禁止任何"恢复世界时间"的调用（切出切回等路径）
    if (p_unpauseGameTime) {
        if (MH_CreateHook((void*)p_unpauseGameTime, (LPVOID)hkUnpauseGameTime,
                          (LPVOID*)&o_unpauseGameTime) == MH_OK) {
            MH_EnableHook((void*)p_unpauseGameTime);
            logf("已挂钩 UnpauseGameTime（面板打开期间禁止恢复世界时间）");
        } else {
            logf("WARN UnpauseGameTime 挂钩失败");
        }
    }
    if (g_soundUpdateFn && MH_CreateHook(g_soundUpdateFn, (LPVOID)hkSoundUpdate, (LPVOID*)&o_soundUpdate) == MH_OK) {
        MH_EnableHook(g_soundUpdateFn);
        logf("已挂钩 SoundManager::Update（用于取音频实例）");
    }
    if (p_soundUnPause &&
        MH_CreateHook((void*)p_soundUnPause, (LPVOID)hkSoundUnPause, (LPVOID*)&o_soundUnPause) == MH_OK) {
        MH_EnableHook((void*)p_soundUnPause);
        logf("已挂钩 SoundManager::UnPause（面板打开期间禁止恢复音频）");
    }

    void* setOpen = resolveSymbol(game, "?SetTransferOpen@GameEngine@GAME@@QEAAX_N@Z", 0x2F52C0);
    MH_STATUS s3 = MH_CreateHook(setOpen, (LPVOID)hkSetTransferOpen, (LPVOID*)&o_setTransferOpen);
    HMODULE user32 = GetModuleHandleA("user32.dll");
    if (user32) {

    }
    if (user32) {
        void* pea = (void*)GetProcAddress(user32, "PeekMessageA");
        if (pea && MH_CreateHook(pea, (LPVOID)hkPeekMessageA, (LPVOID*)&o_peekMessageA) == MH_OK) {
            MH_EnableHook(pea);
            logf("已挂钩 PeekMessageA（队列层拦截面板鼠标消息）");
        } else {
            logf("WARN PeekMessageA 挂钩失败");
        }
    }
    if (user32) {
        void* gas = (void*)GetProcAddress(user32, "GetAsyncKeyState");
        if (gas && MH_CreateHook(gas, (LPVOID)hkGetAsyncKeyState, (LPVOID*)&o_getAsyncKeyState) == MH_OK) {
            MH_EnableHook(gas);
            logf("已挂钩 GetAsyncKeyState（面板挡住时屏蔽鼠标按键）");
        } else {
            logf("WARN GetAsyncKeyState 挂钩失败");
        }
    }
    MH_STATUS e1 = MH_EnableHook(addItem);
    MH_STATUS e2 = MH_EnableHook(update);
    MH_STATUS e3 = (s3 == MH_OK) ? MH_EnableHook(setOpen) : s3;
    MH_STATUS e4 = (s4 == MH_OK) ? MH_EnableHook(addItemDrop) : s4;
    logf("MH_EnableHook AddItem=%d AddItemDrop=%d Update=%d SetTransferOpen=%d", (int)e1, (int)e4,
         (int)e2, (int)e3);
    return e1 == MH_OK && e2 == MH_OK;
}

// ---------------------------------------------------------------- 面板接口
void takePendingIcons(std::vector<PendingIcon>& out) {
    std::lock_guard<std::mutex> lock(g_iconMutex);
    out.insert(out.end(), g_pendingIcons.begin(), g_pendingIcons.end());
    g_pendingIcons.clear();
}

std::string iconPath(uint32_t id) {
    char buf[64];
    snprintf(buf, sizeof(buf), "\\icons\\%05u.icon", id);
    return g_storeDir + buf;
}

std::string iconDir() { return g_storeDir + "\\icons"; }
std::string storeDir() { return g_storeDir; }

std::vector<ItemRecord> snapshot() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_records;
}

void requestInsert(uint32_t id) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (uint32_t v : g_pending)
        if (v == id) return;
    g_pending.push_back(id);
    logf("请求取回 id=%u（队列 %zu）", id, g_pending.size());
}

size_t pendingInsertCount() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_pending.size();
}

bool dataChanged() { return g_dataChanged != 0; }
bool refreshBusy() { return g_refreshBusy != 0; }
long refreshDone() { return g_refreshDone; }
long refreshTotal() { return g_refreshTotal; }
long refreshFailed() { return g_refreshFailedLast; }

void requestRefresh() {
    if (!g_refreshBusy) g_refreshReq = 1;
}

}  // namespace gdia
