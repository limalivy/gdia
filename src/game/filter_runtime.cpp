#include "game/filter_runtime.h"

#include <array>
#include <atomic>
#include <cstring>
#include <string>
#include <unordered_map>

#include "core/filter_model.h"
#include "core/library.h"
#include "game/api.h"
#include "game/replica.h"
#include "game/symbols.h"
#include "gdia.h"
#include "platform/codex_store.h"
#include "platform/filter_service.h"

namespace gdia::filter_rt {
namespace {

std::atomic<bool> g_hooksActive{false};

// 避免钩子内调原函数二次重入
thread_local bool t_inHookOverride = false;
thread_local bool t_inEvaluate = false;

// ---- Grim Dawn v1.3.1.2 (x64) 实证结构布局与偏移（随游戏版本更新时仅需核对此处与桥接表）
struct alignas(16) CharAttrAccumBuf { uint8_t raw[0x340]; };
struct alignas(16) CombatAttrAccumBuf { uint8_t raw[0x80]; };
struct alignas(16) SkillAttrAccumBuf { uint8_t raw[0x60]; };
struct alignas(8)  ConvAttrAccumBuf { uint8_t raw[0x18]; };
static_assert(sizeof(CharAttrAccumBuf) == 0x340, "CharAttributeAccumulator 尺寸不匹配");
static_assert(sizeof(CombatAttrAccumBuf) == 0x80, "CombatAttributeAccumulator 尺寸不匹配");
static_assert(sizeof(SkillAttrAccumBuf) == 0x60, "SkillAttributeAccumulator 尺寸不匹配");
static_assert(sizeof(ConvAttrAccumBuf) == 0x18, "ConversionAttributeAccumulator 尺寸不匹配");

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

struct RacialBonusRaw {
    void* vtable;
    MsvcString* racesBegin;
    MsvcString* racesEnd;
    MsvcString* racesCap;
    float* absDmgBegin;
    float* absDmgEnd;
    float* absDmgCap;
    float* pctDmgBegin;
    float* pctDmgEnd;
    float* pctDmgCap;
    float* absDefBegin;
    float* absDefEnd;
    float* absDefCap;
    float* pctDefBegin;
    float* pctDefEnd;
    float* pctDefCap;
};
static_assert(sizeof(RacialBonusRaw) == 0x80, "RacialBonusRaw 尺寸不匹配");
#pragma pack(pop)

constexpr size_t kOffItemClassEffective     = 0x878;
constexpr size_t kOffItemClassBase          = 0x87C;
constexpr size_t kOffItemPrefixClass        = 0x880;
constexpr size_t kOffItemSuffixClass        = 0x884;
constexpr size_t kOffItemBeamLoop           = 0xB78;
constexpr size_t kOffItemBeamRequested      = 0xB88;
constexpr size_t kOffItemEquipRacialBonuses = 0x1388;
constexpr size_t kOffItemEquipPetBonuses    = 0x13A0;
constexpr size_t kOffItemEquipSkillAugment  = 0x1468;
constexpr size_t kVtActorDetach             = 0x3A0;

// ---- 游戏版本枚举桥接层（屏蔽未来 Grim Dawn 版本枚举重排，核心规则保持永久规范 ID 不变）
struct GameEnumBridge {
    int32_t gameClassCommon       = 0;
    int32_t gameClassMagical      = 1;
    int32_t gameClassRare         = 2;
    int32_t gameClassEpic         = 3;
    int32_t gameClassLegendary    = 4;
    int32_t gameClassBroken       = 5;
    int32_t gameClassDoubleRare   = 16;
    int32_t gameClassMiDoubleRare = 17;

    int32_t toCanonicalClass(int32_t raw) const {
        if (raw == gameClassCommon) return filter::canonical_class::kCommon;
        if (raw == gameClassMagical) return filter::canonical_class::kMagical;
        if (raw == gameClassRare) return filter::canonical_class::kRare;
        if (raw == gameClassEpic) return filter::canonical_class::kEpic;
        if (raw == gameClassLegendary) return filter::canonical_class::kLegendary;
        return -1;
    }

    int32_t beamStyleToGameClass(filter::BeamStyle s) const {
        switch (s) {
            case filter::BeamStyle::Epic:         return gameClassEpic;
            case filter::BeamStyle::Legendary:    return gameClassLegendary;
            case filter::BeamStyle::DoubleRare:   return gameClassDoubleRare;
            case filter::BeamStyle::MiDoubleRare: return gameClassMiDoubleRare;
            default: return -1;
        }
    }

    int32_t minimapStyleToGameClass(filter::MinimapStyle s) const {
        switch (s) {
            case filter::MinimapStyle::Epic:         return gameClassEpic;
            case filter::MinimapStyle::Legendary:    return gameClassLegendary;
            case filter::MinimapStyle::DoubleRare:   return gameClassDoubleRare;
            case filter::MinimapStyle::MiDoubleRare: return gameClassMiDoubleRare;
            default: return -1;
        }
    }

    // 当前 v1.3.1.2 实证表与规范编号 1:1 映射；未来版本改号时只改以下映射函数即可
    int32_t charAttrToGame(uint8_t canonical) const { return static_cast<int32_t>(canonical); }
    int32_t combatAttrToGame(uint8_t canonical) const { return static_cast<int32_t>(canonical); }
    int32_t damageTypeToGame(uint8_t canonical) const { return static_cast<int32_t>(canonical); }
    int32_t skillAttrToGame(uint8_t canonical) const { return static_cast<int32_t>(canonical); }
};

const GameEnumBridge& enumBridge() {
    static const GameEnumBridge b;
    return b;
}

// RAII 临时切换物品 4 个品质字段，复用游戏原生光柱与小地图查表逻辑，析构时无条件恢复
struct ScopedItemClassOverride {
    int32_t* pEff = nullptr;
    int32_t* pBase = nullptr;
    int32_t* pPre = nullptr;
    int32_t* pSuf = nullptr;
    int32_t savedEff = 0, savedBase = 0, savedPre = 0, savedSuf = 0;

    ScopedItemClassOverride(void* item, int32_t targetCls) {
        auto* raw = reinterpret_cast<uint8_t*>(item);
        pEff  = reinterpret_cast<int32_t*>(raw + kOffItemClassEffective);
        pBase = reinterpret_cast<int32_t*>(raw + kOffItemClassBase);
        pPre  = reinterpret_cast<int32_t*>(raw + kOffItemPrefixClass);
        pSuf  = reinterpret_cast<int32_t*>(raw + kOffItemSuffixClass);

        savedEff  = *pEff;
        savedBase = *pBase;
        savedPre  = *pPre;
        savedSuf  = *pSuf;

        const auto& br = enumBridge();
        if (targetCls == br.gameClassDoubleRare) {
            *pPre = br.gameClassRare;
            *pSuf = br.gameClassRare;
            *pBase = br.gameClassMagical;
        } else if (targetCls == br.gameClassMiDoubleRare) {
            *pPre = br.gameClassRare;
            *pSuf = br.gameClassRare;
            *pBase = br.gameClassRare;
        } else {
            *pPre = 0;
            *pSuf = 0;
            *pEff = targetCls;
        }
    }

    ~ScopedItemClassOverride() {
        *pEff  = savedEff;
        *pBase = savedBase;
        *pPre  = savedPre;
        *pSuf  = savedSuf;
    }
};

// 光柱托管回收：严格遵循“谁托管、谁回收”（Actor::Detach + ObjectManager::DestroyObjectEx）
void destroyBeamOnItem(void* item) {
    if (!item) return;
    const auto& a = game::api();
    auto* beamSlot = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(item) + kOffItemBeamLoop);
    void* existing = *beamSlot;
    if (!existing) return;

    using DetachFn = void (*)(void*, void*);
    void* const* vt = *reinterpret_cast<void* const* const*>(item);
    if (vt && vt[kVtActorDetach / 8]) {
        reinterpret_cast<DetachFn>(vt[kVtActorDetach / 8])(item, existing);
    }
    if (a.getObjectManager && a.destroyObjectEx) {
        void* om = a.getObjectManager();
        if (om) a.destroyObjectEx(om, existing, nullptr, 0);
    }
    *beamSlot = nullptr;
}

// 仅游戏主线程访问的缓存与光柱样式表
struct RuntimeCache {
    uint64_t filterVer = 0;
    uint64_t libVer = 0;
    bool hardcore = false;
    std::unordered_map<uint32_t, filter::FilterDecision> evalByObj;
    std::unordered_map<uint32_t, filter::BeamStyle> appliedBeam;
    // 当前模式下 (canonicalBase|statId) -> 仓库同底材装备最小/最大属性值（随 libVer/hardcore 自动失效）
    std::unordered_map<std::string, filter::StashStatBounds> stashBoundsByBaseStat;
    // 已物化单件库存 (itemRecordId|statId) -> 实测属性值（库存条目本身不可变，避免增删单件时全量重物化）
    std::unordered_map<std::string, float> stashItemStat;

    void validateEpoch(uint64_t fver, uint64_t lver, bool hc) {
        if (libVer != lver || hardcore != hc) {
            stashBoundsByBaseStat.clear();
        }
        if (filterVer != fver || libVer != lver || hardcore != hc) {
            filterVer = fver;
            libVer = lver;
            hardcore = hc;
            evalByObj.clear();
        }
        if (evalByObj.size() > 4096) evalByObj.clear();
        if (appliedBeam.size() > 4096) appliedBeam.clear();
        if (stashBoundsByBaseStat.size() > 2048) stashBoundsByBaseStat.clear();
        if (stashItemStat.size() > 16384) stashItemStat.clear();
    }
};

// 遵循「谁托管、谁回收」原则的临时 Item* RAII 句柄（仅交给 ObjectManager::DestroyObjectEx）
struct ScopedTempItem {
    void* ptr = nullptr;
    explicit ScopedTempItem(void* p) : ptr(p) {}
    ~ScopedTempItem() {
        if (!ptr) return;
        const auto& a = game::api();
        if (a.getObjectManager && a.destroyObjectEx) {
            if (void* om = a.getObjectManager()) {
                a.destroyObjectEx(om, ptr, nullptr, 0);
                if (a.getNumDeletedObjects && a.destroyPendingObjects && a.getNumDeletedObjects(om) >= 128) {
                    a.destroyPendingObjects(om, 64);
                }
            }
        }
        ptr = nullptr;
    }
    ScopedTempItem(const ScopedTempItem&) = delete;
    ScopedTempItem& operator=(const ScopedTempItem&) = delete;
};

RuntimeCache& cache() {
    static RuntimeCache c;
    return c;
}

bool isElementalCombat(uint8_t c) { return c == 5 || c == 6 || c == 8; }
bool isStandardResCombat(uint8_t c) {
    return c == 2 || c == 4 || c == 5 || c == 6 || c == 7 || c == 8 || c == 9 || c == 10 || c == 11 || c == 15;
}

bool matchRaceCode(const std::string& raceStr, uint8_t raceId) {
    switch (raceId) {
        case 1:  return raceStr == "Race001";
        case 2:  return raceStr == "Race002";
        case 3:  return raceStr == "Race003" || raceStr == "Aetherial";
        case 4:  return raceStr == "Race004";
        case 5:  return raceStr == "Race005";
        case 7:  return raceStr == "Race007";
        case 8:  return raceStr == "Race008";
        case 9:  return raceStr == "Race009";
        case 12: return raceStr == "Race012";
        default: return false;
    }
}

// 实时只读装备检查器（所有 Accumulator 与 Replica 均按需惰性构造，并在析构时安全释放）
class GameItemInspector final : public filter::IItemView {
public:
    GameItemInspector(const void* item, void* player, bool hardcore)
        : item_(item), player_(player), hardcore_(hardcore) {
        isShield_ = game::isWeaponShield(item_);
    }

    ~GameItemInspector() override {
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

    int effectiveClass() override {
        const auto& a = game::api();
        return (item_ && a.getItemClassification)
                   ? enumBridge().toCanonicalClass(a.getItemClassification(item_, true))
                   : -1;
    }

    int baseClass() override {
        const auto& a = game::api();
        return (item_ && a.getItemClassification)
                   ? enumBridge().toCanonicalClass(a.getItemClassification(item_, false))
                   : -1;
    }

    int prefixClass() override {
        const auto& a = game::api();
        return (item_ && a.getPrefixClassification)
                   ? enumBridge().toCanonicalClass(a.getPrefixClassification(item_))
                   : -1;
    }

    int suffixClass() override {
        const auto& a = game::api();
        return (item_ && a.getSuffixClassification)
                   ? enumBridge().toCanonicalClass(a.getSuffixClassification(item_))
                   : -1;
    }

    int reqLevel() override {
        const auto& a = game::api();
        return (item_ && a.getLevelRequirement) ? static_cast<int>(a.getLevelRequirement(item_)) : 0;
    }

    bool isAscended() override {
        const auto& a = game::api();
        return item_ && a.hasAscendantBonus && a.hasAscendantBonus(item_);
    }

    std::string_view baseRecord() override { ensureReplica(); return base_; }
    std::string_view prefixRecord() override { ensureReplica(); return prefix_; }
    std::string_view suffixRecord() override { ensureReplica(); return suffix_; }
    std::string_view ascendant1() override { ensureReplica(); return asc1_; }
    std::string_view ascendant2() override { ensureReplica(); return asc2_; }
    std::string_view setRecord() override { ensureSet(); return set_; }

    int stashCountSameBase() override {
        ensureReplica();
        // 普通与专家模式严格隔离：按当前角色 hardcore 标志只查对应模式库存
        return filter_svc::stashCountSameBase(base_, hardcore_);
    }

    filter::StashStatBounds stashStatBounds(const filter::StatSpec& spec) override {
        ensureReplica();
        if (base_.empty() || !spec.id) return {};

        auto& c = cache();
        const std::string cacheKey = base_ + "|" + spec.id;
        auto cit = c.stashBoundsByBaseStat.find(cacheKey);
        if (cit != c.stashBoundsByBaseStat.end()) return cit->second;

        // 严格按当前模式（普通/专家独立）获取同底材仓库装备列表
        const auto items = filter_svc::stashItemsSameBase(base_, hardcore_);
        filter::StashStatBounds bounds{};
        if (items.empty()) {
            c.stashBoundsByBaseStat.emplace(cacheKey, bounds);
            return bounds;
        }

        const auto& a = game::api();
        if (!a.createItem || !a.getObjectManager || !a.destroyObjectEx) {
            return bounds;
        }

        for (const auto& rec : items) {
            if (!rec || rec->baseRecord.empty()) continue;
            const std::string itemKey = std::to_string(rec->id) + "|" + spec.id;
            float val = 0.0f;
            bool ok = false;
            auto it = c.stashItemStat.find(itemKey);
            if (it != c.stashItemStat.end()) {
                val = it->second;
                ok = true;
            } else {
                Replica rep{};
                buildItemReplica(*rec, rep);
                void* raw = a.createItem(&rep);
                freeReplica(rep);
                ScopedTempItem temp(raw);
                if (temp.ptr && game::isItemEquipment(temp.ptr)) {
                    GameItemInspector storedIns(temp.ptr, player_, hardcore_);
                    val = storedIns.readStat(spec);
                    c.stashItemStat.emplace(itemKey, val);
                    ok = true;
                }
            }
            if (ok) {
                if (bounds.count == 0) {
                    bounds.minVal = val;
                    bounds.maxVal = val;
                } else {
                    if (val < bounds.minVal) bounds.minVal = val;
                    if (val > bounds.maxVal) bounds.maxVal = val;
                }
                ++bounds.count;
            }
        }
        c.stashBoundsByBaseStat.emplace(cacheKey, bounds);
        return bounds;
    }

    float readStat(const filter::StatSpec& spec) override {
        switch (spec.binding) {
            case filter::StatBinding::Char:
                return readCharStat(false, spec.a, spec.b);
            case filter::StatBinding::PetChar:
                return readCharStat(true, spec.a, spec.b);
            case filter::StatBinding::Combat:
                return readCombatStat(false, static_cast<filter::CombatDomain>(spec.a), spec.b, spec.c);
            case filter::StatBinding::PetCombat:
                return readCombatStat(true, static_cast<filter::CombatDomain>(spec.a), spec.b, spec.c);
            case filter::StatBinding::Skill:
                return readSkillStat(spec.a, spec.b != 0);
            case filter::StatBinding::Shield:
                return readShieldStat(spec.a);
            case filter::StatBinding::Conversion:
                return readConversion(spec.a != 0, spec.b, spec.c);
            case filter::StatBinding::RacialDmg:
                return readRacialDamage(spec.a);
            case filter::StatBinding::AllSkills:
                return static_cast<float>(readAllSkillAugment());
        }
        return 0.0f;
    }

private:
    void ensureReplica() {
        if (replicaReady_) return;
        replicaReady_ = true;
        const auto& a = game::api();
        if (!item_ || !a.getReplica) return;
        Replica rep;
        initReplica(rep);
        a.getReplica(item_, &rep);
        base_   = filter::canonicalPath(readMsvcString(rep.baseRecord));
        prefix_ = filter::canonicalPath(readMsvcString(rep.prefixRecord));
        suffix_ = filter::canonicalPath(readMsvcString(rep.suffixRecord));
        asc1_   = filter::canonicalPath(readMsvcString(rep.ascendant1));
        asc2_   = filter::canonicalPath(readMsvcString(rep.ascendant2));
        freeReplica(rep);
    }

    void ensureSet() {
        if (setReady_) return;
        setReady_ = true;
        const auto& a = game::api();
        if (!item_ || !a.getItemSetName) return;
        const auto* ms = static_cast<const MsvcString*>(a.getItemSetName(item_));
        if (ms) set_ = filter::canonicalPath(readMsvcString(*ms));
    }

    void ensureCharAcc() {
        if (charAccReady_) return;
        const auto& a = game::api();
        if (!a.ctorCharAcc || !a.getCharAttributes) return;
        a.ctorCharAcc(&charAcc_);
        a.getCharAttributes(item_, &charAcc_);
        charAccReady_ = true;
    }

    void ensurePetCharAcc() {
        if (petCharAccReady_) return;
        const auto& a = game::api();
        if (!a.ctorCharAcc) return;
        struct RawVec { void** begin; void** end; void** cap; };
        const auto* pbs = reinterpret_cast<const RawVec*>(
            reinterpret_cast<const uint8_t*>(item_) + kOffItemEquipPetBonuses);
        if (!pbs->begin || pbs->end <= pbs->begin) return;
        const size_t cnt = static_cast<size_t>(pbs->end - pbs->begin);
        if (cnt > 64) return;
        a.ctorCharAcc(&petCharAcc_);
        using AddAttrFn = void (*)(const void*, void*, uint32_t, float);
        for (size_t i = 0; i < cnt; ++i) {
            const void* pb = pbs->begin[i];
            if (!pb) continue;
            const void* attrSet = reinterpret_cast<const uint8_t*>(pb) + 0x28;
            void* const* vt = *reinterpret_cast<void* const* const*>(attrSet);
            auto fn = vt ? reinterpret_cast<AddAttrFn>(vt[0x20 / 8]) : nullptr;
            if (fn) fn(attrSet, &petCharAcc_, 0, 1.0f);
        }
        petCharAccReady_ = true;
    }

    float readCharStat(bool isPet, uint8_t attrType, uint8_t mode) {
        void* acc = nullptr;
        if (isPet) {
            ensurePetCharAcc();
            acc = petCharAccReady_ ? &petCharAcc_ : nullptr;
        } else {
            ensureCharAcc();
            acc = charAccReady_ ? &charAcc_ : nullptr;
        }
        if (!acc) return 0.0f;
        const int32_t gAttr = enumBridge().charAttrToGame(attrType);
        if (gAttr < 0) return 0.0f;
        const auto& a = game::api();
        if (mode == 0 && a.charAccGetValue) return a.charAccGetValue(acc, gAttr);
        if (mode == 1 && a.charAccGetModifier) return a.charAccGetModifier(acc, gAttr);
        if (mode == 2 && a.charAccGetMultiplier) return a.charAccGetMultiplier(acc, gAttr);
        return 0.0f;
    }

    void ensureCombatAcc(int slot) {
        if (slot < 0 || slot >= 5 || combatAccReady_[slot]) return;
        const auto& a = game::api();
        if (!a.ctorCombatAcc) return;
        a.ctorCombatAcc(&combatAcc_[slot]);
        switch (slot) {
            case 0: if (a.getOffensiveDamageAttributes) a.getOffensiveDamageAttributes(item_, &combatAcc_[0], 1.0f); break;
            case 1: if (a.getOffensiveModifierAttributes) a.getOffensiveModifierAttributes(item_, &combatAcc_[1]); break;
            case 2: if (a.getDefenseAttributes) a.getDefenseAttributes(item_, &combatAcc_[2]); break;
            case 3: if (a.getRetaliationAttributes) a.getRetaliationAttributes(item_, &combatAcc_[3], 1.0f); break;
            case 4: if (a.getRetaliationModifierAttributes) a.getRetaliationModifierAttributes(item_, &combatAcc_[4]); break;
            default: break;
        }
        combatAccReady_[slot] = true;
    }

    void ensurePetCombatAcc(int slot) {
        if (slot < 0 || slot >= 5 || petCombatAccReady_[slot]) return;
        const auto& a = game::api();
        if (!a.ctorCombatAcc) return;
        struct RawVec { void** begin; void** end; void** cap; };
        const auto* pbs = reinterpret_cast<const RawVec*>(
            reinterpret_cast<const uint8_t*>(item_) + kOffItemEquipPetBonuses);
        if (!pbs->begin || pbs->end <= pbs->begin) return;
        const size_t cnt = static_cast<size_t>(pbs->end - pbs->begin);
        if (cnt > 64) return;
        static constexpr size_t kPetVtSlot[5] = {0x30, 0x38, 0x50, 0x40, 0x48};
        a.ctorCombatAcc(&petCombatAcc_[slot]);
        using AddAttrFn = void (*)(const void*, void*, uint32_t, float);
        for (size_t i = 0; i < cnt; ++i) {
            const void* pb = pbs->begin[i];
            if (!pb) continue;
            const void* attrSet = reinterpret_cast<const uint8_t*>(pb) + 0x28;
            void* const* vt = *reinterpret_cast<void* const* const*>(attrSet);
            auto fn = vt ? reinterpret_cast<AddAttrFn>(vt[kPetVtSlot[slot] / 8]) : nullptr;
            if (fn) fn(attrSet, &petCombatAcc_[slot], 0, 1.0f);
        }
        petCombatAccReady_[slot] = true;
    }

    static float readDefenseCap(const void* combatAcc, uint8_t combatType) {
        const auto& a = game::api();
        const int32_t gType = enumBridge().combatAttrToGame(combatType);
        if (!combatAcc || gType < 0 || !a.combatAccGetDefenseModVec || !a.vtableDefenseCap) return 0.0f;
        struct RawVec { void** begin; void** end; void** cap; };
        const auto* vec = reinterpret_cast<const RawVec*>(a.combatAccGetDefenseModVec(combatAcc));
        if (!vec || !vec->begin || vec->end <= vec->begin) return 0.0f;
        const size_t count = static_cast<size_t>(vec->end - vec->begin);
        if (count > 256) return 0.0f;
        using GetTypeFn = int32_t (*)(const void*);
        using GetMinMaxFn = void (*)(void*, float*, float*);
        float total = 0.0f;
        for (size_t i = 0; i < count; ++i) {
            void* attr = vec->begin[i];
            if (!attr) continue;
            void* const* vt = *reinterpret_cast<void* const* const*>(attr);
            if (vt != reinterpret_cast<void* const*>(a.vtableDefenseCap)) continue;
            auto getType = reinterpret_cast<GetTypeFn>(vt[0x10 / 8]);
            auto getMinMax = reinterpret_cast<GetMinMaxFn>(vt[0x78 / 8]);
            if (getType && getMinMax && getType(attr) == gType) {
                float mn = 0.0f, mx = 0.0f;
                getMinMax(attr, &mn, &mx);
                total += mn;
            }
        }
        return total;
    }

    static float readDefenseDur(const void* combatAcc, uint8_t combatType) {
        const auto& a = game::api();
        const int32_t gType = enumBridge().combatAttrToGame(combatType);
        if (!combatAcc || gType < 0 || !a.combatAccGetDefenseVec) return 0.0f;
        struct RawVec { void** begin; void** end; void** cap; };
        const auto* vec = reinterpret_cast<const RawVec*>(a.combatAccGetDefenseVec(combatAcc));
        if (!vec || !vec->begin || vec->end <= vec->begin) return 0.0f;
        const size_t count = static_cast<size_t>(vec->end - vec->begin);
        if (count > 256) return 0.0f;
        using GetTypeFn = int32_t (*)(const void*);
        using GetDefFn = void (*)(const void*, float*, float*);
        float total = 0.0f;
        for (size_t i = 0; i < count; ++i) {
            const void* attr = vec->begin[i];
            if (!attr) continue;
            void* const* vt = *reinterpret_cast<void* const* const*>(attr);
            if (!vt) continue;
            auto getType = reinterpret_cast<GetTypeFn>(vt[0x10 / 8]);
            auto getDef = reinterpret_cast<GetDefFn>(vt[0x50 / 8]);
            if (getType && getDef && getType(attr) == gType) {
                float absOut = 0.0f, durOut = 0.0f;
                getDef(attr, &absOut, &durOut);
                total += durOut;
            }
        }
        return total;
    }

    float readCombatStat(bool isPet, filter::CombatDomain domain, uint8_t combatType, uint8_t dmgType) {
        const auto& a = game::api();
        const int32_t gType = enumBridge().combatAttrToGame(combatType);
        const int32_t gDmg  = enumBridge().damageTypeToGame(dmgType);
        if (gType < 0 || gDmg < 0) return 0.0f;
        auto getAcc = [&](int slot) -> void* {
            if (isPet) {
                ensurePetCombatAcc(slot);
                return petCombatAccReady_[slot] ? &petCombatAcc_[slot] : nullptr;
            }
            ensureCombatAcc(slot);
            return combatAccReady_[slot] ? &combatAcc_[slot] : nullptr;
        };

        switch (domain) {
            case filter::CombatDomain::OffenseMin:
            case filter::CombatDomain::OffenseMax: {
                void* acc = getAcc(0);
                if (!acc || !a.combatAccGetMinMaxDamage) return 0.0f;
                float mn = 0.0f, mx = 0.0f;
                a.combatAccGetMinMaxDamage(acc, &mn, &mx, gType, 1.0f, gDmg);
                return domain == filter::CombatDomain::OffenseMin ? mn : mx;
            }
            case filter::CombatDomain::OffenseMod: {
                void* acc = getAcc(1);
                return (acc && a.combatAccGetTotalDamageMod)
                           ? a.combatAccGetTotalDamageMod(acc, player_, gType, gDmg) : 0.0f;
            }
            case filter::CombatDomain::OffenseModEffective: {
                void* acc = getAcc(1);
                if (!acc || !a.combatAccGetTotalDamageMod) return 0.0f;
                float sum = a.combatAccGetTotalDamageMod(acc, player_, gType, gDmg);
                const int32_t gAbs  = enumBridge().damageTypeToGame(1);
                const int32_t gElem = enumBridge().combatAttrToGame(58);
                const int32_t gAll  = enumBridge().combatAttrToGame(60);
                if (combatType != 58 && dmgType == 1 && isElementalCombat(combatType)) {
                    sum += a.combatAccGetTotalDamageMod(acc, player_, gElem, gAbs);
                }
                if (combatType != 60 && combatType != 59) {
                    sum += a.combatAccGetTotalDamageMod(acc, player_, gAll, gAbs);
                }
                return sum;
            }
            case filter::CombatDomain::Defense: {
                void* acc = getAcc(2);
                return (acc && a.combatAccGetTotalDefense) ? a.combatAccGetTotalDefense(acc, gType) : 0.0f;
            }
            case filter::CombatDomain::DefenseEffective: {
                void* acc = getAcc(2);
                if (!acc || !a.combatAccGetTotalDefense) return 0.0f;
                float sum = a.combatAccGetTotalDefense(acc, gType);
                if (combatType != 58 && isElementalCombat(combatType)) {
                    sum += a.combatAccGetTotalDefense(acc, enumBridge().combatAttrToGame(58));
                }
                if (combatType != 60 && isStandardResCombat(combatType)) {
                    sum += a.combatAccGetTotalDefense(acc, enumBridge().combatAttrToGame(60));
                }
                return sum;
            }
            case filter::CombatDomain::DefenseMod: {
                void* acc = getAcc(2);
                return (acc && a.combatAccGetTotalDefenseMod) ? a.combatAccGetTotalDefenseMod(acc, gType) : 0.0f;
            }
            case filter::CombatDomain::DefenseCap: {
                void* acc = getAcc(2);
                return acc ? readDefenseCap(acc, combatType) : 0.0f;
            }
            case filter::CombatDomain::DefenseCapEffective: {
                void* acc = getAcc(2);
                if (!acc) return 0.0f;
                float sum = readDefenseCap(acc, combatType);
                if (combatType != 64 && isStandardResCombat(combatType)) {
                    sum += readDefenseCap(acc, 64);
                }
                return sum;
            }
            case filter::CombatDomain::RetalMin: {
                void* acc = getAcc(3);
                if (!acc || !a.combatAccGetMinMaxDamage) return 0.0f;
                float mn = 0.0f, mx = 0.0f;
                a.combatAccGetMinMaxDamage(acc, &mn, &mx, gType, 1.0f, gDmg);
                return mn;
            }
            case filter::CombatDomain::RetalMod: {
                void* acc = getAcc(4);
                return (acc && a.combatAccGetTotalDamageMod)
                           ? a.combatAccGetTotalDamageMod(acc, player_, gType, gDmg) : 0.0f;
            }
            case filter::CombatDomain::OffenseDurMod: {
                void* acc = getAcc(1);
                return (acc && a.combatAccGetTotalDurMod)
                           ? a.combatAccGetTotalDurMod(acc, player_, gType) : 0.0f;
            }
            case filter::CombatDomain::DefenseDur: {
                void* acc = getAcc(2);
                return acc ? readDefenseDur(acc, combatType) : 0.0f;
            }
        }
        return 0.0f;
    }

    float readSkillStat(uint8_t skillType, bool isMod) {
        const auto& a = game::api();
        if (!skillAccReady_) {
            if (!a.ctorSkillAcc || !a.getSkillAttributes) return 0.0f;
            a.ctorSkillAcc(&skillAcc_);
            a.getSkillAttributes(item_, &skillAcc_);
            skillAccReady_ = true;
        }
        const int32_t gSkill = enumBridge().skillAttrToGame(skillType);
        return (gSkill >= 0 && a.skillAccGetValue) ? a.skillAccGetValue(&skillAcc_, gSkill, isMod) : 0.0f;
    }

    float readShieldStat(uint8_t field) {
        if (!isShield_) return 0.0f;
        const auto& a = game::api();
        switch (field) {
            case 0: return a.getShieldBlockChance ? a.getShieldBlockChance(item_) : 0.0f;
            case 1: return a.getShieldDefense ? a.getShieldDefense(item_) : 0.0f;
            case 2: return a.getShieldAbsorption ? a.getShieldAbsorption(item_) : 0.0f;
            case 3: return a.getShieldRecoveryTime ? static_cast<float>(a.getShieldRecoveryTime(item_)) : 0.0f;
            default: return 0.0f;
        }
    }

    float readConversion(bool isPet, uint8_t fromType, uint8_t toType) {
        void* acc = nullptr;
        const auto& a = game::api();
        if (isPet) {
            if (!petConvAccReady_ && a.ctorConvAcc) {
                struct RawVec { void** begin; void** end; void** cap; };
                const auto* pbs = reinterpret_cast<const RawVec*>(
                    reinterpret_cast<const uint8_t*>(item_) + kOffItemEquipPetBonuses);
                if (pbs->begin && pbs->end > pbs->begin && static_cast<size_t>(pbs->end - pbs->begin) <= 64) {
                    a.ctorConvAcc(&petConvAcc_);
                    using AddConvFn = void (*)(const void*, void*, uint32_t, float);
                    for (void** p = pbs->begin; p < pbs->end; ++p) {
                        if (!*p) continue;
                        const void* attrSet = reinterpret_cast<const uint8_t*>(*p) + 0x28;
                        void* const* vt = *reinterpret_cast<void* const* const*>(attrSet);
                        auto fn = vt ? reinterpret_cast<AddConvFn>(vt[0x58 / 8]) : nullptr;
                        if (fn) fn(attrSet, &petConvAcc_, 0, 1.0f);
                    }
                    petConvAccReady_ = true;
                }
            }
            acc = petConvAccReady_ ? &petConvAcc_ : nullptr;
        } else {
            if (!convAccReady_ && a.ctorConvAcc && a.getConversionAttributes) {
                a.ctorConvAcc(&convAcc_);
                a.getConversionAttributes(item_, &convAcc_);
                convAccReady_ = true;
            }
            acc = convAccReady_ ? &convAcc_ : nullptr;
        }
        if (!acc) return 0.0f;
        const int32_t gFrom = enumBridge().combatAttrToGame(fromType);
        const int32_t gTo   = enumBridge().combatAttrToGame(toType);
        struct ConvVec { ConversionData** begin; ConversionData** end; ConversionData** cap; };
        const auto* vec = reinterpret_cast<const ConvVec*>(acc);
        if (!vec->begin || vec->end <= vec->begin) return 0.0f;
        const size_t cnt = static_cast<size_t>(vec->end - vec->begin);
        if (cnt > 64) return 0.0f;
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
        return sum;
    }

    float readRacialDamage(uint8_t raceId) {
        struct RawVec { const RacialBonusRaw* const* begin; const RacialBonusRaw* const* end; const RacialBonusRaw* const* cap; };
        const auto* rbs = reinterpret_cast<const RawVec*>(
            reinterpret_cast<const uint8_t*>(item_) + kOffItemEquipRacialBonuses);
        if (!rbs->begin || rbs->end <= rbs->begin) return 0.0f;
        const size_t cnt = static_cast<size_t>(rbs->end - rbs->begin);
        if (cnt > 64) return 0.0f;
        if (raceId == 0) {
            static constexpr uint8_t kRaces[] = {1, 2, 3, 4, 5, 7, 8, 9, 12};
            float best = 0.0f;
            for (uint8_t r : kRaces) {
                const float v = readRacialDamage(r);
                if (v > best) best = v;
            }
            return best;
        }
        float sum = 0.0f;
        for (size_t i = 0; i < cnt; ++i) {
            const RacialBonusRaw* rb = rbs->begin[i];
            if (!rb || !rb->racesBegin || rb->racesEnd <= rb->racesBegin) continue;
            if (!rb->pctDmgBegin || rb->pctDmgEnd <= rb->pctDmgBegin) continue;
            const size_t rcnt = static_cast<size_t>(rb->racesEnd - rb->racesBegin);
            if (rcnt > 32) continue;
            for (size_t j = 0; j < rcnt; ++j) {
                if (matchRaceCode(readMsvcString(rb->racesBegin[j]), raceId)) {
                    sum += rb->pctDmgBegin[0];
                    break;
                }
            }
        }
        return sum;
    }

    int readAllSkillAugment() {
        const uint8_t* aug = reinterpret_cast<const uint8_t*>(item_) + kOffItemEquipSkillAugment;
        const uint32_t* begin = *reinterpret_cast<uint32_t* const*>(aug + 0x38);
        const uint32_t* end   = *reinterpret_cast<uint32_t* const*>(aug + 0x40);
        if (!begin || end <= begin) return 0;
        return static_cast<int>(begin[0]);
    }

    const void* item_ = nullptr;
    void* player_ = nullptr;
    bool hardcore_ = false;
    bool isShield_ = false;

    bool replicaReady_ = false;
    bool setReady_ = false;
    std::string base_, prefix_, suffix_, asc1_, asc2_, set_;

    bool charAccReady_ = false;
    CharAttrAccumBuf charAcc_{};
    bool combatAccReady_[5] = {};
    CombatAttrAccumBuf combatAcc_[5]{};
    bool skillAccReady_ = false;
    SkillAttrAccumBuf skillAcc_{};
    bool convAccReady_ = false;
    ConvAttrAccumBuf convAcc_{};
    bool petCharAccReady_ = false;
    CharAttrAccumBuf petCharAcc_{};
    bool petCombatAccReady_[5] = {};
    CombatAttrAccumBuf petCombatAcc_[5]{};
    bool petConvAccReady_ = false;
    ConvAttrAccumBuf petConvAcc_{};
};

bool evaluateGroundItem(const void* item, filter::FilterDecision& out) {
    if (!item || !filter_svc::isEnabled() || t_inEvaluate) return false;
    // 严格只过滤装备（GAME::ItemEquipment），药水/蓝图/镶嵌物/任务品/遗物全部交回原版
    if (!game::isItemEquipment(item)) return false;

    auto prof = filter_svc::compiledProfile();
    if (!prof || !prof->enabled) return false;

    const auto& a = game::api();
    void* player = (g_engine && a.getMainPlayer) ? a.getMainPlayer(g_engine) : nullptr;
    const bool hc = (player && a.isHardcore) ? a.isHardcore(player) : (g_hardcore != 0);

    const uint64_t fver = filter_svc::filterVersion();
    const uint64_t lver = lib::version();
    auto& c = cache();
    c.validateEpoch(fver, lver, hc);

    const uint32_t objId = a.getObjectId ? a.getObjectId(item) : 0;
    if (objId != 0) {
        auto it = c.evalByObj.find(objId);
        if (it != c.evalByObj.end()) {
            out = it->second;
            return true;
        }
    }

    t_inEvaluate = true;
    auto affixIdx = filter_svc::affixStatIndex();
    GameItemInspector inspector(item, player, hc);
    out = filter::evaluate(*prof, inspector, affixIdx.get());

    filter_svc::DropEvalRecord rec;
    rec.objectId = objId;
    rec.basePath = std::string(inspector.baseRecord());
    rec.displayName = filter_svc::localizedEntryName(rec.basePath, rec.basePath);
    rec.reqLevel = inspector.reqLevel();
    rec.matched = out.matched;
    rec.fromPrecision = out.fromPrecision;
    rec.ruleId = out.matchedRuleId;
    rec.action = out.action;
    t_inEvaluate = false;

    if (objId != 0) c.evalByObj[objId] = out;
    filter_svc::recordDropEval(rec);
    return true;
}

}  // namespace

void setHooksActive(bool active) { g_hooksActive.store(active, std::memory_order_release); }
bool hooksActive() { return g_hooksActive.load(std::memory_order_acquire); }

void tick(void* /*engine*/) {
    // 1) 同步普通/专家隔离的仓库库存计数（仅在 lib::version() 变更时重建一次）
    filter_svc::syncStashCounts();

    // 2) 当图鉴索引就绪或重建时刷新词缀属性倒排索引与当前语言本地化名称
    const auto st = codex::state();
    if (st.status == codex::Status::Ready && st.epoch != 0 && st.epoch != filter_svc::codexIndexEpoch()) {
        const std::string dir = storeDir();
        if (!dir.empty()) {
            filter_svc::refreshCodexIndexIfNeeded(dir + "\\codex.db", st.epoch);
        }
    }
}

bool onPassLootFilter(const void* item, int ignoreMode, PassLootFilterFn orig) {
    // ignoreMode != 0（例如按住 Alt 显示全部）沿用原版逻辑
    if (ignoreMode != 0 || !item) return orig(item, ignoreMode);

    // 遵循原版保护：破损物品永不显示
    const auto& a = game::api();
    if (a.getItemClassification && a.getItemClassification(item, true) == enumBridge().gameClassBroken) {
        return false;
    }

    filter::FilterDecision dec;
    if (evaluateGroundItem(item, dec)) {
        if (dec.action.visibility == filter::VisibilityAction::Show) return true;
        if (dec.action.visibility == filter::VisibilityAction::Hide) return false;
    }
    return orig(item, ignoreMode);
}

void onCreateBeamLoop(void* item, ItemVoidFn orig) {
    if (!item || t_inHookOverride) {
        orig(item);
        return;
    }
    filter::FilterDecision dec;
    if (!evaluateGroundItem(item, dec)) {
        orig(item);
        return;
    }

    const auto& a = game::api();
    const uint32_t oid = a.getObjectId ? a.getObjectId(item) : 0;
    auto& c = cache();

    if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.beam == filter::BeamStyle::None) {
        destroyBeamOnItem(item);
        *reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(item) + kOffItemBeamRequested) = 0;
        if (oid != 0) c.appliedBeam[oid] = filter::BeamStyle::None;
        return;
    }

    if (dec.action.beam != filter::BeamStyle::Keep) {
        const int32_t targetCls = enumBridge().beamStyleToGameClass(dec.action.beam);
        if (targetCls >= 0) {
            destroyBeamOnItem(item);
            t_inHookOverride = true;
            {
                ScopedItemClassOverride guard(item, targetCls);
                orig(item);
            }
            t_inHookOverride = false;
            if (oid != 0) c.appliedBeam[oid] = dec.action.beam;
            return;
        }
    }
    orig(item);
}

void onCreateBeamEnd(void* item, ItemVoidFn orig) {
    if (!item || t_inHookOverride) {
        orig(item);
        return;
    }
    filter::FilterDecision dec;
    if (!evaluateGroundItem(item, dec)) {
        orig(item);
        return;
    }
    if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.beam == filter::BeamStyle::None) {
        return;
    }
    if (dec.action.beam != filter::BeamStyle::Keep) {
        const int32_t targetCls = enumBridge().beamStyleToGameClass(dec.action.beam);
        if (targetCls >= 0) {
            t_inHookOverride = true;
            {
                ScopedItemClassOverride guard(item, targetCls);
                orig(item);
            }
            t_inHookOverride = false;
            return;
        }
    }
    orig(item);
}

void onToggleLootBeam(void* item, bool show, ToggleLootBeamFn orig) {
    if (!item || t_inHookOverride) {
        orig(item, show);
        return;
    }
    const auto& a = game::api();
    const uint32_t oid = a.getObjectId ? a.getObjectId(item) : 0;
    auto& c = cache();

    filter::FilterDecision dec;
    if (!evaluateGroundItem(item, dec)) {
        // 过滤总开关被关闭时，若之前替该物品替换过光柱，则恢复为原版光柱
        if (oid != 0) {
            auto it = c.appliedBeam.find(oid);
            if (it != c.appliedBeam.end()) {
                destroyBeamOnItem(item);
                c.appliedBeam.erase(it);
                if (a.createBeamLoop) {
                    t_inHookOverride = true;
                    a.createBeamLoop(item);
                    t_inHookOverride = false;
                }
            }
        }
        orig(item, show);
        return;
    }

    if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.beam == filter::BeamStyle::None) {
        destroyBeamOnItem(item);
        if (oid != 0) c.appliedBeam[oid] = filter::BeamStyle::None;
        return;
    }

    auto* beamSlot = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(item) + kOffItemBeamLoop);
    if (dec.action.beam != filter::BeamStyle::Keep) {
        auto it = (oid != 0) ? c.appliedBeam.find(oid) : c.appliedBeam.end();
        const bool sameApplied = (it != c.appliedBeam.end() && it->second == dec.action.beam && *beamSlot != nullptr);
        if (!sameApplied) {
            const int32_t targetCls = enumBridge().beamStyleToGameClass(dec.action.beam);
            if (targetCls >= 0 && a.createBeamLoop) {
                destroyBeamOnItem(item);
                t_inHookOverride = true;
                {
                    ScopedItemClassOverride guard(item, targetCls);
                    a.createBeamLoop(item);
                }
                t_inHookOverride = false;
                if (oid != 0) c.appliedBeam[oid] = dec.action.beam;
            }
        }
        orig(item, show);
        return;
    }

    // 规则切回 Keep 时，若之前挂载过自定义光柱，则恢复原版光柱
    if (oid != 0) {
        auto it = c.appliedBeam.find(oid);
        if (it != c.appliedBeam.end()) {
            destroyBeamOnItem(item);
            c.appliedBeam.erase(it);
            if (a.createBeamLoop) {
                t_inHookOverride = true;
                a.createBeamLoop(item);
                t_inHookOverride = false;
            }
        }
    }
    orig(item, show);
}

void onAppendDetailMapData(void* item, void* outMinimapVec, AppendDetailMapFn orig) {
    if (!item || t_inHookOverride) {
        orig(item, outMinimapVec);
        return;
    }
    filter::FilterDecision dec;
    if (!evaluateGroundItem(item, dec)) {
        orig(item, outMinimapVec);
        return;
    }
    if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.minimap == filter::MinimapStyle::None) {
        return;
    }
    if (dec.action.minimap == filter::MinimapStyle::Keep) {
        orig(item, outMinimapVec);
        return;
    }
    const int32_t targetCls = enumBridge().minimapStyleToGameClass(dec.action.minimap);
    if (targetCls < 0) {
        orig(item, outMinimapVec);
        return;
    }
    t_inHookOverride = true;
    {
        ScopedItemClassOverride guard(item, targetCls);
        orig(item, outMinimapVec);
    }
    t_inHookOverride = false;
}

void onPlayDropSound(void* item, ItemVoidFn orig) {
    if (!item || t_inHookOverride) {
        orig(item);
        return;
    }
    filter::FilterDecision dec;
    if (evaluateGroundItem(item, dec)) {
        if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.sound == filter::SoundStyle::None) {
            return;
        }
    }
    orig(item);
}

void onPickup(void* item, void* character, OnPickupFn orig) {
    const auto& a = game::api();
    if (item && a.getObjectId) {
        const uint32_t oid = a.getObjectId(item);
        if (oid != 0) {
            auto& c = cache();
            c.evalByObj.erase(oid);
            c.appliedBeam.erase(oid);
        }
    }
    orig(item, character);
}

}  // namespace gdia::filter_rt
