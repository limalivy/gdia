#pragma once

#include <windows.h>
#include <cstdio>
#include "platform/win_utf8.h"

namespace gdia::overlay {
// 槽位目标所在模块（仅用于诊断日志）。正常情况下是 dxgi.dll 自己的 Present/ResizeBuffers；
// ReShade、DXVK、Special K 或 Steam 叠加层等第三方覆盖层可能将槽位指向其自身模块函数。
struct SlotOwner {
    HMODULE module = nullptr;
    char name[64] = {};
};

inline HMODULE currentModule() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&currentModule), &self);
    return self;
}

// 目标必须位于已加载非自身模块的 MEM_IMAGE 可读可执行页里，且首字节非 0xCC/0x00，才允许挂钩。
// 注：使用 UNCHANGED_REFCOUNT 假定第三方覆盖层模块在交换链生命周期内保持驻留。
inline bool slotOwner(const void* target, SlotOwner& owner) {
    owner = SlotOwner{};
    if (!target) return false;
    MEMORY_BASIC_INFORMATION mbi = {};
    if (!VirtualQuery(target, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
        mbi.Type != MEM_IMAGE) {
        return false;
    }
    const DWORD prot = mbi.Protect & 0xFF;
    if ((mbi.Protect & PAGE_GUARD) != 0 ||
        (prot != PAGE_EXECUTE_READ && prot != PAGE_EXECUTE_READWRITE &&
         prot != PAGE_EXECUTE_WRITECOPY)) {
        return false;
    }
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(target), &mod) ||
        !mod || mbi.AllocationBase != static_cast<void*>(mod)) {
        return false;
    }
    if (mod == currentModule()) return false;
    const unsigned char first = *reinterpret_cast<const unsigned char*>(target);
    if (first == 0xCC || first == 0x00) return false;
    owner.module = mod;
    wchar_t path[MAX_PATH * 2] = {};
    const DWORD len = GetModuleFileNameW(mod, path, MAX_PATH * 2);
    if (len > 0 && len < MAX_PATH * 2) {
        const wchar_t* base = path;
        for (const wchar_t* p = path; *p; ++p) {
            if (*p == L'\\' || *p == L'/') base = p + 1;
        }
        const std::string utf8 = gdia::platform::win_utf8::toUtf8(base);
        snprintf(owner.name, sizeof(owner.name), "%s", utf8.empty() ? "?" : utf8.c_str());
    } else {
        snprintf(owner.name, sizeof(owner.name), "?");
    }
    return true;
}
inline bool executableTarget(const void* target) {
    SlotOwner owner;
    return slotOwner(target, owner);
}
}  // namespace gdia::overlay
