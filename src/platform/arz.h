#pragma once
// 解析 database.arz 及其资料片库，读取 DBR 的类型和贴图等字段。
// 格式依据 iagd 的 Parser/Arz（ARZ v3 头 + 记录表 + 字符串表 + 每记录 LZ4）。
#include <cstdint>
#include <string>
#include <string_view>
#include <optional>
#include <vector>
#include "core/text.h"

namespace gdia {
namespace arz {

// 打开游戏目录下的 database.arz 与 gdx*/database/*.arz（DLC 覆盖基础库），
// 可选叠加活跃 Mod（mods\<modName>\database\*.arz）。
bool openAll(const std::string& gameDir, const std::string& modName = {});
void close();
bool isOpen();
size_t recordCount();

// 装备分类用的 Class 字段。返回副本，切换数据库后仍有效。
std::string classOf(const std::string& recordPath);

// 底材品级用的 itemClassification 字段（如 Rare / Epic / Legendary / Common / Broken）。
std::string classificationOf(const std::string& recordPath);

// 零内部偏移入库准入判定：仅接受可装备类（护甲/饰品/武器/盾副手/遗物）。
bool isEquipmentClass(std::string_view cls);

// 离线检查 DBR 是否声明 soulbound=1（替代 Game.dll!Item::IsSoulboundInDBR）。
bool isSoulboundInDbr(const std::string& recordPath);

// 查询结果按值返回，释放锁后不保留数据库中的引用。
std::vector<std::string> recordPaths(std::string_view prefix, size_t limit);
bool hasTextField(const std::string& path, const char* name);
bool flag(const std::string& path, const char* name);

// 按 GameTextClass 查询游戏字体样式的默认颜色。
std::optional<text::Color> textStyleColor(uint32_t cls);

// 返回该 record 的 bitmap 字段（例如 "items/gearweapons/melee2h/bitmaps/a12_axe2h001.tex"）
std::string bitmapOf(const std::string& recordPath);

// 镶嵌物小图：完整镶嵌物取 relicBitmap，碎片取 shardBitmap
std::string relicBitmapOf(const std::string& recordPath);

}  // namespace arz
}  // namespace gdia
