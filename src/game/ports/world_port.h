#pragma once
// 游戏世界、角色模式、云开关与 Mod 身份门面（Vault-Only 精简版）。

#include <cstdint>
#include <string>

#include "platform/store_control.h"

namespace gdia::game::ports {

void* mainPlayer(void* engine);
// 当前角色模式：1=专家(HC)，0=普通，-1=不可用（未进世界或接口缺失）
int currentMode(void* engine);
bool isTransferOpen(void* engine, bool* knownOut = nullptr);
GameCloudState queryCloudStorage(void* engine);
bool isSinglePlayer();
// 获取引擎对象唯一 ID（Engine.dll!Object::GetObjectId），接口缺失或对象为空返回 0。
uint32_t objectIdOf(const void* object);

// 读取当前 GameInfo::GetModName 并做身份归一化：成功返回 true（原版与生存模式/试炼场均归一为空串），
// 接口缺失或读取异常返回 false。
bool queryActiveModName(std::string& outMod);
std::string activeModName();

}  // namespace gdia::game::ports
