#include "game/ports/world_port.h"

#include "game/abi/msvc_abi.h"
#include "game/api.h"
#include "game/symbols.h"

namespace gdia::game::ports {

void* mainPlayer(void* engine) {
    const auto& a = game::api();
    return (engine && a.getMainPlayer) ? a.getMainPlayer(engine) : nullptr;
}

int currentMode(void* engine) {
    const auto& a = game::api();
    void* player = mainPlayer(engine);
    if (!player || !a.isHardcore) return -1;
    return a.isHardcore(player) ? 1 : 0;
}

bool isTransferOpen(void* engine, bool* knownOut) {
    const auto& a = game::api();
    if (!engine || !a.isTransferOpen) {
        if (knownOut) *knownOut = false;
        return false;
    }
    if (knownOut) *knownOut = true;
    return a.isTransferOpen(engine);
}

GameCloudState queryCloudStorage(void* engine) {
    const auto& a = game::api();
    if (!engine || !a.getCloudStorage) return GameCloudState::Unknown;
    return a.getCloudStorage(engine) ? GameCloudState::Enabled : GameCloudState::Disabled;
}

bool isSinglePlayer() {
    const auto& a = game::api();
    if (!a.engineInstance || !*a.engineInstance || !a.getGameInfo || !a.isSinglePlayer) return false;
    const void* info = a.getGameInfo(*a.engineInstance);
    return info && a.isSinglePlayer(info);
}

uint32_t objectIdOf(const void* object) {
    const auto& a = game::api();
    return (object && a.getObjectId) ? a.getObjectId(object) : 0u;
}

bool queryActiveModName(std::string& outMod) {
    outMod.clear();
    const auto& a = game::api();
    if (!a.engineInstance || !*a.engineInstance || !a.getGameInfo || !a.getModName) return false;
    const void* info = a.getGameInfo(*a.engineInstance);
    if (!info) return false;
    const void* raw = a.getModName(info);
    if (!raw) return false;
    std::string mod;
    if (!tryReadMsvcString(*static_cast<const MsvcString*>(raw), mod)) return false;
    // 游戏原版通常返回空串或 "survivalmode" 之外的常规路径；剔除首尾斜杠保持规范段名
    while (!mod.empty() && (mod.front() == '/' || mod.front() == '\\')) mod.erase(mod.begin());
    while (!mod.empty() && (mod.back() == '/' || mod.back() == '\\')) mod.pop_back();
    outMod = std::move(mod);
    return true;
}

std::string activeModName() {
    std::string mod;
    return queryActiveModName(mod) ? mod : std::string();
}

}  // namespace gdia::game::ports
