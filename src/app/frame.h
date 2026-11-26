#pragma once
namespace gdia {
namespace app {

// 游戏线程的每帧管线（由 GameEngine::Update 钩子调用）：
// 轮询世界/仓库 → 测试开关 → 暂停 → 指纹/刷新/图标/取回。
// 顺序是正确性的一部分，别在别处插入游戏调用。
void onGameFrame(void* engine);

}  // namespace app
}  // namespace gdia
