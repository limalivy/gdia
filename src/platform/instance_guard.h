#pragma once
// 同进程单实例防重入守卫（跨不同路径/重命名拷贝生效）。
// 使用按 PID 隔离的 Windows 命名内核互斥体（Local\GDIB_SINGLE_INSTANCE_PID_<pid>），
// 由操作系统内核保证原子仲裁：无论 GDIB.dll 由 d3dcompiler_43.dll 代理、外部助手还是
// 手动注入器以相同或不同路径多次拉起，同一游戏进程内严格只允许首个实例初始化运行。

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>
#include <cwchar>

namespace gdia::platform {

enum class InstanceAcquireResult {
    Acquired,       // 本实例首次取得当前进程唯一所有权
    AlreadyActive,  // 当前进程内已有另一 GDIB 实例持有所有权（二次重入）
    Failed,         // 系统内核对象创建失败（防御性拒止，不放行双实例）
};

inline bool formatProcessInstanceMutexName(wchar_t* out, size_t cap, DWORD pid,
                                           const wchar_t* tag = nullptr) {
    if (!out || cap == 0) return false;
    int n = 0;
    if (tag && tag[0]) {
        n = std::swprintf(out, cap, L"Local\\GDIB_SINGLE_INSTANCE_PID_%lu_%ls",
                          static_cast<unsigned long>(pid), tag);
    } else {
        n = std::swprintf(out, cap, L"Local\\GDIB_SINGLE_INSTANCE_PID_%lu",
                          static_cast<unsigned long>(pid));
    }
    return n > 0 && static_cast<size_t>(n) < cap;
}

class ProcessInstanceGuard {
public:
    ProcessInstanceGuard() = default;
    ProcessInstanceGuard(const ProcessInstanceGuard&) = delete;
    ProcessInstanceGuard& operator=(const ProcessInstanceGuard&) = delete;

    // 不在析构函数里自动关闭：主 DLL 进程级守卫需持有句柄直到进程退出或显式 FreeLibrary。
    InstanceAcquireResult tryAcquire(DWORD pid = GetCurrentProcessId(),
                                     const wchar_t* tag = nullptr) {
        if (handle_) return InstanceAcquireResult::AlreadyActive;
        wchar_t name[128] = {};
        if (!formatProcessInstanceMutexName(name, sizeof(name) / sizeof(name[0]), pid, tag)) {
            return InstanceAcquireResult::Failed;
        }
        SetLastError(0);
        HANDLE h = CreateMutexW(nullptr, FALSE, name);
        const DWORD err = GetLastError();
        if (!h) {
            return err == ERROR_ACCESS_DENIED ? InstanceAcquireResult::AlreadyActive
                                              : InstanceAcquireResult::Failed;
        }
        if (err == ERROR_ALREADY_EXISTS) {
            CloseHandle(h);
            return InstanceAcquireResult::AlreadyActive;
        }
        handle_ = h;
        return InstanceAcquireResult::Acquired;
    }

    bool owns() const { return handle_ != nullptr; }

    void release() {
        if (handle_) {
            CloseHandle(handle_);
            handle_ = nullptr;
        }
    }

private:
    HANDLE handle_ = nullptr;
};

// 只读探测当前进程是否已有 GDIB 实例持有单实例守卫（不创建内核对象）。
inline bool isProcessInstanceActive(DWORD pid = GetCurrentProcessId(),
                                    const wchar_t* tag = nullptr) {
    wchar_t name[128] = {};
    if (!formatProcessInstanceMutexName(name, sizeof(name) / sizeof(name[0]), pid, tag)) {
        return false;
    }
    SetLastError(0);
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (h) {
        CloseHandle(h);
        return true;
    }
    return GetLastError() == ERROR_ACCESS_DENIED;
}

}  // namespace gdia::platform
