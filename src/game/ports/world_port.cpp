#include "game/ports/world_port.h"

#include "core/item.h"
#include "game/abi/msvc_abi.h"
#include "game/api.h"
#include "game/symbols.h"
#include "platform/log.h"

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
    if (!a.engineInstance || !a.getGameInfo || !a.getModName) {
        // 可选 Engine.dll Mod 查询符号缺失时按原版（空 Mod）安全降级，避免静默瘫痪核心存取
        static bool s_warnedModSymMissing = false;
        if (!s_warnedModSymMissing) {
            s_warnedModSymMissing = true;
            logf("WARN WORLD 缺少可选 GetModName 符号，已按原版降级以保持装备存取可用");
        }
        return true;
    }
    if (!*a.engineInstance) return false;
    const void* info = a.getGameInfo(*a.engineInstance);
    if (!info) return false;
    const void* raw = a.getModName(info);
    if (!raw) return false;
    std::string mod;
    if (!tryReadMsvcString(*static_cast<const MsvcString*>(raw), mod)) return false;
    // 主线原版返回空串，官方生存模式/试炼场（Crucible）返回 "survivalmode"；
    // 二者共享角色与共享仓库，经 normalizeModName 统一归一化为空串 ""，仅保留第三方 Mod 名。
    outMod = normalizeModName(mod);
    return true;
}

std::string activeModName() {
    std::string mod;
    return queryActiveModName(mod) ? mod : std::string();
}

}  // namespace gdia::game::ports
