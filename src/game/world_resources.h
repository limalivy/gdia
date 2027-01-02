#pragma once
#include <optional>
// 游戏静态资源与活跃 Mod 协调器（ARZ / ARC / 图标 / 数据指纹 / 进世界活体自检的唯一负责人）。
// 维护全仓唯一的活跃 Mod 身份与单调递增 resourceEpoch，下游缓存（过滤/图标）按 epoch 自动失效。
#include <cstdint>
#include <string>
#include <string_view>

#include "core/item.h"
#include "core/text.h"

struct ID3D11Device;

namespace gdia::world_resources {

// 查询并同步当前世界活跃 Mod 名到共享缓存
bool refreshActiveMod(std::string* outMod = nullptr);
bool activeModKnown();
std::string activeMod();

// 资源版本代次：每次 ARZ 重载或切换活跃 Mod 递增，供下游缓存无耦合自动失效
uint64_t resourceEpoch();

bool gameDataLoaded();
bool isEquipmentRecord(const std::string& baseRecord);
bool isSoulboundRecord(const std::string& baseRecord);
std::string itemClassification(const std::string& baseRecord);
std::string_view itemTypeLabel(const ItemRecord& item);
std::string offlineBitmapName(const ItemRecord& item);
std::optional<text::Color> textStyleColor(uint32_t cls);

// 启动时打开 ARZ（叠加活跃 Mod）、注册描述类型解析器并通知图标模块同步 Mod
std::string initForStartup();

// 游戏主线程定期同步活跃 Mod 对应的 ARZ 与通知图标重载 ARC
void syncActiveMod();

// 强制重新加载资源：reloadArz=true 时同步重载 ARZ 数据库；始终递增 resourceEpoch 并触发下一渲染帧重建 ARC 与图标缓存
void forceReloadResources(bool reloadArz = true);

// 渲染首帧加载 ARC/图标资源并按需推进每帧图标回收与 Mod 重载（UI 层不再直调 arc/arz）
void pumpIconsForDevice(ID3D11Device* device);

// 计算当前游戏数据指纹（含当前 Mod 名与语言/ARZ/ARC/DLL 时间戳）
std::string computeCurrentDataStamp();

void shutdown();
void resetForTest();

}  // namespace gdia::world_resources
