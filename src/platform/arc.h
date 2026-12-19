#pragma once
// 读 Grim Dawn 的 .arc 资源包（基础 + 资料片 gdx1/2/3），取出 .tex 贴图并解析成像素。
// 格式依据 iagd 的 Parser/Arc（ARCHeader/Record/FilePart + LZ4 block）。
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace gdia {
namespace arc {

struct TexImage {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t dxgiFormat = 0;   // D3D11 格式，0 表示不支持
    uint32_t rowPitch = 0;
    std::vector<uint8_t> pixels;
};

// LZ4 block 解压（.arc 数据块和 .arz 记录体都是这个格式）
bool lz4Decompress(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, size_t outLen);

// 打开本体、资料片及可选活跃 Mod（mods\<modName>\resources\*.arc）的贴图资源包。
bool openAll(const std::string& gameDir, const std::string& modName = {});
void close();
bool isOpen();
size_t entryCount();
const std::string& activeMod();

// 按名字取文件原始字节（自动在多个包里找，DLC 覆盖基础包）
bool extract(const std::string& name, std::vector<uint8_t>& out);

// 本地化图鉴在自己的线程上打开独立的文本包。
bool scanText(const std::string& path,
              const std::function<void(std::string_view, std::string_view)>& visit);

// 读取社区汉化包 localization/*.zip 内的 .def / .txt 文本（无第三方依赖，支持 Store 与 Deflate）。
bool scanZipText(const std::string& zipPath,
                 const std::function<void(std::string_view, std::string_view)>& visit);

// .tex = 12 字节 GD 头 + "DDSR" + 124 字节 DDS 头 + 像素
bool decodeTex(const std::vector<uint8_t>& tex, TexImage& img);

// 把游戏给的贴图名解析成包里真实存在的名字（补 .tex / 去 records/、items/ / 大小写）
std::string resolve(const std::string& raw);

// 便捷：按名字取贴图
bool loadTex(const std::string& name, TexImage& img);

}  // namespace arc
}  // namespace gdia
