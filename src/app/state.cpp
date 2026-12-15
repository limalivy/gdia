// 共享运行时状态：面板侧（ui）与游戏侧（game）都要读写的那几个标志。
// 单独一个 TU 定义，避免再有“谁定义了这个全局”的问题。
#include "gdia.h"

namespace gdia {

volatile long g_panelBlockInput = 0;
volatile long g_panelBlockKeyboard = 0;
volatile long g_wantPause = 0;
volatile long g_worldAlive = 0;
volatile long g_hardcore = 0;    // 当前角色是否专家模式（HC）：1=专家 0=普通
volatile long g_panelVisible = 0;
volatile long g_requestClosePanel = 0;
volatile long g_requestEscape = 0;
volatile long g_stashOpen = 0;   // 共享仓库是否打开，每帧用 IsTransferOpen() 刷新
RECT g_panelRect = {0, 0, 0, 0};

volatile long g_captured = 0;
volatile long g_updateTid = 0;
volatile long g_returned = 0;
void* g_engine = nullptr;

}  // namespace gdia
