#include "game/ports/pickup_port.h"

#include "game/api.h"
#include "game/symbols.h"

namespace gdia::game::ports {

bool pickupSymbolsReady() {
    return game::groundPickupSymbolsReady();
}

bool isEntityInWorld(const void* entity) {
    const auto& a = game::api();
    return entity && a.isInWorld && a.isInWorld(entity);
}

uint32_t objectIdOf(const void* obj) {
    const auto& a = game::api();
    return (obj && a.getObjectId) ? a.getObjectId(obj) : 0;
}

bool characterHasItem(const void* character, uint32_t itemId) {
    const auto& a = game::api();
    return character && itemId && a.characterHasItem && a.characterHasItem(character, itemId);
}

void removeCharacterItem(uint32_t characterId, uint32_t itemId) {
    game::removeCharacterItem(characterId, itemId);
}

}  // namespace gdia::game::ports
