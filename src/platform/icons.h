#pragma once
// 图标：**唯一 owner**。按贴图资源路径去重 + 详情页按需懒加载 + 有界 LRU 纹理缓存。
// 面板同一帧最多只渲染 2 件装备（选中 + 固定），启动阶段不做全库预加载，
// 也不再按装备 ID 铺开几十万份重复的 .icon/.ovl 文件。
//
// 线程分工：
//   游戏线程  onCaptured / onRemoved   仅转交极少数无法走 ARC 的现抓 SRV，不做 GPU 操作
//   渲染线程  prepare / pump / srvOf   按需从 ARC/自定义缓存解码上传，LRU 淘汰延迟至下帧释放
#include <cstdint>
#include <string>

#include "gdia.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

namespace gdia {
namespace icons {

void init(const std::string& storeDir);   // 记录 %LOCALAPPDATA%\GDIB\...

// 游戏线程：捕获一件。仅当游戏给出了 SRV（例如 Mod 自定义贴图兜底）时才排队由渲染线程处理；
// 普通原版装备在面板展示时直接按 bitmapName/baseRecord 从 Items.arc 按需懒加载。
void onCaptured(uint32_t id, void* srv, const char* texName, const char* materiaRecord);
// 游戏线程：取回/删除一件。仅清理待处理队列中未消费的条目（纹理按贴图键共享，由 LRU 管理生命周期）。
void onRemoved(uint32_t id);

// 渲染线程：绑定当前 D3D11 设备（零预加载、零阻塞）。
void prepare(ID3D11Device* dev, ID3D11DeviceContext* ctx);

// 渲染线程：每帧推进释放队列（上帧 LRU 淘汰或设备切换的旧 SRV）与少量捕获任务。
void pump(ID3D11Device* dev, ID3D11DeviceContext* ctx);

// 渲染线程：按需获取装备主图标（命中 LRU 直接返回；未命中则从 ARC/自定义缓存单张解码并缓存）。
ID3D11ShaderResourceView* srvOf(const ItemRecord& item, uint32_t* w, uint32_t* h);

// 渲染线程：按需获取镶嵌物小图（复用同一 LRU 纹理池；画在物品图标右下角）。
ID3D11ShaderResourceView* srvOverlayOf(const ItemRecord& item, uint32_t* w, uint32_t* h);

size_t count();   // 当前 LRU 缓存中的纹理数量（日志用）

}  // namespace icons
}  // namespace gdia
