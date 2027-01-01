#pragma once

#include <cstdint>

namespace gdia {

// 编号用于日志和支持记录。同一编号下需要不同处理的情况，分别用枚举表达。
// 启动、版本检查、运行保护
// E101 E102 E103 E104 E105 E106 E107 E108 E109 E110 E111 E112 E113 E114 E115 E116 E117 E118 E119 E120 E121 E122 E123 E124 E125 E126 E127 E128 E129 E130 E131 E132 E133
// 资源、查询与刷新
// E225 E401 E402 E403 E404 E405 E406 E407 E408 E409 E410 E411 E412 E413 E414 E415 E416 E417 E418
// 装备操作与非阻断提示
// E501 E502 E503 E504 E508 E509 E510 E511
// W101 W102 W103 W104 W105 W107 W108 W109 W111 W112 W113 W114
enum class StoreIssue : uint8_t {
    None,
    MissingRoot,  // E201
    CloudUnknown,  // E202
    CloudUnreadable,  // E203
    NewerVersion,  // E204
    SteamUnavailable,  // E205
    CloudLocked,  // E206
    LocalLocked,  // E207
    LocalRead,  // E208
    CloudRead,  // E212
    Unavailable,  // E219
    UpgradePending,  // E301
    LegacyMissing,  // E301
    Incomplete,  // E301
    ContinueFailed,  // E301
    BrokenVault,  // E308
    ResetFailed,  // E308
    BrokenLegacy,  // E701
    FilesChanged,  // W115
    ModeChanged,  // W106
    RemovalPending,  // E505
    DeleteWrite,  // E507
    DeleteChanged,  // E512
    ImportTarget,  // E601
    ImportClaim,  // E602
    ImportBlocked,  // E603
    ImportOpen,  // E605
    ImportRead,  // E606
    ImportHeader,  // E607
    ImportFull,  // E608
    ImportId,  // E609
    ImportSize,  // E610
    ImportWrite,  // E611
    ImportCleanup,  // E612
    ImportRecord,  // E613
    ImportTail,  // E614
};

enum class DescRebuildFailReason : uint8_t {
    None = 0,
    StaleRejected,
    OpenTempFailed,
    WriteFailed,
    ReplaceFailed,
    SourceChanged,
    NotReady,
};

struct ImportResult {
    StoreIssue issue = StoreIssue::None;
    uint32_t added = 0;
    uint32_t skipped = 0;
    bool completed = false;
};

}  // namespace gdia
