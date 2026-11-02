#pragma once
// 路径与数据指纹：游戏根目录、以及“游戏数据有没有变过”的轻量判定。
#include <string>

namespace gdia {
namespace platform {

// 游戏根目录（x64 的上一级）；取不到返回空串。首次调用后缓存。
const std::string& gameRoot();

// 约 30 个文件（ARZ / Text_*.arc / mods / Game.dll）的「大小 + 修改时间」拼接。
// 只查文件属性，不读内容；数据更新/汉化包/校验重下都会让它变化。
std::string buildDataStamp();

// 排查用：打印第一处不同的行（最多 6 行，不做完整 diff）
void logStampDiff(const std::string& a, const std::string& b);

}  // namespace platform
}  // namespace gdia
