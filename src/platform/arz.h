#pragma once
// 解析 database.arz 及其资料片库，读取 DBR 的类型和贴图等字段。
// 格式依据 iagd 的 Parser/Arz（ARZ v3 头 + 记录表 + 字符串表 + 每记录 LZ4）。
#include <cstdint>
#include <string>
#include <string_view>

namespace gdia {
namespace text { struct Color; }
namespace arz {

// 打开游戏目录下的 database.arz 与 gdx*/database/*.arz（DLC 覆盖基础库），
// 可选叠加活跃 Mod（mods\<modName>\database\*.arz）。
bool openAll(const std::string& gameDir, const std::string& modName = {});
void close();
bool isOpen();
size_t recordCount();
const std::string& activeMod();

// 装备分类用的 Class 字段。返回值在资源库关闭前有效。
std::string_view classOf(const std::string& recordPath);

// 底材品级用的 itemClassification 字段（如 Rare / Epic / Legendary / Common / Broken）。
std::string_view classificationOf(const std::string& recordPath);

// 零内部偏移入库准入判定：仅接受可装备类（护甲/饰品/武器/盾副手/遗物）。
bool isEquipmentClass(std::string_view cls);

// 离线检查 DBR 是否声明 soulbound=1（替代 Game.dll!Item::IsSoulboundInDBR）。
bool isSoulboundInDbr(const std::string& recordPath);

// 启动活体自检样本（优先使用原版盐袋 a00_necklace.dbr + 合法前缀 + 适用附魔，兼容 Mod 缺省回退）。
struct SelfTestSamples {
    std::string baseItem;        // 必选：非灵魂绑定可装备物品
    std::string prefixRecord;    // 可选：带名称的前缀（验证 prefixRecord 偏移语义）
    std::string amuletEnchant;   // 可选：适用项链且 soulbound=1 的附魔（验证 enchantmentRecord + IsSoulbound）
};
bool findSelfTestSamples(SelfTestSamples& out);

// 按 GameTextClass 查询游戏字体样式的默认颜色。
const text::Color* textStyleColor(uint32_t cls);

// 返回该 record 的 bitmap 字段（例如 "items/gearweapons/melee2h/bitmaps/a12_axe2h001.tex"）
std::string bitmapOf(const std::string& recordPath);

// 镶嵌物小图：完整镶嵌物取 relicBitmap，碎片取 shardBitmap
std::string relicBitmapOf(const std::string& recordPath);

}  // namespace arz
}  // namespace gdia
