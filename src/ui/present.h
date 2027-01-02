#pragma once

struct ID3D11Device;

namespace gdia::overlay {
class IPanelHost;
using IconPumpFn = void (*)(ID3D11Device* device);

void setPanelHost(IPanelHost* host);
void setIconPump(IconPumpFn fn);
bool install(const char** failCodeOut = nullptr, const char** failReasonOut = nullptr);
void tickPresentWatchdog();
}  // namespace gdia::overlay
