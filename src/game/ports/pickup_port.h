#pragma once
// 单人地面拾取观测与移除命令门面。

#include <cstdint>

namespace gdia::game::ports {

bool pickupSymbolsReady();
bool isEntityInWorld(const void* entity);
uint32_t objectIdOf(const void* obj);
bool characterHasItem(const void* character, uint32_t itemId);
void removeCharacterItem(uint32_t characterId, uint32_t itemId);

}  // namespace gdia::game::ports
