#pragma once
// GDIB 对外只读联动接口（遵循 GDSF 统一自描述纯 C ABI v3）。
// 零强依赖 GDSuperFilter.dll：单独运行 GDIB 时完全静默无开销。

#include <cstdint>
#include <memory>

#include "core/item.h"
#include "ext/gdsf_ext_abi.h"

namespace gdia {
namespace ext {

// 当同进程已载入 GDSuperFilter.dll 时，主动 Push 注册 GDIB 只读 Provider（幂等，缺失时静默跳过）。
void tryRegisterWithGdsf();

// 离线单测注入钩子：允许测试绕过 bridge.cpp 直接提供模拟库存快照与就绪状态。
struct ProviderSourceHooks {
    bool (*isReady)() = nullptr;
    uint64_t (*version)() = nullptr;
    std::shared_ptr<const ItemList> (*snapshot)(uint64_t* version) = nullptr;
};

void setProviderSourceForTest(const ProviderSourceHooks* hooks);
void resetProviderIndexForTest();

}  // namespace ext
}  // namespace gdia

// 供 GDSuperFilter.dll（同进程 Pull）及桌面端（离线无副作用自省）探测的标准导出入口
extern "C" __declspec(dllexport) const GdsfProviderDesc* gdsf_export_provider(void);
