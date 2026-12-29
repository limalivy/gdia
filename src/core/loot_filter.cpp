#include "core/loot_filter.h"

#include <algorithm>

namespace gdia::loot_filter {

Config sanitizeConfig(Config cfg) {
    cfg.maxOwnedToShow = std::clamp(cfg.maxOwnedToShow, kMinOwnedThreshold, kMaxOwnedThreshold);
    if (cfg.miAffixMode != AffixMatchMode::BaseOnly && cfg.miAffixMode != AffixMatchMode::BaseAndAffixes) {
        cfg.miAffixMode = AffixMatchMode::BaseAndAffixes;
    }
    return cfg;
}

bool hasAnyActiveRule(const Config& cfg) {
    if (!cfg.enabled) return false;
    return cfg.showMonsterInfrequent || cfg.showEpic || cfg.showLegendary ||
           cfg.forceShowUniqueAffix || cfg.forceShowAscendant;
}

bool needsVaultCounts(const Config& cfg) {
    if (!cfg.enabled) return false;
    return cfg.showMonsterInfrequent || cfg.showEpic || cfg.showLegendary;
}

std::string normalizeRecord(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        out.push_back(c);
    }
    return out;
}

std::string makeBaseKey(BaseRarity rarity, std::string_view normBase) {
    std::string out;
    out.reserve(normBase.size() + 2);
    out.push_back(static_cast<char>('0' + static_cast<uint8_t>(rarity)));
    out.push_back(':');
    out.append(normBase);
    return out;
}

std::string makeAffixKey(std::string_view normBase, std::string_view normPrefix, std::string_view normSuffix) {
    std::string out;
    out.reserve(normBase.size() + normPrefix.size() + normSuffix.size() + 2);
    out.append(normBase);
    out.push_back('\0');
    out.append(normPrefix);
    out.push_back('\0');
    out.append(normSuffix);
    return out;
}

BaseRarity classifyBaseRecord(std::string_view baseClassification) {
    if (baseClassification == "Rare") return BaseRarity::MonsterInfrequent;
    if (baseClassification == "Epic") return BaseRarity::Epic;
    if (baseClassification == "Legendary") return BaseRarity::Legendary;
    return BaseRarity::Other;
}

bool isUniqueAffixRecord(std::string_view normAffix) {
    if (normAffix.empty()) return false;
    return normAffix.find("/prefixunique/") != std::string_view::npos ||
           normAffix.find("/suffixunique/") != std::string_view::npos;
}

GroundItemMeta buildGroundItemMeta(const ItemRecord& probe, bool isEquipClass, bool isSoulbound,
                                   std::string_view baseClassification) {
    GroundItemMeta meta;
    if (!isEquipClass || isSoulbound || probe.stackSize > 1 || probe.baseRecord.empty() ||
        baseClassification == "Broken") {
        return meta;
    }

    const BaseRarity rarity = classifyBaseRecord(baseClassification);
    const std::string normPrefix = normalizeRecord(probe.prefixRecord);
    const std::string normSuffix = normalizeRecord(probe.suffixRecord);
    const bool hasAscendant = !probe.ascendant1.empty() || !probe.ascendant2.empty();
    const bool hasUniqueAffix =
        isUniqueAffixRecord(normPrefix) || isUniqueAffixRecord(normSuffix) ||
        ((rarity == BaseRarity::Epic || rarity == BaseRarity::Legendary) &&
         (!normPrefix.empty() || !normSuffix.empty()));

    // 白装/黄装/普通非特绿装若既不属于目标三档也不含特殊词缀，不保留任何字符串直接短路
    if (rarity == BaseRarity::Other && !hasUniqueAffix && !hasAscendant) {
        return meta;
    }

    meta.eligible = true;
    meta.rarity = rarity;
    meta.hasUniqueAffix = hasUniqueAffix;
    meta.hasAscendant = hasAscendant;
    if (rarity != BaseRarity::Other) {
        const std::string normBase = normalizeRecord(probe.baseRecord);
        meta.baseKey = makeBaseKey(rarity, normBase);
        if (rarity == BaseRarity::MonsterInfrequent) {
            meta.miAffixKey = makeAffixKey(normBase, normPrefix, normSuffix);
        }
    }
    return meta;
}

void VaultCountIndex::clear() {
    populated_ = false;
    libVersion_ = 0;
    hardcore_ = false;
    mod_.clear();
    indexedItems_ = 0;
    baseCounts_.clear();
    miAffixCounts_.clear();
}

bool VaultCountIndex::matches(uint64_t libVersion, bool hardcore, std::string_view mod) const {
    return populated_ && libVersion_ == libVersion && hardcore_ == hardcore &&
           mod_ == normalizeModName(mod);
}

void VaultCountIndex::rebuild(const ItemList& items, uint64_t libVersion, bool hardcore, std::string_view mod,
                              const ClassifyBaseFn& classifyBase) {
    baseCounts_.clear();
    miAffixCounts_.clear();
    indexedItems_ = 0;
    libVersion_ = libVersion;
    hardcore_ = hardcore;
    mod_ = normalizeModName(mod);
    populated_ = true;

    if (!classifyBase) return;

    for (const auto& ptr : items) {
        if (!ptr) continue;
        const ItemRecord& r = *ptr;
        if (r.returnState != ReturnState::Available) continue;
        if (r.hardcore != hardcore || !sameModName(r.mod, mod_)) continue;
        if (r.baseRecord.empty()) continue;

        const BaseRarity rarity = classifyBaseRecord(classifyBase(r.baseRecord));
        if (rarity == BaseRarity::Other) continue;

        const std::string normBase = normalizeRecord(r.baseRecord);
        ++baseCounts_[makeBaseKey(rarity, normBase)];
        if (rarity == BaseRarity::MonsterInfrequent) {
            ++miAffixCounts_[makeAffixKey(normBase, normalizeRecord(r.prefixRecord),
                                          normalizeRecord(r.suffixRecord))];
        }
        ++indexedItems_;
    }
}

uint32_t VaultCountIndex::countFor(const GroundItemMeta& meta, const Config& cfg) const {
    if (!meta.eligible || meta.rarity == BaseRarity::Other) return 0;
    if (meta.rarity == BaseRarity::MonsterInfrequent && cfg.miAffixMode == AffixMatchMode::BaseAndAffixes) {
        const auto it = miAffixCounts_.find(meta.miAffixKey);
        return (it != miAffixCounts_.end()) ? it->second : 0;
    }
    const auto it = baseCounts_.find(meta.baseKey);
    return (it != baseCounts_.end()) ? it->second : 0;
}

bool shouldForceShow(const GroundItemMeta& meta, const Config& cfg, const VaultCountIndex& counts) {
    if (!cfg.enabled || !meta.eligible) return false;
    if (cfg.forceShowUniqueAffix && meta.hasUniqueAffix) return true;
    if (cfg.forceShowAscendant && meta.hasAscendant) return true;

    bool rarityEnabled = false;
    switch (meta.rarity) {
        case BaseRarity::MonsterInfrequent:
            rarityEnabled = cfg.showMonsterInfrequent;
            break;
        case BaseRarity::Epic:
            rarityEnabled = cfg.showEpic;
            break;
        case BaseRarity::Legendary:
            rarityEnabled = cfg.showLegendary;
            break;
        case BaseRarity::Other:
            return false;
    }
    if (!rarityEnabled) return false;
    const uint32_t threshold = static_cast<uint32_t>(std::max(cfg.maxOwnedToShow, kMinOwnedThreshold));
    return counts.countFor(meta, cfg) < threshold;
}

void GroundFilterCache::clearAll() {
    hasEpoch_ = false;
    epoch_ = {};
    meta_.clear();
    decisions_.clear();
}

void GroundFilterCache::clearDecisions() {
    hasEpoch_ = false;
    decisions_.clear();
}

void GroundFilterCache::syncEpoch(const FilterEpoch& epoch) {
    if (!hasEpoch_ || epoch_ != epoch) {
        decisions_.clear();
        epoch_ = epoch;
        hasEpoch_ = true;
    }
}

bool GroundFilterCache::tryGetDecision(uint32_t objectId, const FilterEpoch& epoch, bool& outShow) {
    if (objectId == 0) return false;
    syncEpoch(epoch);
    const auto it = decisions_.find(objectId);
    if (it == decisions_.end()) return false;
    outShow = it->second;
    return true;
}

void GroundFilterCache::putDecision(uint32_t objectId, const FilterEpoch& epoch, bool show) {
    if (objectId == 0) return;
    syncEpoch(epoch);
    if (decisions_.size() >= kMaxCachedGroundObjects) decisions_.clear();
    decisions_[objectId] = show;
}

const GroundItemMeta* GroundFilterCache::findMeta(uint32_t objectId) const {
    if (objectId == 0) return nullptr;
    const auto it = meta_.find(objectId);
    return (it != meta_.end()) ? &it->second : nullptr;
}

const GroundItemMeta& GroundFilterCache::putMeta(uint32_t objectId, GroundItemMeta meta) {
    if (meta_.size() >= kMaxCachedGroundObjects) meta_.clear();
    return meta_.insert_or_assign(objectId, std::move(meta)).first->second;
}

}  // namespace gdia::loot_filter
