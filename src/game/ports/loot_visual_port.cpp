#include "game/ports/loot_visual_port.h"

#include "game/abi/version_spec.h"
#include "game/api.h"
#include "game/ports/object_lifecycle.h"
#include "game/symbols.h"

namespace gdia::game::ports {
namespace {

thread_local ScopedItemClassOverride* t_activeClassOverride = nullptr;
thread_local bool t_suppressDropSoundFilter = false;

}  // namespace

bool isBrokenItem(const void* item) {
    const auto& a = game::api();
    return item && a.getItemClassification &&
           a.getItemClassification(item, true) == abi::enumBridge().gameClassBroken;
}

bool visualOverrideAvailable() {
    return game::hasCapability(abi::CapFilterVisualOverride);
}

ScopedSuppressDropSoundFilter::ScopedSuppressDropSoundFilter() : prev_(t_suppressDropSoundFilter) {
    t_suppressDropSoundFilter = true;
}

ScopedSuppressDropSoundFilter::~ScopedSuppressDropSoundFilter() {
    t_suppressDropSoundFilter = prev_;
}

bool isDropSoundFilterSuppressed() {
    return t_suppressDropSoundFilter;
}

ScopedItemClassOverride::ScopedItemClassOverride(void* item, int32_t targetGameClass) : item_(item) {
    if (!item || targetGameClass < 0 || !visualOverrideAvailable()) return;
    const auto& a = game::api();
    if (!a.getItemClassification || !a.getPrefixClassification || !a.getSuffixClassification) return;

    // 读旧值全部走导出 getter（保留原始枚举值，绝不归一化），消除 4 处直接内存读取
    savedEff_  = a.getItemClassification(item, true);
    savedBase_ = a.getItemClassification(item, false);
    savedPre_  = a.getPrefixClassification(item);
    savedSuf_  = a.getSuffixClassification(item);

    const auto& br = abi::enumBridge();
    if (targetGameClass == br.gameClassDoubleRare) {
        overPre_ = br.gameClassRare;
        overSuf_ = br.gameClassRare;
        overBase_ = br.gameClassMagical;
        overEff_ = br.gameClassRare;
    } else if (targetGameClass == br.gameClassMiDoubleRare) {
        overPre_ = br.gameClassRare;
        overSuf_ = br.gameClassRare;
        overBase_ = br.gameClassRare;
        overEff_ = br.gameClassRare;
    } else {
        overPre_ = 0;
        overSuf_ = 0;
        overBase_ = targetGameClass;
        overEff_ = targetGameClass;
    }

    auto* raw = reinterpret_cast<uint8_t*>(item);
    pEff_  = reinterpret_cast<int32_t*>(raw + abi::GameLayout::kItemClassEffective);
    pBase_ = reinterpret_cast<int32_t*>(raw + abi::GameLayout::kItemClassBase);
    pPre_  = reinterpret_cast<int32_t*>(raw + abi::GameLayout::kItemPrefixClass);
    pSuf_  = reinterpret_cast<int32_t*>(raw + abi::GameLayout::kItemSuffixClass);

    *pPre_  = overPre_;
    *pSuf_  = overSuf_;
    *pBase_ = overBase_;
    *pEff_  = overEff_;

    prev_ = t_activeClassOverride;
    t_activeClassOverride = this;
    active_ = true;
}

ScopedItemClassOverride::~ScopedItemClassOverride() {
    if (!active_) return;
    t_activeClassOverride = prev_;
    *pEff_  = savedEff_;
    *pBase_ = savedBase_;
    *pPre_  = savedPre_;
    *pSuf_  = savedSuf_;
}

ScopedRestoreOriginalItemClass::ScopedRestoreOriginalItemClass(const void* item) {
    if (!item) return;
    for (auto* cur = t_activeClassOverride; cur; cur = cur->prev_) {
        if (cur->item_ == item && cur->active_) {
            ov_ = cur;
            *ov_->pEff_  = ov_->savedEff_;
            *ov_->pBase_ = ov_->savedBase_;
            *ov_->pPre_  = ov_->savedPre_;
            *ov_->pSuf_  = ov_->savedSuf_;
            break;
        }
    }
}

ScopedRestoreOriginalItemClass::~ScopedRestoreOriginalItemClass() {
    if (!ov_) return;
    *ov_->pEff_  = ov_->overEff_;
    *ov_->pBase_ = ov_->overBase_;
    *ov_->pPre_  = ov_->overPre_;
    *ov_->pSuf_  = ov_->overSuf_;
}

bool canReplaceBeam() {
    const auto& a = game::api();
    return visualOverrideAvailable() && a.getItemClassification && a.getPrefixClassification &&
           a.getSuffixClassification && a.actorDetach && a.createBeamLoop &&
           a.getObjectManager && a.destroyObjectEx && a.getObjectManager();
}

bool destroyBeamOnItem(void* item) {
    if (!item || !visualOverrideAvailable()) return false;
    const auto& a = game::api();
    if (!a.actorDetach || !a.getObjectManager || !a.destroyObjectEx) return false;
    // 先取得本次清理所需的管理器，绝不在解绑后再次查询。
    void* manager = a.getObjectManager();
    if (!manager) return false;
    void* destroyed = nullptr;

    const size_t offsets[2] = {abi::GameLayout::kItemBeamLoop, abi::GameLayout::kItemBeamStart};
    for (size_t off : offsets) {
        auto* slot = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(item) + off);
        void* existing = *slot;
        if (!existing) continue;
        if (existing != destroyed) {
            a.actorDetach(item, existing);
            a.destroyObjectEx(manager, existing, nullptr, 0);
            destroyed = existing;
        }
        *slot = nullptr;
    }
    return true;
}

bool hasActiveBeamLoop(const void* item) {
    if (!item || !visualOverrideAvailable()) return false;
    const auto* slot = reinterpret_cast<void* const*>(
        reinterpret_cast<const uint8_t*>(item) + abi::GameLayout::kItemBeamLoop);
    return *slot != nullptr;
}

bool createVanillaBeamLoop(void* item) {
    const auto& a = game::api();
    if (!item || !a.createBeamLoop) return false;
    a.createBeamLoop(item);
    return hasActiveBeamLoop(item);
}

}  // namespace gdia::game::ports
