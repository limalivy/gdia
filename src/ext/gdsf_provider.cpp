// GDIB 只读联动 Provider（纯 C ABI v3）：
// 1. 标量函数 count_same_base(scope, match_mode)：O(1) 返回库存中同底材/同前后缀装备件数；
// 2. 集合函数 same_base(scope, match_mode)：遍历匹配库存装备并递出完整 GdsfItemReplicaV1，
//    由 GDSuperFilter.dll 统一物化与缓存全部游戏属性，实现任意公式对比（如 OA+DA > 仓库最大值）；
// 3. 零强依赖 GDSuperFilter.dll：未安装 GDSF 时不产生任何外部调用或额外内存占用。
#include "ext/gdsf_provider.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cctype>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/library.h"
#include "gdia.h"

namespace gdia {
namespace ext {
namespace {

struct IndexSnapshot {
    uint64_t version = 0;
    std::shared_ptr<const ItemList> backingList;
    std::unordered_map<std::string, std::vector<ItemPtr>> byBase;
};

std::mutex g_indexMu;
std::shared_ptr<const IndexSnapshot> g_index;
ProviderSourceHooks g_testHooks{};
bool g_useTestHooks = false;

std::string normalizeRecord(const char* raw) {
    if (!raw || raw[0] == '\0') return {};
    const size_t n = std::strlen(raw);
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        char c = raw[i];
        if (c == '\\') c = '/';
        else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        out.push_back(c);
    }
    return out;
}

std::string normalizeRecordStr(const std::string& raw) {
    if (raw.empty()) return {};
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '\\') c = '/';
        else c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        out.push_back(c);
    }
    return out;
}

bool sourceReady() {
    if (g_useTestHooks) return g_testHooks.isReady ? g_testHooks.isReady() : false;
    return storeInitialized();
}

uint64_t sourceVersion() {
    if (g_useTestHooks) return g_testHooks.version ? g_testHooks.version() : 0;
    return lib::version();
}

std::shared_ptr<const ItemList> sourceSnapshot(uint64_t* verOut) {
    if (g_useTestHooks) {
        return g_testHooks.snapshot ? g_testHooks.snapshot(verOut) : nullptr;
    }
    return lib::snapshot(verOut);
}

std::shared_ptr<const IndexSnapshot> getFreshIndex() {
    if (!sourceReady()) return nullptr;
    const uint64_t curVer = sourceVersion();
    {
        std::lock_guard<std::mutex> lk(g_indexMu);
        if (g_index && g_index->version == curVer) return g_index;
    }

    uint64_t snapVer = 0;
    auto list = sourceSnapshot(&snapVer);
    if (!list) return nullptr;

    auto next = std::make_shared<IndexSnapshot>();
    next->version = snapVer;
    next->backingList = list;
    next->byBase.reserve(list->size() / 2 + 16);
    for (const auto& ptr : *list) {
        if (!ptr || ptr->returnState != ReturnState::Available || ptr->baseRecord.empty()) continue;
        next->byBase[normalizeRecordStr(ptr->baseRecord)].push_back(ptr);
    }

    std::lock_guard<std::mutex> lk(g_indexMu);
    if (!g_index || g_index->version != next->version) {
        g_index = next;
    }
    return g_index;
}

bool readIntArg(const GdsfExtValue* args, uint32_t argc, uint32_t idx, int32_t defVal, int32_t& out) {
    if (idx >= argc || !args) {
        out = defVal;
        return true;
    }
    const auto& v = args[idx];
    if (v.type == GDSF_VAL_INT32) {
        out = v.i32;
        return true;
    }
    if (v.type == GDSF_VAL_FLOAT64) {
        out = static_cast<int32_t>(v.f64);
        return true;
    }
    if (v.type == GDSF_VAL_FLOAT32) {
        out = static_cast<int32_t>(v.f32);
        return true;
    }
    return false;
}

bool itemMatchesFilter(
    const ItemRecord& rec,
    uint8_t curHardcore,
    int32_t scope,
    int32_t matchMode,
    const std::string& normPrefix,
    const std::string& normSuffix) {
    // scope: 0 = 当前角色模式 (SC/HC)，1 = 全部模式合计
    if (scope == 0) {
        const bool wantHc = (curHardcore != 0);
        if (rec.hardcore != wantHc) return false;
    }
    // matchMode: 0 = 同底材（紫装/蓝装即同名），1 = 同底材且同前后缀
    if (matchMode == 1) {
        if (normalizeRecordStr(rec.prefixRecord) != normPrefix) return false;
        if (normalizeRecordStr(rec.suffixRecord) != normSuffix) return false;
    }
    return true;
}

uint64_t gdibGetStateVersion(void*) {
    if (!sourceReady()) return 0;
    return sourceVersion() + 1;
}

int32_t gdibCountSameBase(
    const GdsfItemViewV1* item,
    const GdsfExtValue* args,
    uint32_t argc,
    GdsfExtValue* outResult,
    void*) {
    if (!item || !outResult) return GDSF_EXT_ERROR;
    if (!sourceReady()) return GDSF_EXT_UNAVAILABLE;

    int32_t scope = 0;
    int32_t matchMode = 0;
    if (!readIntArg(args, argc, 0, 0, scope) || !readIntArg(args, argc, 1, 0, matchMode)) {
        return GDSF_EXT_ERROR;
    }

    const std::string base = normalizeRecord(item->baseRecord);
    if (base.empty()) {
        outResult->type = GDSF_VAL_INT32;
        outResult->i32 = 0;
        return GDSF_EXT_OK;
    }

    auto idx = getFreshIndex();
    if (!idx) return GDSF_EXT_UNAVAILABLE;

    const auto it = idx->byBase.find(base);
    if (it == idx->byBase.end()) {
        outResult->type = GDSF_VAL_INT32;
        outResult->i32 = 0;
        return GDSF_EXT_OK;
    }

    const std::string normPre = (matchMode == 1) ? normalizeRecord(item->prefixRecord) : std::string();
    const std::string normSuf = (matchMode == 1) ? normalizeRecord(item->suffixRecord) : std::string();

    int32_t count = 0;
    for (const auto& rec : it->second) {
        if (rec && itemMatchesFilter(*rec, item->isHardcore, scope, matchMode, normPre, normSuf)) {
            ++count;
        }
    }
    outResult->type = GDSF_VAL_INT32;
    outResult->i32 = count;
    return GDSF_EXT_OK;
}

int32_t gdibIterateSameBase(
    const GdsfItemViewV1* currentItem,
    const GdsfExtValue* args,
    uint32_t argc,
    GdsfElemVisitorFn visitor,
    void* vmCtx,
    void*) {
    if (!currentItem || !visitor) return GDSF_EXT_ERROR;
    if (!sourceReady()) return GDSF_EXT_UNAVAILABLE;

    int32_t scope = 0;
    int32_t matchMode = 0;
    if (!readIntArg(args, argc, 0, 0, scope) || !readIntArg(args, argc, 1, 0, matchMode)) {
        return GDSF_EXT_ERROR;
    }

    const std::string base = normalizeRecord(currentItem->baseRecord);
    if (base.empty()) return GDSF_EXT_OK;

    auto idx = getFreshIndex();
    if (!idx) return GDSF_EXT_UNAVAILABLE;

    const auto it = idx->byBase.find(base);
    if (it == idx->byBase.end()) return GDSF_EXT_OK;

    const std::string normPre = (matchMode == 1) ? normalizeRecord(currentItem->prefixRecord) : std::string();
    const std::string normSuf = (matchMode == 1) ? normalizeRecord(currentItem->suffixRecord) : std::string();

    for (const auto& rec : it->second) {
        if (!rec || !itemMatchesFilter(*rec, currentItem->isHardcore, scope, matchMode, normPre, normSuf)) {
            continue;
        }

        GdsfItemViewV1 view{};
        view.structSize = sizeof(GdsfItemViewV1);
        view.objectId = rec->id;
        view.itemLevel = static_cast<int32_t>(rec->level);
        view.isHardcore = rec->hardcore ? 1 : 0;
        view.isAscended = (!rec->ascendant1.empty() || !rec->ascendant2.empty()) ? 1 : 0;
        view.baseRecord = rec->baseRecord.c_str();
        view.prefixRecord = rec->prefixRecord.c_str();
        view.suffixRecord = rec->suffixRecord.c_str();
        view.setRecord = "";
        view.modName = rec->mod.c_str();

        GdsfItemReplicaV1 replica{};
        replica.structSize = sizeof(GdsfItemReplicaV1);
        replica.stableElemId = rec->id;
        replica.baseRecord = rec->baseRecord.c_str();
        replica.prefixRecord = rec->prefixRecord.c_str();
        replica.suffixRecord = rec->suffixRecord.c_str();
        replica.modifierRecord = rec->modifierRecord.c_str();
        replica.materiaRecord = rec->materiaRecord.c_str();
        replica.relicBonus = rec->relicBonus.c_str();
        replica.enchantmentRecord = rec->enchantmentRecord.c_str();
        replica.transmuteRecord = rec->transmuteRecord.c_str();
        replica.ascendant1 = rec->ascendant1.c_str();
        replica.ascendant2 = rec->ascendant2.c_str();
        replica.seed = rec->seed;
        replica.relicSeed = rec->relicSeed;
        replica.enchantmentLevel = rec->enchantmentLevel;
        replica.enchantmentSeed = rec->enchantmentSeed;
        replica.var1 = rec->var1;
        replica.seedRerolls = rec->seedRerolls;
        replica.affixRerolls = rec->affixRerolls;
        replica.unknownFoa1 = rec->unknownFoa1;
        replica.unknownFoa2 = rec->unknownFoa2;
        replica.isHardcore = rec->hardcore ? 1 : 0;

        GdsfExtElemV1 elem{};
        elem.structSize = sizeof(GdsfExtElemV1);
        elem.view = &view;
        elem.replica = &replica;

        if (visitor(&elem, vmCtx) != 0) break;
    }
    return GDSF_EXT_OK;
}

const GdsfExtArgOptionDesc kScopeOptions[] = {
    {"当前模式 (普通/专家)", "0"},
    {"全部模式合计",         "1"},
};

const GdsfExtArgOptionDesc kMatchModeOptions[] = {
    {"同底材 (紫装/蓝装同名)", "0"},
    {"同底材且同前后缀",       "1"},
};

const GdsfExtArgDesc kQueryArgs[] = {
    {"scope",      "统计范围", GDSF_VAL_INT32, "0", 2, kScopeOptions},
    {"match_mode", "匹配口径", GDSF_VAL_INT32, "0", 2, kMatchModeOptions},
};

const GdsfExtFnDesc kGdibFunctions[] = {
    {
        "count_same_base",
        "GDIB 中同名/同底材装备数量",
        "返回 GDIB 装备盒中与当前掉落装备相同底材（或相同前后缀）的库存件数，例如 < 5 时显示光柱",
        "GDIB 装备盒",
        285,
        GDSF_VAL_INT32,
        2,
        kQueryArgs,
        &gdibCountSameBase,
        nullptr,
    },
};

const GdsfExtCollectionDesc kGdibCollections[] = {
    {
        "same_base",
        "GDIB 中同名/同底材装备集合",
        "遍历 GDIB 装备盒中与当前掉落装备相同底材（或相同前后缀）的全部装备，支持任意属性与计算公式极值比较（如 OA+DA > 仓库最大值）",
        "GDIB 装备盒",
        285,
        2,
        kQueryArgs,
        &gdibIterateSameBase,
        nullptr,
    },
};

const GdsfProviderDesc kGdibProviderDesc = {
    sizeof(GdsfProviderDesc),
    GDSF_EXT_ABI_VERSION,
    "stash",
    "GDIB 装备盒",
    "1.0.0",
    "Grim Dawn Item Box 实现 GDSF 标准外部仓库契约 stash（支持本地与 Steam 云存档，实时同步）",
    &gdibGetStateVersion,
    1,
    kGdibFunctions,
    1,
    kGdibCollections,
    nullptr,
};

}  // namespace

void tryRegisterWithGdsf() {
    HMODULE gdsf = GetModuleHandleW(L"GDSuperFilter.dll");
    if (!gdsf) return;
    auto regFn = reinterpret_cast<GdsfRegisterProviderFn>(
        reinterpret_cast<void*>(GetProcAddress(gdsf, "gdsf_register_provider")));
    if (!regFn) return;
    const int32_t rc = regFn(&kGdibProviderDesc);
    if (rc == 0) {
        logf("GDSF 联动：已向 GDSuperFilter.dll 注册 GDIB 只读 Provider（1 标量 / 1 集合）");
    } else {
        logf("GDSF 联动：向 GDSuperFilter.dll 注册失败 rc=%d", rc);
    }
}

void setProviderSourceForTest(const ProviderSourceHooks* hooks) {
    std::lock_guard<std::mutex> lk(g_indexMu);
    g_index.reset();
    if (hooks) {
        g_testHooks = *hooks;
        g_useTestHooks = true;
    } else {
        g_testHooks = {};
        g_useTestHooks = false;
    }
}

void resetProviderIndexForTest() {
    std::lock_guard<std::mutex> lk(g_indexMu);
    g_index.reset();
}

}  // namespace ext
}  // namespace gdia

extern "C" __declspec(dllexport) const GdsfProviderDesc* gdsf_export_provider(void) {
    return &gdia::ext::kGdibProviderDesc;
}
