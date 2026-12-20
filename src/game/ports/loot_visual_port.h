#pragma once
// 装备过滤视觉与音效门面（严格分层）：
// - L0 零写入层：破损判定、可见性/音效/光柱开关抑制、内部回填音效屏蔽，0 处活对象写入；
// - L1 受版本守卫样式层（CapFilterVisualOverride）：自定义光柱/小地图换色的作用域品质覆写
//   （读旧值全部改用导出 getter）与具名 Engine.dll!Actor::Detach 特效回收，
//   已彻底消除高危持久化位 Item+0xB88 写入。

#include <cstdint>

#include "core/filter_model.h"
#include "game/api.h"

namespace gdia::game::ports {

bool isBrokenItem(const void* item);
bool visualOverrideAvailable();

// 内部回填/取回调用原版 AddItem 时屏蔽 PlayDropSound 过滤钩子，避免回填音效被当作地面掉落（G06）。
class ScopedSuppressDropSoundFilter {
public:
    ScopedSuppressDropSoundFilter();
    ~ScopedSuppressDropSoundFilter();
    ScopedSuppressDropSoundFilter(const ScopedSuppressDropSoundFilter&) = delete;
    ScopedSuppressDropSoundFilter& operator=(const ScopedSuppressDropSoundFilter&) = delete;
private:
    bool prev_ = false;
};
bool isDropSoundFilterSuppressed();

// L1 作用域品质覆写：
// - 读旧值全部走 GetItemClassification(true/false) / GetPrefixClassification / GetSuffixClassification；
// - 仅当 CapFilterVisualOverride 启用且目标品质有效时才执行作用域写入，析构无条件恢复。
class ScopedItemClassOverride {
public:
    ScopedItemClassOverride(void* item, int32_t targetGameClass);
    ~ScopedItemClassOverride();
    ScopedItemClassOverride(const ScopedItemClassOverride&) = delete;
    ScopedItemClassOverride& operator=(const ScopedItemClassOverride&) = delete;

    bool active() const { return active_; }

private:
    friend class ScopedRestoreOriginalItemClass;
    const void* item_ = nullptr;
    bool active_ = false;
    int32_t* pEff_ = nullptr;
    int32_t* pBase_ = nullptr;
    int32_t* pPre_ = nullptr;
    int32_t* pSuf_ = nullptr;
    int32_t savedEff_ = 0, savedBase_ = 0, savedPre_ = 0, savedSuf_ = 0;
    int32_t overEff_ = 0, overBase_ = 0, overPre_ = 0, overSuf_ = 0;
    ScopedItemClassOverride* prev_ = nullptr;
};

// 小地图等 Hook 临时改写品质后重入 Item::PassLootFilter 时，临时还原真实品质再求值/透传原版。
class ScopedRestoreOriginalItemClass {
public:
    explicit ScopedRestoreOriginalItemClass(const void* item);
    ~ScopedRestoreOriginalItemClass();
    ScopedRestoreOriginalItemClass(const ScopedRestoreOriginalItemClass&) = delete;
    ScopedRestoreOriginalItemClass& operator=(const ScopedRestoreOriginalItemClass&) = delete;

private:
    ScopedItemClassOverride* ov_ = nullptr;
};

// 清理物品当前挂载的循环光柱 (+0xB78) 与周期闪光 (+0xB70)：
// 使用 Engine.dll 具名 Actor::Detach + ObjectManager::DestroyObjectEx，绝不修改持久化请求位 +0xB88。
bool destroyBeamOnItem(void* item);
bool canReplaceBeam();

// L1 检查循环光柱槽 (+0xB78) 是否已有实例（仅在 CapFilterVisualOverride 启用时读取）。
bool hasActiveBeamLoop(const void* item);
// L1 调用原版 Item::CreateBeamLoop（供自定义光柱重建与切回 Keep 时使用）。
bool createVanillaBeamLoop(void* item);

}  // namespace gdia::game::ports
