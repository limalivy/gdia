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
    // 输入端 128 字节全零安全尾区：若未来 CreateItem 越界读取扩容字段，
    // 任意对齐位置的标量读到 0，任意 std::string 读到 size=0, cap=0 (<16 合法空 SSO)，避免解引用未初始化栈内存。
    uint8_t safeInputTail[128] = {};
    ScopedReplica() { initReplica(rep); }
    ~ScopedReplica() { freeReplica(rep); }
    ScopedReplica(const ScopedReplica&) = delete;
    ScopedReplica& operator=(const ScopedReplica&) = delete;
};
static_assert(offsetof(ScopedReplica, rep) == 0, "ScopedReplica::rep 必须位于偏移 0");
static_assert(offsetof(ScopedReplica, safeInputTail) == sizeof(Replica), "输入端安全尾区必须紧贴 Replica");
static_assert(sizeof(ScopedReplica::safeInputTail) == 128, "输入端安全尾区应为 128 字节");

// 带尾部 128 字节平移不变 SSO 保护区的栈副本：不依赖 PE 指纹强阻断时，若未来大资料片扩容 ItemReplicaInfo
// （无论尾部新增标量、std::string，还是“先加 8/16/24B 标量再加 std::string”的混合扩容），
// 每 8 字节均填为 0x000000000000000F（15），使 [0x190..0x1F0] 任意 8 字节对齐窗口都构成合法 MSVC SSO 短串
// （size=15, cap=15 < 16, buf[15]==0），std::string::assign 绝不解引用野指针；
// 同时写入空串 ""、长串或标量 0 都会改写 0x0F 字节而被 100% 检出。
struct GuardedReplica {
    static constexpr size_t kCanaryWords = 16;          // 16 * 8 = 128 字节保护区
    static constexpr uint64_t kCanarySsoWord = 15ULL;   // 平移不变 SSO 哨兵字（cap=15, size=15, buf[0]=0x0F）

    Replica rep;
    uint64_t canary[kCanaryWords];
    bool armed = true;

    GuardedReplica() {
        initReplica(rep);
        for (size_t i = 0; i < kCanaryWords; ++i) canary[i] = kCanarySsoWord;
    }

    // 仅涂抹 Replica 尾部纯标量区（+0x160..+0x18F），严禁触碰前 10 个 MsvcString 槽位；
    // 配合双色（0xAA / 0x55）写足迹比对，精确探测缩容与 +0x18C 尾对齐空洞新塞字段。
    void paintScalarTail(uint8_t pattern) {
        auto* raw = reinterpret_cast<uint8_t*>(&rep);
        constexpr size_t kTailBegin = offsetof(Replica, var1);
        static_assert(kTailBegin == 0x160, "Replica 标量尾区起点应为 0x160");
        memset(raw + kTailBegin, pattern, sizeof(Replica) - kTailBegin);
    }

    // 布局/哨兵校验失败时由调用方 disarm() 解除释放，宁可泄漏少量异常内存也绝不按旧布局误 free（R03）
    void disarm() { armed = false; }
    ~GuardedReplica() {
        if (armed) freeReplica(rep);
    }
    bool canaryIntact() const {
        for (size_t i = 0; i < kCanaryWords; ++i) {
            if (canary[i] != kCanarySsoWord) return false;
        }
        return true;
    }
    // 扫描尾部哨兵区最后一个被改写的相对偏移（相对 &rep，0 = 完好无损），用于诊断日志。
    size_t highestCanaryMutationOffset() const {
        size_t highest = 0;
        const uint64_t expectedWord = kCanarySsoWord;
        const auto* exp = reinterpret_cast<const uint8_t*>(&expectedWord);
        for (size_t i = 0; i < kCanaryWords; ++i) {
            if (canary[i] == kCanarySsoWord) continue;
            const auto* cur = reinterpret_cast<const uint8_t*>(&canary[i]);
            for (size_t b = 0; b < sizeof(uint64_t); ++b) {
                if (cur[b] != exp[b]) highest = sizeof(Replica) + i * sizeof(uint64_t) + b;
            }
        }
        return highest;
    }
    GuardedReplica(const GuardedReplica&) = delete;
    GuardedReplica& operator=(const GuardedReplica&) = delete;
};
static_assert(offsetof(GuardedReplica, rep) == 0, "GuardedReplica::rep 必须位于偏移 0");
static_assert(offsetof(GuardedReplica, canary) == sizeof(Replica), "哨兵必须紧贴 Replica 尾部");
static_assert(sizeof(GuardedReplica::canary) == 128, "GuardedReplica 尾部保护区应为 128 字节");

struct ReplicaTailFootprint {
    bool ok = false;
    bool canaryOverflow = false;
    bool tailShrink = false;
    bool paddingHoleWritten = false;
    size_t maxWrittenOffset = 0;
};

// 双色涂抹写足迹比对：对同一个游戏 Item 分别在 +0x160..+0x18F 涂 0xAA 与 0x55 后各调一次 GetItemReplicaInfo，
// 核对末字段 +0x188..+0x18B 确已被写、+0x18C..+0x18F 尾洞未被写、且 +0x190..+0x20F SSO 哨兵完好。
inline ReplicaTailFootprint analyzeReplicaTailFootprint(const GuardedReplica& aa, const GuardedReplica& f5) {
    ReplicaTailFootprint out{};
    if (!aa.canaryIntact() || !f5.canaryIntact()) {
        out.canaryOverflow = true;
        const size_t ha = aa.highestCanaryMutationOffset();
        const size_t hf = f5.highestCanaryMutationOffset();
        out.maxWrittenOffset = (ha >= hf) ? ha : hf;
        return out;
    }

    const auto* bAA = reinterpret_cast<const uint8_t*>(&aa.rep);
    const auto* b55 = reinterpret_cast<const uint8_t*>(&f5.rep);
    constexpr size_t kTailBegin = offsetof(Replica, var1);
    constexpr size_t kLastFieldBegin = offsetof(Replica, unknownFoa2);
    constexpr size_t kLastFieldEnd = kLastFieldBegin + sizeof(Replica::unknownFoa2);
    static_assert(kLastFieldBegin == 0x188 && kLastFieldEnd == 0x18C,
                  "Replica 末字段 unknownFoa2 应占 0x188..0x18B，0x18C..0x18F 为 4B 尾对齐洞");

    auto byteUnwritten = [&](size_t off) { return bAA[off] == 0xAAu && b55[off] == 0x55u; };
    auto byteWrittenConsistently = [&](size_t off) { return !byteUnwritten(off) && bAA[off] == b55[off]; };

    for (size_t off = kTailBegin; off < sizeof(Replica); ++off) {
        if (!byteUnwritten(off)) out.maxWrittenOffset = off;
    }
    for (size_t off = kLastFieldBegin; off < kLastFieldEnd; ++off) {
        if (!byteWrittenConsistently(off)) out.tailShrink = true;
    }
    for (size_t off = kLastFieldEnd; off < sizeof(Replica); ++off) {
        if (!byteUnwritten(off)) out.paddingHoleWritten = true;
    }
    out.ok = !out.canaryOverflow && !out.tailShrink && !out.paddingHoleWritten;
    return out;
}

using MsvcGameTextVector = MsvcVectorView<GameTextLineW>;

constexpr size_t kDefaultGameTextLineStride = sizeof(GameTextLineW);  // 当前已知基线步长（64B）
constexpr size_t kMinGameTextLineStride = 40;                         // textClass(4)+pad(4)+MsvcWString(32)
constexpr size_t kMaxGameTextLineStride = 128;                        // 覆盖未来大幅尾部扩容
constexpr size_t kGameTextLineStrideAlign = 8;                        // x64 含指针/size_t 成员必 8 字节对齐
constexpr uint32_t kMaxGameTextClassId = 256;

inline bool isValidGameTextLineStride(size_t stride) {
    return stride >= kMinGameTextLineStride && stride <= kMaxGameTextLineStride &&
           (stride % kGameTextLineStrideAlign) == 0;
}

inline bool validGameTextVector(const MsvcGameTextVector& vec, size_t stride, size_t maxCount, size_t& outCount) {
    outCount = 0;
    if (!isValidGameTextLineStride(stride)) return false;
    const auto* rawBegin = reinterpret_cast<const uint8_t*>(vec.begin);
    const auto* rawEnd = reinterpret_cast<const uint8_t*>(vec.end);
    const auto* rawCap = reinterpret_cast<const uint8_t*>(vec.capEnd);
    // 严格要求全空三指针，或满足 begin <= end <= capEnd 且跨度与容量均按步长整除的完整向量。
    if (!rawBegin && !rawEnd && !rawCap) return true;
    if (!rawBegin || !rawEnd || !rawCap) return false;
    if (rawEnd < rawBegin || rawCap < rawEnd) return false;
    const auto byteSpan = static_cast<size_t>(rawEnd - rawBegin);
    const auto capSpan = static_cast<size_t>(rawCap - rawBegin);
    if ((byteSpan % stride) != 0 || (capSpan % stride) != 0) return false;
    const size_t n = byteSpan / stride;
    if (n > maxCount) return false;
    outCount = n;
    return true;
}

inline uint8_t* gameTextElementBytes(const MsvcGameTextVector& vec, size_t stride, size_t index) {
    return reinterpret_cast<uint8_t*>(vec.begin) + index * stride;
}

inline const MsvcWString& gameTextElementWString(const uint8_t* elem) {
    return *reinterpret_cast<const MsvcWString*>(elem + offsetof(GameTextLineW, text));
}

inline MsvcWString& gameTextElementWString(uint8_t* elem) {
    return *reinterpret_cast<MsvcWString*>(elem + offsetof(GameTextLineW, text));
}

inline uint32_t gameTextElementClass(const uint8_t* elem) {
    uint32_t cls = 0;
    memcpy(&cls, elem + offsetof(GameTextLineW, textClass), sizeof(cls));
    return cls;
}

// 严格探测单元素校验：用于自动计算 GameTextLine 步长。
// MSVC std::wstring SSO 容量恒为 7（0 填充的尾部 padding 绝不能伪装成合法 SSO 空串），
// 且无论 SSO 或堆串均要求末尾有 NUL 终止符并可读。
inline bool probeValidateGameTextElement(const uint8_t* elem, bool requireNonEmpty, std::string* outText = nullptr) {
    if (!elem || !isReadableMemoryRange(elem, kMinGameTextLineStride)) return false;
    const uint32_t cls = gameTextElementClass(elem);
    if (cls >= kMaxGameTextClassId) return false;
    const MsvcWString& ws = gameTextElementWString(elem);
    if (ws.size > 8192) return false;
    if (ws.cap < 8) {
        if (ws.cap != 7 || ws.size > 7) return false;
        if (ws.buf[ws.size] != 0) return false;
    } else {
        if (ws.size > ws.cap || ws.cap >= (1u << 20)) return false;
        if (!ws.ptr || !isReadableMemoryRange(ws.ptr, (ws.size + 1) * sizeof(wchar_t))) return false;
        if (ws.ptr[ws.size] != 0) return false;
    }
    if (requireNonEmpty && ws.size == 0) return false;
    std::string decoded;
    if (!tryReadMsvcWString(ws, decoded)) return false;
    if (requireNonEmpty && decoded.empty()) return false;
    if (outText) *outText = std::move(decoded);
    return true;
}

// 识别倍步长跳过陷阱的内部特征：检查候选大步长元素内部子偏移处是否嵌着一个真实或轻度损坏的 GameTextLine
// （例如 64B 行的第二行被损坏为 size=8, cap=7 时，128B 步长跳过它后仍可在 +64 处观测到合法 textClass + SSO cap=7）。
inline bool probeLooksLikeEmbeddedGameTextElement(const uint8_t* elem) {
    if (!elem || !isReadableMemoryRange(elem, kMinGameTextLineStride)) return false;
    if (probeValidateGameTextElement(elem, false)) return true;
    const uint32_t cls = gameTextElementClass(elem);
    const MsvcWString& ws = gameTextElementWString(elem);
    return cls < kMaxGameTextClassId && ws.cap == 7;
}

// 从游戏 GetUIDisplayText 填出的一个或多个连续 mem::vector<GameTextLine> 中自动反推真实步长：
// 1. 严格要求三指针完整（全空或 begin <= end <= capEnd 且跨度/容量同时被步长整除）；
// 2. 逐行验证所有元素布局合法，允许合法前置空行，要求每个非空探针至少包含 1 条非空文本；
// 3. 拒绝倍步长跳过陷阱：若候选步长存在对齐真约数 sub >= 40 且元素内部 +sub 处呈现 GameTextLine 特征，立即拒绝；
// 4. 非基线步长（!= 64）必须至少有 1 组探针包含 >= 2 行以验证真实相邻元素间距，避免单元素巧合。
inline size_t probeGameTextLineStride(const MsvcGameTextVector* vecs, size_t vecCount) {
    if (!vecs || vecCount == 0) return 0;
    bool hasNonEmpty = false;
    for (size_t v = 0; v < vecCount; ++v) {
        const auto* b = reinterpret_cast<const uint8_t*>(vecs[v].begin);
        const auto* e = reinterpret_cast<const uint8_t*>(vecs[v].end);
        const auto* c = reinterpret_cast<const uint8_t*>(vecs[v].capEnd);
        if (!b && !e && !c) continue;
        if (!b || !e || !c || e < b || c < e) return 0;
        const auto span = static_cast<size_t>(e - b);
        if (span == 0) continue;
        if (span > 4096u * kMaxGameTextLineStride || !isReadableMemoryRange(b, span)) return 0;
        hasNonEmpty = true;
    }
    if (!hasNonEmpty) return 0;

    for (size_t stride = kMinGameTextLineStride; stride <= kMaxGameTextLineStride; stride += kGameTextLineStrideAlign) {
        bool ok = true;
        bool hasMultiLineProbe = false;
        for (size_t v = 0; v < vecCount && ok; ++v) {
            size_t n = 0;
            if (!validGameTextVector(vecs[v], stride, 4096, n)) {
                ok = false;
                break;
            }
            if (n == 0) continue;
            if (n >= 2) hasMultiLineProbe = true;
            bool probeHasNonEmptyText = false;
            for (size_t i = 0; i < n; ++i) {
                const uint8_t* elem = gameTextElementBytes(vecs[v], stride, i);
                std::string decoded;
                if (!probeValidateGameTextElement(elem, false, &decoded)) {
                    ok = false;
                    break;
                }
                if (!decoded.empty()) probeHasNonEmptyText = true;
                // 检查是否属于倍步长跳过陷阱（例如 128B 跳过了损坏的 64B 子元素）
                for (size_t sub = kMinGameTextLineStride; sub * 2 <= stride; sub += kGameTextLineStrideAlign) {
                    if ((stride % sub) != 0) continue;
                    for (size_t off = sub; off + kMinGameTextLineStride <= stride; off += sub) {
                        if (probeLooksLikeEmbeddedGameTextElement(elem + off)) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok) break;
                }
                if (!ok) break;
            }
            if (!probeHasNonEmptyText) ok = false;
        }
        if (ok && (stride == kDefaultGameTextLineStride || hasMultiLineProbe)) return stride;
    }
    return 0;
}

inline void clearGameTextVector(MsvcGameTextVector& vec, size_t stride = kDefaultGameTextLineStride) {
    size_t n = 0;
    if (!validGameTextVector(vec, stride, 4096, n)) {
        vec.end = vec.begin;
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        freeMsvcWString(gameTextElementWString(gameTextElementBytes(vec, stride, i)));
    }
    vec.end = vec.begin;
}

inline void freeGameTextVector(MsvcGameTextVector& vec, size_t stride = kDefaultGameTextLineStride) {
    clearGameTextVector(vec, stride);
    if (vec.begin && vec.capEnd > vec.begin && isValidGameTextLineStride(stride)) {
        const size_t bytes = static_cast<size_t>(
            reinterpret_cast<const uint8_t*>(vec.capEnd) - reinterpret_cast<const uint8_t*>(vec.begin));
        if ((bytes % stride) == 0 && bytes < (64u << 20)) {
            msvcDeallocate(vec.begin, bytes);
        }
    }
    vec = {};
}

}  // namespace gdia
