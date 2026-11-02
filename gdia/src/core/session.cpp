#include "core/session.h"

namespace gdia {
namespace session {

State step(State in, const World& w, bool toggle, bool close) {
    // F8：只有“进了世界、共享仓库没开、不在重建”才允许切换
    if (toggle && w.playerAlive && !w.stashOpen && !w.refreshBusy) in.wanted = !in.wanted;

    // ESC：重建期间不收（进度要一直看得见）
    if (close && !w.refreshBusy) in.wanted = false;

    in.visible = in.wanted && w.playerAlive && !w.stashOpen;
    in.paused = in.visible;
    return in;
}

}  // namespace session
}  // namespace gdia
