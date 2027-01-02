#include "core/store_messages.h"
#include <string_view>

namespace gdia::messages {
namespace {
const char* modeName(GameCloudState mode) {
    switch (mode) {
        case GameCloudState::Enabled: return "Steam 云库";
        case GameCloudState::Disabled: return "本地库";
        default: return "未知模式";
    }
}
}  // namespace

const char* issueText(StoreIssue issue) {
    switch (issue) {
        case StoreIssue::None: return "";
        case StoreIssue::MissingRoot: return "无法读取系统用户目录，请检查系统环境变量后重启游戏 [E201]";
        case StoreIssue::CloudUnknown: return "无法读取游戏云存档设置，已暂停装备存取。请重启游戏或更新盒子 [E202]";
        case StoreIssue::CloudUnreadable: return "无法读取游戏云存档设置，已暂停装备操作 [E203]";
        case StoreIssue::NewerVersion: return "请更新盒子后再读取新版存档。原存档已保留 [E204]";
        case StoreIssue::SteamUnavailable: return "游戏开启了云存档，但未检测到 Steam 接口。请通过 Steam 启动游戏，或在主菜单关闭云存档后使用本地库 [E205]";
        case StoreIssue::CloudLocked: return "Steam 装备库缓存目录被占用。关闭占用程序后点击「重试加载」[E206]";
        case StoreIssue::LocalLocked: return "本地装备库被占用。关闭占用程序后点击「重试加载」[E207]";
        case StoreIssue::LocalRead: return "本地装备存档读取失败。请检查文件占用或权限后点击「重试加载」[E208]";
        case StoreIssue::CloudRead: return "Steam 云存档读取失败。请等待同步完成后点击「重试加载」[E212]";
        case StoreIssue::Unavailable: return "当前无法操作装备库，请检查文件占用和同步状态后重试 [E219]";
        case StoreIssue::UpgradePending: return "旧版存档已升级，新版主存档还未同步到位 [E301]";
        case StoreIssue::LegacyMissing: return "已找到旧版装备改动记录，旧版主存档 items.gsv 还未同步到位 [E301]";
        case StoreIssue::Incomplete: return "存档尚未同步完整，目前只能查看较早的完整存档 [E301]";
        case StoreIssue::ContinueFailed: return "未能保存旧存档，请检查磁盘空间或 Steam 同步状态后重试 [E301]";
        case StoreIssue::BrokenVault: return "两份主存档都已损坏。请先检查同步和文件占用后重试，确认无法恢复后再重置仓库 [E308]";
        case StoreIssue::ResetFailed: return "写入空仓库失败，请检查文件权限或 Steam 同步状态后重试 [E308]";
        case StoreIssue::BrokenLegacy: return "旧版 items.gsv 损坏或格式过旧，无法自动升级。已保留原文件，可选择新建空仓库 [E701]";
        case StoreIssue::FilesChanged: return "存档文件已变化，已取消覆盖并重新加载。请确认最新状态 [W115]";
        case StoreIssue::ModeChanged: return "游戏云存档设置已变更，返回主菜单后将自动切换装备库 [W106]";
        case StoreIssue::RemovalPending: return "装备已放入共享仓库，正在等待盒子同步移除记录。若长时间未恢复，请重启游戏 [E505]";
        case StoreIssue::DeleteWrite: return "删除装备写入存档失败，请检查文件占用或 Steam 同步状态后重试 [E507]";
        case StoreIssue::DeleteChanged: return "装备状态或当前模式已变更，本次删除已取消 [E512]";
        case StoreIssue::ImportTarget: return "无法确定导入目标，请确认账号和云存档设置后重启游戏 [E601]";
        case StoreIssue::ImportClaim: return "无法接收导入文件，请检查文件占用和权限后重启游戏 [E602]";
        case StoreIssue::ImportBlocked: return "当前装备库暂不可写，请先处理顶部提示后重启游戏继续导入 [E603]";
        case StoreIssue::ImportOpen: return "无法打开导入文件，请关闭占用程序并检查权限后重启游戏 [E605]";
        case StoreIssue::ImportRead: return "导入文件读取失败，原文件已保留。请检查文件是否完整可读 [E606]";
        case StoreIssue::ImportHeader: return "导入文件头损坏或版本不兼容，请退出游戏移走文件后重新生成 [E607]";
        case StoreIssue::ImportFull: return "导入后将超过 50 万件上限，请腾出空间后重启游戏 [E608]";
        case StoreIssue::ImportId: return "装备库编号已达上限，无法继续导入。原文件已保留 [E609]";
        case StoreIssue::ImportSize: return "导入后存档体积过大，请减少本次导入的装备数量 [E610]";
        case StoreIssue::ImportWrite: return "写入装备库失败，原导入文件已保留。确认装备库可写后重启游戏即可自动重试 [E611]";
        case StoreIssue::ImportCleanup: return "导入文件未能自动清理，请退出游戏后手动移走 [E612]";
        case StoreIssue::ImportRecord: return "导入文件中的装备记录损坏，请退出游戏移走文件后重新生成 [E613]";
        case StoreIssue::ImportTail: return "导入文件尾部长度异常，请退出游戏移走文件后重新生成 [E614]";
    }
    return "";
}

std::string describe(StoreIssue issue, const StoreStatus& state) {
    std::string text = issueText(issue);
    if (issue == StoreIssue::NewerVersion)
        text = "存档版本为 v" + std::to_string(state.unsupportedVersion) + "。" + text;
    if (issue == StoreIssue::UpgradePending || issue == StoreIssue::LegacyMissing || issue == StoreIssue::Incomplete) {
        text += state.mode == GameCloudState::Enabled ? "。请退出游戏，等待 Steam 云同步完成后重开。"
                                                     : "。请检查文件占用和同步进度后点击「重试加载」。";
    }
    return text;
}

StoreStatusView storeView(const StoreStatus& state) {
    StoreStatusView view;
    view.modeLabel = modeName(state.mode);
    view.writable = state.writable;
    view.blockReason = describe(state.issue, state);
    if (state.recoveredLog)
        view.notice = "最近的改动记录异常，已自动恢复到最近完整状态，可能丢失少量近期变动 [W114]";
    if (state.syncOff) {
        if (!view.notice.empty()) view.notice += "。";
        view.notice += "Steam 云同步已关闭，当前仅保存在本机 Steam 目录。重新开启后，请等同步完成再换电脑 [W113]";
    }
    view.primaryAction = state.primaryAction;
    view.secondaryAction = state.secondaryAction;
    if (state.primaryAction == StoreRecoveryAction::RetryReload) view.primaryLabel = "重试加载";
    if (state.secondaryAction == StoreRecoveryAction::ForceContinueOldBase) {
        view.secondaryLabel = "放弃未同步改动，以当前旧存档继续";
        view.secondaryConfirmText = "这将放弃其他设备尚未同步的近期改动，包括可能刚导入的 IAGD 装备。建议先退出等待同步完成。确认以本机旧存档继续吗？";
    } else if (state.secondaryAction == StoreRecoveryAction::ResetEmptyVault) {
        if (state.issue == StoreIssue::BrokenLegacy) {
            view.secondaryLabel = "跳过旧档，新建空仓库继续使用";
            view.secondaryConfirmText = "旧版 items.gsv 文件会原样保留。确认新建空仓库吗？";
        } else {
            view.secondaryLabel = "重置为空仓库并继续";
            view.secondaryConfirmText = "这将覆盖损坏的主存档并新建空仓库，操作不可撤销。确认重置吗？";
        }
    }
    return view;
}

std::string importText(const StoreStatus& state) {
    const auto& result = state.imported;
    if (!result.completed) return issueText(result.issue);
    std::string text = std::string(modeName(state.mode)) + "导入完成。";
    if (result.added == 0)
        text += "这批装备共 " + std::to_string(result.skipped) + " 件，库中都已存在，未重复添加。";
    else
        text += "新增 " + std::to_string(result.added) + " 件，跳过已有装备 " + std::to_string(result.skipped) + " 件。";
    return text + issueText(result.issue);
}

std::string refreshText(const RefreshFailure& result) {
    switch (result.reason) {
    case DescRebuildFailReason::None:
        if (result.failed == 0) return {};
        if (result.failed == result.total)
            return "上次刷新缓存全部 " + std::to_string(result.failed) +
                   " 件装备均未能生成属性，请确认当前角色世界与 Mod 后重试 [E408]";
        return "上次刷新缓存有 " + std::to_string(result.failed) + " 件装备未能生成属性，其余装备已更新 [E406]";
    case DescRebuildFailReason::SourceChanged:
        return "刷新缓存期间游戏数据或 Mod 发生变化，本轮刷新已放弃，请重试 [E417]";
    case DescRebuildFailReason::OpenTempFailed:
        return "装备属性已读取，但无法创建本地临时缓存文件（请检查目录权限或磁盘空间）[E413]";
    case DescRebuildFailReason::WriteFailed:
        return "装备属性已读取，但写入本地临时缓存失败（请检查磁盘空间后重试）[E414]";
    case DescRebuildFailReason::StaleRejected:
        return "刷新缓存期间装备库发生变动，本次已保留旧缓存，请稍后重试 [E415]";
    case DescRebuildFailReason::ReplaceFailed:
    default:
        return "装备属性已读取，但替换本地缓存失败（可能正被其他程序占用），请稍后重试 [E407]";
    }
}

const char* repairText(DescRebuildFailReason reason) {
    switch (reason) {
    case DescRebuildFailReason::None:
        return "";
    case DescRebuildFailReason::NotReady:
        return "检索索引修复失败，装备库尚未完成初始化，请稍后重试 [E412]";
    case DescRebuildFailReason::OpenTempFailed:
        return "检索索引修复失败，无法创建临时缓存文件，请检查目录权限或磁盘空间后重试 [E409]";
    case DescRebuildFailReason::WriteFailed:
        return "检索索引修复失败，写入临时缓存库失败，请检查磁盘空间后重试 [E410]";
    case DescRebuildFailReason::StaleRejected:
        return "检索索引修复失败，期间装备库持续变动，请等待存取完成后重试 [E411]";
    case DescRebuildFailReason::ReplaceFailed:
    default:
        return "检索索引修复失败，目标缓存文件可能正被其他程序占用或无写入权限，请稍后重试 [E404]";
    }
}

std::string protectionText(const char* code) {
    const char* detail = std::string_view(code) == "E133"
        ? "临时装备未能交还引擎，盒子已切换为只读保护。请重启游戏后再试"
        : "游戏版本不兼容，盒子已切换为只读保护。仍可查看和搜索，请更新盒子";
    return std::string(detail) + " [" + code + "]";
}
}  // namespace gdia::messages
