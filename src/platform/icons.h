#pragma once
// 图标：**唯一 owner**。按贴图资源路径去重 + 详情页按需懒加载 + 有界 LRU 纹理缓存。
// 所有图标统一通过 ARC 资源包（本体 + DLC + 活跃 Mod）离线解码上传，
// 已彻底移除 RenderTexture 256B 内存扫描与 D3D11 Staging 纹理回读。
#include <cstdint>
#include <string>

#include "gdia.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

namespace gdia {
namespace icons {

void init(const std::string& storeDir);
// 游戏线程检测到活跃 Mod 变更时请求渲染线程同步重载 ARC 资源包并清理解析缓存。
void requestModReload(const std::string& modName);

// 兼容通知接口（纹理按贴图键共享并由 LRU 统一管理生命周期）。
void onCaptured(uint32_t id, void* srv, const char* texName, const char* materiaRecord);
void onRemoved(uint32_t id);

// 渲染线程：绑定当前 D3D11 设备（零预加载、零阻塞）。
void prepare(ID3D11Device* dev, ID3D11DeviceContext* ctx);

// 渲染线程：每帧推进延迟释放队列（上帧 LRU 淘汰或设备切换的旧 SRV）与 Mod 资源包热重载。
void pump(ID3D11Device* dev, ID3D11DeviceContext* ctx);

// 渲染线程：按需获取装备主图标（命中 LRU 直接返回；未命中则从 ARC 单张解码并缓存）。
ID3D11ShaderResourceView* srvOf(const ItemRecord& item, uint32_t* w, uint32_t* h);

// 渲染线程：按需获取镶嵌物小图（复用同一 LRU 纹理池；画在物品图标右下角）。
ID3D11ShaderResourceView* srvOverlayOf(const ItemRecord& item, uint32_t* w, uint32_t* h);

size_t count();

}  // namespace icons
}  // namespace gdia
