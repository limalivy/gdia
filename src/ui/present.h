#pragma once

namespace gdia::overlay {
class IPanelHost;

void setPanelHost(IPanelHost* host);
bool install(const char** failCodeOut = nullptr, const char** failReasonOut = nullptr);
void tickPresentWatchdog();
}  // namespace gdia::overlay
