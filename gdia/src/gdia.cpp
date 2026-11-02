// GDIA 核心：符号解析、inline hook、物品捕获 / 回填、落盘。
//
// 关键点：ItemReplicaInfo（0x190）里带 std::string（MSVC 布局：16 字节内联缓冲 +
// size + capacity，32 字节/个）。长串（所有 records/... 路径）走堆指针，
// 所以不能整块 memcpy 存盘——必须把 10 个字符串单独序列化，回填时用自己分配的
// MSVC 兼容串重建结构体。布局来自 iagd 的 GrimTypes.h（GD 1.3.0.8）。
#include "gdia.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "MinHook.h"
#include "core/library.h"
#include "core/store_port.h"
#include "core/text.h"
#include "game/api.h"
#include "game/replica.h"
#include "game/symbols.h"
#include "platform/icons.h"
#include <d3d11.h>

namespace gdia {

volatile long g_panelBlockInput = 0;
volatile long g_wantPause = 0;
volatile long g_worldAlive = 0;
volatile long g_panelVisible = 0;
volatile long g_requestClosePanel = 0;
RECT g_panelRect = {0, 0, 0, 0};

volatile long g_captured = 0;
volatile long g_updateTid = 0;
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

// 跳板：MinHook 填，钩子里调原函数
static AddItemFn o_addItem = nullptr;
static AddItemDropFn o_addItemDrop = nullptr;
static UpdateFn o_update = nullptr;
static SetTransferOpenFn o_setTransferOpen = nullptr;


static bool g_inserting = false;
static void updatePauseState();   // 前置声明（实现放在 installHooks 之前）
volatile long g_stashOpen = 0;   // 共享仓库是否打开，每帧用 IsTransferOpen() 刷新
static bool g_forceTest = false;            // autotest.txt 存在时为真：忽略"仓库打开"门槛
static bool g_iconProbe = false;            // icon_probe.txt 存在时：用合成物品验证图标路径
static bool g_refreshTest = false;          // refresh_test.txt 存在时：进世界后自动触发一次重建
static bool g_refreshTestFired = false;
static bool g_autoRequested = false;
static uint64_t g_startMs = 0;


// ---------------------------------------------------------------- 符号 / 预检
// 实现在 game/symbols.cpp；gdia.h 保留这两个名字给 app 层调用。
bool resolveSymbols() { return game::resolveSymbols(); }
bool preflight() { return game::preflight(); }

// ---------------------------------------------------------------- 仓库页
static void** transferVector() {
    if (!g_engine || !game::api().getPlayerTransfer) return nullptr;
    return (void**)game::api().getPlayerTransfer(g_engine);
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

// 库存与只读快照都在 core::lib（core/library.cpp）；这里只做日志与游戏侧编排。
static void bumpDataVersion() { lib::bumpVersion(); }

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
    ensureDir(g_storeDir + "\\icons");
    icons::init(g_storeDir);

    // 装备本体（单文件、定长块、每块 CRC）+ 描述缓存（SQLite，可重建）：都由 core::lib 打开
    const lib::InitResult loaded = lib::init(g_storeDir);
    const std::string& descStamp = loaded.descStamp;

    // store_test.txt：自检 items.gsv 的追加 / 读回 / 删除（一次性，跑完自动删标记）
    if (GetFileAttributesA((g_storeDir + "\\store_test.txt").c_str()) != INVALID_FILE_ATTRIBUTES) {
        ItemRecord probe;
        probe.timeMs = GetTickCount64();
        probe.level = 84;
        probe.baseRecord = "records/items/selftest/base.dbr";
        probe.prefixRecord = "records/items/lootaffixes/prefix/selftest_a.dbr";
        probe.seed = 0x12345678u;
        probe.relicSeed = 7;
        probe.stackSize = 3;
        probe.mod = "selftest-mod";
        const uint32_t id = storeAppend(probe);
        std::vector<ItemRecord> back;
        storeLoadAll(back);
        bool same = false;
        for (const auto& x : back) {
            if (x.id == id && x.seed == probe.seed && x.relicSeed == probe.relicSeed &&
                x.stackSize == probe.stackSize && x.baseRecord == probe.baseRecord &&
                x.prefixRecord == probe.prefixRecord && x.mod == probe.mod) {
                same = true;
                break;
            }
        }
        const bool removed = storeRemove(id);
        logf("[自检] items.gsv 追加/读回/删除：id=%u 一致=%d 删除=%d", id, same ? 1 : 0,
             removed ? 1 : 0);
        DeleteFileA((g_storeDir + "\\store_test.txt").c_str());
    }

    g_startMs = GetTickCount64();
    g_forceTest =
        (GetFileAttributesA((g_storeDir + "\\autotest.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    g_iconProbe =
        (GetFileAttributesA((g_storeDir + "\\icon_probe.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
    // refresh_test.txt：进世界 6 秒后自动触发一次「刷新缓存」，用于无人值守验证
    g_refreshTest =
        (GetFileAttributesA((g_storeDir + "\\refresh_test.txt").c_str()) != INVALID_FILE_ATTRIBUTES);

    // 数据指纹：以描述缓存里记的为准，缺库/不一致都提示刷新
    g_gdRoot = gameRootDir();
    if (g_gdRoot.empty()) {
        logf("WARN 取不到游戏根目录，跳过数据指纹");
    } else {
        const std::string cur = buildDataStamp();
        g_dataStampSaved = descStamp;
        if (lib::count() == 0 || descStamp.empty()) {
            g_dataChanged = lib::count() == 0 ? 0 : 1;
            if (g_dataChanged) logf("数据指纹：描述缓存缺失，面板会提示「刷新缓存」");
        } else {
            g_dataChanged = (descStamp != cur) ? 1 : 0;
            if (g_dataChanged) {
                logf("数据指纹与描述缓存不一致：游戏数据更新过，面板会提示「刷新缓存」");
                logStampDiff(descStamp, cur);
            } else {
                logf("数据指纹：与描述缓存一致（%zu 项）", std::count(cur.begin(), cur.end(), '\n'));
            }
        }
    }

    logf("store: %s，已载入 %zu 件（本体 %s / 描述 %s），自动测试=%s", g_storeDir.c_str(),
         loaded.loaded, storePath().c_str(), descStamp.empty() ? "缺失" : "就绪",
         g_forceTest ? "开（忽略仓库打开门槛）" : "关");
}

// ---------------------------------------------------------------- 捕获

// 调游戏自己的 GetUIDisplayText —— 名称/属性/词缀都是游戏按当前语言生成的，
// 我们只负责存字符串，不做任何语言表或资源映射。
// quiet：批量重建时上千件不能每件都写日志（logf 逐行 flush，会拖慢游戏线程）。
static void fillDisplayText(void* item, ItemRecord& r, bool quiet = false) {
    if (!game::api().getMainPlayer || !g_engine) {
        if (!quiet) logf("display-text: 没有角色/引擎，跳过");
        return;
    }
    const int slot = game::displayTextSlot(item);
    if (slot < 0) {
        if (!quiet) logf("display-text: vtable 里没找到 GetUIDisplayText 槽位");
        return;
    }
    void* character = game::api().getMainPlayer(g_engine);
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
    if (game::api().getBitmapName) {
        MsvcString nm = {};
        game::api().getBitmapName(item, &nm);
        std::string s = readMsvcString(nm);
        if (!s.empty()) snprintf(texName, sizeof(texName), "%s", s.c_str());
        logf("icon: GetBitmapName=\"%s\"", texName[0] ? texName : "(空)");
    }

    void* srv = nullptr;
    if (game::api().gtGetTexture) {
        const int slot = game::bitmapSlot(item);
        if (slot >= 0) {
            typedef void* (*BitmapFn)(void*);
            void** vt = *(void***)item;
            void* gt = ((BitmapFn)vt[slot])(item);
            if (gt) {
                bool ready = game::api().gtReady ? game::api().gtReady(gt) : true;
                void* rt = game::api().gtGetTexture(gt, 0);
                srv = ready ? findSRV(rt) : nullptr;
                logf("icon: gt=%p ready=%d rt=%p srv=%p", gt, ready ? 1 : 0, rt, srv);
            } else {
                logf("icon: GetBitmap 返回空");
            }
        }
    }

    if (!srv && !texName[0]) return;
    logf("icon: 登记 id=%u（srv=%p 贴图名=\"%s\"）", itemId, srv, texName);
    icons::onCaptured(itemId, srv, texName);   // 复制/上传/落盘由 icons 模块在渲染线程做
}
static bool captureItem(void* item) {
    Replica rep = {};
    game::api().getReplica(item, &rep);

    ItemRecord r;
    r.itemId = rep.id;   // 只用于日志，不再持久化
    r.timeMs = GetTickCount64();
    r.level = game::api().getItemLevel ? game::api().getItemLevel(item) : 0;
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
    if (game::api().getBitmapName) {
        MsvcString nm = {};
        game::api().getBitmapName(item, &nm);
        r.bitmapName = readMsvcString(nm);
    }
    fillDisplayText(item, r);
    r.name = text::composeName(r);
    for (const auto& l : r.lines) {
        if (text::isNameClass(l.cls)) {
            r.name = l.text;
            break;
        }
    }

    // 本体 + 描述一起落盘（id 由存储层单调分配）；写失败就把物品让回游戏。
    // 指纹用“当前游戏数据”：这批文本就是按它生成的，两边的朝代必须一致。
    if (!lib::add(r, buildDataStamp())) {
        logf("CAPTURE 跳过：存储写入失败，物品留在仓库");
        return false;
    }
    grabIcon(item, r.id);
    InterlockedIncrement(&g_captured);
    logf("CAPTURE id=%u itemId=%u lv=%u base=%s", r.id, r.itemId, r.level, r.baseRecord.c_str());
    logf("       prefix=%s suffix=%s modifier=%s", r.prefixRecord.c_str(), r.suffixRecord.c_str(),
         r.modifierRecord.c_str());
    logf("       已写块 slot 存储=%s", storePath().c_str());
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
    if (game::api().getMainPlayer && !game::api().getMainPlayer(g_engine)) return;
    uint64_t now = GetTickCount64();
    if (now - g_lastInsertMs < 1000) return;

    uint32_t id = 0;
    if (!lib::pendingFront(id)) return;

    ItemRecord r;
    if (!lib::read(id, r)) {
        lib::pendingDrop(id);
        return;
    }

    void* sack = intakeSack();
    if (!sack) { logf("INSERT 跳过：拿不到仓库页指针"); return; }

    Replica rep = {};
    buildReplica(r, rep);

    logf("INSERT[1/4] 开始：id=%u base=%s stackSize=1", id, r.baseRecord.c_str());
    void* item = game::api().createItem(&rep);
    logf("INSERT[2/4] CreateItem -> %p", item);
    if (!item) {
        logf("INSERT 失败：CreateItem 返回空");
        lib::pendingDrop(id);
        g_lastInsertMs = now;
        return;
    }

    float pos[4] = {0, 0, 0, 0};
    bool ok = game::api().findNextPosition && game::api().findNextPosition(sack, item, pos, true);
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

    if (!lib::remove(id)) {   // 块没清掉：磁盘上这件还在，不能装作取回完成
        lib::pendingDrop(id);   // 取回已经在游戏里生效，再试会造出第二件
        logf("INSERT 警告 id=%u：items.gsv 清块失败，记录与图标保留", id);
        logf("      这件已经进了仓库，但库里还占着一块；重启后它会再出现一次，需要手动处理");
        return;
    }
    icons::onRemoved(id);   // 删 .icon + 排队释放 GPU 纹理（唯一出口）
    InterlockedIncrement(&g_returned);
    logf("INSERT ok id=%u base=%s item=%p sack=%p", id, r.baseRecord.c_str(), item, sack);
}

// ---------------------------------------------------------------- 缓存重建
// 面板「刷新缓存」：按当前游戏数据重新生成每件装备的文本（名称 + 属性行）。
// 文本只能由游戏自己生成，所以必须把物品再造一次（CreateItem + GetUIDisplayText）。
// 造出来的 Item* **不主动析构**：游戏没有导出单件销毁接口，唯一可行的是虚表第 0 槽的
// scalar deleting destructor，属于未公开的内部 ABI；万一释放方式与分配器不匹配、
// 或对象在游戏内部被登记过，代价是游戏崩溃/存档损坏，远大于这点内存。
// 代价：每件约 5.7KB（ItemEquipment，0x1650），1000 件约 5.8MB，游戏退出才归还。
// 详见 gdia/README.md「造出来的 Item* 只创建、不析构」。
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

// 重建一件：保留原 id / timeMs（选中/固定/排序都不会乱），只换文本。
// 造出来的 Item* 用完就不管了（不析构，原因见本节开头与 gdia/README.md）。
static bool refreshOne(uint32_t id) {
    ItemRecord old;
    if (!lib::read(id, old)) return true;   // 刷新期间被取回 → 跳过，不算失败

    Replica rep = {};
    buildReplica(old, rep);
    void* item = game::api().createItem(&rep);
    if (!item) {
        logf("REFRESH 失败 id=%u base=%s：CreateItem 返回空", id, old.baseRecord.c_str());
        return false;
    }
    ItemRecord nr = old;
    nr.lines.clear();
    fillDisplayText(item, nr, true);
    if (game::api().getItemLevel) nr.level = game::api().getItemLevel(item);   // level 属于描述，跟着一起刷新
    // item 不析构：释放方式不可控，宁可泄漏（每件约 5.7KB），见 gdia/README.md

    if (nr.lines.empty()) {
        logf("REFRESH 失败 id=%u base=%s：游戏没给文本", id, old.baseRecord.c_str());
        return false;
    }
    nr.name = text::composeName(nr);
    for (const auto& l : nr.lines)
        if (text::isNameClass(l.cls)) {
            nr.name = l.text;
            break;
        }
    // 文本只进内存；整库重建在 stepRefresh 收尾时统一写 items.desc.db
    lib::replaceInMemory(id, nr);
    return true;
}

static void startRefresh() {
    if (!g_refreshReq || g_refreshBusy) return;
    g_refreshReq = 0;
    if (!game::api().createItem || !game::api().getMainPlayer || !g_engine || !game::api().getMainPlayer(g_engine)) {
        logf("REFRESH 跳过：还没进世界");
        return;
    }
    if (lib::count() == 0) {
        logf("REFRESH 跳过：库里没有装备");
        return;
    }
    g_refreshIds = lib::ids();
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
    // 标题/等级/属性行都换过了：只在这里 +1，避免逐件刷新时面板每帧重算
    bumpDataVersion();
    if (g_refreshFailed == 0) {
        // 整库重建描述缓存（临时文件 + 原子替换），装备本体一个字节都不动
        const std::string cur = buildDataStamp();
        std::vector<ItemRecord> all = lib::all();
        const unsigned long long t0 = GetTickCount64();
        if (descRebuild(all, cur)) {
            g_dataStampSaved = cur;
            g_dataChanged = 0;
            logf("REFRESH 描述库重建完成（%zu 件，%llu ms）", all.size(), GetTickCount64() - t0);
        } else {
            logf("REFRESH 描述库重建失败，保持旧缓存");
        }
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
    if (!g_iconProbe || !g_engine || !game::api().createItem) return;
    bool alive = game::api().getMainPlayer && game::api().getMainPlayer(g_engine) != nullptr;
    if (alive ? g_probeTriedWorld : g_probeTriedMenu) return;
    if (alive)
        g_probeTriedWorld = true;
    else
        g_probeTriedMenu = true;
    logf("ICON 探测：引擎=%p 世界=%s（图标不需要角色，文字才需要）", g_engine, alive ? "已加载" : "未加载");

    ItemRecord r;
    {
        const std::vector<uint32_t> all = lib::ids();
        if (all.empty()) {
            logf("ICON 探测：库里没有物品，跳过");
            return;
        }
        if (!lib::read(all.front(), r)) return;
    }
    Replica rep = {};
    buildReplica(r, rep);
    void* item = game::api().createItem(&rep);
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
        InterlockedExchange(&g_updateTid, (long)GetCurrentThreadId());
        logf("Update 钩子生效（engine=%p 仓库页数=%zu 线程=%ld）", engine, transferSackCount(),
             (long)g_updateTid);
    }
    // 仓库是否打开：用游戏自己的查询（权威），每帧刷新
    if (game::api().isTransferOpen) {
        const long open = game::api().isTransferOpen(engine) ? 1 : 0;
        if (open != g_stashOpen) {
            g_stashOpen = open;
            logf("共享仓库%s → 面板%s", open ? "已打开" : "已关闭", open ? "不可用" : "可用");
        }
    }

    // 世界是否已加载（选人/主菜单为 0）——面板只在世界里可用。
    // 加载过程中 GetMainPlayer 会短暂非空，必须防抖，否则会在加载中途暂停、把加载卡住。
    if (game::api().getMainPlayer) {
        static int aliveFrames = 0;
        static int deadFrames = 0;
        if (game::api().getMainPlayer(engine)) {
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
        const std::vector<uint32_t> all = lib::ids();
        if (!all.empty()) {
            const uint32_t firstId = all.front();
            logf("[自动测试] 直接请求取回 id=%u（不经过面板点击）", firstId);
            lib::enqueueInsert(firstId);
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
// 函数地址在 kSymbols 里统一解析，这里只留状态
static bool g_pausedByUs = false;

// ---- 音频：SoundManager 是成员函数，先钩每帧调用的 Update 拿到实例
static SoundUpdateFn o_soundUpdate = nullptr;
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
        if (!g_audioPausedByUs && game::api().soundPause) {
            game::api().soundPause(g_soundManager);
            g_audioPausedByUs = true;
            logf("面板打开 → 已暂停音频");
        }
    } else {
        if (g_audioPausedByUs) {
            if (o_soundUnPause)
                o_soundUnPause(g_soundManager);
            else if (game::api().soundUnPause)
                game::api().soundUnPause(g_soundManager);
            g_audioPausedByUs = false;
            logf("面板关闭 → 恢复音频");
        }
    }
}

// 面板打开期间，任何来源（切出切回、菜单、其它逻辑）对 UnpauseGameTime 的调用都吞掉
static UnpauseGameTimeFn o_unpauseGameTime = nullptr;
static void hkUnpauseGameTime();

static void updatePauseState() {
    if (!game::api().pauseGameTime || !game::api().unpauseGameTime) return;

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
        if (game::api().getMainPlayer && g_engine && !game::api().getMainPlayer(g_engine)) return;  // 没世界不碰
        if (game::api().isGameTimePaused && game::api().isGameTimePaused()) return;                // 已经暂停
        // 面板开着但世界没暂停 —— 不管是被谁恢复的，一律重新暂停（自愈）
        game::api().pauseGameTime();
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
            game::api().unpauseGameTime();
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
    // 函数地址已经由 resolveSymbols() 按 kSymbols 填好，这里只负责装钩子
    logf("暂停接口: pause=%p unpause=%p isPaused=%p", (void*)game::api().pauseGameTime,
         (void*)game::api().unpauseGameTime, (void*)game::api().isGameTimePaused);
    logf("音频接口: update=%p pause=%p unpause=%p", game::api().soundUpdate, (void*)game::api().soundPause,
         (void*)game::api().soundUnPause);
    if (!game::api().pauseGameTime) logf("WARN 找不到 Engine.dll，暂停功能不可用");

    if (!GetModuleHandleA("Game.dll")) return false;
    if (MH_Initialize() != MH_OK) {
        logf("FATAL MinHook 初始化失败");
        return false;
    }
    if (!game::api().addItem || !game::api().update) {
        logf("FATAL 钩子目标为空（AddItem=%p Update=%p）", (void*)game::api().addItem, (void*)game::api().update);
        return false;
    }

    MH_STATUS s1 = MH_CreateHook((void*)game::api().addItem, (LPVOID)hkAddItem, (LPVOID*)&o_addItem);
    MH_STATUS s2 = MH_CreateHook((void*)game::api().update, (LPVOID)hkUpdate, (LPVOID*)&o_update);
    logf("MH_CreateHook AddItem=%d Update=%d", (int)s1, (int)s2);
    if (s1 != MH_OK || s2 != MH_OK) return false;
    MH_STATUS s4 = (game::api().addItemDrop)
                       ? MH_CreateHook((void*)game::api().addItemDrop, (LPVOID)hkAddItemDrop,
                                       (LPVOID*)&o_addItemDrop)
                       : MH_ERROR_NOT_EXECUTABLE;
    // 面板打开期间禁止任何"恢复世界时间"的调用（切出切回等路径）
    if (game::api().unpauseGameTime) {
        if (MH_CreateHook((void*)game::api().unpauseGameTime, (LPVOID)hkUnpauseGameTime,
                          (LPVOID*)&o_unpauseGameTime) == MH_OK) {
            MH_EnableHook((void*)game::api().unpauseGameTime);
            logf("已挂钩 UnpauseGameTime（面板打开期间禁止恢复世界时间）");
        } else {
            logf("WARN UnpauseGameTime 挂钩失败");
        }
    }
    if (game::api().soundUpdate && MH_CreateHook(game::api().soundUpdate, (LPVOID)hkSoundUpdate, (LPVOID*)&o_soundUpdate) == MH_OK) {
        MH_EnableHook(game::api().soundUpdate);
        logf("已挂钩 SoundManager::Update（用于取音频实例）");
    }
    if (game::api().soundUnPause &&
        MH_CreateHook((void*)game::api().soundUnPause, (LPVOID)hkSoundUnPause, (LPVOID*)&o_soundUnPause) == MH_OK) {
        MH_EnableHook((void*)game::api().soundUnPause);
        logf("已挂钩 SoundManager::UnPause（面板打开期间禁止恢复音频）");
    }

    MH_STATUS s3 = (game::api().setTransferOpen)
                       ? MH_CreateHook((void*)game::api().setTransferOpen, (LPVOID)hkSetTransferOpen,
                                       (LPVOID*)&o_setTransferOpen)
                       : MH_ERROR_NOT_EXECUTABLE;
    if (game::api().peekMessageA &&
        MH_CreateHook((void*)game::api().peekMessageA, (LPVOID)hkPeekMessageA, (LPVOID*)&o_peekMessageA) == MH_OK) {
        MH_EnableHook((void*)game::api().peekMessageA);
        logf("已挂钩 PeekMessageA（队列层拦截面板鼠标消息）");
    } else {
        logf("WARN PeekMessageA 挂钩失败");
    }
    if (game::api().getAsyncKeyState &&
        MH_CreateHook((void*)game::api().getAsyncKeyState, (LPVOID)hkGetAsyncKeyState,
                      (LPVOID*)&o_getAsyncKeyState) == MH_OK) {
        MH_EnableHook((void*)game::api().getAsyncKeyState);
        logf("已挂钩 GetAsyncKeyState（面板挡住时屏蔽鼠标按键）");
    } else {
        logf("WARN GetAsyncKeyState 挂钩失败");
    }
    MH_STATUS e1 = MH_EnableHook((void*)game::api().addItem);
    MH_STATUS e2 = MH_EnableHook((void*)game::api().update);
    MH_STATUS e3 = (s3 == MH_OK) ? MH_EnableHook((void*)game::api().setTransferOpen) : s3;
    MH_STATUS e4 = (s4 == MH_OK) ? MH_EnableHook((void*)game::api().addItemDrop) : s4;
    logf("MH_EnableHook AddItem=%d AddItemDrop=%d Update=%d SetTransferOpen=%d", (int)e1, (int)e4,
         (int)e2, (int)e3);
    return e1 == MH_OK && e2 == MH_OK;
}

// ---------------------------------------------------------------- 面板接口
std::string storeDir() { return g_storeDir; }

std::vector<ItemRecord> snapshot() { return lib::all(); }

uint64_t dataVersion() { return lib::version(); }

std::shared_ptr<const std::vector<ItemRecord>> snapshotShared(uint64_t* version) {
    return lib::snapshot(version);
}

void requestInsert(uint32_t id) {
    if (lib::pendingContains(id)) return;
    lib::enqueueInsert(id);
    logf("请求取回 id=%u（队列 %zu）", id, lib::pendingCount());
}

size_t pendingInsertCount() { return lib::pendingCount(); }

bool dataChanged() { return g_dataChanged != 0; }
bool refreshBusy() { return g_refreshBusy != 0; }
long refreshDone() { return g_refreshDone; }
long refreshTotal() { return g_refreshTotal; }
long refreshFailed() { return g_refreshFailedLast; }

void requestRefresh() {
    if (!g_refreshBusy) g_refreshReq = 1;
}

}  // namespace gdia
