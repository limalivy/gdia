#include "game/filter_runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "core/filter_model.h"
#include "core/library.h"
#include "game/api.h"
#include "game/replica.h"
#include "game/symbols.h"
#include "gdia.h"
#include "platform/filter_service.h"

namespace gdia::filter_rt {
namespace {

std::atomic<bool> g_hooksActive{false};
std::atomic<bool> g_loggedWrongThread{false};

// 避免钩子内调原函数二次重入（统一走 RAII 守卫，杜绝漏复位）
thread_local bool t_inHookOverride = false;
thread_local bool t_inEvaluate = false;

struct ScopedBool {
    bool& flag;
    bool prev;
    explicit ScopedBool(bool& f) : flag(f), prev(f) { flag = true; }
    ~ScopedBool() { flag = prev; }
    ScopedBool(const ScopedBool&) = delete;
    ScopedBool& operator=(const ScopedBool&) = delete;
};

bool isGameUpdateThread() {
    const LONG tid = InterlockedCompareExchange(&g_updateTid, 0, 0);
    if (tid != 0 && static_cast<DWORD>(tid) == GetCurrentThreadId()) return true;
    if (tid != 0 && !g_loggedWrongThread.exchange(true, std::memory_order_relaxed)) {
        logf("[filter] WARN 过滤钩子在非更新线程被触发 (cur=%lu update=%ld)，已自动透传原版",
             static_cast<unsigned long>(GetCurrentThreadId()), static_cast<long>(tid));
    }
    return false;
}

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
            *pEff = br.gameClassRare;
        } else if (targetCls == br.gameClassMiDoubleRare) {
            *pPre = br.gameClassRare;
            *pSuf = br.gameClassRare;
            *pBase = br.gameClassRare;
            *pEff = br.gameClassRare;
        } else {
            *pPre = 0;
            *pSuf = 0;
            *pBase = targetCls;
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

struct ObjKey {
    uint32_t objId = 0;
    uintptr_t ptr = 0;
    bool operator==(const ObjKey& o) const { return objId == o.objId && ptr == o.ptr; }
};

struct ObjKeyHash {
    size_t operator()(const ObjKey& k) const noexcept {
        size_t h = std::hash<uint32_t>{}(k.objId);
        h ^= std::hash<uintptr_t>{}(k.ptr) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

struct StashPrecomputeTask {
    std::string baseRecord;
    bool hardcore = false;
    uint64_t libVer = 0;
    uint64_t filterVer = 0;
    size_t nextItemIdx = 0;
    std::vector<std::shared_ptr<const ItemRecord>> items;
    std::vector<const filter::StatSpec*> specs;
    std::vector<filter::StashStatBounds> partial;
};

// 仅游戏主线程访问的缓存与光柱样式表（受 isGameUpdateThread() 严格保护）
struct RuntimeCache {
    uint64_t worldSessionEpoch = 0;
    long lastWorldAlive = 0;
    void* lastPlayer = nullptr;
    uint64_t filterVer = 0;
    uint64_t libVer = 0;
    uint64_t boundsGen = 0;
    bool hardcore = false;
    std::unordered_map<ObjKey, filter::FilterDecision, ObjKeyHash> evalByObj;
    std::unordered_map<ObjKey, filter::BeamStyle, ObjKeyHash> appliedBeam;
    std::unordered_map<ObjKey, uint64_t, ObjKeyHash> loggedSigByObj;
    // 当前模式下 (canonicalBase|statId) -> 仓库同底材装备最小/最大属性值（随 libVer/hardcore/session 自动失效）
    std::unordered_map<std::string, filter::StashStatBounds> stashBoundsByBaseStat;
    // 已物化单件库存 (itemRecordId|statId) -> 实测属性值（按世界会话与模式清理）
    std::unordered_map<std::string, float> stashItemStat;
    // 待在帧初 filter_rt::tick() 分片物化的底材任务队列（热路径 Hook 绝不调用 CreateItem / DestroyPendingObjects）
    std::deque<StashPrecomputeTask> pendingTasks;
    std::unordered_set<std::string> queuedBases;

    void resetWorldSession() {
        ++worldSessionEpoch;
        evalByObj.clear();
        appliedBeam.clear();
        loggedSigByObj.clear();
        stashBoundsByBaseStat.clear();
        stashItemStat.clear();
        pendingTasks.clear();
        queuedBases.clear();
    }

    void validateEpoch(uint64_t fver, uint64_t lver, bool hc) {
        if (libVer != lver || hardcore != hc) {
            stashBoundsByBaseStat.clear();
            pendingTasks.clear();
            queuedBases.clear();
            if (hardcore != hc) stashItemStat.clear();
        }
        if (filterVer != fver || libVer != lver || hardcore != hc) {
            filterVer = fver;
            libVer = lver;
            hardcore = hc;
            evalByObj.clear();
        }
        if (evalByObj.size() > 4096) {
            // 仅淘汰部分条目，避免整表清空引起地上物品反复重评
            size_t toDrop = evalByObj.size() / 2;
            for (auto it = evalByObj.begin(); it != evalByObj.end() && toDrop > 0; --toDrop) {
                it = evalByObj.erase(it);
            }
        }
        if (loggedSigByObj.size() > 4096) {
            size_t toDrop = loggedSigByObj.size() / 2;
            for (auto it = loggedSigByObj.begin(); it != loggedSigByObj.end() && toDrop > 0; --toDrop) {
                it = loggedSigByObj.erase(it);
            }
        }
        if (appliedBeam.size() > 8192) {
            size_t toDrop = appliedBeam.size() / 4;
            for (auto it = appliedBeam.begin(); it != appliedBeam.end() && toDrop > 0; --toDrop) {
                it = appliedBeam.erase(it);
            }
        }
        if (stashBoundsByBaseStat.size() > 2048) stashBoundsByBaseStat.clear();
        if (stashItemStat.size() > 16384) stashItemStat.clear();
    }

    void eraseObject(uint32_t objId, const void* item) {
        if (objId == 0) return;
        const ObjKey key{objId, reinterpret_cast<uintptr_t>(item)};
        evalByObj.erase(key);
        appliedBeam.erase(key);
        loggedSigByObj.erase(key);
    }
};

// 遵循「谁托管、谁回收」原则的临时 Item* RAII 句柄（仅交给 ObjectManager::DestroyObjectEx，绝不在析构中同步排空全局待删队列）
struct ScopedTempItem {
    void* ptr = nullptr;
    explicit ScopedTempItem(void* p) : ptr(p) {}
    ~ScopedTempItem() {
        if (!ptr) return;
        const auto& a = game::api();
        if (a.getObjectManager && a.destroyObjectEx) {
            if (void* om = a.getObjectManager()) {
                a.destroyObjectEx(om, ptr, nullptr, 0);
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

uint64_t decisionLogSignature(const filter::FilterDecision& d) {
    uint64_t sig = d.matched ? 1ULL : 0ULL;
    sig |= (d.fromPrecision ? 2ULL : 0ULL);
    sig |= (static_cast<uint64_t>(d.action.visibility) << 4);
    sig |= (static_cast<uint64_t>(d.action.beam) << 8);
    sig |= (static_cast<uint64_t>(d.action.minimap) << 12);
    sig |= (static_cast<uint64_t>(d.action.sound) << 16);
    sig ^= (d.matchedRuleId * 0x9e3779b97f4a7c15ULL);
    return sig;
}

// 构造不含镶嵌物/附魔的“裸装副本”，避免仓库成品装的镶嵌/附魔加成抬高极值把极品地面裸装误判落选
void buildBareItemReplica(const ItemRecord& rec, Replica& out) {
    ItemRecord bare = rec;
    bare.materiaRecord.clear();
    bare.relicBonus.clear();
    bare.relicSeed = 0;
    bare.var1 = 0;
    bare.enchantmentRecord.clear();
    bare.enchantmentLevel = 0;
    bare.enchantmentSeed = 0;
    buildItemReplica(bare, out);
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
    GameItemInspector(const void* item, void* player, bool hardcore,
                      const filter::CompiledProfile* compiled = nullptr,
                      uint64_t filterVer = 0, uint64_t libVer = 0)
        : item_(item),
          player_(player),
          hardcore_(hardcore),
          compiled_(compiled),
          filterVer_(filterVer),
          libVer_(libVer) {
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
        filter::StashStatBounds out{};
        if (base_.empty() || !spec.id) {
            out.status = filter::StashStatStatus::Unavailable;
            return out;
        }

        auto& c = cache();
        const std::string cacheKey = base_ + "|" + spec.id;
        auto cit = c.stashBoundsByBaseStat.find(cacheKey);
        if (cit != c.stashBoundsByBaseStat.end()) return cit->second;

        // 严格按当前模式（普通/专家独立）获取同底材仓库装备列表
        const auto items = filter_svc::stashItemsSameBase(base_, hardcore_);
        if (items.empty()) {
            out.status = filter::StashStatStatus::Empty;
            out.count = 0;
            c.stashBoundsByBaseStat.emplace(cacheKey, out);
            return out;
        }

        const auto& a = game::api();
        if (!a.createItem || !a.getObjectManager || !a.destroyObjectEx) {
            out.status = filter::StashStatStatus::Unavailable;
            return out;
        }

        // 先尝试纯内存命中已物化单件缓存；若全部已缓存则立即就绪，否则排入帧初 filter_rt::tick() 分片物化队列
        bool allCached = true;
        filter::StashStatBounds bounds{};
        bounds.status = filter::StashStatStatus::Ready;
        for (const auto& rec : items) {
            if (!rec || rec->baseRecord.empty()) continue;
            const std::string itemKey = std::to_string(rec->id) + "|" + spec.id;
            auto it = c.stashItemStat.find(itemKey);
            if (it == c.stashItemStat.end()) {
                allCached = false;
                break;
            }
            const float val = it->second;
            if (bounds.count == 0) {
                bounds.minVal = val;
                bounds.maxVal = val;
            } else {
                if (val < bounds.minVal) bounds.minVal = val;
                if (val > bounds.maxVal) bounds.maxVal = val;
            }
            ++bounds.count;
        }
        if (allCached) {
            if (bounds.count == 0) bounds.status = filter::StashStatStatus::Unavailable;
            c.stashBoundsByBaseStat.emplace(cacheKey, bounds);
            return bounds;
        }

        // 仅登记到帧初分片任务队列，热路径 Hook 绝不调用 CreateItem / DestroyPendingObjects
        if (c.queuedBases.insert(base_).second) {
            StashPrecomputeTask task;
            task.baseRecord = base_;
            task.hardcore = hardcore_;
            task.libVer = libVer_;
            task.filterVer = filterVer_;
            task.items = items;
            if (compiled_) {
                auto sit = compiled_->stashBoundSpecsByBase.find(base_);
                if (sit != compiled_->stashBoundSpecsByBase.end()) task.specs = sit->second;
            }
            if (std::find(task.specs.begin(), task.specs.end(), &spec) == task.specs.end()) {
                task.specs.push_back(&spec);
            }
            task.partial.resize(task.specs.size());
            c.pendingTasks.push_back(std::move(task));
        }

        out.status = filter::StashStatStatus::Pending;
        return out;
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
        // AttributePak 实机 ABI：
        // slot 0(0x30) GetOffensiveDamageAttributes / slot 3(0x40) GetRetaliationAttributes 为 6 参
        //   (this, uint32_t seed, CombatAttributeAccumulator&, uint32_t level, float scale1, float scale2)
        // slot 1(0x38) / slot 2(0x50) / slot 4(0x48) 为 4 参
        //   (this, CombatAttributeAccumulator&, uint32_t level, float scale)
        using AddDmgFn = void (*)(const void*, uint32_t, void*, uint32_t, float, float);
        using AddModFn = void (*)(const void*, void*, uint32_t, float);
        for (size_t i = 0; i < cnt; ++i) {
            const void* pb = pbs->begin[i];
            if (!pb) continue;
            const void* attrSet = reinterpret_cast<const uint8_t*>(pb) + 0x28;
            void* const* vt = *reinterpret_cast<void* const* const*>(attrSet);
            if (!vt) continue;
            void* fnPtr = vt[kPetVtSlot[slot] / 8];
            if (!fnPtr) continue;
            if (slot == 0 || slot == 3) {
                reinterpret_cast<AddDmgFn>(fnPtr)(attrSet, 0, &petCombatAcc_[slot], 0, 1.0f, 0.0f);
            } else {
                reinterpret_cast<AddModFn>(fnPtr)(attrSet, &petCombatAcc_[slot], 0, 1.0f);
            }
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
                return (acc && player_ && a.combatAccGetTotalDamageMod)
                           ? a.combatAccGetTotalDamageMod(acc, player_, gType, gDmg) : 0.0f;
            }
            case filter::CombatDomain::OffenseModEffective: {
                void* acc = getAcc(1);
                if (!acc || !player_ || !a.combatAccGetTotalDamageMod) return 0.0f;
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
                return (acc && player_ && a.combatAccGetTotalDamageMod)
                           ? a.combatAccGetTotalDamageMod(acc, player_, gType, gDmg) : 0.0f;
            }
            case filter::CombatDomain::OffenseDurMod: {
                void* acc = getAcc(1);
                return (acc && player_ && a.combatAccGetTotalDurMod)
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
                    using AddConvFn = void (*)(const void*, void*, uint32_t);
                    for (void** p = pbs->begin; p < pbs->end; ++p) {
                        if (!*p) continue;
                        const void* attrSet = reinterpret_cast<const uint8_t*>(*p) + 0x28;
                        void* const* vt = *reinterpret_cast<void* const* const*>(attrSet);
                        auto fn = vt ? reinterpret_cast<AddConvFn>(vt[0x58 / 8]) : nullptr;
                        if (fn) fn(attrSet, &petConvAcc_, 0);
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
            std::unordered_map<std::string, float> byRace;
            for (size_t i = 0; i < cnt; ++i) {
                const RacialBonusRaw* rb = rbs->begin[i];
                if (!rb || !rb->racesBegin || rb->racesEnd <= rb->racesBegin) continue;
                if (!rb->pctDmgBegin || rb->pctDmgEnd <= rb->pctDmgBegin) continue;
                const size_t rcnt = static_cast<size_t>(rb->racesEnd - rb->racesBegin);
                if (rcnt > 32) continue;
                const float pct = rb->pctDmgBegin[0];
                std::unordered_set<std::string> seen;
                for (size_t j = 0; j < rcnt; ++j) {
                    std::string rname = readMsvcString(rb->racesBegin[j]);
                    if (!rname.empty() && seen.insert(rname).second) {
                        byRace[rname] += pct;
                    }
                }
            }
            float best = 0.0f;
            for (const auto& kv : byRace) {
                if (kv.second > best) best = kv.second;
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
    const filter::CompiledProfile* compiled_ = nullptr;
    uint64_t filterVer_ = 0;
    uint64_t libVer_ = 0;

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

// 帧初分片物化仓库同底材装备极值，避免在掉落 Hook 中同步 CreateItem / 排空待删队列
void stepStashPrecompute(void* player, bool hc) {
    auto& c = cache();
    if (c.pendingTasks.empty()) return;
    const auto& a = game::api();
    if (!a.createItem || !a.getObjectManager || !a.destroyObjectEx) {
        c.pendingTasks.clear();
        c.queuedBases.clear();
        return;
    }

    constexpr int kMaxItemsPerFrame = 6;
    int budget = kMaxItemsPerFrame;
    bool anyCompleted = false;

    while (!c.pendingTasks.empty() && budget > 0) {
        auto& task = c.pendingTasks.front();
        if (task.hardcore != hc || task.libVer != c.libVer || task.filterVer != c.filterVer) {
            c.queuedBases.erase(task.baseRecord);
            c.pendingTasks.pop_front();
            continue;
        }
        while (task.nextItemIdx < task.items.size() && budget > 0) {
            const auto& rec = task.items[task.nextItemIdx++];
            if (!rec || rec->baseRecord.empty()) continue;

            // 先检查是否所有属性均已命中单件缓存
            bool needCreate = false;
            for (const auto* spec : task.specs) {
                if (!spec || !spec->id) continue;
                if (c.stashItemStat.find(std::to_string(rec->id) + "|" + spec->id) == c.stashItemStat.end()) {
                    needCreate = true;
                    break;
                }
            }

            if (needCreate) {
                --budget;
                Replica rep{};
                buildBareItemReplica(*rec, rep);
                void* raw = a.createItem(&rep);
                freeReplica(rep);
                ScopedTempItem temp(raw);
                if (temp.ptr && game::isItemEquipment(temp.ptr)) {
                    GameItemInspector storedIns(temp.ptr, player, hc);
                    for (size_t si = 0; si < task.specs.size(); ++si) {
                        const auto* spec = task.specs[si];
                        if (!spec || !spec->id) continue;
                        const std::string itemKey = std::to_string(rec->id) + "|" + spec->id;
                        float val = 0.0f;
                        auto it = c.stashItemStat.find(itemKey);
                        if (it != c.stashItemStat.end()) {
                            val = it->second;
                        } else {
                            val = storedIns.readStat(*spec);
                            c.stashItemStat.emplace(itemKey, val);
                        }
                        auto& b = task.partial[si];
                        if (b.count == 0) {
                            b.minVal = val;
                            b.maxVal = val;
                        } else {
                            if (val < b.minVal) b.minVal = val;
                            if (val > b.maxVal) b.maxVal = val;
                        }
                        ++b.count;
                    }
                }
            } else {
                for (size_t si = 0; si < task.specs.size(); ++si) {
                    const auto* spec = task.specs[si];
                    if (!spec || !spec->id) continue;
                    const float val = c.stashItemStat[std::to_string(rec->id) + "|" + spec->id];
                    auto& b = task.partial[si];
                    if (b.count == 0) {
                        b.minVal = val;
                        b.maxVal = val;
                    } else {
                        if (val < b.minVal) b.minVal = val;
                        if (val > b.maxVal) b.maxVal = val;
                    }
                    ++b.count;
                }
            }
        }

        if (task.nextItemIdx >= task.items.size()) {
            for (size_t si = 0; si < task.specs.size(); ++si) {
                const auto* spec = task.specs[si];
                if (!spec || !spec->id) continue;
                auto b = task.partial[si];
                b.status = (b.count > 0) ? filter::StashStatStatus::Ready
                                         : filter::StashStatStatus::Unavailable;
                c.stashBoundsByBaseStat[task.baseRecord + "|" + spec->id] = b;
            }
            c.queuedBases.erase(task.baseRecord);
            c.pendingTasks.pop_front();
            anyCompleted = true;
        }
    }

    // 帧初安全排空 ObjectManager 待删队列（与 stepCodexPreview 同阶段，脱离所有掉落 Hook 回调栈）
    if (a.getObjectManager && a.getNumDeletedObjects && a.destroyPendingObjects) {
        if (void* om = a.getObjectManager()) {
            if (a.getNumDeletedObjects(om) >= 64) {
                a.destroyPendingObjects(om, 64);
            }
        }
    }
    if (anyCompleted) {
        ++c.boundsGen;
        c.evalByObj.clear();
    }
}

std::string buildAffixLogSummary(GameItemInspector& ins) {
    std::string out;
    auto appendOne = [&](std::string_view p) {
        if (p.empty()) return;
        std::string nm = filter_svc::localizedEntryName(p, "");
        if (nm.empty()) {
            const size_t sl = p.find_last_of('/');
            nm = (sl == std::string_view::npos) ? std::string(p) : std::string(p.substr(sl + 1));
        }
        if (!out.empty()) out += " + ";
        out += nm;
    };
    appendOne(ins.prefixRecord());
    appendOne(ins.suffixRecord());
    appendOne(ins.ascendant1());
    appendOne(ins.ascendant2());
    return out;
}

bool evaluateGroundItem(const void* item, filter::FilterDecision& out) {
    if (!item || !hooksActive() || t_inEvaluate) return false;
    // 原子获取联合快照（enabled / filterVersion / syncedLibVersion / compiled / affixIndex），防止快照撕裂与版本锚定错位
    const auto snap = filter_svc::runtimeSnapshot();
    if (!snap.enabled || !snap.compiled || !snap.compiled->enabled) return false;

    // 严格只过滤装备（GAME::ItemEquipment），药水/蓝图/镶嵌物/任务品/遗物全部交回原版
    if (!game::isItemEquipment(item)) return false;

    const auto& a = game::api();
    void* player = (g_engine && a.getMainPlayer) ? a.getMainPlayer(g_engine) : nullptr;
    const bool hc = (player && a.isHardcore) ? a.isHardcore(player) : (g_hardcore != 0);

    auto& c = cache();
    c.validateEpoch(snap.filterVersion, snap.syncedLibVersion, hc);

    const uint32_t objId = a.getObjectId ? a.getObjectId(item) : 0;
    const ObjKey key{objId, reinterpret_cast<uintptr_t>(item)};
    if (objId != 0) {
        auto it = c.evalByObj.find(key);
        if (it != c.evalByObj.end()) {
            out = it->second;
            return true;
        }
    }

    ScopedBool evalGuard(t_inEvaluate);
    GameItemInspector inspector(item, player, hc, snap.compiled.get(), snap.filterVersion, snap.syncedLibVersion);
    out = filter::evaluate(*snap.compiled, inspector, snap.affixIndex.get());

    // 若命中尚未在帧初完成物化的仓库极值条件，不写入 evalByObj，待下一帧分片完成后自动重评
    if (objId != 0 && !out.deferred) {
        c.evalByObj[key] = out;
    }

    if (!out.deferred) {
        const uint64_t sig = decisionLogSignature(out);
        bool shouldLog = true;
        if (objId != 0) {
            auto lit = c.loggedSigByObj.find(key);
            if (lit != c.loggedSigByObj.end() && lit->second == sig) {
                shouldLog = false;
            } else {
                c.loggedSigByObj[key] = sig;
            }
        }
        if (shouldLog) {
            filter_svc::DropEvalRecord rec;
            rec.objectId = objId;
            rec.hardcore = hc;
            rec.basePath = std::string(inspector.baseRecord());
            std::string fallbackName;
            const size_t sl = rec.basePath.find_last_of('/');
            fallbackName = (sl == std::string::npos) ? rec.basePath : rec.basePath.substr(sl + 1);
            rec.displayName = filter_svc::localizedEntryName(rec.basePath, fallbackName);
            rec.affixSummary = buildAffixLogSummary(inspector);
            rec.reqLevel = inspector.reqLevel();
            rec.matched = out.matched;
            rec.fromPrecision = out.fromPrecision;
            rec.ruleId = out.matchedRuleId;
            rec.action = out.action;
            filter_svc::recordDropEval(rec);
        }
    }
    return true;
}

}  // namespace

void setHooksActive(bool active) { g_hooksActive.store(active, std::memory_order_release); }
bool hooksActive() { return g_hooksActive.load(std::memory_order_acquire); }

void tick(void* engine) {
    // 1) 同步普通/专家与 MOD 隔离的仓库库存计数（仅在 lib::version() 变更时重建一次）
    filter_svc::syncStashCounts();

    // 2) 检测世界会话与角色切换，清空过期的对象决策与光柱跟踪缓存
    const auto& a = game::api();
    void* player = (engine && a.getMainPlayer) ? a.getMainPlayer(engine) : nullptr;
    const bool hc = (player && a.isHardcore) ? a.isHardcore(player) : (g_hardcore != 0);
    auto& c = cache();
    const long alive = g_worldAlive;
    if (alive != c.lastWorldAlive || (player != nullptr && c.lastPlayer != nullptr && player != c.lastPlayer)) {
        c.resetWorldSession();
    }
    c.lastWorldAlive = alive;
    c.lastPlayer = player;

    // 3) 帧初分片物化仓库同底材极值并安全排空待删队列（脱离所有掉落 Hook 回调栈）
    const auto snap = filter_svc::runtimeSnapshot();
    c.validateEpoch(snap.filterVersion, snap.syncedLibVersion, hc);
    stepStashPrecompute(player, hc);
}

bool onPassLootFilter(const void* item, int ignoreMode, PassLootFilterFn orig) {
    // ignoreMode != 0（例如按住 Alt 显示全部）、钩子未就绪、非主线程或过滤关闭时直接透传原版
    if (ignoreMode != 0 || !item || !hooksActive() || !isGameUpdateThread() || !filter_svc::isEnabled()) {
        return orig(item, ignoreMode);
    }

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
    if (!item || t_inHookOverride || !hooksActive() || !isGameUpdateThread()) {
        orig(item);
        return;
    }
    const auto& a = game::api();
    const uint32_t oid = a.getObjectId ? a.getObjectId(item) : 0;
    const ObjKey key{oid, reinterpret_cast<uintptr_t>(item)};
    auto& c = cache();

    filter::FilterDecision dec;
    if (!evaluateGroundItem(item, dec)) {
        if (oid != 0) {
            auto it = c.appliedBeam.find(key);
            if (it != c.appliedBeam.end()) {
                destroyBeamOnItem(item);
                c.appliedBeam.erase(it);
            }
        }
        orig(item);
        return;
    }

    if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.beam == filter::BeamStyle::None) {
        destroyBeamOnItem(item);
        *reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(item) + kOffItemBeamRequested) = 0;
        if (oid != 0) c.appliedBeam[key] = filter::BeamStyle::None;
        return;
    }

    if (dec.action.beam != filter::BeamStyle::Keep) {
        const int32_t targetCls = enumBridge().beamStyleToGameClass(dec.action.beam);
        if (targetCls >= 0) {
            destroyBeamOnItem(item);
            ScopedBool hookGuard(t_inHookOverride);
            {
                ScopedItemClassOverride guard(item, targetCls);
                orig(item);
            }
            if (oid != 0) c.appliedBeam[key] = dec.action.beam;
            return;
        }
    }

    // Keep 分支：清理此前挂载的自定义光柱，再交给原版生成
    if (oid != 0) {
        auto it = c.appliedBeam.find(key);
        if (it != c.appliedBeam.end()) {
            destroyBeamOnItem(item);
            c.appliedBeam.erase(it);
        }
    }
    orig(item);
}

void onCreateBeamEnd(void* item, ItemVoidFn orig) {
    if (!item || t_inHookOverride || !hooksActive() || !isGameUpdateThread()) {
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
            ScopedBool hookGuard(t_inHookOverride);
            ScopedItemClassOverride guard(item, targetCls);
            orig(item);
            return;
        }
    }
    orig(item);
}

void onToggleLootBeam(void* item, bool show, ToggleLootBeamFn orig) {
    if (!item || t_inHookOverride || !hooksActive() || !isGameUpdateThread()) {
        orig(item, show);
        return;
    }
    const auto& a = game::api();
    const uint32_t oid = a.getObjectId ? a.getObjectId(item) : 0;
    const ObjKey key{oid, reinterpret_cast<uintptr_t>(item)};
    auto& c = cache();

    filter::FilterDecision dec;
    if (!evaluateGroundItem(item, dec)) {
        // 过滤总开关被关闭时，仅在需要显示光柱（show == true）时恢复原版光柱
        if (show && oid != 0) {
            auto it = c.appliedBeam.find(key);
            if (it != c.appliedBeam.end()) {
                destroyBeamOnItem(item);
                c.appliedBeam.erase(it);
                if (a.createBeamLoop) {
                    ScopedBool hookGuard(t_inHookOverride);
                    a.createBeamLoop(item);
                }
            }
        }
        orig(item, show);
        return;
    }

    if (dec.action.visibility == filter::VisibilityAction::Hide || dec.action.beam == filter::BeamStyle::None) {
        destroyBeamOnItem(item);
        *reinterpret_cast<uint8_t*>(reinterpret_cast<uint8_t*>(item) + kOffItemBeamRequested) = 0;
        if (oid != 0) c.appliedBeam[key] = filter::BeamStyle::None;
        return;
    }

    // 引擎请求隐藏光柱（show == false）时绝不新建/重建光柱粒子，直接交给原版关闭可见性
    if (!show) {
        orig(item, false);
        return;
    }

    auto* beamSlot = reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(item) + kOffItemBeamLoop);
    if (dec.action.beam != filter::BeamStyle::Keep) {
        auto it = (oid != 0) ? c.appliedBeam.find(key) : c.appliedBeam.end();
        const bool sameApplied = (it != c.appliedBeam.end() && it->second == dec.action.beam && *beamSlot != nullptr);
        if (!sameApplied) {
            const int32_t targetCls = enumBridge().beamStyleToGameClass(dec.action.beam);
            if (targetCls >= 0 && a.createBeamLoop) {
                destroyBeamOnItem(item);
                ScopedBool hookGuard(t_inHookOverride);
                {
                    ScopedItemClassOverride guard(item, targetCls);
                    a.createBeamLoop(item);
                }
                if (oid != 0) c.appliedBeam[key] = dec.action.beam;
            }
        }
        orig(item, true);
        return;
    }

    // 规则切回 Keep 且 show == true：若之前挂载过自定义光柱或抑制过原版光柱，则恢复原版光柱
    if (oid != 0) {
        auto it = c.appliedBeam.find(key);
        if (it != c.appliedBeam.end()) {
            destroyBeamOnItem(item);
            c.appliedBeam.erase(it);
            if (a.createBeamLoop) {
                ScopedBool hookGuard(t_inHookOverride);
                a.createBeamLoop(item);
            }
        }
    }
    orig(item, true);
}

void onAppendDetailMapData(void* item, void* outMinimapVec, AppendDetailMapFn orig) {
    if (!item || t_inHookOverride || !hooksActive() || !isGameUpdateThread()) {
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
    ScopedBool hookGuard(t_inHookOverride);
    ScopedItemClassOverride guard(item, targetCls);
    orig(item, outMinimapVec);
}

void onPlayDropSound(void* item, ItemVoidFn orig) {
    if (!item || t_inHookOverride || !hooksActive() || !isGameUpdateThread()) {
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
    if (item && hooksActive() && isGameUpdateThread()) {
        const auto& a = game::api();
        if (a.getObjectId) {
            cache().eraseObject(a.getObjectId(item), item);
        }
    }
    orig(item, character);
}

}  // namespace gdia::filter_rt
