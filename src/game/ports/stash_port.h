#pragma once
#include <cstddef>

namespace gdia::game::ports {

using AddItemCallback = bool (*)(void*, const void*, void*, bool);
AddItemCallback bindOriginalAddItem(AddItemCallback fn);
bool callOriginalAddItem(void* sack, const void* pos, void* item, bool skipSound);

size_t transferSackCount(void* engine);
void* intakeSack(void* engine);
void* returnTargetSack(void* engine, size_t* pageOut = nullptr, size_t* pagesOut = nullptr);
void* findReturnPosition(void* engine, void* item, float outRect[4],
                         size_t* pageOut = nullptr, size_t* pagesOut = nullptr);

}  // namespace gdia::game::ports
