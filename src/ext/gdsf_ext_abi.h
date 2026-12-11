#pragma once
// Grim Dawn Super Filter (GDSF) - 统一自描述外部 Provider 与运行库纯 C ABI (v3)
//
// 设计原则：
// 1. 单一自描述结构体 GdsfProviderDesc 同时涵盖标量函数、只读装备集合与 UI/参数元数据，
//    不再需要额外手写易失步的 .provider.json；
// 2. 纯 C ABI，严禁跨 DLL 抛出 C++ 异常；
// 3. 所有回调必须线程安全（通常在游戏主线程调用）且尽量 O(1)；
// 4. 所有字符串指针均为只读 UTF-8。

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GDSF_EXT_ABI_VERSION 3u
#define GDSF_MAX_EXT_ARGS    8u

typedef enum GdsfExtValType {
    GDSF_VAL_UNKNOWN    = 0,
    GDSF_VAL_BOOL       = 1,
    GDSF_VAL_INT32      = 2,
    GDSF_VAL_FLOAT32    = 3,
    GDSF_VAL_STRING     = 4,
    GDSF_VAL_FLOAT64    = 5,
    GDSF_VAL_COLLECTION = 6
} GdsfExtValType;

typedef struct GdsfExtValue {
    uint32_t type;       // GdsfExtValType
    uint32_t reserved;
    union {
        int32_t     i32;
        float       f32;
        double      f64;
        uint8_t     b;
        const char* str;
    };
} GdsfExtValue;

typedef struct GdsfItemViewV1 {
    uint32_t    structSize;
    uint32_t    objectId;
    int32_t     classification;      // GAME::ItemClassification (0..15)
    int32_t     dropClassification;  // 含 DoubleRare(16) / MonsterDoubleRare(17)
    int32_t     itemLevel;
    int32_t     reqLevel;
    int32_t     itemType;            // GAME::Item_Type
    int32_t     weaponType;          // GAME::Weapon_Type
    uint8_t     isHardcore;          // 当前角色是否专家模式
    uint8_t     isMI;                // 基底是否为 Rare(2)
    uint8_t     isSet;               // 是否套装部件
    uint8_t     isAscended;          // 是否含升华加成 (GDX3)
    const char* baseRecord;          // 规范小写 DBR 路径（可能为空串 ""）
    const char* prefixRecord;
    const char* suffixRecord;
    const char* setRecord;
    const char* modName;             // 原版为空串 ""
} GdsfItemViewV1;

typedef enum GdsfExtStatus {
    GDSF_EXT_OK          = 0,
    GDSF_EXT_UNAVAILABLE = 1,  // 工具未就绪/数据尚未加载 -> VM 压入 Unknown
    GDSF_EXT_ERROR       = -1  // 参数错误或内部错误 -> 计入熔断计数并压入 Unknown
} GdsfExtStatus;

// 外部集合元素只读属性查询域（供受限高阶聚合 VM 回调使用）
typedef enum GdsfExtElemStatKind {
    GDSF_ELEM_STAT_CHAR       = 0,  // (attrType, mode, 0)
    GDSF_ELEM_STAT_COMBAT     = 1,  // (domain, combatType, dmgType)
    GDSF_ELEM_STAT_SKILL      = 2,  // (skillType, isMod, 0)
    GDSF_ELEM_STAT_SHIELD     = 3,  // (field, 0, 0)
    GDSF_ELEM_STAT_PET_CHAR   = 4,  // (attrType, mode, 0)
    GDSF_ELEM_STAT_PET_COMBAT = 5,  // (domain, combatType, dmgType)
    GDSF_ELEM_STAT_CONVERSION = 6,  // (scope, fromType, toType)
    GDSF_ELEM_STAT_ALL_SKILLS = 7,  // (0, 0, 0)
    GDSF_ELEM_STAT_RACIAL_DMG = 8   // (raceId, 0, 0)
} GdsfExtElemStatKind;

// 外部仓库装备的完整只读副本描述（纯 C ABI，供 GDSF 在游戏主线程统一按需物化与缓存全部 494 项属性）
// 外部工具无需自行解析 Game.dll 属性，仅需传递此只读结构即可 100% 复用 GDSF 权威求值引擎。
typedef struct GdsfItemReplicaV1 {
    uint32_t    structSize;         // sizeof(GdsfItemReplicaV1)
    uint32_t    reserved0;
    uint64_t    stableElemId;       // 可选：外部库内稳定记录 ID（0 表示仅按内容哈希缓存）
    const char* baseRecord;
    const char* prefixRecord;
    const char* suffixRecord;
    const char* modifierRecord;
    const char* materiaRecord;
    const char* relicBonus;
    const char* enchantmentRecord;
    const char* transmuteRecord;
    const char* ascendant1;
    const char* ascendant2;
    uint32_t    seed;
    uint32_t    relicSeed;
    uint32_t    enchantmentLevel;
    uint32_t    enchantmentSeed;
    uint32_t    var1;
    uint32_t    seedRerolls;
    uint32_t    affixRerolls;
    uint32_t    unknownFoa1;
    uint32_t    unknownFoa2;
    uint8_t     isHardcore;
    uint8_t     reserved1[3];
} GdsfItemReplicaV1;

// 外部集合中单件装备的轻量只读视图（栈上构造，零堆分配）
// 向后兼容：若 structSize 涵盖 replica 且 replica != NULL，GDSF 运行时优先使用统一 Replica 求值与缓存引擎。
typedef struct GdsfExtElemV1 {
    uint32_t              structSize;
    const GdsfItemViewV1* view;
    uint8_t (*hasFlag)(uint8_t flagId, void* elemUserData);
    int32_t (*readStat)(uint8_t statKind, uint32_t a, uint32_t b, uint32_t c, double* outVal, void* elemUserData);
    int32_t (*readPropByHash)(uint64_t keyHash, GdsfExtValue* outVal, void* elemUserData);
    void* elemUserData;
    const GdsfItemReplicaV1* replica;
} GdsfExtElemV1;

// VM 提供的元素访问回调：返回 0 继续迭代，返回非 0 表示短路停止遍历
typedef int32_t (*GdsfElemVisitorFn)(const GdsfExtElemV1* elem, void* vmCtx);

typedef int32_t (*GdsfExtFn)(
    const GdsfItemViewV1* item,
    const GdsfExtValue*   args,
    uint32_t              argc,
    GdsfExtValue*         outResult,
    void*                 userData);

typedef int32_t (*GdsfExtCollectionFn)(
    const GdsfItemViewV1* currentItem,
    const GdsfExtValue*   args,
    uint32_t              argc,
    GdsfElemVisitorFn     visitor,
    void*                 vmCtx,
    void*                 userData);

// ---- 自描述元数据结构体（直接由外部 DLL 提供，驱动类型检查与 Blockly 动态积木）----

typedef struct GdsfExtArgOptionDesc {
    const char* label;      // 下拉框显示文案（UTF-8）
    const char* valueJson;  // JSON 字面量值，如 "0"、"1"、"true"、"\"sc\""
} GdsfExtArgOptionDesc;

typedef struct GdsfExtArgDesc {
    const char*                 name;         // 参数名（标识符，如 "scope"）
    const char*                 displayName;  // 可选：界面显示名（如 "统计范围"）
    uint32_t                    type;         // GdsfExtValType (BOOL/INT32/FLOAT32/FLOAT64/STRING)
    const char*                 defaultJson;  // 可选：默认值 JSON 字面量（如 "0"）
    uint32_t                    optionCount;  // 可选：固定下拉枚举数量（0 表示自由输入）
    const GdsfExtArgOptionDesc* options;      // optionCount 个选项
} GdsfExtArgDesc;

typedef struct GdsfExtFnDesc {
    const char*           name;         // 规范函数名（如 "count_current_item"）
    const char*           displayName;  // 界面显示名（如 "仓库中该装备数量"）
    const char*           description;  // 含义与用法说明（Blockly tooltip）
    const char*           category;     // 可选：Blockly 分组名
    int32_t               colour;       // 可选：Blockly 色相（<=0 时默认 285）
    uint32_t              returnType;   // GdsfExtValType（不可为 COLLECTION）
    uint32_t              argc;         // 0..8
    const GdsfExtArgDesc* args;         // argc 个自描述参数（argc==0 时可为 NULL）
    GdsfExtFn             fn;           // 标量执行回调
    void*                 userData;     // 回调自定义上下文（NULL 时继承 Provider.userData）
} GdsfExtFnDesc;

typedef struct GdsfExtCollectionDesc {
    const char*           name;         // 集合函数名（如 "same_base"）
    const char*           displayName;  // 界面显示名（如 "仓库中同底材装备集合"）
    const char*           description;  // 含义与用法说明（Blockly tooltip）
    const char*           category;     // 可选：Blockly 分组名
    int32_t               colour;       // 可选：Blockly 色相（<=0 时默认 285）
    uint32_t              argc;         // 0..8
    const GdsfExtArgDesc* args;         // argc 个自描述参数（argc==0 时可为 NULL）
    GdsfExtCollectionFn   iterateFn;    // 集合迭代回调
    void*                 userData;     // 回调自定义上下文（NULL 时继承 Provider.userData）
} GdsfExtCollectionDesc;

typedef struct GdsfProviderDesc {
    uint32_t                     structSize;       // sizeof(GdsfProviderDesc)
    uint32_t                     abiVersion;       // GDSF_EXT_ABI_VERSION (3)
    const char*                  providerId;       // 全局唯一小写标识（如 "gdib"）
    const char*                  displayName;      // 显示名称
    const char*                  version;          // 版本号（如 "1.0.0"）
    const char*                  description;      // 插件简介
    uint64_t                   (*getStateVersion)(void* userData);
    uint32_t                     functionCount;
    const GdsfExtFnDesc*         functions;
    uint32_t                     collectionCount;
    const GdsfExtCollectionDesc* collections;
    void*                        userData;
} GdsfProviderDesc;

// 外部 Provider DLL 标准 Pull/离线探测导出签名（返回静态只读结构体指针，严禁在调用中产生游戏注入副作用）
typedef const GdsfProviderDesc* (*GdsfExportProviderFn)(void);

// GDSuperFilter.dll 导出的运行时与桌面端无状态接口签名
typedef int32_t     (*GdsfAttachGameFn)(void);
typedef int32_t     (*GdsfIsGameAttachedFn)(void);
typedef const char* (*GdsfGetSchemaJsonFn)(uint32_t* outLen);
typedef int32_t     (*GdsfRegisterProviderFn)(const GdsfProviderDesc* provider);
typedef void        (*GdsfUnregisterProviderFn)(const char* providerId);
typedef int32_t     (*GdsfGetProvidersJsonFn)(char* outBuf, uint32_t bufSize, uint32_t* outLen);
typedef int32_t     (*GdsfInspectProviderDllJsonFn)(const wchar_t* dllPath, char* outBuf, uint32_t bufSize, uint32_t* outLen);
typedef int32_t     (*GdsfVerifySfbinFn)(const uint8_t* data, uint32_t size, char* errBuf, uint32_t errBufSize);
typedef int32_t     (*GdsfSimulateSfbinFn)(
    const uint8_t* sfbin,
    uint32_t       sfbinSize,
    const char*    simItemJson,
    char*          outResultJson,
    uint32_t       outBufSize,
    uint32_t*      outLen);

#ifdef __cplusplus
}
#endif
