#pragma once
// SQLite 描述检索库 Schema 常量与列下标单一事实源（消除多处硬编码版本号 2 与数字下标）。

namespace gdia::store_detail {

inline constexpr int kDescSchemaVersionInt = 2;
inline constexpr const char* kDescSchemaVersion = "2";
inline constexpr const char* kDescStatsVersion = "2";

// descRebuild 复用旧缓存查询 SELECT 列下标（与 IndexWriter::copyCached 严格对称）
namespace PriorDescCol {
inline constexpr int kId = 0;
inline constexpr int kHardcore = 1;
inline constexpr int kLevelReq = 2;
inline constexpr int kRarityIdx = 3;
inline constexpr int kRarityCls = 4;
inline constexpr int kTypeLabel = 5;
inline constexpr int kFlags = 6;
inline constexpr int kName = 7;
inline constexpr int kNameLines = 8;
inline constexpr int kBitmap = 9;
inline constexpr int kSearchText = 10;
inline constexpr int kStatsBlob = 11;
inline constexpr int kLinesBlob = 12;
inline constexpr int kItemDescCopyCount = 11;  // 列 0..10 原样复制到 item_desc(1..11)
}  // namespace PriorDescCol

// item_desc INSERT 绑定参数序号（1-based）
namespace InsertDescBind {
inline constexpr int kId = 1;
inline constexpr int kHardcore = 2;
inline constexpr int kLevelReq = 3;
inline constexpr int kRarityIdx = 4;
inline constexpr int kRarityCls = 5;
inline constexpr int kTypeLabel = 6;
inline constexpr int kFlags = 7;
inline constexpr int kName = 8;
inline constexpr int kNameLines = 9;
inline constexpr int kBitmap = 10;
inline constexpr int kSearchText = 11;
inline constexpr int kContentKey = 12;
}  // namespace InsertDescBind

}  // namespace gdia::store_detail
