#pragma once
#include <string>

namespace gdia::game::ports {

// 启动活体自检样本（优先使用原版盐袋 a00_necklace.dbr + 合法前缀 + 适用附魔，兼容 Mod 缺省回退）。
struct SelfTestSamples {
    std::string baseItem;        // 必选：非灵魂绑定可装备物品
    std::string prefixRecord;    // 可选：带名称的前缀（验证 prefixRecord 偏移语义）
    std::string amuletEnchant;   // 可选：适用项链且 soulbound=1 的附魔（验证 enchantmentRecord + IsSoulbound）
};

struct SelfTestResult {
    bool ok = false;
    bool skipped = false;
    std::string failReason;
};

// 进世界一次性活体探针：使用已知固定装备（优先原版出生盐袋 + 前缀 + 适用附魔）
// 端到端校验 CreateItem / GetItemReplicaInfo(128B 哨兵) / IsSoulbound / GetUIDisplayText(GameTextLine)，
// 临时探针立刻交还 ObjectManager::DestroyObjectEx 回收，零存档污染；失败自动切只读并警告。
SelfTestResult runStartupSelfTest(void* engine, const SelfTestSamples& samples);
SelfTestResult runStartupSelfTest(void* engine);

}  // namespace gdia::game::ports
