#pragma once
namespace gdia {
namespace app {

// 游戏线程的每帧管线（由 GameEngine::Update 钩子调用）：
// 轮询世界/仓库 → 指纹/刷新/云模式/冲突/删除/取回/检查点。
// 顺序是正确性的一部分，别在别处插入游戏调用。
void onGameFrame(void* engine);

// 仅供离线测试重置帧循环状态（进出世界计数、自检去重状态等）
void resetFrameLoopForTest();

}  // namespace app
}  // namespace gdia
