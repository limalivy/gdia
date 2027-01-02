#include "core/session.h"

namespace gdia {
namespace session {

State step(State in, const World& w, bool toggle, bool close) {
    // F8：只要进了世界且共享仓库没开即允许切换（缓存刷新等 P3 维护不阻塞面板收起与存取）
    if (toggle && w.playerAlive && !w.stashOpen) in.wanted = !in.wanted;

    // ESC：随时允许收起面板去开共享仓库存/取装备
    if (close) in.wanted = false;

    in.visible = in.wanted && w.playerAlive && !w.stashOpen;
    return in;
}

}  // namespace session
}  // namespace gdia
