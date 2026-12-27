#pragma once
// MSVC x64 STL 与 Grim Dawn 共享值类型 ABI 封装：
// 集中管理 MsvcString / MsvcWString / MsvcVectorView / Replica / GuardedReplica / GameTextLineW。
// 关键约束：
// 1. SSO 必须严格按 capacity（< 16 / < 8）而非 size 判定；
// 2. 跨模块分配/释放必须遵循 MSVC _Allocate<16> 的 4096 字节对齐规则；
// 3. 读写字符串与构建 Replica 必须返回显式成功标志，绝不把损坏布局或分配失败静默当成合法空串（G07）。

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/item.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace gdia {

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

struct MsvcWString {   // MSVC std::wstring = 32 字节（8 个 wchar_t 内联缓冲）
    union {
        wchar_t buf[8];
        wchar_t* ptr;
    };
    size_t size;
    size_t cap;
};
static_assert(sizeof(MsvcWString) == 32, "MSVC std::wstring 应为 32 字节");

// mem::vector<T> 通用 3 指针只读视图（与 MSVC std::vector 布局一致）
template <typename T>
struct MsvcVectorView {
    T* begin = nullptr;
    T* end = nullptr;
    T* capEnd = nullptr;

    bool empty() const { return !begin || !end || end == begin; }

    bool valid(size_t maxCount, size_t& outCount) const {
        outCount = 0;
        if (!begin && !end) return true;
        if (!begin || !end || end < begin) return false;
        if (capEnd && capEnd < end) return false;
        const auto byteSpan = static_cast<size_t>(
            reinterpret_cast<const uint8_t*>(end) - reinterpret_cast<const uint8_t*>(begin));
        if ((byteSpan % sizeof(T)) != 0) return false;
        const size_t n = byteSpan / sizeof(T);
        if (n > maxCount) return false;
        outCount = n;
        return true;
    }
};
static_assert(sizeof(MsvcVectorView<void*>) == 24, "MsvcVectorView 应为 3 指针");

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
static_assert(offsetof(GameTextLineW, needsProcessing) == 0x28, "GameTextLine.needsProcessing 偏移");
static_assert(offsetof(GameTextLineW, leadingIcon) == 48, "GameTextLine.leadingIcon 偏移");
static_assert(offsetof(GameTextLineW, iconScale) == 0x38, "GameTextLine.iconScale 偏移");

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
    // operator= 在 +0x164 复制一个标志，在 +0x168 复制 8 字节。按原始字节保留运行态数据。
    uint8_t runtimeData[12];
    uint32_t owner;
    uint32_t unknownDropData;
    uint32_t stackSize;
    // 原生字段按 Item 的 getter 命名。历史 GSV / IAGD 字段名与游戏相反，读写时保留原有物理映射。
    uint32_t gameAffixRerolls;
    uint32_t gameSeedRerolls;
    uint32_t unknownFoa1;
    uint32_t unknownFoa2;
};
#pragma pack(pop)

static_assert(sizeof(Replica) == 0x190, "ItemReplicaInfo 布局必须等于 0x190");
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
static_assert(offsetof(Replica, enchantmentSeed) == 0x0FC, "offset enchantmentSeed");
static_assert(offsetof(Replica, transmuteRecord) == 0x100, "offset transmuteRecord");
static_assert(offsetof(Replica, ascendant1) == 0x120, "offset ascendant1");
static_assert(offsetof(Replica, ascendant2) == 0x140, "offset ascendant2");
static_assert(offsetof(Replica, var1) == 0x160, "offset var1");
static_assert(offsetof(Replica, runtimeData) == 0x164, "offset runtimeData");
static_assert(sizeof(Replica::runtimeData) == 12, "sizeof runtimeData");
static_assert(offsetof(Replica, owner) == 0x170, "offset owner");
static_assert(offsetof(Replica, unknownDropData) == 0x174, "offset unknownDropData");
static_assert(offsetof(Replica, stackSize) == 0x178, "offset stackSize");
static_assert(offsetof(Replica, gameAffixRerolls) == 0x17C, "offset gameAffixRerolls");
static_assert(offsetof(Replica, gameSeedRerolls) == 0x180, "offset gameSeedRerolls");
static_assert(offsetof(Replica, unknownFoa1) == 0x184, "offset unknownFoa1");
static_assert(offsetof(Replica, unknownFoa2) == 0x188, "offset unknownFoa2");

// 与 MSVC 2019/2022 STL _Allocate<16> / _Deallocate<16> 字节级等价（共享动态 UCRT 堆）。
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

// 读/释放来自游戏的跨模块指针前先校验内存页可读，防止大版本中间插字段把整数误作堆指针解引用/free 导致崩溃。
inline bool isReadableMemoryRange(const void* ptr, size_t bytes) {
    if (!ptr || bytes == 0) return false;
    uintptr_t cur = reinterpret_cast<uintptr_t>(ptr);
    if (cur < 0x10000u) return false;  // 拦截空指针偏移或小整数误解释为指针
    size_t remaining = bytes;
    while (remaining > 0) {
        MEMORY_BASIC_INFORMATION mbi = {};
        if (!VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi))) return false;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
        const DWORD prot = mbi.Protect & 0xFFu;
        const bool readable = (prot == PAGE_READONLY || prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
                               prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE ||
                               prot == PAGE_EXECUTE_WRITECOPY);
        if (!readable) return false;
        const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regionEnd <= cur) return false;
        const size_t avail = static_cast<size_t>(regionEnd - cur);
        if (avail >= remaining) return true;
        cur = regionEnd;
        remaining -= avail;
    }
    return true;
}

inline void msvcDeallocate(void* ptr, size_t bytes) {
    if (!ptr) return;
    if (bytes >= 0x1000) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
        if ((addr & 0x1Fu) != 0 || addr < 0x10000u + sizeof(void*)) return;
        const void* metaPtr = reinterpret_cast<const void*>(addr - sizeof(void*));
        if (!isReadableMemoryRange(metaPtr, sizeof(void*))) return;
        void* raw = *reinterpret_cast<void* const*>(metaPtr);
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

// 严格读取 MSVC std::string：区分“合法空串（true, empty）”与“布局损坏/超长/不可读堆指针（false）”
inline bool tryReadMsvcString(const MsvcString& s, std::string& out, size_t maxLen = 16384) {
    out.clear();
    if (s.size > maxLen) return false;
    if (s.cap < 16) {
        if (s.size > 15 || s.size > s.cap) return false;
        if (s.size > 0) out.assign(s.buf, s.size);
        return true;
    }
    if (s.size > s.cap || s.cap >= (1u << 20)) return false;
    if (s.size == 0) return true;
    if (!s.ptr || !isReadableMemoryRange(s.ptr, s.size)) return false;
    out.assign(s.ptr, s.size);
    return true;
}

inline std::string readMsvcString(const MsvcString& s) {
    std::string out;
    return tryReadMsvcString(s, out) ? out : std::string();
}

// 轻量校验 MSVC std::wstring 结构布局是否可信（用于释放前验证尾部超限行，不做编码转换）
inline bool isValidMsvcWStringLayout(const MsvcWString& s, size_t maxLen = 8192) {
    if (s.size > maxLen) return false;
    if (s.cap < 8) return s.size <= 7 && s.size <= s.cap;
    if (s.size > s.cap || s.cap >= (1u << 20)) return false;
    if (s.size == 0) return true;
    return s.ptr && isReadableMemoryRange(s.ptr, s.size * sizeof(wchar_t));
}

// 严格读取 MSVC std::wstring（UTF-16 → UTF-8）：校验 SSO/堆指针页可读性，拦截 GameTextLine 布局错位
inline bool tryReadMsvcWString(const MsvcWString& s, std::string& out, size_t maxLen = 8192) {
    out.clear();
    if (s.size > maxLen) return false;
    const wchar_t* p = nullptr;
    if (s.cap < 8) {
        if (s.size > 7 || s.size > s.cap) return false;
        if (s.size == 0) return true;
        p = s.buf;
    } else {
        if (s.size > s.cap || s.cap >= (1u << 20)) return false;
        if (s.size == 0) return true;
        if (!s.ptr || !isReadableMemoryRange(s.ptr, s.size * sizeof(wchar_t))) return false;
        p = s.ptr;
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, p, static_cast<int>(s.size), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return false;
    out.resize(static_cast<size_t>(n));
    WideCharToMultiByte(CP_UTF8, 0, p, static_cast<int>(s.size), &out[0], n, nullptr, nullptr);
    return true;
}

inline std::string toUtf8(const MsvcWString& s) {
    std::string out;
    return tryReadMsvcWString(s, out) ? out : std::string();
}

// 严格写入 MSVC std::string：分配失败或超限时返回 false，避免静默丢词缀（G07）
inline bool tryWriteMsvcString(MsvcString& dst, const std::string& v, size_t maxLen = 16384) {
    initMsvcString(dst);
    if (v.size() > maxLen) return false;
    if (v.size() <= 15) {
        if (!v.empty()) memcpy(dst.buf, v.data(), v.size());
        dst.size = v.size();
        dst.cap = 15;
        return true;
    }
    char* p = static_cast<char*>(msvcAllocate(v.size() + 1));
    if (!p) return false;
    memcpy(p, v.data(), v.size());
    p[v.size()] = 0;
    dst.ptr = p;
    dst.size = v.size();
    dst.cap = v.size();
    return true;
}

inline void writeMsvcString(MsvcString& dst, const std::string& v) {
    (void)tryWriteMsvcString(dst, v);
}

inline void freeMsvcString(MsvcString& s) {
    if (s.cap >= 16 && s.cap < (1u << 20) && s.ptr && isReadableMemoryRange(s.ptr, 1)) {
        msvcDeallocate(s.ptr, s.cap + 1);
    }
    initMsvcString(s);
}

inline void freeMsvcWString(MsvcWString& s) {
    if (s.cap >= 8 && s.cap < (1u << 20) && s.ptr && isReadableMemoryRange(s.ptr, sizeof(wchar_t))) {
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

// 严格构建 ItemReplicaInfo：任一身份字符串写入失败即全量释放并返回 false（G07）。
inline bool tryBuildItemReplica(const ItemRecord& r, Replica& rep) {
    initReplica(rep);
    if (r.baseRecord.empty()) return false;
    rep.id = 0;
    rep.stackSize = 1;
    rep.seed = r.seed;
    rep.gameAffixRerolls = r.seedRerolls;
    rep.gameSeedRerolls = r.affixRerolls;
    rep.relicSeed = r.relicSeed;
    rep.enchantmentLevel = r.enchantmentLevel;
    rep.enchantmentSeed = r.enchantmentSeed;
    rep.var1 = r.var1;
    const bool ok =
        tryWriteMsvcString(rep.baseRecord, r.baseRecord) &&
        tryWriteMsvcString(rep.prefixRecord, r.prefixRecord) &&
        tryWriteMsvcString(rep.suffixRecord, r.suffixRecord) &&
        tryWriteMsvcString(rep.modifierRecord, r.modifierRecord) &&
        tryWriteMsvcString(rep.materiaRecord, r.materiaRecord) &&
        tryWriteMsvcString(rep.relicBonus, r.relicBonus) &&
        tryWriteMsvcString(rep.enchantmentRecord, r.enchantmentRecord) &&
        tryWriteMsvcString(rep.transmuteRecord, r.transmuteRecord) &&
        tryWriteMsvcString(rep.ascendant1, r.ascendant1) &&
        tryWriteMsvcString(rep.ascendant2, r.ascendant2);
    if (!ok) freeReplica(rep);
    return ok;
}

struct ScopedReplica {
    Replica rep;
    ScopedReplica() { initReplica(rep); }
    ~ScopedReplica() { freeReplica(rep); }
    ScopedReplica(const ScopedReplica&) = delete;
    ScopedReplica& operator=(const ScopedReplica&) = delete;
};

// 带尾部 128 字节哨兵的栈副本：不依赖 PE 指纹强阻断时，若未来大资料片扩容 ItemReplicaInfo
// （即使一次新增多个 std::string 成员），GetItemReplicaInfo 越界写入也会立即被哨兵拦截而不破坏调用栈。
struct GuardedReplica {
    static constexpr size_t kCanaryWords = 16;  // 16 * 8 = 128 字节保护区
    static constexpr uint64_t kCanarySeed = 0x474449425F524550ULL;
    static constexpr uint64_t kCanaryStep = 0x9E3779B97F4A7C15ULL;

    Replica rep;
    uint64_t canary[kCanaryWords];
    bool armed = true;

    static constexpr uint64_t canaryWord(size_t i) {
        return kCanarySeed ^ (static_cast<uint64_t>(i + 1) * kCanaryStep);
    }

    GuardedReplica() {
        initReplica(rep);
        for (size_t i = 0; i < kCanaryWords; ++i) canary[i] = canaryWord(i);
    }
    // 布局/哨兵校验失败时由调用方 disarm() 解除释放，宁可泄漏少量异常内存也绝不按旧布局误 free（R03）
    void disarm() { armed = false; }
    ~GuardedReplica() {
        if (armed) freeReplica(rep);
    }
    bool canaryIntact() const {
        for (size_t i = 0; i < kCanaryWords; ++i) {
            if (canary[i] != canaryWord(i)) return false;
        }
        return true;
    }
    GuardedReplica(const GuardedReplica&) = delete;
    GuardedReplica& operator=(const GuardedReplica&) = delete;
};
static_assert(offsetof(GuardedReplica, rep) == 0, "GuardedReplica::rep 必须位于偏移 0");
static_assert(offsetof(GuardedReplica, canary) == sizeof(Replica), "哨兵必须紧贴 Replica 尾部");
static_assert(sizeof(GuardedReplica::canary) == 128, "GuardedReplica 尾部保护区应为 128 字节");

using MsvcGameTextVector = MsvcVectorView<GameTextLineW>;

inline void clearGameTextVector(MsvcGameTextVector& vec) {
    size_t n = 0;
    if (!vec.valid(4096, n)) {
        vec.end = vec.begin;
        return;
    }
    for (size_t i = 0; i < n; ++i) freeMsvcWString(vec.begin[i].text);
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
