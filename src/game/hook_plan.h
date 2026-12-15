#pragma once
// MinHook 批量安装与回滚策略（纯逻辑，支持离线注入假操作表测试部分启用与全量回滚）。
#include <cstddef>

namespace gdia {
namespace game {

struct HookSpec {
    const char* name = nullptr;
    void* target = nullptr;
    void* detour = nullptr;
    void** original = nullptr;
    bool created = false;
    bool enabled = false;
};

struct HookOps {
    int (*initialize)() = nullptr;
    int (*uninitialize)() = nullptr;
    int (*createHook)(void* target, void* detour, void** original) = nullptr;
    int (*enableHook)(void* target) = nullptr;
    int (*disableHook)(void* target) = nullptr;
    int (*removeHook)(void* target) = nullptr;
    void* allHooks = nullptr;   // MH_ALL_HOOKS
    int ok = 0;                 // MH_OK
    int alreadyEnabled = 4;     // MH_ERROR_ENABLED
};

struct HookInstallReport {
    bool initialized = false;
    bool requiredOk = false;
    bool batchEnableOk = false;
    bool rolledBack = false;
    bool atomicGroupEnabled = false;
    bool atomicGroup2Enabled = false;
    int batchEnableStatus = 0;
};

inline bool hookStatusEnabled(int status, const HookOps& ops) {
    return status == ops.ok || status == ops.alreadyEnabled;
}

inline void rollbackAllHooks(const HookOps& ops,
                             HookSpec* required, size_t reqCount,
                             HookSpec* optional, size_t optCount,
                             HookSpec* atomicGroup, size_t atomicCount,
                             HookSpec* atomicGroup2 = nullptr, size_t atomicCount2 = 0) {
    if (ops.disableHook) ops.disableHook(ops.allHooks);
    auto cleanList = [&](HookSpec* list, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            if (list[i].created && ops.removeHook) ops.removeHook(list[i].target);
            list[i].created = false;
            list[i].enabled = false;
        }
    };
    cleanList(atomicGroup2, atomicCount2);
    cleanList(atomicGroup, atomicCount);
    cleanList(optional, optCount);
    cleanList(required, reqCount);
    if (ops.uninitialize) ops.uninitialize();
}

// 规则：
// 1. required 组任一项缺失、创建失败或启用失败 → 撤销本轮全部已创建/已启用钩子并返回 false；
// 2. 批量 enableHook(allHooks) 失败时回退逐个启用：已生效的钩子返回 alreadyEnabled 视为成功，
//    避免误判失败并留下半启用状态；
// 3. optional 组单项创建/启用失败时立即移除该项，不影响必需组；
// 4. atomicGroup / atomicGroup2（如地面拾取 3 钩子、装备过滤 7 钩子）全有或全无：任一项失败则禁用并移除整组。
inline HookInstallReport runHookInstallPlan(const HookOps& ops,
                                            HookSpec* required, size_t reqCount,
                                            HookSpec* optional, size_t optCount,
                                            HookSpec* atomicGroup, size_t atomicCount,
                                            HookSpec* atomicGroup2 = nullptr, size_t atomicCount2 = 0) {
    HookInstallReport report;
    auto resetList = [](HookSpec* list, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            list[i].created = false;
            list[i].enabled = false;
        }
    };
    resetList(required, reqCount);
    resetList(optional, optCount);
    resetList(atomicGroup, atomicCount);
    resetList(atomicGroup2, atomicCount2);

    if (!ops.initialize || ops.initialize() != ops.ok) return report;
    report.initialized = true;

    // 1) 创建全部必需钩子
    for (size_t i = 0; i < reqCount; ++i) {
        if (!required[i].target ||
            ops.createHook(required[i].target, required[i].detour, required[i].original) != ops.ok) {
            rollbackAllHooks(ops, required, reqCount, optional, optCount, atomicGroup, atomicCount,
                             atomicGroup2, atomicCount2);
            report.rolledBack = true;
            return report;
        }
        required[i].created = true;
    }

    // 2) 创建可选钩子（单项失败不影响必需组）
    for (size_t i = 0; i < optCount; ++i) {
        if (!optional[i].target) continue;
        if (ops.createHook(optional[i].target, optional[i].detour, optional[i].original) == ops.ok) {
            optional[i].created = true;
        }
    }

    // 3) 创建原子可选组（全部成功才保留，否则撤销组内已创建项）
    auto createAtomicGroup = [&](HookSpec* group, size_t count) -> bool {
        if (!group || count == 0) return false;
        bool ok = true;
        for (size_t i = 0; i < count; ++i) {
            if (!group[i].target ||
                ops.createHook(group[i].target, group[i].detour, group[i].original) != ops.ok) {
                ok = false;
                break;
            }
            group[i].created = true;
        }
        if (!ok) {
            for (size_t i = 0; i < count; ++i) {
                if (group[i].created) {
                    if (ops.removeHook) ops.removeHook(group[i].target);
                    group[i].created = false;
                }
            }
        }
        return ok;
    };
    const bool atomicCreated = createAtomicGroup(atomicGroup, atomicCount);
    const bool atomic2Created = createAtomicGroup(atomicGroup2, atomicCount2);

    // 4) 批量启用全部已创建钩子
    report.batchEnableStatus = ops.enableHook(ops.allHooks);
    if (report.batchEnableStatus == ops.ok) {
        report.batchEnableOk = true;
        report.requiredOk = true;
        for (size_t i = 0; i < reqCount; ++i) required[i].enabled = true;
        for (size_t i = 0; i < optCount; ++i) optional[i].enabled = optional[i].created;
        if (atomicCreated) {
            for (size_t i = 0; i < atomicCount; ++i) atomicGroup[i].enabled = true;
            report.atomicGroupEnabled = true;
        }
        if (atomic2Created) {
            for (size_t i = 0; i < atomicCount2; ++i) atomicGroup2[i].enabled = true;
            report.atomicGroup2Enabled = true;
        }
        return report;
    }

    // 5) 批量启用中途失败：前面部分钩子可能已经生效（再次启用返回 alreadyEnabled）。
    // 先逐个确认必需组全部启用；任一必需项无法启用则整体回滚。
    for (size_t i = 0; i < reqCount; ++i) {
        if (hookStatusEnabled(ops.enableHook(required[i].target), ops)) {
            required[i].enabled = true;
        } else {
            rollbackAllHooks(ops, required, reqCount, optional, optCount, atomicGroup, atomicCount,
                             atomicGroup2, atomicCount2);
            report.rolledBack = true;
            return report;
        }
    }
    report.requiredOk = true;

    // 逐个确认可选钩子；失败的移除，不留半挂钩残留。
    for (size_t i = 0; i < optCount; ++i) {
        if (!optional[i].created) continue;
        if (hookStatusEnabled(ops.enableHook(optional[i].target), ops)) {
            optional[i].enabled = true;
        } else {
            if (ops.removeHook) ops.removeHook(optional[i].target);
            optional[i].created = false;
            optional[i].enabled = false;
        }
    }

    // 逐个确认原子可选组；任一项失败则禁用并移除整组。
    auto enableAtomicGroup = [&](HookSpec* group, size_t count, bool created) -> bool {
        if (!created) return false;
        bool groupOk = true;
        for (size_t i = 0; i < count; ++i) {
            if (hookStatusEnabled(ops.enableHook(group[i].target), ops)) {
                group[i].enabled = true;
            } else {
                groupOk = false;
                break;
            }
        }
        if (!groupOk) {
            for (size_t i = 0; i < count; ++i) {
                if (ops.disableHook) ops.disableHook(group[i].target);
                if (ops.removeHook) ops.removeHook(group[i].target);
                group[i].created = false;
                group[i].enabled = false;
            }
        }
        return groupOk;
    };
    report.atomicGroupEnabled = enableAtomicGroup(atomicGroup, atomicCount, atomicCreated);
    report.atomicGroup2Enabled = enableAtomicGroup(atomicGroup2, atomicCount2, atomic2Created);

    return report;
}

}  // namespace game
}  // namespace gdia
