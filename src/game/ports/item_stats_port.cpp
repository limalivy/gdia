#include "game/ports/item_stats_port.h"

#include <cstring>
#include <unordered_set>
#include <vector>

#include "game/abi/msvc_abi.h"
#include "game/api.h"
#include "game/symbols.h"
#include "platform/arz.h"
#include "platform/filter_service.h"

namespace gdia::game::ports {
namespace {

#pragma pack(push, 8)
struct ConversionTarget {
    int32_t toType;
    float percentage;
};
struct ConversionData {
    int32_t fromType;
    int32_t pad0;
    ConversionTarget* begin;
    ConversionTarget* end;
    ConversionTarget* cap;
    uint64_t weight;
};
static_assert(sizeof(ConversionData) == 0x28, "ConversionData 尺寸不匹配");
#pragma pack(pop)

bool isElementalCombat(uint8_t c) { return c == 5 || c == 6 || c == 8; }
bool isStandardResCombat(uint8_t c) {
    return c == 2 || c == 4 || c == 5 || c == 6 || c == 7 || c == 8 || c == 9 || c == 10 || c == 11 || c == 15;
}

void raceAliasesForId(uint8_t raceId, std::vector<const char*>& out) {
    out.clear();
    switch (raceId) {
        case 1:  out.push_back("Race001"); break;
        case 2:  out.push_back("Race002"); break;
        case 3:  out.push_back("Race003"); out.push_back("Aetherial"); break;
        case 4:  out.push_back("Race004"); break;
        case 5:  out.push_back("Race005"); break;
        case 7:  out.push_back("Race007"); break;
        case 8:  out.push_back("Race008"); break;
        case 9:  out.push_back("Race009"); break;
        case 12: out.push_back("Race012"); break;
        default: break;
    }
}

bool callContributeRacial(const void* item, const std::vector<std::string>& tags, float& outPct) {
    outPct = 0.0f;
    const auto& a = game::api();
    if (!item || !a.contributeRacialBonusDamage) return false;
    if (tags.empty()) return true;

    std::vector<MsvcString> msvcTags(tags.size());
    for (size_t i = 0; i < tags.size(); ++i) {
        if (!tryWriteMsvcString(msvcTags[i], tags[i])) {
            for (size_t j = 0; j < i; ++j) freeMsvcString(msvcTags[j]);
            return false;
        }
    }
    MsvcVectorView<MsvcString> vec{};
    vec.begin = msvcTags.data();
    vec.end = msvcTags.data() + msvcTags.size();
    vec.capEnd = vec.end;

    RacialBonusDamageOut result{};
    a.contributeRacialBonusDamage(item, &vec, &result, 1.0f);
    for (auto& s : msvcTags) freeMsvcString(s);
    outPct = result.percent;
    return true;
}

}  // namespace

GameItemView::GameItemView(const void* item, void* player, bool hardcore,
                           std::string activeMod, StashBoundsProvider boundsProvider)
    : item_(item),
      player_(player),
      hardcore_(hardcore),
      activeMod_(std::move(activeMod)),
      boundsProvider_(std::move(boundsProvider)) {
    const game::ItemTypeInfo info = game::classifyItem(item_);
    typeKnown_ = info.known;
    isShield_ = info.isShield;
    if (!typeKnown_ && game::isWeaponShield(item_)) {
        typeKnown_ = true;
        isShield_ = true;
    }
}

GameItemView::~GameItemView() {
    const auto& a = game::api();
    if (charAccReady_ && a.dtorCharAcc) a.dtorCharAcc(&charAcc_);
    for (int i = 0; i < 5; ++i) {
        if (combatAccReady_[i] && a.dtorCombatAcc) a.dtorCombatAcc(&combatAcc_[i]);
    }
    if (skillAccReady_ && a.dtorSkillAcc) a.dtorSkillAcc(&skillAcc_);
    if (convAccReady_ && a.dtorConvAcc) a.dtorConvAcc(&convAcc_);
    if (petCharAccReady_ && a.dtorCharAcc) a.dtorCharAcc(&petCharAcc_);
    for (int i = 0; i < 5; ++i) {
        if (petCombatAccReady_[i] && a.dtorCombatAcc) a.dtorCombatAcc(&petCombatAcc_[i]);
    }
    if (petConvAccReady_ && a.dtorConvAcc) a.dtorConvAcc(&petConvAcc_);
}

int GameItemView::effectiveClass() {
    const auto& a = game::api();
    return (item_ && a.getItemClassification)
               ? abi::enumBridge().toCanonicalClass(a.getItemClassification(item_, true))
               : -1;
}

int GameItemView::baseClass() {
    const auto& a = game::api();
    return (item_ && a.getItemClassification)
               ? abi::enumBridge().toCanonicalClass(a.getItemClassification(item_, false))
               : -1;
}

int GameItemView::prefixClass() {
    const auto& a = game::api();
    return (item_ && a.getPrefixClassification)
               ? abi::enumBridge().toCanonicalClass(a.getPrefixClassification(item_))
               : -1;
}

int GameItemView::suffixClass() {
    const auto& a = game::api();
    return (item_ && a.getSuffixClassification)
               ? abi::enumBridge().toCanonicalClass(a.getSuffixClassification(item_))
               : -1;
}

int GameItemView::reqLevel() {
    const auto& a = game::api();
    return (item_ && a.getLevelRequirement) ? static_cast<int>(a.getLevelRequirement(item_)) : 0;
}

bool GameItemView::isAscended() {
    const auto& a = game::api();
    return item_ && a.hasAscendantBonus && a.hasAscendantBonus(item_);
}

std::string_view GameItemView::baseRecord() { ensureReplica(); return base_; }
std::string_view GameItemView::prefixRecord() { ensureReplica(); return prefix_; }
std::string_view GameItemView::suffixRecord() { ensureReplica(); return suffix_; }
std::string_view GameItemView::ascendant1() { ensureReplica(); return asc1_; }
std::string_view GameItemView::ascendant2() { ensureReplica(); return asc2_; }
std::string_view GameItemView::setRecord() { ensureSet(); return set_; }

int GameItemView::stashCountSameBase() {
    ensureReplica();
    return filter_svc::stashCountSameBase(base_, hardcore_, activeMod_);
}

filter::StashStatBounds GameItemView::stashStatBounds(const filter::StatSpec& spec) {
    ensureReplica();
    filter::StashStatBounds out{};
    if (!boundsProvider_ || base_.empty() || !spec.id) {
        out.status = filter::StashStatStatus::Unavailable;
        return out;
    }
    return boundsProvider_(base_, spec);
}

float GameItemView::readStat(const filter::StatSpec& spec) {
    float val = 0.0f;
    return tryReadStat(spec, val) ? val : 0.0f;
}

bool GameItemView::tryReadStat(const filter::StatSpec& spec, float& out) {
    out = 0.0f;
    switch (spec.binding) {
        case filter::StatBinding::Char:
            return tryReadCharStat(false, spec.a, spec.b, out);
        case filter::StatBinding::PetChar:
            return tryReadCharStat(true, spec.a, spec.b, out);
        case filter::StatBinding::Combat:
            return tryReadCombatStat(false, static_cast<filter::CombatDomain>(spec.a), spec.b, spec.c, out);
        case filter::StatBinding::PetCombat:
            return tryReadCombatStat(true, static_cast<filter::CombatDomain>(spec.a), spec.b, spec.c, out);
        case filter::StatBinding::Skill:
            return tryReadSkillStat(spec.a, spec.b != 0, out);
        case filter::StatBinding::Shield:
            return tryReadShieldStat(spec.a, out);
        case filter::StatBinding::Conversion:
            return tryReadConversion(spec.a != 0, spec.b, spec.c, out);
        case filter::StatBinding::RacialDmg:
            return tryReadRacialDamage(spec.a, out);
        case filter::StatBinding::AllSkills:
            return tryReadAllSkillAugment(out);
    }
    return false;
}

void GameItemView::ensureReplica() {
    if (replicaReady_) return;
    replicaReady_ = true;
    const auto& a = game::api();
    if (!item_ || !a.getReplica) return;
    ScopedReplica scoped;
    a.getReplica(item_, &scoped.rep);
    std::string b, pre, suf, mod, a1, a2;
    const bool ok =
        tryReadMsvcString(scoped.rep.baseRecord, b) &&
        tryReadMsvcString(scoped.rep.prefixRecord, pre) &&
        tryReadMsvcString(scoped.rep.suffixRecord, suf) &&
        tryReadMsvcString(scoped.rep.modifierRecord, mod) &&
        tryReadMsvcString(scoped.rep.ascendant1, a1) &&
        tryReadMsvcString(scoped.rep.ascendant2, a2);
    if (!ok) return;
    base_     = filter::canonicalPath(b);
    prefix_   = filter::canonicalPath(pre);
    suffix_   = filter::canonicalPath(suf);
    modifier_ = filter::canonicalPath(mod);
    asc1_     = filter::canonicalPath(a1);
    asc2_     = filter::canonicalPath(a2);
    replicaValid_ = !base_.empty();
}

void GameItemView::ensureSet() {
    if (setReady_) return;
    const auto& a = game::api();
    if (!item_ || !a.getItemSetName) return;
    setReady_ = true;
    const auto* ms = static_cast<const MsvcString*>(a.getItemSetName(item_));
    if (ms) {
        std::string raw;
        if (tryReadMsvcString(*ms, raw)) set_ = filter::canonicalPath(raw);
    }
}

bool GameItemView::ensureCharAcc() {
    if (charAccReady_) return true;
    const auto& a = game::api();
    if (!a.ctorCharAcc || !a.dtorCharAcc || !a.getCharAttributes) return false;
    a.ctorCharAcc(&charAcc_);
    a.getCharAttributes(item_, &charAcc_);
    charAccReady_ = true;
    return true;
}

// 宠物属性双布尔门控（O-10）：
// 1. 先查 HasPetBonus() 与 HasAscendantBonus()，两者皆 false 时零内存偏移直接返回 0 件；
// 2. 任一为 true 时才受 CapFilterStatsLayout 守卫读取对应正例指针并缓存于本轮评估。
bool GameItemView::ensurePetBonusesCollected() {
    if (petCollected_) return petCollectOk_;
    petCollected_ = true;
    petCount_ = 0;

    const auto& a = game::api();
    if (!item_ || !a.hasPetBonus || !a.hasAscendantBonus) {
        petCollectOk_ = false;
        return false;
    }
    const bool hasBasePet = a.hasPetBonus(item_);
    const bool hasAsc = a.hasAscendantBonus(item_);
    if (!hasBasePet && !hasAsc) {
        petCollectOk_ = true;
        return true;
    }
    if (!game::hasCapability(abi::CapFilterStatsLayout)) {
        petCollectOk_ = false;
        return false;
    }

    const auto* raw = reinterpret_cast<const uint8_t*>(item_);
    if (hasBasePet) {
        const auto* pbs = reinterpret_cast<const MsvcVectorView<void*>*>(
            raw + abi::GameLayout::kItemEquipPetBonuses);
        size_t cnt = 0;
        if (!pbs->valid(64, cnt)) {
            petCollectOk_ = false;
            return false;
        }
        for (size_t i = 0; i < cnt; ++i) {
            if (pbs->begin[i] && petCount_ < 65) petList_[petCount_++] = pbs->begin[i];
        }
    }
    if (hasAsc) {
        const auto* asc = *reinterpret_cast<const uint8_t* const*>(
            raw + abi::GameLayout::kItemEquipAscendant);
        if (asc) {
            const void* ascPet = *reinterpret_cast<const void* const*>(
                asc + abi::GameLayout::kAscendantPetBonus);
            if (ascPet && petCount_ < 65) petList_[petCount_++] = ascPet;
        }
    }
    petCollectOk_ = true;
    return true;
}

bool GameItemView::ensurePetCharAcc(bool& hasBonusesOut) {
    hasBonusesOut = petCharAccReady_;
    if (petCharAccReady_) return true;
    const auto& a = game::api();
    if (!a.ctorCharAcc || !a.dtorCharAcc) return false;
    if (!ensurePetBonusesCollected()) return false;
    if (petCount_ == 0) return true;

    a.ctorCharAcc(&petCharAcc_);
    using AddAttrFn = void (*)(const void*, void*, uint32_t, float);
    for (size_t i = 0; i < petCount_; ++i) {
        const void* attrSet = reinterpret_cast<const uint8_t*>(petList_[i]) + abi::GameLayout::kPetBonusAttrPak;
        void* const* vt = *reinterpret_cast<void* const* const*>(attrSet);
        auto fn = vt ? reinterpret_cast<AddAttrFn>(vt[abi::GameLayout::kVtAttrPakChar / 8]) : nullptr;
        if (!fn) {
            a.dtorCharAcc(&petCharAcc_);
            return false;
        }
        // CharAttributeVal/Mod::AddToAccumulator 为 1-based 等级（level=0 直接返回 0.0f）
        fn(attrSet, &petCharAcc_, 1, 1.0f);
    }
    petCharAccReady_ = true;
    hasBonusesOut = true;
    return true;
}

bool GameItemView::tryReadCharStat(bool isPet, uint8_t attrType, uint8_t mode, float& out) {
    out = 0.0f;
    const int32_t gAttr = abi::enumBridge().charAttrToGame(attrType);
    if (gAttr < 0) return false;
    const auto& a = game::api();
    const bool hasGetter = (mode == 0 && a.charAccGetValue) ||
                           (mode == 1 && a.charAccGetModifier) ||
                           (mode == 2 && a.charAccGetMultiplier);
    if (!hasGetter) return false;

    void* acc = nullptr;
    if (isPet) {
        bool hasBonuses = false;
        if (!ensurePetCharAcc(hasBonuses)) return false;
        if (!hasBonuses) return true;
        acc = &petCharAcc_;
    } else {
        if (!ensureCharAcc()) return false;
        acc = &charAcc_;
    }
    if (mode == 0) { out = a.charAccGetValue(acc, gAttr); return true; }
    if (mode == 1) { out = a.charAccGetModifier(acc, gAttr); return true; }
    if (mode == 2) { out = a.charAccGetMultiplier(acc, gAttr); return true; }
    return false;
}

bool GameItemView::ensureCombatAcc(int slot) {
    if (slot < 0 || slot >= 5) return false;
    if (combatAccReady_[slot]) return true;
    const auto& a = game::api();
    if (!a.ctorCombatAcc || !a.dtorCombatAcc) return false;
    const bool hasFiller =
        (slot == 0 && a.getOffensiveDamageAttributes) ||
        (slot == 1 && a.getOffensiveModifierAttributes) ||
        (slot == 2 && a.getDefenseAttributes) ||
        (slot == 3 && a.getRetaliationAttributes) ||
        (slot == 4 && a.getRetaliationModifierAttributes);
    if (!hasFiller) return false;
    a.ctorCombatAcc(&combatAcc_[slot]);
    switch (slot) {
        case 0: a.getOffensiveDamageAttributes(item_, &combatAcc_[0], 1.0f); break;
        case 1: a.getOffensiveModifierAttributes(item_, &combatAcc_[1]); break;
        case 2: a.getDefenseAttributes(item_, &combatAcc_[2]); break;
        case 3: a.getRetaliationAttributes(item_, &combatAcc_[3], 1.0f); break;
        case 4: a.getRetaliationModifierAttributes(item_, &combatAcc_[4]); break;
        default: break;
    }
    combatAccReady_[slot] = true;
    return true;
}

bool GameItemView::ensurePetCombatAcc(int slot, bool& hasBonusesOut) {
    hasBonusesOut = false;
    if (slot < 0 || slot >= 5) return false;
    if (petCombatAccReady_[slot]) {
        hasBonusesOut = true;
        return true;
    }
    const auto& a = game::api();
    if (!a.ctorCombatAcc || !a.dtorCombatAcc) return false;
    if (!ensurePetBonusesCollected()) return false;
    if (petCount_ == 0) return true;

    static constexpr size_t kPetVtSlot[5] = {
        abi::GameLayout::kVtAttrPakOffDmg,
        abi::GameLayout::kVtAttrPakOffMod,
        abi::GameLayout::kVtAttrPakDef,
        abi::GameLayout::kVtAttrPakRetDmg,
        abi::GameLayout::kVtAttrPakRetMod,
    };
    a.ctorCombatAcc(&petCombatAcc_[slot]);
    using AddDmgFn = void (*)(const void*, uint32_t, void*, uint32_t, float, float);
    using AddModFn = void (*)(const void*, void*, uint32_t, float);
    for (size_t i = 0; i < petCount_; ++i) {
        const void* attrSet = reinterpret_cast<const uint8_t*>(petList_[i]) + abi::GameLayout::kPetBonusAttrPak;
        void* const* vt = *reinterpret_cast<void* const* const*>(attrSet);
        void* fnPtr = vt ? vt[kPetVtSlot[slot] / 8] : nullptr;
        if (!fnPtr) {
            a.dtorCombatAcc(&petCombatAcc_[slot]);
            return false;
        }
        if (slot == 0 || slot == 3) {
            reinterpret_cast<AddDmgFn>(fnPtr)(attrSet, 0, &petCombatAcc_[slot], 1, 1.0f, 0.0f);
        } else {
            reinterpret_cast<AddModFn>(fnPtr)(attrSet, &petCombatAcc_[slot], 1, 1.0f);
        }
    }
    petCombatAccReady_[slot] = true;
    hasBonusesOut = true;
    return true;
}

bool GameItemView::tryReadDefenseCap(const void* combatAcc, uint8_t combatType, float& out) {
    out = 0.0f;
    if (!game::hasCapability(abi::CapFilterStatsLayout)) return false;
    const auto& a = game::api();
    const int32_t gType = abi::enumBridge().combatAttrToGame(combatType);
    if (!combatAcc || gType < 0 || !a.combatAccGetDefenseModVec || !a.vtableDefenseCap) return false;
    const auto* vec = reinterpret_cast<const MsvcVectorView<void*>*>(a.combatAccGetDefenseModVec(combatAcc));
    size_t count = 0;
    if (!vec || !vec->valid(256, count)) return false;
    using GetTypeFn = int32_t (*)(const void*);
    using GetMinMaxFn = void (*)(void*, float*, float*);
    float total = 0.0f;
    for (size_t i = 0; i < count; ++i) {
        void* attr = vec->begin[i];
        if (!attr) continue;
        void* const* vt = *reinterpret_cast<void* const* const*>(attr);
        if (vt != reinterpret_cast<void* const*>(a.vtableDefenseCap)) continue;
        auto getType = reinterpret_cast<GetTypeFn>(vt[abi::GameLayout::kVtCombatAttrType / 8]);
        auto getMinMax = reinterpret_cast<GetMinMaxFn>(vt[abi::GameLayout::kVtCombatAttrMinMax / 8]);
        if (getType && getMinMax && getType(attr) == gType) {
            float mn = 0.0f, mx = 0.0f;
            getMinMax(attr, &mn, &mx);
            total += mn;
        }
    }
    out = total;
    return true;
}

bool GameItemView::tryReadDefenseDur(const void* combatAcc, uint8_t combatType, float& out) {
    out = 0.0f;
    if (!game::hasCapability(abi::CapFilterStatsLayout)) return false;
    const auto& a = game::api();
    const int32_t gType = abi::enumBridge().combatAttrToGame(combatType);
    if (!combatAcc || gType < 0 || !a.combatAccGetDefenseVec) return false;
    const auto* vec = reinterpret_cast<const MsvcVectorView<void*>*>(a.combatAccGetDefenseVec(combatAcc));
    size_t count = 0;
    if (!vec || !vec->valid(256, count)) return false;
    using GetTypeFn = int32_t (*)(const void*);
    using GetDefFn = void (*)(const void*, float*, float*);
    float total = 0.0f;
    for (size_t i = 0; i < count; ++i) {
        const void* attr = vec->begin[i];
        if (!attr) continue;
        void* const* vt = *reinterpret_cast<void* const* const*>(attr);
        if (!vt) continue;
        auto getType = reinterpret_cast<GetTypeFn>(vt[abi::GameLayout::kVtCombatAttrType / 8]);
        auto getDef = reinterpret_cast<GetDefFn>(vt[abi::GameLayout::kVtCombatAttrDef / 8]);
        if (getType && getDef && getType(attr) == gType) {
            float absOut = 0.0f, durOut = 0.0f;
            getDef(attr, &absOut, &durOut);
            total += durOut;
        }
    }
    out = total;
    return true;
}

bool GameItemView::tryReadCombatStat(bool isPet, filter::CombatDomain domain, uint8_t combatType,
                                     uint8_t dmgType, float& out) {
    out = 0.0f;
    const auto& a = game::api();
    const int32_t gType = abi::enumBridge().combatAttrToGame(combatType);
    const int32_t gDmg  = abi::enumBridge().damageTypeToGame(dmgType);
    if (gType < 0 || gDmg < 0) return false;

    auto acquireAcc = [&](int slot, void*& accOut) -> bool {
        accOut = nullptr;
        if (isPet) {
            bool hasBonuses = false;
            if (!ensurePetCombatAcc(slot, hasBonuses)) return false;
            if (hasBonuses) accOut = &petCombatAcc_[slot];
            return true;
        }
        if (!ensureCombatAcc(slot)) return false;
        accOut = &combatAcc_[slot];
        return true;
    };

    switch (domain) {
        case filter::CombatDomain::OffenseMin:
        case filter::CombatDomain::OffenseMax: {
            if (!a.combatAccGetMinMaxDamage) return false;
            void* acc = nullptr;
            if (!acquireAcc(0, acc)) return false;
            if (!acc) return true;
            float mn = 0.0f, mx = 0.0f;
            a.combatAccGetMinMaxDamage(acc, &mn, &mx, gType, 1.0f, gDmg);
            out = (domain == filter::CombatDomain::OffenseMin) ? mn : mx;
            return true;
        }
        case filter::CombatDomain::OffenseMod: {
            if (!player_ || !a.combatAccGetTotalDamageMod) return false;
            void* acc = nullptr;
            if (!acquireAcc(1, acc)) return false;
            if (!acc) return true;
            out = a.combatAccGetTotalDamageMod(acc, player_, gType, gDmg);
            return true;
        }
        case filter::CombatDomain::OffenseModEffective: {
            if (!player_ || !a.combatAccGetTotalDamageMod) return false;
            void* acc = nullptr;
            if (!acquireAcc(1, acc)) return false;
            if (!acc) return true;
            float sum = a.combatAccGetTotalDamageMod(acc, player_, gType, gDmg);
            const int32_t gAbs  = abi::enumBridge().damageTypeToGame(1);
            const int32_t gElem = abi::enumBridge().combatAttrToGame(58);
            const int32_t gAll  = abi::enumBridge().combatAttrToGame(60);
            if (combatType != 58 && dmgType == 1 && isElementalCombat(combatType)) {
                sum += a.combatAccGetTotalDamageMod(acc, player_, gElem, gAbs);
            }
            if (combatType != 60 && combatType != 59) {
                sum += a.combatAccGetTotalDamageMod(acc, player_, gAll, gAbs);
            }
            out = sum;
            return true;
        }
        case filter::CombatDomain::Defense: {
            if (!a.combatAccGetTotalDefense) return false;
            void* acc = nullptr;
            if (!acquireAcc(2, acc)) return false;
            if (!acc) return true;
            out = a.combatAccGetTotalDefense(acc, gType);
            return true;
        }
        case filter::CombatDomain::DefenseEffective: {
            if (!a.combatAccGetTotalDefense) return false;
            void* acc = nullptr;
            if (!acquireAcc(2, acc)) return false;
            if (!acc) return true;
            float sum = a.combatAccGetTotalDefense(acc, gType);
            if (combatType != 58 && isElementalCombat(combatType)) {
                sum += a.combatAccGetTotalDefense(acc, abi::enumBridge().combatAttrToGame(58));
            }
            if (combatType != 60 && isStandardResCombat(combatType)) {
                sum += a.combatAccGetTotalDefense(acc, abi::enumBridge().combatAttrToGame(60));
            }
            out = sum;
            return true;
        }
        case filter::CombatDomain::DefenseMod: {
            if (!a.combatAccGetTotalDefenseMod) return false;
            void* acc = nullptr;
            if (!acquireAcc(2, acc)) return false;
            if (!acc) return true;
            out = a.combatAccGetTotalDefenseMod(acc, gType);
            return true;
        }
        case filter::CombatDomain::DefenseCap: {
            if (!a.combatAccGetDefenseModVec || !a.vtableDefenseCap) return false;
            void* acc = nullptr;
            if (!acquireAcc(2, acc)) return false;
            if (!acc) return true;
            return tryReadDefenseCap(acc, combatType, out);
        }
        case filter::CombatDomain::DefenseCapEffective: {
            if (!a.combatAccGetDefenseModVec || !a.vtableDefenseCap) return false;
            void* acc = nullptr;
            if (!acquireAcc(2, acc)) return false;
            if (!acc) return true;
            float sum = 0.0f;
            if (!tryReadDefenseCap(acc, combatType, sum)) return false;
            if (combatType != 64 && isStandardResCombat(combatType)) {
                float extra = 0.0f;
                if (!tryReadDefenseCap(acc, 64, extra)) return false;
                sum += extra;
            }
            out = sum;
            return true;
        }
        case filter::CombatDomain::RetalMin: {
            if (!a.combatAccGetMinMaxDamage) return false;
            void* acc = nullptr;
            if (!acquireAcc(3, acc)) return false;
            if (!acc) return true;
            float mn = 0.0f, mx = 0.0f;
            a.combatAccGetMinMaxDamage(acc, &mn, &mx, gType, 1.0f, gDmg);
            out = mn;
            return true;
        }
        case filter::CombatDomain::RetalMod: {
            if (!player_ || !a.combatAccGetTotalDamageMod) return false;
            void* acc = nullptr;
            if (!acquireAcc(4, acc)) return false;
            if (!acc) return true;
            out = a.combatAccGetTotalDamageMod(acc, player_, gType, gDmg);
            return true;
        }
        case filter::CombatDomain::OffenseDurMod: {
            if (!player_ || !a.combatAccGetTotalDurMod) return false;
            void* acc = nullptr;
            if (!acquireAcc(1, acc)) return false;
            if (!acc) return true;
            out = a.combatAccGetTotalDurMod(acc, player_, gType);
            return true;
        }
        case filter::CombatDomain::DefenseDur: {
            if (!a.combatAccGetDefenseVec) return false;
            void* acc = nullptr;
            if (!acquireAcc(2, acc)) return false;
            if (!acc) return true;
            return tryReadDefenseDur(acc, combatType, out);
        }
    }
    return false;
}

bool GameItemView::tryReadSkillStat(uint8_t skillType, bool isMod, float& out) {
    out = 0.0f;
    const auto& a = game::api();
    const int32_t gSkill = abi::enumBridge().skillAttrToGame(skillType);
    if (gSkill < 0 || !a.skillAccGetValue) return false;
    if (!skillAccReady_) {
        if (!a.ctorSkillAcc || !a.dtorSkillAcc || !a.getSkillAttributes) return false;
        a.ctorSkillAcc(&skillAcc_);
        a.getSkillAttributes(item_, &skillAcc_);
        skillAccReady_ = true;
    }
    out = a.skillAccGetValue(&skillAcc_, gSkill, isMod);
    return true;
}

bool GameItemView::tryReadShieldStat(uint8_t field, float& out) {
    out = 0.0f;
    if (!typeKnown_) return false;
    if (!isShield_) return true;
    const auto& a = game::api();
    switch (field) {
        case 0:
            if (!a.getShieldBlockChance) return false;
            out = a.getShieldBlockChance(item_);
            return true;
        case 1:
            if (!a.getShieldDefense) return false;
            out = a.getShieldDefense(item_);
            return true;
        case 2:
            if (!a.getShieldAbsorption) return false;
            out = a.getShieldAbsorption(item_);
            return true;
        case 3:
            if (!a.getShieldRecoveryTime) return false;
            out = static_cast<float>(a.getShieldRecoveryTime(item_));
            return true;
        default:
            return false;
    }
}

bool GameItemView::tryReadConversion(bool isPet, uint8_t fromType, uint8_t toType, float& out) {
    out = 0.0f;
    if (!game::hasCapability(abi::CapFilterStatsLayout)) return false;
    void* acc = nullptr;
    const auto& a = game::api();
    const int32_t gFrom = abi::enumBridge().combatAttrToGame(fromType);
    const int32_t gTo   = abi::enumBridge().combatAttrToGame(toType);
    if (gFrom < 0 || gTo < 0) return false;

    if (isPet) {
        if (!a.ctorConvAcc || !a.dtorConvAcc) return false;
        if (!petConvAccReady_) {
            if (!ensurePetBonusesCollected()) return false;
            if (petCount_ == 0) return true;
            a.ctorConvAcc(&petConvAcc_);
            using AddConvFn = void (*)(const void*, void*, uint32_t);
            for (size_t i = 0; i < petCount_; ++i) {
                const void* attrSet = reinterpret_cast<const uint8_t*>(petList_[i]) + abi::GameLayout::kPetBonusAttrPak;
                void* const* vt = *reinterpret_cast<void* const* const*>(attrSet);
                auto fn = vt ? reinterpret_cast<AddConvFn>(vt[abi::GameLayout::kVtAttrPakConv / 8]) : nullptr;
                if (!fn) {
                    a.dtorConvAcc(&petConvAcc_);
                    return false;
                }
                // ConversionAttrSet::GetConversionAttributes 为 1-based level（传 0 下溢读末档）
                fn(attrSet, &petConvAcc_, 1);
            }
            petConvAccReady_ = true;
        }
        acc = &petConvAcc_;
    } else {
        if (!convAccReady_) {
            if (!a.ctorConvAcc || !a.dtorConvAcc || !a.getConversionAttributes) return false;
            a.ctorConvAcc(&convAcc_);
            a.getConversionAttributes(item_, &convAcc_);
            convAccReady_ = true;
        }
        acc = &convAcc_;
    }

    const auto* vec = reinterpret_cast<const MsvcVectorView<ConversionData*>*>(acc);
    size_t cnt = 0;
    if (!vec->valid(64, cnt)) return false;
    float sum = 0.0f;
    for (size_t i = 0; i < cnt; ++i) {
        const ConversionData* d = vec->begin[i];
        if (!d || d->fromType != gFrom || !d->begin || d->end <= d->begin) continue;
        const size_t tcnt = static_cast<size_t>(d->end - d->begin);
        if (tcnt > 64) continue;
        for (size_t j = 0; j < tcnt; ++j) {
            if (d->begin[j].toType == gTo) sum += d->begin[j].percentage;
        }
    }
    out = sum;
    return true;
}

// 原生函数聚合种族伤害（替代 +0x1388 / +0x5B0 / RacialBonusRaw 0x80 直接内存读取）：
// - 指定种族（raceId != 0）：一次传入该种族及其别名，避免单条记录重复计数；
// - 任意种族最大值（raceId == 0）：按 Replica 的 5 个记录路径从离线 ARZ 动态收集标签，逐标签调用取最大值；
// - 通过 HasRelic() / HasEnchantment() 守卫裸装口径（成品带附件时不把附件伤害混入裸装比较）。
bool GameItemView::tryReadRacialDamage(uint8_t raceId, float& out) {
    out = 0.0f;
    const auto& a = game::api();
    if (!item_ || !a.contributeRacialBonusDamage) return false;
    if ((a.hasRelic && a.hasRelic(item_)) || (a.hasEnchantment && a.hasEnchantment(item_))) {
        return false;
    }

    if (raceId != 0) {
        std::vector<const char*> aliases;
        raceAliasesForId(raceId, aliases);
        if (aliases.empty()) return false;
        std::vector<std::string> tags;
        tags.reserve(aliases.size());
        for (const char* s : aliases) tags.emplace_back(s);
        return callContributeRacial(item_, tags, out);
    }

    // 任意种族最大值：由 ARZ 索引按物品实际参与的记录收集全部原始种族标签
    ensureReplica();
    if (!replicaValid_ || !arz::isOpen()) return false;
    std::vector<std::string> rawTags;
    const std::string* sources[5] = {
        &base_,
        &prefix_,
        &suffix_,
        &modifier_,
        (isAscended() ? &asc1_ : nullptr),
    };
    for (const std::string* src : sources) {
        if (!src || src->empty()) continue;
        if (!arz::racialTagsOf(*src, rawTags)) return false;
    }
    if (rawTags.empty()) {
        out = 0.0f;
        return true;
    }
    std::unordered_set<std::string> uniqueTags;
    float best = 0.0f;
    for (const std::string& tag : rawTags) {
        if (tag.empty() || !uniqueTags.insert(tag).second) continue;
        float val = 0.0f;
        if (!callContributeRacial(item_, {tag}, val)) return false;
        if (val > best) best = val;
    }
    out = best;
    return true;
}

// 离线 ARZ 重建 +全技能等级（替代 +0x1468 / +0x5C0 / ItemSkillAugment +0x38/+0x40 直接读取）：
// 严格遵循原版聚合路径：baseRecord + prefixRecord + suffixRecord + 生效的 ascendant1，
// 任一非空记录无法在 ARZ 中解码时返回 false（Unavailable），绝不误作 0。
bool GameItemView::tryReadAllSkillAugment(float& out) {
    out = 0.0f;
    ensureReplica();
    if (!replicaValid_ || !arz::isOpen()) return false;
    const auto& a = game::api();
    const bool hasAsc = a.hasAscendantBonus ? a.hasAscendantBonus(item_) : !asc1_.empty();
    const std::string* sources[4] = {
        &base_,
        &prefix_,
        &suffix_,
        (hasAsc ? &asc1_ : nullptr),
    };
    int total = 0;
    for (const std::string* src : sources) {
        if (!src || src->empty()) continue;
        int lv = 0;
        if (!arz::augmentAllLevelOf(*src, lv)) return false;
        total += lv;
    }
    out = static_cast<float>(total);
    return true;
}

}  // namespace gdia::game::ports
