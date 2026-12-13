#pragma once
// 解析 database.arz 及其资料片库，读取 DBR 的类型和贴图等字段。
// 格式依据 iagd 的 Parser/Arz（ARZ v3 头 + 记录表 + 字符串表 + 每记录 LZ4）。
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace gdia {
namespace text { struct Color; }
namespace arz {

// 打开游戏目录下的 database.arz 与 gdx*/database/*.arz（DLC 覆盖基础库）
bool openAll(const std::string& gameDir);
void close();
bool isOpen();
size_t recordCount();

// 独立于渲染线程的索引及文件句柄。回调内的字段视图随记录读取结束失效。
using FieldVisitor = std::function<void(std::string_view name, std::string_view value,
                                         double number, bool isText, unsigned index)>;
using RecordReader = std::function<void(const FieldVisitor&)>;
using RecordVisitor = std::function<void(std::string_view path, std::string_view type,
                                          const RecordReader&)>;
bool scan(const std::string& gameDir, const std::vector<std::string>& overlays,
          const RecordVisitor& visit);

// 装备分类用的 Class 字段。由渲染线程查询，返回值在资源库关闭前有效。
std::string_view classOf(const std::string& recordPath);

// 渲染线程按 GameTextClass 查询游戏字体样式的默认颜色。
const text::Color* textStyleColor(uint32_t cls);

// 返回该 record 的 bitmap 字段（例如 "items/gearweapons/melee2h/bitmaps/a12_axe2h001.tex"）
std::string bitmapOf(const std::string& recordPath);

// 镶嵌物小图：完整镶嵌物取 relicBitmap，碎片取 shardBitmap
// （对应游戏 ItemRelic::GetBitmap 的选择规则；装备的 materiaRecord 一般已完整）
std::string relicBitmapOf(const std::string& recordPath);

}  // namespace arz
}  // namespace gdia
