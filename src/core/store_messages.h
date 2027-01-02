#pragma once
#include "core/store_types.h"

namespace gdia::messages {
const char* issueText(StoreIssue issue);
std::string describe(StoreIssue issue, const StoreStatus& state);
StoreStatusView storeView(const StoreStatus& state);
std::string importText(const StoreStatus& state);
std::string refreshText(const RefreshFailure& result);
const char* repairText(DescRebuildFailReason reason);
std::string protectionText(const char* code);
}  // namespace gdia::messages
