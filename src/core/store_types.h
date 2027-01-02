#pragma once
#include "core/error_codes.h"
// 存储公共纯值类型（零函数、零平台头）：供 core / game / ui / platform 共享，避免透传底层控制接口。

#include <cstdint>
#include <string>

namespace gdia {

enum class GameCloudState { Disabled, Enabled, Unknown };

enum class StoreRecoveryAction : uint8_t {
    None = 0,
    RetryReload,          // 重新打开并加载当前装备库（无需重启游戏）
    ForceContinueOldBase, // 放弃未同步改动，以当前完好旧主档推进至 maxGen+1 继续（仅 [E301] 情形 B）
    ResetEmptyVault,      // 立即落盘含有效 gen=1 空主档的 6 槽空库并恢复可写（[E308] / [E701]）
};

enum class StoreRecoveryResult : uint8_t {
    Failed = 0,                // 恢复失败（保留原列表）
    LoadedReadOnly,            // 已加载可展示的只读旧库快照（需同步列表，保持只读拦截）
    RecoveredWritable,         // 已恢复可写（需同步列表并解除只读）
    CancelledReloadedWritable, // 破坏性操作前复核发现文件已更新，已取消覆盖并自动重载恢复可写
};

// 存储层只提供事实，界面层根据模式和操作生成文案。
struct StoreStatus {
    bool writable = false;
    GameCloudState mode = GameCloudState::Unknown;
    StoreIssue issue = StoreIssue::None;
    uint32_t unsupportedVersion = 0;
    bool recoveredLog = false;
    bool syncOff = false;
    StoreRecoveryAction primaryAction = StoreRecoveryAction::None;
    StoreRecoveryAction secondaryAction = StoreRecoveryAction::None;
    ImportResult imported;
};

struct StoreStatusView {
    bool writable = false;
    std::string modeLabel;                       // 如 "本地库" / "Steam 云库" / "未知模式"
    std::string blockReason;                     // 非空 = 当前只读原因（含唯一 [E###] 编号与明确处置步骤）
    std::string notice;                          // 非空 = 非阻塞弱提示（如 [W113] / [W114]，可关闭）
    StoreRecoveryAction primaryAction = StoreRecoveryAction::None;
    StoreRecoveryAction secondaryAction = StoreRecoveryAction::None;
    const char* primaryLabel = nullptr;          // 如 "重试加载"
    const char* secondaryLabel = nullptr;        // 如 "放弃未同步改动，以当前旧存档继续" / "重置为空仓库并继续"
    const char* secondaryConfirmText = nullptr;  // 破坏性次级操作的二次确认提示文案
};

struct StoreRecoveryUiState {
    StoreStatusView status;
    std::string issueText;      // 非空 = 当前只读或阻断原因（实时优先反映运行期游戏接口不兼容保护）
    std::string importMessage;
    bool importFailed = false;  // true = 导入未完成失败（[E601]..[E614] 标红）；false 且含 [E612] = 完成但清理告警（标黄）
    bool pending = false;
    bool failed = false;
    std::string failReason;
};

enum class DeleteStatus : uint8_t { Ready, Pending, Failed };

struct RefreshFailure {
    DescRebuildFailReason reason = DescRebuildFailReason::None;
    long failed = 0;
    long total = 0;
};

enum class DescRepairStatus : uint8_t { Idle, Running, Succeeded, Failed };

}  // namespace gdia
