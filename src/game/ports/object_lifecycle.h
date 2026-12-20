#pragma once
// 托管游戏对象生命周期门面：统一收口 CreateItem 临时物品与 Engine ObjectManager 延迟回收。
// 遵循“谁托管、谁回收”原则，严禁手工析构或直接 free 游戏对象内存。

#include <cstdint>

#include "core/item.h"

namespace gdia::game::ports {

// 将未交付给游戏世界/仓库的托管对象交还 Engine.dll ObjectManager 延迟销毁队列。
bool recycleObject(void* obj);
bool canCreateManagedItem();
uint32_t pendingDeletedCount();
void drainDeletedObjects(uint32_t maxCount);

// 全项目唯一的临时游戏物品 RAII 句柄（合并原 bridge::TempItem 与 filter_runtime::ScopedTempItem）。
class ManagedItem {
public:
    ManagedItem() = default;
    explicit ManagedItem(void* item) : item_(item) {}
    ~ManagedItem() { reset(); }

    ManagedItem(const ManagedItem&) = delete;
    ManagedItem& operator=(const ManagedItem&) = delete;

    ManagedItem(ManagedItem&& other) noexcept : item_(other.item_) { other.item_ = nullptr; }
    ManagedItem& operator=(ManagedItem&& other) noexcept {
        if (this != &other) {
            reset();
            item_ = other.item_;
            other.item_ = nullptr;
        }
        return *this;
    }

    void* get() const { return item_; }
    explicit operator bool() const { return item_ != nullptr; }

    // 对象已正式交付游戏（例如 AddItem 成功）后调用，放弃本地回收责任。
    void* release() {
        void* p = item_;
        item_ = nullptr;
        return p;
    }

    bool reset(void* next = nullptr) {
        bool destroyed = false;
        if (item_ && item_ != next) destroyed = recycleObject(item_);
        item_ = next;
        return destroyed;
    }

private:
    void* item_ = nullptr;
};

// 从 ItemRecord 构建临时物品；bareOnly=true 时剥离镶嵌物与附魔用于裸装属性对比。
ManagedItem createTempItem(const ItemRecord& record, bool bareOnly = false);

}  // namespace gdia::game::ports
