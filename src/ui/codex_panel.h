#pragma once

#include <cstdint>
#include <string>

namespace gdia::overlay {

// 返回用户请求在仓库精确定位的底材路径。
std::string drawCodexPanel(float footerHeight, bool hardcore, uint64_t version, bool& popupOpen,
                           bool& fullscreen);

}  // namespace gdia::overlay
