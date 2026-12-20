#pragma once

#include <cstdint>
#include <string>

#include "ui/filter_panel.h"

namespace gdia::overlay {

struct CodexPanelAction {
    std::string locateInWarehouse;  // 请求在仓库精确定位的底材路径
    std::string ownershipMod;
    FilterLinkRequest createFilter; // 请求在过滤面板创建精准规则（baseRecord 非空即触发）
};

// 从外部（如过滤规则页）直接定位到指定图鉴条目（底材或词缀）
void focusCodexEntry(const std::string& entryPath);

CodexPanelAction drawCodexPanel(float footerHeight, bool hardcore, uint64_t version, bool& popupOpen,
                                bool& fullscreen);

}  // namespace gdia::overlay
