#pragma once
// 游戏内装备过滤面板（ImGui），与装备图鉴、仓库双向联动。

#include <cstdint>
#include <string>

namespace gdia::overlay {

// 从图鉴或仓库一键发起新建精准规则的联动参数
struct FilterLinkRequest {
    std::string baseRecord;       // 目标底材 DBR（规范路径或原始路径）
    std::string baseFamily;       // 可选：图鉴家族（空时自动按 baseRecord 查图鉴）
    std::string baseName;         // 可选：展示名
    std::string prefixRecord;      // 可选：预填前缀 DBR
    std::string suffixRecord;      // 可选：预填后缀 DBR
    std::string ascendantRecord;   // 可选：预填飞升词缀 1 DBR
    std::string ascendantRecord2;  // 可选：预填飞升词缀 2 DBR
    bool autoAddAffixes = false;
};

// 创建并选中一条基于目标装备的精准规则（调用方随后切到过滤页签）
void openFilterWithItem(const FilterLinkRequest& req);

// 统计当前激活方案中命中指定底材的精准规则数（用于图鉴详情页角标）
int countPrecisionRulesForBase(const std::string& baseRecord);

// 绘制过滤主面板；若用户点击“去图鉴查看”，返回目标图鉴条目路径（否则返回空串）。
std::string drawFilterPanel(float footerHeight, bool hardcore, uint64_t dataVersion, bool& popupOpen);

}  // namespace gdia::overlay
