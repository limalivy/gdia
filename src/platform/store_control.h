#pragma once

#include <cstdint>
#include <string>

namespace gdia {

struct ItemRecord;

// 在打开库前选定存储，返回本次会话的本机描述和图标缓存目录。
std::string prepareStore(const std::string& root, bool gameCloudEnabled);
bool storeUsesSteam();
bool storeWritable();

// 先记下云模式的取回意图，再把装备交给游戏。中断后避免再次取回同一件。
bool storeBeginReturn(uint32_t id);
void storeFinishReturn();
uint32_t storeInterruptedReturn();

enum class PickupFile { Missing, Readable, Unreadable };
bool storeStagePickup(const ItemRecord& item);
PickupFile storeReadPickup(ItemRecord& item);
bool storeClearPickup();

}  // namespace gdia
