#pragma once
#include <cstddef>

namespace gdia::game::ports {

// 首次发生不兼容时通知宿主。告警只携带编号，宿主决定怎样提示用户。
using AbiAlert = void (*)(const char* code);
void setAbiAlert(AbiAlert callback);
enum class AbiFailure { Replica, DisplayText, SelfTest, Recycle };
bool latchAbiFailure(AbiFailure failure, const char* code, bool duringSelfTest = false);

bool replicaLayoutMismatch();
bool displayTextLayoutMismatch();
const char* displayTextDegradeCode();  // 展示文本局部降级编号（E108~E110、E122~E130），不触发全局只读保护
// 运行期探测锁存的 GameTextLine 元素步长（未探测前默认 64B，自检自动适应 56/64/72/80... 等尾部扩容版本）
size_t gameTextLineStride();
bool gameTextLineStrideProbed();
void setGameTextLineStride(size_t stride);
bool selfTestFailed();
bool abiReadOnlyLock();
const char* abiLockCode();  // 返回首个触发只读保护的唯一问题编号（E105~E110、E115~E133），未触发返回 nullptr
void resetAbiGuardsForTest();

}  // namespace gdia::game::ports
