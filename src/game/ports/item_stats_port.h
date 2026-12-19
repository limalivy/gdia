#pragma once
// 装备结构化只读属性读取门面：
// 将全部原生 Accumulator、质量 getter、种族聚合函数、ARZ 离线全技能、双布尔门控宠物读取、
// 盾牌/防御/转换读取收口于此，filter_runtime.cpp 彻底零字节偏移、零裸虚槽、零 game::api() 直调。

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "core/filter_model.h"
#include "game/abi/version_spec.h"

namespace gdia::game::ports {

using StashBoundsProvider = std::function<filter::StashStatBounds(const std::string& canonicalBase,
                                                                  const filter::StatSpec& spec)>;

class GameItemView final : public filter::IItemView {
public:
    GameItemView(const void* item, void* player, bool hardcore,
                 std::string activeMod = {},
                 StashBoundsProvider boundsProvider = {});
    ~GameItemView() override;

    GameItemView(const GameItemView&) = delete;
    GameItemView& operator=(const GameItemView&) = delete;

    int effectiveClass() override;
    int baseClass() override;
    int prefixClass() override;
    int suffixClass() override;
    int reqLevel() override;
    bool isAscended() override;

    std::string_view baseRecord() override;
    std::string_view prefixRecord() override;
    std::string_view suffixRecord() override;
    std::string_view ascendant1() override;
    std::string_view ascendant2() override;
    std::string_view setRecord() override;

    int stashCountSameBase() override;
    filter::StashStatBounds stashStatBounds(const filter::StatSpec& spec) override;
    float readStat(const filter::StatSpec& spec) override;
    bool tryReadStat(const filter::StatSpec& spec, float& out) override;

private:
    struct alignas(16) CharAttrAccumBuf   { uint8_t raw[abi::GameLayout::kCharAccSize]; };
    struct alignas(16) CombatAttrAccumBuf { uint8_t raw[abi::GameLayout::kCombatAccSize]; };
    struct alignas(16) SkillAttrAccumBuf  { uint8_t raw[abi::GameLayout::kSkillAccSize]; };
    struct alignas(8)  ConvAttrAccumBuf   { uint8_t raw[abi::GameLayout::kConvAccSize]; };

    void ensureReplica();
    void ensureSet();
    bool ensureCharAcc();
    bool ensurePetBonusesCollected();
    bool ensurePetCharAcc(bool& hasBonusesOut);
    bool ensureCombatAcc(int slot);
    bool ensurePetCombatAcc(int slot, bool& hasBonusesOut);
    bool tryReadCharStat(bool isPet, uint8_t attrType, uint8_t mode, float& out);
    bool tryReadCombatStat(bool isPet, filter::CombatDomain domain, uint8_t combatType, uint8_t dmgType, float& out);
    bool tryReadSkillStat(uint8_t skillType, bool isMod, float& out);
    bool tryReadShieldStat(uint8_t field, float& out);
    bool tryReadConversion(bool isPet, uint8_t fromType, uint8_t toType, float& out);
    bool tryReadRacialDamage(uint8_t raceId, float& out);
    bool tryReadAllSkillAugment(float& out);

    static bool tryReadDefenseCap(const void* combatAcc, uint8_t combatType, float& out);
    static bool tryReadDefenseDur(const void* combatAcc, uint8_t combatType, float& out);

    const void* item_ = nullptr;
    void* player_ = nullptr;
    bool hardcore_ = false;
    std::string activeMod_;
    StashBoundsProvider boundsProvider_;

    bool typeKnown_ = false;
    bool isShield_ = false;

    bool replicaReady_ = false;
    bool replicaValid_ = false;
    bool setReady_ = false;
    std::string base_, prefix_, suffix_, modifier_, asc1_, asc2_, set_;

    // 单次评估周期内惰性复用的宠物指针缓存（受 HasPetBonus + HasAscendantBonus 双布尔门控）
    bool petCollected_ = false;
    bool petCollectOk_ = false;
    const void* petList_[65] = {};
    size_t petCount_ = 0;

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

}  // namespace gdia::game::ports
