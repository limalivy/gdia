#pragma once
// 游戏 ItemReplicaInfo 的字段布局（GD 1.3.0.8 / x64）。
//
// 关键点：ItemReplicaInfo（0x190）里带 10 个 MSVC std::string（16 字节内联缓冲 +
// size + capacity，32 字节/个）。长串（所有 records/... 路径）走堆指针，所以不能
// 整块 memcpy 存盘——必须按字段读出来；回填时用自己 malloc 的 MSVC 兼容串重建。
// 布局用 static_assert 在编译期校验，改游戏版本时先改这里。
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/item.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace gdia {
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

inline std::string toUtf8(const MsvcWString& s) {
    if (s.size == 0 || s.size > 8192) return std::string();
    // MSVC std::wstring SSO 按 capacity(_Myres) 判定内联或堆指针（而非 size）：
    // 若长串被重新赋短串，cap 仍 >= 8，此时 buf[0..3] 存放的是堆指针而非字符。
    const wchar_t* p = nullptr;
    if (s.cap < 8) {
        if (s.size > 7) return std::string();
        p = s.buf;
    } else {
        p = s.ptr;
    }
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
    uint32_t var1;       // 镶嵌物完成度 / 碎片数（materiaCombines，供 AddRelic 使用）
    float velocity[3];   // 实测 1.3.1.2 为 +0x164 1字节标志(构造置1) + 3B对齐 + 8B值；保留占位与历史 GSV 兼容
    uint32_t owner;
    uint32_t unknownDropData;
    uint32_t stackSize;
    // 历史兼容说明（不可私自互换偏移或位图映射）：
    // Game.dll 1.3.1.2 二进制中 Item::GetAffixRerolls 读 +0x17C、Item::GetSeedRerolls 读 +0x180，
    // 但 IAGD HookDll/Hook/GrimTypes.h 将 +0x17C 命名为 seedRerolls（落库 RerollsUsed）、+0x180 命名为 affixRerolls（落库 AffixRerollsUsed）。
    // GDIB 既有 GSV1/GSV2 存档与 IAGD->gdibHelper 导入链路均沿用同一物理偏移映射，保持字段原位可确保双边无损往返；
    // 若未来在 UI/过滤器中直接读取重铸次数语义，请以物理偏移对应的游戏 getter 语义为准。
    uint32_t seedRerolls;    // 物理偏移 +0x17C（游戏实际对应 GetAffixRerolls；沿用 IAGD 字段名以兼容既有存档与导入）
    uint32_t affixRerolls;   // 物理偏移 +0x180（游戏实际对应 GetSeedRerolls；沿用 IAGD 字段名以兼容既有存档与导入）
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

inline std::string readMsvcString(const MsvcString& s) {
    if (s.size == 0) return std::string();
    if (s.size > 512) return std::string();   // 防脏数据
    // MSVC std::string SSO 按 capacity(_Myres) 判定内联或堆指针（< 16 内联，>= 16 堆指针）。
    const char* p = nullptr;
    if (s.cap < 16) {
        if (s.size > 15) return std::string();
        p = s.buf;
    } else {
        p = s.ptr;
    }
    if (!p) return std::string();
    return std::string(p, s.size);
}

// 与 MSVC 2019/2022 STL _Allocate<16> / _Deallocate<16> 字节级等价。
// Game.dll、Engine.dll、GDIA.dll 共享动态 UCRT 堆（api-ms-win-crt-heap-l1-1-0.dll）：
// < 4096 B 直接走 malloc/free；>= 4096 B 按 32 字节对齐并在 [ptr - 8] 存放原始指针。
inline void* msvcAllocate(size_t bytes) {
    if (bytes == 0) return nullptr;
    if (bytes >= 0x1000) {
        if (bytes > SIZE_MAX - 0x27) return nullptr;
        void* raw = malloc(bytes + 0x27);
        if (!raw) return nullptr;
        const uintptr_t aligned = (reinterpret_cast<uintptr_t>(raw) + 0x27u) & ~uintptr_t(0x1Fu);
        *reinterpret_cast<void**>(aligned - sizeof(void*)) = raw;
        return reinterpret_cast<void*>(aligned);
    }
    return malloc(bytes);
}

inline void msvcDeallocate(void* ptr, size_t bytes) {
    if (!ptr) return;
    if (bytes >= 0x1000) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        if ((addr & 0x1Fu) != 0) return;   // 非法对齐，宁可跳过也不破坏堆
        void* raw = *reinterpret_cast<void* const*>(addr - sizeof(void*));
        const uintptr_t rawAddr = reinterpret_cast<uintptr_t>(raw);
        if (!raw || rawAddr >= addr) return;
        const uintptr_t delta = addr - rawAddr;
        if (delta < sizeof(void*) || delta > 0x27u) return;
        free(raw);
        return;
    }
    free(ptr);
}

inline void initMsvcString(MsvcString& dst) {
    memset(&dst, 0, sizeof(dst));
    dst.cap = 15;
}

inline void initReplica(Replica& rep) {
    memset(&rep, 0, sizeof(rep));
    initMsvcString(rep.baseRecord);
    initMsvcString(rep.prefixRecord);
    initMsvcString(rep.suffixRecord);
    initMsvcString(rep.modifierRecord);
    initMsvcString(rep.materiaRecord);
    initMsvcString(rep.relicBonus);
    initMsvcString(rep.enchantmentRecord);
    initMsvcString(rep.transmuteRecord);
    initMsvcString(rep.ascendant1);
    initMsvcString(rep.ascendant2);
}

inline void writeMsvcString(MsvcString& dst, const std::string& v) {
    memset(&dst, 0, sizeof(dst));
    if (v.size() <= 15) {
        if (!v.empty()) memcpy(dst.buf, v.data(), v.size());
        dst.size = v.size();
        dst.cap = 15;
    } else {
        char* p = static_cast<char*>(msvcAllocate(v.size() + 1));
        if (!p) {
            dst.cap = 15;
            return;
        }
        memcpy(p, v.data(), v.size());
        p[v.size()] = 0;
        dst.ptr = p;
        dst.size = v.size();
        dst.cap = v.size();
    }
}

inline void freeMsvcString(MsvcString& s) {
    if (s.cap >= 16 && s.cap < (1u << 20) && s.ptr) {
        msvcDeallocate(s.ptr, s.cap + 1);
    }
    initMsvcString(s);
}

inline void freeMsvcWString(MsvcWString& s) {
    if (s.cap >= 8 && s.cap < (1u << 20) && s.ptr) {
        msvcDeallocate(s.ptr, (s.cap + 1) * sizeof(wchar_t));
    }
    memset(&s, 0, sizeof(s));
    s.cap = 7;
}

inline void freeReplica(Replica& rep) {
    freeMsvcString(rep.baseRecord);
    freeMsvcString(rep.prefixRecord);
    freeMsvcString(rep.suffixRecord);
    freeMsvcString(rep.modifierRecord);
    freeMsvcString(rep.materiaRecord);
    freeMsvcString(rep.relicBonus);
    freeMsvcString(rep.enchantmentRecord);
    freeMsvcString(rep.transmuteRecord);
    freeMsvcString(rep.ascendant1);
    freeMsvcString(rep.ascendant2);
}

// 从 ItemRecord 重建 ItemReplicaInfo：按游戏 ItemEquipment::InitializeItem 实际读取的字段回填，
// id 留 0、stackSize 强制 1（游戏自己的构造也置 1），包含镶嵌物完成度 var1 与附魔等级 enchantmentLevel。
inline void buildItemReplica(const ItemRecord& r, Replica& rep) {
    rep = {};
    rep.id = 0;
    rep.stackSize = 1;
    rep.seed = r.seed;
    rep.seedRerolls = r.seedRerolls;
    rep.affixRerolls = r.affixRerolls;
    rep.relicSeed = r.relicSeed;
    rep.enchantmentLevel = r.enchantmentLevel;
    rep.enchantmentSeed = r.enchantmentSeed;
    rep.var1 = r.var1;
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

// mem::vector<GAME::GameTextLine>（3 指针布局，与 MSVC std::vector 一致）
struct MsvcGameTextVector {
    GameTextLineW* begin = nullptr;
    GameTextLineW* end = nullptr;
    GameTextLineW* capEnd = nullptr;
};
static_assert(sizeof(MsvcGameTextVector) == 24, "MsvcGameTextVector 应为 3 指针");

// 释放所有元素的文本缓冲并重置长度，保留外层数组供批量刷新复用。
inline void clearGameTextVector(MsvcGameTextVector& vec) {
    if (!vec.begin || !vec.end || vec.end < vec.begin) {
        vec.end = vec.begin;
        return;
    }
    const size_t n = static_cast<size_t>(vec.end - vec.begin);
    if (n <= 4096) {
        for (size_t i = 0; i < n; ++i) freeMsvcWString(vec.begin[i].text);
    }
    vec.end = vec.begin;
}

inline void freeGameTextVector(MsvcGameTextVector& vec) {
    clearGameTextVector(vec);
    if (vec.begin && vec.capEnd > vec.begin) {
        const size_t bytes = static_cast<size_t>(
            reinterpret_cast<const uint8_t*>(vec.capEnd) - reinterpret_cast<const uint8_t*>(vec.begin));
        if ((bytes % sizeof(GameTextLineW)) == 0 && bytes < (64u << 20)) {
            msvcDeallocate(vec.begin, bytes);
        }
    }
    vec = {};
}


}  // namespace gdia
