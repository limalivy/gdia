#pragma once

namespace gdia {
using GameFrameCallback = void (*)(void* engine);
void setGameFrameCallback(GameFrameCallback cb);
bool installHooks();
void uninstallHooks();
}  // namespace gdia
