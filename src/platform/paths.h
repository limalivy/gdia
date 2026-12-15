#pragma once
// 路径与数据指纹：游戏根目录、以及“游戏数据有没有变过”的轻量判定。
#include <string>
#include <string_view>
#include <vector>

namespace gdia {
namespace platform {

// 将可能为 UTF-8（离线测试）或 Windows CP_ACP（如 getenv("LOCALAPPDATA")）的路径统一转换为 UTF-16 / UTF-8。
// 先以 CP_UTF8 | MB_ERR_INVALID_CHARS 严格校验，失败时回退 CP_ACP，避免中文用户名下乱码或双转码。
std::wstring pathToWide(std::string_view path);
std::string pathToUtf8(std::string_view path);

// 游戏根目录（x64 的上一级）；取不到返回空串。首次调用后缓存。
const std::string& gameRoot();

// 资料片目录（gdx1、gdx2…，按编号升序）。不写死 gdx1/2/3：
// 以后新增资料片只要目录名是 gdx<数字>，ARC/ARZ/数据指纹会自动带上。
std::vector<std::string> expansionDirs();
std::vector<std::string> expansionDirs(const std::string& root);

// 试炼场目录（mods\survivalmode + survivalmode<数字>），仅补充主线未包含的试炼场专属记录。
std::vector<std::string> survivalDirs();
std::vector<std::string> survivalDirs(const std::string& root);

// 全部官方 DLC 叠加目录（用于指纹与资源扫描）。
std::vector<std::string> dlcDirs();
std::vector<std::string> dlcDirs(const std::string& root);

// 约 30 个文件（ARZ / Text_*.arc / mods / Game.dll）的「大小 + 修改时间」拼接。
// 只查文件属性，不读内容；数据更新/汉化包/校验重下都会让它变化。
std::string buildDataStamp();
std::string buildCodexDataStamp();

// 排查用：打印第一处不同的行（最多 6 行，不做完整 diff）
void logStampDiff(const std::string& a, const std::string& b);

}  // namespace platform
}  // namespace gdia
