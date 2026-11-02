#pragma once
// 钩子层对用例层暴露的少量能力（其余钩子函数都是 static）。
namespace gdia {

// 调原始 AddItem（绕过我们自己的钩子）；取回时把造出来的物品真正放进仓库
bool callOriginalAddItem(void* sack, const void* pos, void* item, bool skipSound);

}  // namespace gdia
