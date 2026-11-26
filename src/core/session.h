#pragma once
// 面板会话状态：可见性 / 暂停 / F8 / ESC 的规则收在这里（纯函数，可离线测）。
// 实机规则见 README「仓库打开时不允许开面板」与「面板打开时暂停游戏世界」。
namespace gdia {
namespace session {

struct World {
    bool engineReady = false;
    bool playerAlive = false;   // 角色在世界中（选人/主菜单为 false）
    bool stashOpen = false;     // **共享**仓库打开
    bool refreshBusy = false;   // 正在重建描述缓存
};

struct State {
    bool wanted = false;    // 用户意图（F8 切换出来的）
    bool visible = false;   // 实际绘制（由 wanted + 世界状态推导）
    bool paused = false;    // 面板可见 → 请求暂停游戏时间
};

// 处理一次 UI 事件后重算状态：
//   toggle = F8 刚按下（仅在“在世界中 + 仓库关闭 + 不在重建”时生效）
//   close  = ESC（重建期间忽略，避免把进度条关掉）
State step(State in, const World& w, bool toggle, bool close);

}  // namespace session
}  // namespace gdia
