// 符号表 + 预检 + ItemEquipment 主虚表初始化定位（Vault-Only 极简零偏移版）。
// 共 26 个符号（25 游戏/引擎 + 1 user32），零内部偏移、零栈命令对象 ABI、零 PE 指纹强阻断；
// GetUIDisplayText、ObjectManager、地面拾取、地面装备过滤均为独立可降级能力。
#include "game/symbols.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstring>

#include "game/abi/version_spec.h"
#include "game/api.h"
#include "platform/log.h"

namespace gdia {
namespace game {
namespace {

std::atomic<int> g_displayTextSlot{-1};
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
// 共 26 项（25 游戏/引擎 + 1 user32），零游戏内部成员偏移、零栈命令对象 ABI、不暂停游戏世界时间。
static const SymDef kSymbols[] = {
    // ---- 核心捕获 / 取回（11 项必需 + 2 项可选只读）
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
    {"Game.dll", "?IsHardcore@Player@GAME@@QEBA_NXZ", 0, true, (void**)&api().isHardcore},
    {"Game.dll", "?IsSoulbound@Item@GAME@@QEBA?B_NXZ", 0, true, (void**)&api().isSoulbound},
    {"Game.dll", "?GetItemLevel@Item@GAME@@QEBAIXZ", 0, false, (void**)&api().getItemLevel},
    {"Game.dll", "?GetCloudStorage@GameEngine@GAME@@QEBA_NXZ", 0, false, (void**)&api().getCloudStorage},

    // ---- 核心钩子目标（AddItem 两个重载 + 每帧 Update）
    {"Game.dll", "?AddItem@InventorySack@GAME@@QEAA_NAEBVVec2@2@PEAVItem@2@_N@Z",
     0, true, (void**)&api().addItem},
    {"Game.dll", "?AddItem@InventorySack@GAME@@QEAA_NPEAVItem@2@_N1@Z",
     0, true, (void**)&api().addItemDrop},
    {"Game.dll", "?Update@GameEngine@GAME@@QEAAXH@Z", 0, true, (void**)&api().update},

    // ---- 主虚表锚点（可选降级：缺失或槽位变化时不阻断核心仓库启动）
    {"Game.dll", "??_7ItemEquipment@GAME@@6BObject@1@@", 0, false,
     (void**)&api().vtableItemEquipment, true},
    {"Game.dll",
     "?GetUIDisplayText@ItemEquipment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z",
     0, false, (void**)&api().itemEquipDisplayText},

    // ---- Mod 身份与单人地面拾取（2 钩子进包前直存，零栈命令对象 ABI）
    {"Engine.dll", "?gEngine@GAME@@3PEAVEngine@1@EA", 0, false, (void**)&api().engineInstance, true},
    {"Engine.dll", "?GetGameInfo@Engine@GAME@@QEAAPEAVGameInfo@2@XZ", 0, false, (void**)&api().getGameInfo},
    {"Engine.dll",
     "?GetModName@GameInfo@GAME@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ",
     0, false, (void**)&api().getModName},
    {"Engine.dll", "?GetIsSinglePlayer@GameInfo@GAME@@QEBA_NXZ", 0, false, (void**)&api().isSinglePlayer},
    {"Game.dll", "?Execute@CharPickUpConfigCmd@GAME@@UEAAXXZ", 0, false, (void**)&api().executePickup},
    {"Game.dll", "?GiveItemToCharacter@Player@GAME@@UEAAXPEAVItem@2@_N1@Z",
     0, false, (void**)&api().giveItemToCharacter},

    // ---- Engine.dll：ObjectManager 托管生命周期（仅 2 符号，依赖引擎自身每帧清理队列）
    {"Engine.dll", "?Get@?$Singleton@VObjectManager@GAME@@@GAME@@SAPEAVObjectManager@2@XZ", 0, false,
     (void**)&api().getObjectManager},
    {"Engine.dll", "?DestroyObjectEx@ObjectManager@GAME@@QEAAXPEAVObject@2@PEBDH@Z", 0, false,
     (void**)&api().destroyObjectEx},

    // ---- 有限功能地面装备过滤（仅 2 符号，可选降级，缺失时仅停用过滤不影响核心仓库）
    {"Engine.dll", "?GetObjectId@Object@GAME@@QEBAIXZ", 0, false, (void**)&api().getObjectId},
    {"Game.dll", "?PassLootFilter@Item@GAME@@QEBA_NW4ItemIgnore@InGameUIActorCapture@2@@Z", 0, false,
     (void**)&api().passLootFilter},

    // ---- 输入：与游戏版本无关，但需确认可挂钩
    {"user32.dll", "PeekMessageA", 0, true, (void**)&api().peekMessageA},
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
void setDisplayTextSlotForTest(int slot) { g_displayTextSlot.store(slot, std::memory_order_release); }

bool groundPickupSymbolsReady() {
    const auto& a = api();
    return a.isSoulbound && a.engineInstance && a.getGameInfo && a.isSinglePlayer &&
           a.executePickup && a.giveItemToCharacter && a.getObjectManager && a.destroyObjectEx;
}

bool lootFilterSymbolsReady() {
    const auto& a = api();
    return a.getObjectId && a.passLootFilter && a.getReplica && a.isSoulbound;
}

uint32_t capabilities() {
    const auto& a = api();
    uint32_t caps = abi::CapNone;
    if (a.getReplica && a.createItem && a.getPlayerTransfer && a.isTransferOpen &&
        a.findNextPosition && a.getMainPlayer && a.isHardcore && a.isSoulbound &&
        a.addItem && a.addItemDrop && a.update) {
        caps |= abi::CapCoreVault;
    }
    if (displayTextSlot() >= 0) caps |= abi::CapDisplayText;
    if (a.getObjectManager && a.destroyObjectEx) caps |= abi::CapObjectLifecycle;
    if (groundPickupSymbolsReady()) caps |= abi::CapGroundPickup;
    if (lootFilterSymbolsReady()) caps |= abi::CapLootFilter;
    caps &= ~g_disabledCapsForTest.load(std::memory_order_acquire);
    return caps;
}

bool hasCapability(uint32_t capMask) {
    return (capabilities() & capMask) == capMask;
}

void setDisabledCapabilitiesForTest(uint32_t mask) {
    g_disabledCapsForTest.store(mask, std::memory_order_release);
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
    const auto& a = api();
    if (a.vtableItemEquipment && a.itemEquipDisplayText &&
        vtableRangeReadable(game, a.vtableItemEquipment, abi::GameLayout::kItemVtableProbeMax)) {
        dtSlot = findUniqueSlotInVtable(a.vtableItemEquipment, abi::GameLayout::kItemVtableProbeMax,
                                        reinterpret_cast<const void*>(a.itemEquipDisplayText));
    }
    g_displayTextSlot.store(dtSlot, std::memory_order_release);

    logf("vtable-anchor: ItemEquipment=%p displayTextSlot=%d（%s）",
         (void*)a.vtableItemEquipment, dtSlot, dtSlot >= 0 ? "就绪" : "缺失，降级跳过描述生成");
    logf("symbols ok: replica=%p create=%p transfer=%p caps=0x%02X", (void*)a.getReplica,
         (void*)a.createItem, (void*)a.getPlayerTransfer, capabilities());
    logf("object-manager: get=%p destroy=%p（%s）",
         (void*)a.getObjectManager, (void*)a.destroyObjectEx,
         (a.getObjectManager && a.destroyObjectEx) ? "托管回收就绪" : "符号缺失，降级禁用临时造物与地面拾取");
    return a.getReplica && a.createItem && a.getPlayerTransfer;
}

bool preflight() {
    int fails = 0;
    int optionalMissing = 0;

    // 1) 模块加载诊断（仅记录当前 Game.dll / Engine.dll 大小与时间戳，不按 PE 指纹强阻断）
    for (const char* modName : {"Game.dll", "Engine.dll"}) {
        unsigned long long size = 0;
        DWORD stamp = 0;
        if (!readPeStamp(GetModuleHandleA(modName), &size, &stamp)) {
            logf("预检失败：读不到 %s", modName);
            ++fails;
        } else {
            logf("模块信息：%s size=%llu stamp=0x%08lX", modName, size, (unsigned long)stamp);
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

    // 3) ItemEquipment 主虚表槽位诊断（可选降级，不阻断核心仓库启动）
    HMODULE game = GetModuleHandleA("Game.dll");
    void** vt = game ? reinterpret_cast<void**>(GetProcAddress(game, "??_7ItemEquipment@GAME@@6BObject@1@@"))
                     : nullptr;
    void* dtFn = game ? reinterpret_cast<void*>(GetProcAddress(
                            game,
                            "?GetUIDisplayText@ItemEquipment@GAME@@UEBAXPEBVCharacter@2@AEAV?$vector@UGameTextLine@GAME@@@mem@@_N@Z"))
                      : nullptr;
    if (!vt || !dtFn || !vtableRangeReadable(game, vt, abi::GameLayout::kItemVtableProbeMax) ||
        findUniqueSlotInVtable(vt, abi::GameLayout::kItemVtableProbeMax, dtFn) < 0) {
        logf("WARN ItemEquipment 主虚表未唯一定位 GetUIDisplayText，将以无描述刷新降级模式启动");
    }

    if (fails) {
        logf("预检失败 %d 项（可选缺失 %d）→ 不装钩子、不建 overlay，游戏不受影响", fails, optionalMissing);
        return false;
    }
    logf("预检通过：必需符号齐全，可选缺失 %d（极简零偏移模式）", optionalMissing);
    return true;
}

const SymDef* symbolTable(size_t* countOut) {
    if (countOut) *countOut = sizeof(kSymbols) / sizeof(kSymbols[0]);
    return kSymbols;
}

}  // namespace game
}  // namespace gdia
