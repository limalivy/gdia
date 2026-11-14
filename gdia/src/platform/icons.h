#pragma once
// 图标：**唯一 owner**。`.icon` 磁盘缓存、GPU 纹理表、待处理队列都在这里，
// 别在别处 DeleteFileA、也别自己 Release——否则就是"取回之后显存不还"那种坑。
//
// 线程分工：
//   游戏线程  onCaptured / onRemoved   只登记（拿到 SRV 或贴图名），不做 GPU 操作
//   渲染线程  pump / loadAll / srvOf   复制、上传、落盘、释放，按帧推进
#include <cstdint>
#include <string>
#include <vector>

#include "gdia.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

namespace gdia {
namespace icons {

void init(const std::string& storeDir);   // 记录 %LOCALAPPDATA%\GDIA

// 游戏线程：捕获一件。srv 是游戏贴图（可为空，此时只有贴图名走 arc 兜底）；
// materiaRecord 是镶嵌物的 dbr 路径（没有就传空），小图由 ARZ 的 relicBitmap 解析
void onCaptured(uint32_t id, void* srv, const char* texName, const char* materiaRecord);
// 游戏线程：取回/删除一件。删 .icon 文件 + 排队释放 GPU 纹理（唯一出口）
void onRemoved(uint32_t id);

// 渲染线程：推进队列（复制 SRV、上传、落盘、释放待释放的纹理）
void pump(ID3D11Device* dev, ID3D11DeviceContext* ctx);

// 渲染线程：启动时读 icons\*.icon / *.ovl；缺图的按 baseRecord / materiaRecord
// 从 Items.arc 补（调用前 arc/arz 必须已 openAll）
void loadAll(ID3D11Device* dev, ID3D11DeviceContext* ctx, const std::vector<ItemRecord>& items);

// 渲染线程：面板取图（没有就返回空，调用方画占位块）
ID3D11ShaderResourceView* srvOf(uint32_t id, uint32_t* w, uint32_t* h);

// 渲染线程：面板取镶嵌物小图（没有就返回空；画在物品图标右下角）
ID3D11ShaderResourceView* srvOverlayOf(uint32_t id, uint32_t* w, uint32_t* h);

size_t count();   // 已加载数量（日志用）

}  // namespace icons
}  // namespace gdia
