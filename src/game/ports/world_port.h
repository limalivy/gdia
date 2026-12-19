#pragma once
// 游戏世界、角色模式、云开关、Mod 身份、语言快照与暂停/音频控制门面。

#include <string>

#include "platform/store_control.h"

namespace gdia::game::ports {

void* mainPlayer(void* engine);
// 当前角色模式：1=专家(HC)，0=普通，-1=不可用（未进世界或接口缺失）
int currentMode(void* engine);
bool isTransferOpen(void* engine, bool* knownOut = nullptr);
GameCloudState queryCloudStorage(void* engine);
bool isSinglePlayer();

// 读取当前 GameInfo::GetModName：成功返回 true（原版游戏 outMod 为空串），接口缺失或读取异常返回 false。
bool queryActiveModName(std::string& outMod);
std::string activeModName();

// 主线程快照 Engine.dll::LocalizationManager 语言名与路径（内部封装 sret 生命周期）。
bool queryRuntimeLanguage(std::string& outRawName, std::string& outLocPath);

}  // namespace gdia::game::ports
