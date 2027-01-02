#pragma once
// 存档业务会话门面（游戏侧操作装备本体的唯一入口）：
// 统一收敛开库、模式热切换、恢复、写前门禁、入库、取回预检/提交/补删、直接删除、定期切代与数据指纹协同。
// 业务层其余文件严禁直接 include platform/store_control.h 或直调 lib::add/remove/markReturned/replaceAll。

#include <cstdint>
#include <string>

#include "core/item.h"
#include "core/store_types.h"

namespace gdia::vault {

// 装备身份内容校验值（供删除与取回补删核对，防止同号异件误删）
uint64_t itemContentSignature(const ItemRecord& r);

// ---- 开库与环境异常（仅游戏线程）
void markOpenEnvFailed();
// 游戏线程在整库替换后通知宿主清理旧库的临时提示。
void setVaultChangedHandler(void (*handler)());
// 完成后端装配、首载 6 槽、发布库存快照、对齐指纹并同步界面状态
void openVault(const std::string& root, GameCloudState cloudState, const std::string& activeMod);

// ---- 写前门禁与入库（仅游戏线程）
bool hasBlockingIssue();
bool canDeposit(void* engine, bool refreshBusy);
bool depositItem(void* engine, bool refreshBusy, ItemRecord& r,
                 const char* source);

// ---- 取回三态预检、提交与补删（仅游戏线程）
enum class WithdrawCheck : uint8_t {
    Ready,      // 可写且装备仍在库中，允许放进游戏共享仓库
    Pause,      // 只读、云开关变动或正在等补删：保留队首，结束本批
    StaleItem,  // 当前库可写但该记录已不在库中：丢弃队首，继续下一件
};
WithdrawCheck checkWithdraw(void* engine, uint32_t id, uint64_t* vaultIdOut = nullptr);
// 仅在游戏 AddItem 成功后调用：标记已交付并写盘移除。
// 返回 true = 已移除；返回 false = 进入内存短时补删 [E505]，调用方须立即结束本批、绝不重调 AddItem。
bool commitWithdraw(uint32_t id, uint64_t vaultId, uint64_t contentSig);
// 返回 true = 当前仍有待补删记录阻塞正常取回；false = 无待补删（或刚补删成功/已失效清理）
bool retryPendingRemoval(void* engine, bool refreshBusy, uint64_t nowMs);
bool hasPendingRemoval();
bool canProcessInserts(void* engine, bool refreshBusy);

// ---- 直接删除（收口于存档会话内，消除外部双向互调）
enum class DeleteResult : uint8_t { Ok, PreconditionFailed, WriteFailed };
DeleteResult deleteItem(void* engine, uint32_t id, uint64_t expectedGen, uint64_t expectedSig, int playerMode);
bool isDeletePendingFor(uint32_t id);
void processDelete(bool refreshBusy);

// ---- 每帧调度与数据指纹协同（仅游戏线程，由 app/frame.cpp 推进）
void pollDataStamp(bool refreshBusy, uint64_t nowMs);
void processCloudModeSync(bool maintenanceBusy);
void processStoreRecovery(bool maintenanceBusy);
void processStoreCheckpoint(bool refreshBusy);

void setDataStampsAfterDescRebuild(const std::string& currentStamp, const std::string& savedStamp,
                                   bool hasCurrentModItems, bool markChangedWhenSavedEmpty);
std::string activeStorePath();

// ---- 面板侧只读状态与意图入口（由 app/LivePanelHost 与内部会话共用）
bool dataChanged();
bool cacheDetailsMissing();
StoreRecoveryUiState storeRecoveryUiState();
void requestStoreRecovery(StoreRecoveryAction action);
void dismissStoreNotice();
std::string storeModeLabel();
std::string storeSwitchNotice();
void dismissStoreSwitchNotice();
DeleteStatus deleteStatus();
const char* deleteFailMessage();
void requestDelete(uint32_t id);
void clearDeleteFailed();

void shutdown();
void resetForTest();

}  // namespace gdia::vault
