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

inline std::string readMsvcString(const MsvcString& s) {
    if (s.size == 0) return std::string();
    if (s.size > 512) return std::string();   // 防脏数据
    const char* p = (s.size <= 15) ? s.buf : s.ptr;
    if (!p) return std::string();
    return std::string(p, s.size);
}

inline void writeMsvcString(MsvcString& dst, const std::string& v) {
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

inline void freeMsvcString(MsvcString& s) {
    if (s.cap > 15 && s.ptr) free(s.ptr);
    memset(&s, 0, sizeof(s));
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


}  // namespace gdia
