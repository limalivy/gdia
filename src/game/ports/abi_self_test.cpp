#include "game/ports/abi_self_test.h"

#include "game/ports/abi_guard.h"
#include "game/ports/item_port.h"
#include "game/api.h"
#include "game/ports/object_lifecycle.h"
#include "game/ports/world_port.h"
#include "game/symbols.h"
#include "platform/arz.h"
#include "platform/log.h"

namespace gdia::game::ports {
namespace {
bool sameTextLines(const std::vector<TextLine>& a, const std::vector<TextLine>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].cls != b[i].cls || a[i].text != b[i].text) return false;
    }
    return true;
}

// 先试原版样本。Mod 可能替换这些记录，此时只在相应目录中选取少量候选。
bool findSelfTestSamples(SelfTestSamples& out) {
    auto select = [](const char* preferred, const char* prefix, size_t limit, auto usable) -> std::string {
        if (usable(preferred)) return preferred;
        for (const auto& path : arz::recordPaths(prefix, limit))
            if (usable(path)) return path;
        return {};
    };
    auto isUsableBase = [](const std::string& path) {
        return arz::isEquipmentClass(arz::classOf(path)) && !arz::isSoulboundInDbr(path);
    };
    out.baseItem = select("records/items/gearaccessories/necklaces/a00_necklace.dbr",
                          "records/items/gear", 256, isUsableBase);
    if (out.baseItem.empty()) {
        // 全改 Mod 可能更改装备目录前缀：兜底扫描全库找到首个可用非绑定装备即停
        for (const auto& path : arz::recordPaths("records/", 4096)) {
            if (isUsableBase(path)) {
                out.baseItem = path;
                break;
            }
        }
    }
    if (out.baseItem.empty()) return false;
    out.prefixRecord = select("records/items/lootaffixes/prefix/aa002a_exp_01.dbr",
                              "records/items/lootaffixes/prefix/", 64, [](const std::string& path) {
        return path.find("blank") == std::string::npos && arz::classOf(path) == "LootRandomizer" &&
               arz::hasTextField(path, "lootRandomizerName");
    });
    if (arz::classOf(out.baseItem) == "ArmorJewelry_Amulet") {
        out.amuletEnchant = select("records/items/enchants/a09a_enchant.dbr",
                                   "records/items/enchants/", 64, [](const auto& path) {
            return arz::classOf(path) == "ItemEnchantment" && arz::flag(path, "amulet") &&
                   arz::isSoulboundInDbr(path);
        });
    }
    return true;
}
}  // namespace

SelfTestResult runStartupSelfTest(void* engine, const SelfTestSamples& samples) {
    SelfTestResult res{};
    if (samples.baseItem.empty()) {
        res.skipped = true;
        return res;
    }
    const auto& a = game::api();
    void* player = mainPlayer(engine);
    if (!engine || !player || !canCreateManagedItem() || !a.getReplica || !a.isSoulbound) {
        res.skipped = true;
        return res;
    }
    auto fail = [&](const char* code, const char* reason, AbiFailure kind = AbiFailure::SelfTest) {
        latchAbiFailure(kind, code, true);
        logf("FATAL 进世界接口自检未通过（%s），已切换为只读保护 [%s]", reason, abiLockCode());
        return res;
    };

    const int dtSlot = game::displayTextSlot();
    bool testDisplayText = game::hasCapability(abi::CapDisplayText) && dtSlot >= 0;
    auto degradeDisplayText = [&](const char* code, const char* reason) {
        latchAbiFailure(AbiFailure::DisplayText, code, true);
        logf("WARN SELFTEST 展示文本自检未通过（%s），已自动降级停用文本生成，核心存取不受影响 [%s]",
             reason, code);
        testDisplayText = false;
    };

    auto callRawDisplayText = [&](void* item, MsvcGameTextVector& outVec) -> bool {
        outVec = {};
        if (!item || !testDisplayText) return false;
        void** vt = *static_cast<void***>(item);
        if (!vt || !isReadableMemoryRange(vt + dtSlot, sizeof(void*)) || !vt[dtSlot]) return false;
        reinterpret_cast<GetDisplayTextFn>(vt[dtSlot])(item, player, &outVec, true);
        return true;
    };

    auto decodeProbeVec = [](const MsvcGameTextVector& vec, size_t stride, std::vector<TextLine>& out) -> bool {
        out.clear();
        size_t n = 0;
        if (!validGameTextVector(vec, stride, 4096, n) || n == 0) return false;
        const size_t limit = (n > 400) ? 400 : n;
        out.reserve(limit);
        for (size_t i = 0; i < limit; ++i) {
            const uint8_t* elem = gameTextElementBytes(vec, stride, i);
            std::string text;
            if (!tryReadMsvcWString(gameTextElementWString(elem), text)) return false;
            if (!text.empty()) out.push_back({gameTextElementClass(elem), std::move(text)});
        }
        return !out.empty() && !out[0].text.empty();
    };

    // 探针 A：纯净基础装备（原版优先盐袋 a00_necklace.dbr，长度 > 15 同时验证堆串 SSO/释放规则）
    ItemRecord expA;
    expA.baseRecord = samples.baseItem;
    expA.seed = 0x13572468u;
    expA.stackSize = 1;

    ManagedItem itemA = createTempItem(expA);
    if (!itemA) return fail("E115", "CreateItem 无法构建基础探针装备");

    ItemRecord gotA;
    if (!readItemReplica(itemA.get(), gotA)) return fail("E116", "GetItemReplicaInfo 读取基础探针失败或布局异常");
    if (gotA.itemId == 0 || gotA.baseRecord != expA.baseRecord ||
        gotA.seed != expA.seed || gotA.stackSize > 1) {
        return fail("E117", "ItemReplicaInfo 基础探针回环字段不一致");
    }
    if (a.isSoulbound(itemA.get())) {
        return fail("E118", "Item::IsSoulbound 对非绑定基础探针误返回 true");
    }

    // 双色涂抹写足迹校验（仅在基础回环校验通过后运行，绝不触碰前 10 个 MsvcString 槽位）：
    // 精确感知 ItemReplicaInfo 扩容、缩容（末字段 +0x188 未被写）以及 +0x18C 尾对齐空洞新塞字段。
    {
        GuardedReplica paintAA;
        GuardedReplica paint55;
        paintAA.paintScalarTail(0xAAu);
        paint55.paintScalarTail(0x55u);
        a.getReplica(itemA.get(), &paintAA.rep);
        a.getReplica(itemA.get(), &paint55.rep);
        const ReplicaTailFootprint fp = analyzeReplicaTailFootprint(paintAA, paint55);
        if (!fp.ok) {
            paintAA.disarm();
            paint55.disarm();
            if (fp.canaryOverflow) {
                logf("FATAL SELFTEST 写足迹检测到 ItemReplicaInfo 扩容（最高写入偏移=+0x%zX）[E119]",
                     fp.maxWrittenOffset);
                return fail("E119", "ItemReplicaInfo 写足迹检测到尾部扩容", AbiFailure::Replica);
            }
            if (fp.paddingHoleWritten) {
                logf("FATAL SELFTEST 写足迹检测到 +0x18C..+0x18F 尾对齐空洞被写入（最高写入偏移=+0x%zX）[E120]",
                     fp.maxWrittenOffset);
                return fail("E120", "ItemReplicaInfo 尾对齐空洞疑似新增字段", AbiFailure::Replica);
            }
            logf("FATAL SELFTEST 写足迹检测到末字段 +0x188..+0x18B 未被写入（最高写入偏移=+0x%zX，疑似结构缩容）[E121]",
                 fp.maxWrittenOffset);
            return fail("E121", "ItemReplicaInfo 写足迹检测到结构缩容或尾偏移变化", AbiFailure::Replica);
        }
    }

    // 步长自动探测专用探针向量（仅启动自检运行一次，异常时按“宁漏不崩”放弃释放并局部降级，不锁存取）
    MsvcGameTextVector probeVecs[2] = {};
    size_t probeCount = 0;
    if (testDisplayText) {
        if (!callRawDisplayText(itemA.get(), probeVecs[0])) {
            degradeDisplayText("E122", "GetUIDisplayText 基础探针主虚表调用失败");
        } else if (probeGameTextLineStride(&probeVecs[0], 1) == 0) {
            degradeDisplayText("E123", "GetUIDisplayText 或 GameTextLine 基础探针步长探测失败（布局异常或返回空）");
        } else {
            probeCount = 1;
        }
    }

    // 探针 B：语义验证（同基础装备 + 前缀 / 适用项链附魔），破除 operator= 自己抄自己假阳性，
    // 同时提供第二组不同行数的 mem::vector<GameTextLine> 联合约束步长探测。
    const bool hasPrefix = !samples.prefixRecord.empty();
    const bool hasEnchant = !samples.amuletEnchant.empty();
    if (hasPrefix || hasEnchant) {
        ItemRecord expB = expA;
        expB.prefixRecord = samples.prefixRecord;
        expB.enchantmentRecord = samples.amuletEnchant;
        if (hasEnchant) expB.enchantmentSeed = 0x24681357u;

        ManagedItem itemB = createTempItem(expB);
        if (!itemB) return fail("E124", "CreateItem 无法构建词缀/附魔探针装备");
        if (!verifyReconstructedItem(itemB.get(), expB)) {
            return fail("E125", "ItemReplicaInfo 词缀/附魔探针回环字段不一致");
        }
        if (hasEnchant && !a.isSoulbound(itemB.get())) {
            return fail("E126", "附魔探针未触发 Item::IsSoulbound=true（疑似 enchantmentRecord 偏移或绑定接口变化）");
        }
        if (testDisplayText) {
            if (!callRawDisplayText(itemB.get(), probeVecs[1])) {
                degradeDisplayText("E127", "GetUIDisplayText 词缀/附魔探针主虚表调用失败");
            } else {
                probeCount = 2;
            }
        }
    }

    if (testDisplayText) {
        const size_t probedStride = probeGameTextLineStride(probeVecs, probeCount);
        if (probedStride == 0) {
            degradeDisplayText("E128", "GetUIDisplayText 或 GameTextLine 步长自动探测失败（布局异常或返回空）");
        } else if (!decodeProbeVec(probeVecs[0], probedStride, gotA.lines)) {
            degradeDisplayText("E129", "GetUIDisplayText 或 GameTextLine 基础探针输出异常");
        } else {
            if (probeCount == 2) {
                std::vector<TextLine> linesB;
                if (!decodeProbeVec(probeVecs[1], probedStride, linesB)) {
                    degradeDisplayText("E130", "GetUIDisplayText 词缀/附魔探针输出异常");
                } else if (sameTextLines(gotA.lines, linesB)) {
                    return fail("E131", "词缀/附魔探针未产生任何展示文本变化（疑似 ItemReplicaInfo 偏移漂移）");
                }
            }
            if (testDisplayText) {
                // 全部探针布局与语义校验通过后，再正式发布探测步长并安全回收探针缓冲
                setGameTextLineStride(probedStride);
                if (probedStride != kDefaultGameTextLineStride) {
                    logf("WARN SELFTEST GameTextLine 步长已自适应调整：%zu → %zu 字节",
                         kDefaultGameTextLineStride, probedStride);
                }
                for (size_t i = 0; i < probeCount; ++i) {
                    freeGameTextVector(probeVecs[i], probedStride);
                }
                res.ok = true;
                logf("SELFTEST 通过：base=%s prefix=%s enchant=%s linesA=%zu textStride=%zu",
                     samples.baseItem.c_str(),
                     hasPrefix ? samples.prefixRecord.c_str() : "(无)",
                     hasEnchant ? samples.amuletEnchant.c_str() : "(无)",
                     gotA.lines.size(),
                     probedStride);
                return res;
            }
        }
    }

    res.ok = true;
    logf("SELFTEST 通过（无描述降级模式，核心存取可用）：base=%s prefix=%s enchant=%s",
         samples.baseItem.c_str(),
         hasPrefix ? samples.prefixRecord.c_str() : "(无)",
         hasEnchant ? samples.amuletEnchant.c_str() : "(无)");
    return res;
}

SelfTestResult runStartupSelfTest(void* engine) {
    SelfTestResult res{};
    const auto& a = game::api();
    if (!engine || !mainPlayer(engine) || !canCreateManagedItem() || !a.getReplica || !a.isSoulbound ||
        !arz::isOpen()) {
        res.skipped = true;
        return res;
    }
    SelfTestSamples samples;
    if (!findSelfTestSamples(samples)) {
        res.skipped = true;
        return res;
    }
    return runStartupSelfTest(engine, samples);
}

}  // namespace gdia::game::ports
