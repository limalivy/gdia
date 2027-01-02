// 双槽存储引擎（2 GSV + 4 WAL）全量离线自动化测试：
// 覆盖内存后端故障注入、真实磁盘 LocalFsBackend 与 mock SteamRemoteBackend 三端等价、
// 延迟首提交、Ping-Pong 轮写、连续两代切代、单坏无损自愈、双 WAL 降级 [W114]、
// 三大一键脱困动作、64 组合半同步穷举、一次性旧档升级、Steam 隔离与 [W113]、以及 IAGD 直写导入。
#include "core/item.h"
#include "core/query_port.h"
#include "core/store_port.h"
#include "platform/log.h"
#include "platform/steam_cloud.h"
#include "platform/store_control.h"
#include "platform/store_internal.h"
#include "core/store_messages.h"
#include "platform/win_fs.h"
#include "platform/index/index_db.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace gdia {
void logf(const char*, ...) {}
bool sampleProcessMemory(ProcessMemSample&) { return false; }
void logPerfMem(const char*, double, const char*) {}
}  // namespace gdia

namespace {

using namespace gdia;
using namespace gdia::store_detail;

int g_checks = 0;

void require(bool cond, const char* msg) {
    ++g_checks;
    if (!cond) {
        fprintf(stderr, "TEST FAIL: %s\n", msg);
        std::exit(1);
    }
}

bool containsStr(const std::string& hay, const char* needle) {
    return hay.find(needle) != std::string::npos;
}

// ---------------------------------------------------------------- Mock Steam Remote Storage

struct MockSteamState {
    steam_cloud::Status status = steam_cloud::Status::Ready;
    uint64_t account = 76561198000000001ULL;
    std::map<std::string, std::vector<uint8_t>> files;
    std::set<std::string> failReadKeys;
    std::set<std::string> failWriteKeys;
    int failWriteCountdown = 0;  // >0 时第 N 次 writeFile 失败
    int connectCalls = 0;
    int readCalls = 0;
    int writeCalls = 0;
    int batchDepth = 0;

    void reset(steam_cloud::Status st = steam_cloud::Status::Ready, uint64_t acc = 76561198000000001ULL) {
        status = st;
        account = acc;
        files.clear();
        failReadKeys.clear();
        failWriteKeys.clear();
        failWriteCountdown = 0;
        connectCalls = readCalls = writeCalls = batchDepth = 0;
    }
};

MockSteamState g_steam;

}  // namespace

namespace gdia::steam_cloud {

Status connect(uint64_t& account) {
    ++g_steam.connectCalls;
    if (g_steam.status == Status::Unavailable) {
        account = 0;
        return Status::Unavailable;
    }
    account = g_steam.account;
    return g_steam.status;
}

bool enabled() { return g_steam.status == Status::Ready; }

ReadResult readFile(const char* name, std::vector<uint8_t>& bytes) {
    ++g_steam.readCalls;
    bytes.clear();
    if (!name || !name[0]) return ReadResult::IoError;
    if (g_steam.failReadKeys.count(name)) return ReadResult::IoError;
    auto it = g_steam.files.find(name);
    if (it == g_steam.files.end()) return ReadResult::Missing;
    bytes = it->second;  // 0 字节文件原样返回 Ok(空)
    return ReadResult::Ok;
}

bool writeFile(const char* name, const std::vector<uint8_t>& bytes) {
    ++g_steam.writeCalls;
    if (!name || !name[0] || bytes.empty() || bytes.size() > kMaxBytes) return false;
    if (g_steam.failWriteKeys.count(name)) return false;
    if (g_steam.failWriteCountdown > 0) {
        if (--g_steam.failWriteCountdown == 0) return false;
    }
    g_steam.files[name] = bytes;
    return true;
}

bool getQuota(uint64_t& totalBytes, uint64_t& availableBytes) {
    totalBytes = 1000000000ULL;
    availableBytes = 900000000ULL;
    return g_steam.status != Status::Unavailable;
}

bool beginBatch() {
    ++g_steam.batchDepth;
    return true;
}

bool endBatch() {
    if (g_steam.batchDepth > 0) --g_steam.batchDepth;
    return true;
}

}  // namespace gdia::steam_cloud

namespace {

// ---------------------------------------------------------------- 纯内存假后端（故障注入与写序审计）

struct MemoryStore {
    std::map<std::string, std::vector<uint8_t>> kv;
    std::vector<std::string> writeLog;
    std::set<std::string> failReads;
    std::set<std::string> failWrites;
    int failOnWriteIndex = 0;   // 1-based：第 N 次 writeKey 失败（0 = 不启用）
    int writeCount = 0;
    bool tornOnFail = false;    // 写失败时是否留半截残片

    void clearFaults() {
        failReads.clear();
        failWrites.clear();
        failOnWriteIndex = 0;
        writeCount = 0;
        tornOnFail = false;
    }
};

class MemoryBackend final : public IVaultBackend {
public:
    explicit MemoryBackend(MemoryStore* store) : store_(store) {
        meta_.logName = "Memory";
        meta_.cacheDir = "";
        meta_.importTag = "mem";
    }

    const BackendMeta& meta() const override { return meta_; }
    std::string describeKey(const char* key) const override { return std::string("mem://") + (key ? key : ""); }

    ReadStatus readKey(const char* key, std::vector<uint8_t>& out) override {
        out.clear();
        if (!key || !store_) return ReadStatus::IoError;
        if (store_->failReads.count(key)) return ReadStatus::IoError;
        auto it = store_->kv.find(key);
        if (it == store_->kv.end()) return ReadStatus::Missing;
        out = it->second;
        return ReadStatus::Ok;
    }

    bool writeKey(const char* key, const std::vector<uint8_t>& bytes) override {
        if (!key || !store_ || bytes.empty()) return false;
        ++store_->writeCount;
        store_->writeLog.push_back(key);
        if (store_->failWrites.count(key) ||
            (store_->failOnWriteIndex > 0 && store_->writeCount == store_->failOnWriteIndex)) {
            if (store_->tornOnFail) {
                store_->kv[key].assign(bytes.begin(), bytes.begin() + (std::min)(bytes.size(), static_cast<size_t>(20)));
            }
            return false;
        }
        store_->kv[key] = bytes;
        return true;
    }

private:
    MemoryStore* store_ = nullptr;
    BackendMeta meta_;
};

// ---------------------------------------------------------------- 测试数据构造工具

ItemRecord makeSampleItem(uint32_t seed, bool hc = false, const char* suffix = "01",
                          const std::string& iagdHash32 = {}) {
    ItemRecord r;
    r.baseRecord = std::string("records/items/gearweapons/swords1h/test_sword_") + suffix + ".dbr";
    r.prefixRecord = "records/items/lootaffixes/prefix/b001_fire.dbr";
    r.suffixRecord = "records/items/lootaffixes/suffix/b002_of_fury.dbr";
    r.modifierRecord = "records/items/lootaffixes/crafting/m01.dbr";
    r.materiaRecord = "records/items/materia/comp_01.dbr";
    r.relicBonus = "records/items/lootaffixes/completionrelics/rb01.dbr";
    r.enchantmentRecord = "records/items/enchantments/e01.dbr";
    r.transmuteRecord = "records/items/gearweapons/swords1h/trans_01.dbr";
    r.ascendant1 = "records/items/lootaffixes/ascended/a1.dbr";
    r.ascendant2 = "records/items/lootaffixes/ascended/mastery/a2.dbr";
    r.cloudId = "pickup:{01234567-89AB-CDEF-0123-456789ABCDEF}";
    r.mod = "";
    r.hardcore = hc;
    r.rawFlags = hc ? 1u : 0u;
    r.seed = seed;
    r.relicSeed = seed * 3 + 1;
    r.enchantmentSeed = seed * 5 + 2;
    r.enchantmentLevel = 2;
    r.var1 = 7;
    r.stackSize = 1;
    r.seedRerolls = 1;
    r.affixRerolls = 2;
    r.materiaCombines = 3;
    r.prefixRarity = 4;
    r.timeMs = 1700000000000ULL + seed;
    if (iagdHash32.size() == 32) {
        // TLV: tag=0x49414744 (varint), len=36 (varint), 32B hash + 4B pad
        auto putVar = [](std::vector<uint8_t>& v, uint32_t x) {
            while (x >= 0x80u) {
                v.push_back(static_cast<uint8_t>((x & 0x7Fu) | 0x80u));
                x >>= 7;
            }
            v.push_back(static_cast<uint8_t>(x));
        };
        putVar(r.unknownExt, 0x49414744u);
        putVar(r.unknownExt, 36u);
        r.unknownExt.insert(r.unknownExt.end(), iagdHash32.begin(), iagdHash32.end());
        for (int i = 0; i < 4; ++i) r.unknownExt.push_back(0);
    }
    return r;
}

std::vector<uint8_t> buildIagdImportPackage(const std::vector<ItemRecord>& items) {
    WalHeaderV2 h{};
    memcpy(h.magic, kWalV2HeaderMagic, 8);
    h.version = kWalV2Version;
    h.baseItemCount = static_cast<uint32_t>(items.size());
    memcpy(h.reserved, "IAGDIMP1", 8);
    h.headerCrc = crc32(reinterpret_cast<const uint8_t*>(&h), sizeof(h));

    std::vector<uint8_t> out(sizeof(h));
    memcpy(out.data(), &h, sizeof(h));
    for (size_t i = 0; i < items.size(); ++i) {
        std::vector<uint8_t> pay;
        require(encodeCompactPayload(items[i], pay), "编码 IAGD 样例装备");
        auto frame = encodeWalRecordV2(static_cast<uint32_t>(i + 1), kWalOpAdd,
                                       static_cast<uint32_t>(i + 1), pay);
        out.insert(out.end(), frame.begin(), frame.end());
    }
    return out;
}

bool writeRawFile(const std::string& path, const std::vector<uint8_t>& bytes) {
    HANDLE h = CreateFileW(toWidePath(path).c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    const bool ok = bytes.empty() || (WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &put, nullptr) &&
                                      put == bytes.size());
    CloseHandle(h);
    return ok;
}

bool readRawFile(const std::string& path, std::vector<uint8_t>& bytes) {
    bytes.clear();
    HANDLE h = CreateFileW(toWidePath(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        CloseHandle(h);
        return false;
    }
    bytes.resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    const bool ok = bytes.empty() || (ReadFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) &&
                                      got == bytes.size());
    CloseHandle(h);
    return ok;
}

bool fileExists(const std::string& path) {
    return GetFileAttributesW(toWidePath(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

void makeDir(const std::string& path) { CreateDirectoryW(toWidePath(path).c_str(), nullptr); }

std::vector<ItemRecord> reloadMemoryEngine(VaultEngine& eng, MemoryStore& store,
                                           const std::string& root = {}, bool checkImport = false) {
    eng.attachBackend(std::make_unique<MemoryBackend>(&store), root, GameCloudState::Disabled, true);
    std::vector<ItemRecord> items;
    eng.loadAll(items, checkImport);
    return items;
}

// ---------------------------------------------------------------- 测试组 1：基础读写、延迟首提交与 Ping-Pong

void testStoreMessages() {
    StoreStatus state;
    state.mode = GameCloudState::Enabled;
    state.issue = StoreIssue::NewerVersion;
    state.unsupportedVersion = 9;
    auto view = messages::storeView(state);
    require(containsStr(view.blockReason, "v9") && !view.primaryLabel && !view.secondaryLabel,
            "新版存档只报告版本，不提供重置操作");
    state.issue = StoreIssue::BrokenLegacy;
    state.secondaryAction = StoreRecoveryAction::ResetEmptyVault;
    view = messages::storeView(state);
    require(view.secondaryConfirmText && containsStr(view.secondaryConfirmText, "原样保留") && !view.primaryLabel,
            "跳过损坏旧档时明确保留旧文件");
    state.issue = StoreIssue::BrokenVault;
    state.primaryAction = StoreRecoveryAction::RetryReload;
    view = messages::storeView(state);
    require(view.primaryLabel && view.secondaryConfirmText && containsStr(view.secondaryConfirmText, "不可撤销"),
            "重置双主档有明确不可撤销提示");
    state.issue = StoreIssue::Incomplete;
    state.secondaryAction = StoreRecoveryAction::ForceContinueOldBase;
    view = messages::storeView(state);
    require(containsStr(view.blockReason, "Steam") && view.secondaryConfirmText &&
            containsStr(view.secondaryConfirmText, "IAGD"), "以旧档继续时说明可能丢失的改动");
    state = {};
    state.writable = true;
    state.syncOff = state.recoveredLog = true;
    view = messages::storeView(state);
    require(containsStr(view.notice, "W113") && containsStr(view.notice, "W114") && view.blockReason.empty(),
            "关闭云同步和日志恢复可同时提示，不阻断操作");
    state.imported = {StoreIssue::ImportCleanup, 4, 2, true};
    const auto imported = messages::importText(state);
    require(containsStr(imported, "新增 4 件") && containsStr(imported, "2 件") && containsStr(imported, "E612"),
            "导入已写入但源文件未清理，显示准确的新增和跳过数量");
    require(containsStr(messages::protectionText("E133"), "重启游戏") &&
            containsStr(messages::protectionText("E108"), "[E108]"), "回收失败与版本不兼容分别提示");
}

void testBasicAndPingPong() {
    printf("[1] 基础读写、延迟首提交写序、Ping-Pong 失败不翻槽、600 切代容错与 nextId 上限...\n");
    MemoryStore store;
    VaultEngine eng;

    // 1.1 全新空库：零写入
    auto items = reloadMemoryEngine(eng, store);
    require(items.empty() && eng.writable() && !eng.committedForTest() && store.kv.empty() && store.writeLog.empty(),
            "空库初始化零写入");

    // 1.2 延迟首提交前 1..5 步任一写失败：均不残留首件，重启后仍为 0 件（防地面拾取复制装备）
    for (int failStep = 1; failStep <= 6; ++failStep) {
        MemoryStore s;
        s.failOnWriteIndex = failStep;
        VaultEngine e;
        reloadMemoryEngine(e, s);
        ItemRecord first = makeSampleItem(100 + failStep);
        require(e.append(first) == 0 && e.writable() && !e.committedForTest(),
                "首件建库第 N 步失败返回 0 且保持可写");
        s.clearFaults();
        auto after = reloadMemoryEngine(e, s);
        require(after.empty() && e.writable(), "首件建库任意一步失败后重启为 0 件（绝不产生幽灵复制件）");
    }

    // 1.3 首件正常提交：严格先写空壳（vault_1.gsv + 4 占位），最后写 vault_1a.wal
    store = {};
    reloadMemoryEngine(eng, store);
    ItemRecord r1 = makeSampleItem(1);
    require(eng.append(r1) == 1 && eng.committedForTest() && eng.activeSetForTest() == 0 &&
                eng.activeWalSlotForTest() == 0,
            "首件入库成功并落入 vault_1a.wal");
    require(store.writeLog.size() == 6 && store.writeLog.front() == "vault_1.gsv" &&
                store.writeLog.back() == "vault_1a.wal",
            "延迟首提交严格遵守：首写 vault_1.gsv、末写 vault_1a.wal");
    require(store.kv.size() == 6, "首次建库写全 6 个槽位");

    // 1.4 连续写入在 vault_1a.wal / vault_1b.wal 严格交替
    ItemRecord r2 = makeSampleItem(2);
    ItemRecord r3 = makeSampleItem(3);
    ItemRecord r4 = makeSampleItem(4);
    require(eng.append(r2) == 2 && eng.activeWalSlotForTest() == 1 && store.writeLog.back() == "vault_1b.wal",
            "第 2 笔写 vault_1b.wal");
    require(eng.append(r3) == 3 && eng.activeWalSlotForTest() == 0 && store.writeLog.back() == "vault_1a.wal",
            "第 3 笔写 vault_1a.wal");
    const auto intactSlotA = store.kv["vault_1a.wal"];

    // 1.5 单槽写失败铁律：绝不翻槽、不改内存、不锁只读，重试仍写同一失败槽，原完好槽 100% 完好
    store.failWrites.insert("vault_1b.wal");
    store.tornOnFail = true;
    require(eng.append(r4) == 0 && eng.writable() && eng.activeWalSlotForTest() == 0 &&
                eng.liveCount() == 3 && store.kv["vault_1a.wal"] == intactSlotA,
            "写 vault_1b.wal 失败不翻槽、不改内存、不污染 vault_1a.wal、不锁只读");
    // 再次重试仍只写 vault_1b.wal，绝不碰 vault_1a.wal
    require(eng.append(r4) == 0 && store.writeLog.back() == "vault_1b.wal" &&
                store.kv["vault_1a.wal"] == intactSlotA,
            "失败后重试仍写失败槽 vault_1b.wal");
    store.clearFaults();
    require(eng.append(r4) == 4 && eng.activeWalSlotForTest() == 1 && eng.liveCount() == 4,
            "解除故障后重试立即可写并正常翻槽");

    // 重启校验 4 件全部存在
    items = reloadMemoryEngine(eng, store);
    require(items.size() == 4 && items[0].seed == 1 && items[3].seed == 4, "重启后 4 件全部完整读回");

    // 1.6 满 600 条时切代失败：已落盘成功的第 600 笔入库绝不改判失败，保留 needsCheckpoint 后续可补齐
    store = {};
    reloadMemoryEngine(eng, store);
    for (uint32_t i = 1; i <= 599; ++i) {
        ItemRecord it = makeSampleItem(i);
        require(eng.append(it) == i, "连续写入前 599 件");
    }
    require(eng.needsCheckpoint() && eng.walRecordCount() == 599, "满 500 条置 needsCheckpoint");
    store.failWrites.insert("vault_2.gsv");
    ItemRecord item600 = makeSampleItem(600);
    require(eng.append(item600) == 600 && eng.writable() && eng.needsCheckpoint() && eng.activeSetForTest() == 0,
            "第 600 条 WAL 已落盘但切代写 vault_2.gsv 失败时，入库仍返回成功且保留待切代标记");
    store.clearFaults();
    require(eng.checkpoint(true) && !eng.needsCheckpoint() && eng.activeSetForTest() == 1 && eng.walRecordCount() == 0,
            "故障解除后补切代成功");

    // 1.7 取空最后一件时切代失败：remove 仍返回成功，重启为 0 件
    store = {};
    reloadMemoryEngine(eng, store);
    ItemRecord sole = makeSampleItem(77);
    require(eng.append(sole) == 1, "写入唯一装备");
    store.failWrites.insert("vault_2.gsv");
    require(eng.remove(1) && eng.liveIsEmpty() && eng.needsCheckpoint(), "取空切代失败时不改判 remove 失败");
    store.clearFaults();
    items = reloadMemoryEngine(eng, store);
    require(items.empty() && eng.writable(), "取空后未切代重启仍准确重放移除为 0 件");

    // 1.8 nextId 耗尽（UINT32_MAX）：仅拒新增，仍允许取回和删除
    store = {};
    reloadMemoryEngine(eng, store);
    ItemRecord last = makeSampleItem(99);
    require(eng.append(last) == 1, "写入测试件");
    eng.setNextIdForTest((std::numeric_limits<uint32_t>::max)());
    ItemRecord blockedAdd = makeSampleItem(100);
    require(eng.append(blockedAdd) == 0, "nextId 耗尽拒绝新增");
    require(eng.remove(1) && eng.liveIsEmpty(), "nextId 耗尽仍允许取回与删除");
    printf("  PASS\n");
}

// ---------------------------------------------------------------- 测试组 2：单文件原子切代与多代轮转

void testCheckpointAndMultiGen() {
    printf("[2] 单文件原子切代、同会话连续切两代（1000 件）、切代崩溃与 4 代轮转...\n");
    MemoryStore store;
    VaultEngine eng;
    reloadMemoryEngine(eng, store);

    // 2.1 同一会话内不重启连续切两代（0 → 500 → 1000 件），核对 g_mainPayloads 接管与重启 100% 完整
    for (uint32_t i = 1; i <= 500; ++i) {
        ItemRecord r = makeSampleItem(i, (i % 3) == 0);
        require(eng.append(r) == i, "第一代写入 1..500");
    }
    require(eng.needsCheckpoint() && eng.activeSetForTest() == 0, "500 条触发软阈值");
    const size_t writesBeforeCp = store.writeLog.size();
    require(eng.checkpoint(false), "第一次切代（Set0 → Set1, gen=2）");
    require(store.writeLog.size() == writesBeforeCp + 1 && store.writeLog.back() == "vault_2.gsv",
            "切代严格只写 1 个对槽主档文件");
    require(eng.activeSetForTest() == 1 && eng.generation() == 2 && eng.walRecordCount() == 0,
            "切代后 activeSet=1, gen=2, wal=0");

    // 紧接着同一会话不重启再写 500 件并切第二代（Set1 → Set0, gen=3）
    for (uint32_t i = 501; i <= 1000; ++i) {
        ItemRecord r = makeSampleItem(i, (i % 5) == 0);
        require(eng.append(r) == i, "第二代写入 501..1000");
    }
    require(eng.checkpoint(false) && eng.activeSetForTest() == 0 && eng.generation() == 3 &&
                store.writeLog.back() == "vault_1.gsv",
            "第二次切代（Set1 → Set0, gen=3）");

    // 重启核对全部 1000 件 ID 与内容 100% 完整，且刚切代两槽为旧代时零提示
    auto items = reloadMemoryEngine(eng, store);
    require(items.size() == 1000 && eng.writable() && !eng.status().recoveredLog && !eng.status().syncOff &&
                eng.generation() == 3 && eng.activeSetForTest() == 0,
            "同会话连续两代切代后重启：1000 件 100% 完整且零提示");
    for (uint32_t i = 0; i < 1000; ++i) {
        require(items[i].id == i + 1 && items[i].seed == i + 1 &&
                    items[i].cloudId == "pickup:{01234567-89AB-CDEF-0123-456789ABCDEF}",
                "逐件 ID/seed/GUID 无损一致");
    }

    // 2.2 写新 GSV 中途崩溃（截断）→ 重启无感回退旧套（0 丢件、零提示）
    ItemRecord extra1 = makeSampleItem(1001);
    ItemRecord extra2 = makeSampleItem(1002);
    require(eng.append(extra1) == 1001 && eng.append(extra2) == 1002, "第 3 代追加 2 件");
    store.failWrites.insert("vault_2.gsv");
    store.tornOnFail = true;
    require(!eng.checkpoint(true), "模拟切代写 vault_2.gsv 中途崩溃");
    store.clearFaults();
    items = reloadMemoryEngine(eng, store);
    require(items.size() == 1002 && eng.writable() && !eng.status().recoveredLog && !eng.status().syncOff && eng.generation() == 3,
            "切代中途崩溃重启无感回退旧套，1002 件 0 丢件且零弹窗");

    // 2.3 连续轮转到 gen=6（验证跨多代旧 WAL 被安全忽略）
    for (int g = 4; g <= 6; ++g) {
        ItemRecord it = makeSampleItem(2000 + g);
        require(eng.append(it) != 0 && eng.checkpoint(true) && eng.generation() == static_cast<uint64_t>(g),
                "多代连续轮转");
    }
    items = reloadMemoryEngine(eng, store);
    require(items.size() == 1005 && eng.generation() == 6 && !eng.status().recoveredLog && !eng.status().syncOff,
            "多代轮转后旧代残留 WAL 被安全忽略");
    printf("  PASS\n");
}

// ---------------------------------------------------------------- 测试组 3：单坏自愈、双坏降级与脱困

void testFaultsSelfHealAndRecovery() {
    printf("[3] 单坏无损自愈（含 0 字节 WAL / 空基线链式自愈 / 对槽重建）、双 WAL 降级 [W114] 与脱困闭环...\n");

    // 3.1 活跃 WAL 单槽 0 字节 / 截断 / 位翻转 → 静默回退另一完好槽
    {
        MemoryStore store;
        VaultEngine eng;
        reloadMemoryEngine(eng, store);
        for (uint32_t i = 1; i <= 5; ++i) {
            ItemRecord r = makeSampleItem(i);
            require(eng.append(r) == i, "写入 5 件");
        }
        // 第 5 件在 vault_1a.wal，第 4 件在 vault_1b.wal
        store.kv["vault_1a.wal"].clear();  // 模拟 0 字节损坏文件
        auto items = reloadMemoryEngine(eng, store);
        require(items.size() == 4 && eng.writable() && !eng.status().recoveredLog && !eng.status().syncOff,
                "0 字节 WAL 不触发 IoError，静默回退另一完好 WAL 槽");

        // 截断与位翻转同样静默回退
        store.kv["vault_1a.wal"] = store.kv["vault_1b.wal"];
        store.kv["vault_1a.wal"][20] ^= 0xFF;  // 破坏头 CRC
        items = reloadMemoryEngine(eng, store);
        require(items.size() == 4 && eng.writable() && !eng.status().recoveredLog && !eng.status().syncOff,
                "位翻转 WAL 静默回退另一完好槽");
    }

    // 3.2 切代后第 1 步写 WAL 崩溃 → 静默回退新 GSV，零弹窗
    {
        MemoryStore store;
        VaultEngine eng;
        reloadMemoryEngine(eng, store);
        ItemRecord r = makeSampleItem(1);
        require(eng.append(r) == 1 && eng.checkpoint(true) && eng.activeSetForTest() == 1, "切到 Set1");
        // 模拟切代后第 1 笔写 vault_2a.wal 截断（含有效头 + 半截帧 1）
        auto partial = makeEmptyWalV2Bytes(eng.vaultId(), eng.generation(),
                                           parseGsv2Strict(store.kv["vault_2.gsv"]).anchor.snapshotId,
                                           parseGsv2Strict(store.kv["vault_2.gsv"]).anchor.contentHash,
                                           1, 2);
        partial.insert(partial.end(), {'G', 'D', 'I', 'A', 'W', 'R', '0', '2', 1, 0, 0, 0});
        store.kv["vault_2a.wal"] = partial;
        auto items = reloadMemoryEngine(eng, store);
        require(items.size() == 1 && eng.writable() && !eng.status().recoveredLog && !eng.status().syncOff,
                "切代后第 1 笔写 WAL 崩溃静默回退新 GSV，零弹窗");
    }

    // 3.3 Step 3.5 空基线重建 + 汇入 Step 4 链式重建第 2 代（双主档同时损毁仍 0 丢件！）
    {
        MemoryStore store;
        VaultEngine eng;
        reloadMemoryEngine(eng, store);
        for (uint32_t i = 1; i <= 10; ++i) {
            ItemRecord r = makeSampleItem(i);
            require(eng.append(r) == i, "新库写入 10 件（gen=1 空主档）");
        }
        // 仅破坏 vault_1.gsv（未切代）
        const auto savedGsv1 = store.kv["vault_1.gsv"];
        store.kv["vault_1.gsv"] = {0x01, 0x02, 0x03};
        auto items = reloadMemoryEngine(eng, store);
        require(items.size() == 10 && eng.writable() && !eng.status().recoveredLog && !eng.status().syncOff &&
                    parseGsv2Strict(store.kv["vault_1.gsv"]).kind == Gsv2Kind::Valid,
                "Step 3.5：新库未切代前 vault_1.gsv 损坏，凭空基线 WAL 无损重建");

        // 切代到 gen=2 并追加第 11 件，然后同时破坏 vault_1.gsv 和 vault_2.gsv！
        require(eng.checkpoint(true) && eng.generation() == 2 && eng.activeSetForTest() == 1, "切至 gen=2");
        ItemRecord r11 = makeSampleItem(11);
        require(eng.append(r11) == 11, "gen=2 追加第 11 件");
        store.kv["vault_1.gsv"] = {0xDE, 0xAD};
        store.kv["vault_2.gsv"] = {0xBE, 0xEF};
        items = reloadMemoryEngine(eng, store);
        require(items.size() == 11 && eng.writable() && !eng.status().recoveredLog && !eng.status().syncOff && eng.generation() == 2 &&
                    parseGsv2Strict(store.kv["vault_1.gsv"]).kind == Gsv2Kind::Valid &&
                    parseGsv2Strict(store.kv["vault_2.gsv"]).kind == Gsv2Kind::Valid,
                "Step 3.5 → Step 4 链式无损自愈：双主档同毁仍自动重建第 1 代与第 2 代（11 件 0 丢件）");
    }

    // 3.4 Step 4 活跃 GSV 损坏/缺失但对槽前代完好 → 校验 baseContentHash 无损写回对槽
    //     以及同槽/跳代更新 WAL 绝不原地覆写唯一有效主档 → [E301] 情形 B → ForceContinueOldBase 脱困
    {
        MemoryStore store;
        VaultEngine eng;
        reloadMemoryEngine(eng, store);
        for (uint32_t i = 1; i <= 5; ++i) {
            ItemRecord r = makeSampleItem(i);
            require(eng.append(r) == i, "gen=1 写 5 件");
        }
        require(eng.checkpoint(true) && eng.generation() == 2 && eng.activeSetForTest() == 1, "切到 Set1 gen=2");
        ItemRecord r6 = makeSampleItem(6);
        require(eng.append(r6) == 6, "gen=2 写第 6 件");
        require(eng.checkpoint(true) && eng.generation() == 3 && eng.activeSetForTest() == 0, "切到 Set0 gen=3");
        ItemRecord r7 = makeSampleItem(7);
        require(eng.append(r7) == 7, "gen=3 写第 7 件");

        // 删除活跃的 vault_1.gsv (gen=3)，对槽 vault_2.gsv (gen=2) + vault_2a.wal 完好 → 自动重建
        store.kv.erase("vault_1.gsv");
        auto items = reloadMemoryEngine(eng, store);
        require(items.size() == 7 && eng.writable() && !eng.status().recoveredLog && !eng.status().syncOff &&
                    eng.generation() == 3 && eng.activeSetForTest() == 0 &&
                    parseGsv2Strict(store.kv["vault_1.gsv"]).kind == Gsv2Kind::Valid,
                "Step 4：活跃 GSV 缺失时用对槽前代无损重建并写回对槽（7 件 0 丢件）");

        // 构造跳代不可重建（active=vault_2 gen=2，vault_1 被删，且 vault_2b.wal 被换成同槽 gen=5 WAL）
        const auto savedGsv2 = store.kv["vault_2.gsv"];
        store.kv.erase("vault_1.gsv");
        auto futureWal = makeEmptyWalV2Bytes(eng.vaultId(), 5, generateRandom64(), 0x12345678ULL, 99, 100);
        store.kv["vault_2b.wal"] = futureWal;
        store.kv.erase("vault_1a.wal");
        store.kv.erase("vault_1b.wal");
        items = reloadMemoryEngine(eng, store);
        const auto st = eng.status();
        require(!eng.writable() && containsStr(messages::storeView(st).blockReason, "[E301]") &&
                    st.primaryAction == StoreRecoveryAction::RetryReload &&
                    st.secondaryAction == StoreRecoveryAction::ForceContinueOldBase &&
                    store.kv["vault_2.gsv"] == savedGsv2 && items.size() == 6,
                "同槽/跳代更新 WAL 绝不覆写唯一有效主档，精准进入 [E301] 情形 B 并可读旧存档");

        // 执行次级逃生按钮 ForceContinueOldBase：推进至 maxGen+1 = 6 写对槽 vault_1.gsv，立即可写
        std::vector<ItemRecord> recovered;
        StoreIssue err = StoreIssue::None;
        require(eng.runRecovery(StoreRecoveryAction::ForceContinueOldBase, recovered, &err) ==
                        StoreRecoveryResult::RecoveredWritable &&
                    eng.writable() && eng.generation() == 6 && eng.activeSetForTest() == 0 &&
                    recovered.size() == 6,
                "ForceContinueOldBase 推进至 maxGen+1 并立刻恢复可写");
        items = reloadMemoryEngine(eng, store);
        require(items.size() == 6 && eng.writable() && eng.generation() == 6 && !eng.status().recoveredLog && !eng.status().syncOff,
                "ForceContinueOldBase 后重启干净加载且自动忽略旧代 gen=5 WAL");
    }

    // 3.5 同代双 WAL 同时截断/损坏 → 按最长合法前缀恢复 + [W114] + 保持可写 + 下一笔写对槽
    {
        MemoryStore store;
        VaultEngine eng;
        reloadMemoryEngine(eng, store);
        for (uint32_t i = 1; i <= 6; ++i) {
            ItemRecord r = makeSampleItem(i);
            require(eng.append(r) == i, "写入 6 件");
        }
        // vault_1a.wal 含 1..5，vault_1b.wal 含 1..6；把两槽都截断最后 5 字节（分别剩 1..4 和 1..5）
        store.kv["vault_1a.wal"].resize(store.kv["vault_1a.wal"].size() - 5);
        store.kv["vault_1b.wal"].resize(store.kv["vault_1b.wal"].size() - 5);
        auto items = reloadMemoryEngine(eng, store);
        require(items.size() == 5 && eng.writable() && eng.status().recoveredLog &&
                    eng.activeWalSlotForTest() == 1 && eng.walRecordCount() == 5,
                "双 WAL 截断按较长前缀 1..5 恢复、弹 [W114]、保持可写并锁定来源槽 1");
        // 下一笔必须写槽 0（vault_1a.wal），绝不污染刚恢复前缀的槽 1
        ItemRecord r7 = makeSampleItem(70);
        require(eng.append(r7) == 6 && store.writeLog.back() == "vault_1a.wal" && eng.activeWalSlotForTest() == 0,
                "前缀恢复后下一笔自然写入另一槽，无需强制切代");
        items = reloadMemoryEngine(eng, store);
        require(items.size() == 6 && eng.writable() && !eng.status().recoveredLog && !eng.status().syncOff,
                "自然覆写另一槽后重启 100% 干净且 [W114] 消失");

        // 双 WAL 均在首帧前损坏 → 退回主档 + [W114] + 保持可写
        require(eng.checkpoint(true), "切代到 Set1");
        const auto actGsv = parseGsv2Strict(store.kv["vault_2.gsv"]);
        auto bad1 = makeEmptyWalV2Bytes(actGsv.anchor.vaultId, actGsv.anchor.generation,
                                        actGsv.anchor.snapshotId, actGsv.anchor.contentHash,
                                        actGsv.anchor.itemCount, actGsv.anchor.nextId);
        bad1.push_back(0xAA);
        store.kv["vault_2a.wal"] = bad1;
        store.kv["vault_2b.wal"] = bad1;
        items = reloadMemoryEngine(eng, store);
        require(items.size() == 6 && eng.writable() && eng.status().recoveredLog,
                "双绑定 WAL 正文均坏时按主档恢复、弹 [W114] 且保持可写");
    }

    // 3.6 双 GSV 同毁 → [E308] → ResetEmptyVault 落盘有效 gen=1 空主档，重启不循环报错
    {
        MemoryStore store;
        VaultEngine eng;
        reloadMemoryEngine(eng, store);
        ItemRecord r = makeSampleItem(1);
        require(eng.append(r) == 1 && eng.checkpoint(true), "建非空双 GSV");
        store.kv["vault_1.gsv"] = {1, 2, 3, 4};
        store.kv["vault_2.gsv"] = {5, 6, 7, 8};
        store.kv.erase("vault_1a.wal");
        store.kv.erase("vault_1b.wal");
        auto items = reloadMemoryEngine(eng, store);
        const auto st = eng.status();
        require(!eng.writable() && st.issue == StoreIssue::BrokenVault &&
                    st.primaryAction == StoreRecoveryAction::RetryReload &&
                    st.secondaryAction == StoreRecoveryAction::ResetEmptyVault,
                "双 GSV 全毁进入 [E308] 并提供重试与重置空库按钮");
        std::vector<ItemRecord> resetOut;
        require(eng.runRecovery(StoreRecoveryAction::ResetEmptyVault, resetOut) ==
                        StoreRecoveryResult::RecoveredWritable &&
                    eng.writable() && resetOut.empty() &&
                    parseGsv2Strict(store.kv["vault_1.gsv"]).kind == Gsv2Kind::Valid &&
                    parseGsv2Strict(store.kv["vault_1.gsv"]).anchor.generation == 1,
                "ResetEmptyVault 立即落盘有效 gen=1 空主档与 5 占位");
        // 未存入任何装备直接重启，验证不再循环 [E308]
        items = reloadMemoryEngine(eng, store);
        require(items.empty() && eng.writable() && eng.status().issue == StoreIssue::None,
                "ResetEmptyVault 后零写入重启干净可写");
    }

    // 3.7 读 IoError → RetryReload 解除后立即恢复；高版本 v3+ → [E204] 无重置按钮
    {
        MemoryStore store;
        VaultEngine eng;
        reloadMemoryEngine(eng, store);
        ItemRecord r = makeSampleItem(1);
        require(eng.append(r) == 1, "写 1 件");
        store.failReads.insert("vault_1a.wal");
        reloadMemoryEngine(eng, store);
        require(!eng.writable() && eng.status().issue == StoreIssue::LocalRead &&
                    eng.status().primaryAction == StoreRecoveryAction::RetryReload,
                "读 IoError 报 [E208] 并提供 RetryReload");
        store.clearFaults();
        std::vector<ItemRecord> out;
        require(eng.runRecovery(StoreRecoveryAction::RetryReload, out) == StoreRecoveryResult::RecoveredWritable &&
                    eng.writable() && out.size() == 1,
                "RetryReload 解除读失败后无需重启立刻恢复");

        // 高版本检测（v4 主档与 v3 WAL）
        auto v4Gsv = store.kv["vault_1.gsv"];
        v4Gsv[8] = 4;
        v4Gsv[9] = 0;
        store.kv["vault_1.gsv"] = v4Gsv;
        reloadMemoryEngine(eng, store);
        require(!eng.writable() && eng.status().issue == StoreIssue::NewerVersion &&
                    eng.status().primaryAction == StoreRecoveryAction::None &&
                    eng.status().secondaryAction == StoreRecoveryAction::None,
                "高版本主档触发 [E204] 且不提供重置按钮");

        // C1：直接调用当前状态未提供的破坏性动作必须被引擎拒绝且零写入
        store.writeLog.clear();
        require(eng.runRecovery(StoreRecoveryAction::ResetEmptyVault, out) == StoreRecoveryResult::Failed &&
                    eng.runRecovery(StoreRecoveryAction::ForceContinueOldBase, out) == StoreRecoveryResult::Failed &&
                    store.writeLog.empty(),
                "C1：高版本 [E204] 状态直接调用重置或强开被引擎拒绝且零写入");

        store = {};
        std::vector<uint8_t> v3Wal(64, 0);
        memcpy(v3Wal.data(), "GDIAWH03", 8);
        const uint32_t ver3 = 3;
        memcpy(v3Wal.data() + 8, &ver3, 4);
        store.kv["vault_2b.wal"] = v3Wal;
        reloadMemoryEngine(eng, store);
        require(!eng.writable() && eng.status().issue == StoreIssue::NewerVersion,
                "高版本 WAL 同样触发 [E204]");
    }

    // 3.8 破坏性恢复过期复核（C2）与 RetryReload 转入只读快照（G）
    {
        // 先准备一套含 1 件装备的完好存档
        MemoryStore good;
        VaultEngine creator;
        reloadMemoryEngine(creator, good);
        ItemRecord g1 = makeSampleItem(10);
        require(creator.append(g1) == 1, "准备完好 1 件存档");

        // C2a：[E308] 提供重置后、确认前好档已到位 → 取消覆盖、零写入并自动加载出原有 1 件
        MemoryStore store;
        store.kv["vault_1.gsv"] = {0};
        VaultEngine eng;
        reloadMemoryEngine(eng, store);
        require(eng.status().secondaryAction == StoreRecoveryAction::ResetEmptyVault, "C2a：进入 [E308]");
        store.kv = good.kv;
        store.writeLog.clear();
        std::vector<ItemRecord> out;
        require(eng.runRecovery(StoreRecoveryAction::ResetEmptyVault, out) ==
                        StoreRecoveryResult::CancelledReloadedWritable &&
                    store.writeLog.empty() && eng.writable() && out.size() == 1 && out[0].seed == 10,
                "C2a：确认前好档已到位时自动取消重置（0 写入）并载入原有 1 件");
        auto reloaded = reloadMemoryEngine(eng, store);
        require(reloaded.size() == 1 && reloaded[0].seed == 10, "C2a：重开仍保留原有 1 件");

        // C2b：[E301] 情形 B 提供强开旧档后、确认前缺失的新主档已到达 → 取消覆盖、零写入并载入全部最新装备
        MemoryStore fullGen2;
        VaultEngine c2;
        reloadMemoryEngine(c2, fullGen2);
        for (uint32_t i = 1; i <= 3; ++i) {
            ItemRecord r = makeSampleItem(200 + i);
            require(c2.append(r) == i, "C2b：写 3 件");
        }
        require(c2.checkpoint(true), "C2b：切 gen=2");
        ItemRecord r4 = makeSampleItem(204);
        require(c2.append(r4) == 4 && c2.checkpoint(true), "C2b：写第 4 件并切 gen=3");
        ItemRecord r5 = makeSampleItem(205);
        require(c2.append(r5) == 5, "C2b：gen=3 写第 5 件");

        // 模拟半同步：删掉 vault_1.gsv (gen=3) 和旧代 WAL，并把 vault_2b.wal 换成跳代 gen=5 WAL 使之进 [E301] 情形 B
        MemoryStore half = fullGen2;
        half.kv.erase("vault_1.gsv");
        half.kv["vault_2b.wal"] = makeEmptyWalV2Bytes(c2.vaultId(), 5, generateRandom64(), 0x11223344ULL, 9, 10);
        reloadMemoryEngine(eng, half);
        require(!eng.writable() && eng.status().secondaryAction == StoreRecoveryAction::ForceContinueOldBase,
                "C2b：进入 [E301] 情形 B");
        // 确认前完整好档 fullGen2 已到位
        half.kv = fullGen2.kv;
        half.writeLog.clear();
        out.clear();
        require(eng.runRecovery(StoreRecoveryAction::ForceContinueOldBase, out) ==
                        StoreRecoveryResult::CancelledReloadedWritable &&
                    half.writeLog.empty() && eng.writable() && out.size() == 5,
                "C2b：确认前新主档到达时自动取消强开（0 写入）并保留全部 5 件");

        // G：首次 [E208] 读失败（0 件），解除后遇到 [E301] 情形 B → RetryReload 返回 LoadedReadOnly 且带出旧库 1 件
        store = {};
        store.kv = good.kv;
        store.failReads.insert("vault_1.gsv");
        auto before = reloadMemoryEngine(eng, store);
        require(!eng.writable() && before.empty() && eng.status().issue == StoreIssue::LocalRead,
                "G：首次读失败进入 [E208] 且 0 件");
        store.clearFaults();
        store.kv["vault_2a.wal"] =
            makeEmptyWalV2Bytes(creator.vaultId(), 5, generateRandom64(), 0x12345678ULL, 99, 100);
        out.clear();
        require(eng.runRecovery(StoreRecoveryAction::RetryReload, out) == StoreRecoveryResult::LoadedReadOnly &&
                    !eng.writable() && containsStr(messages::storeView(eng.status()).blockReason, "[E301]") &&
                    eng.status().secondaryAction == StoreRecoveryAction::ForceContinueOldBase &&
                    out.size() == 1 && out[0].seed == 10,
                "G：RetryReload 转入 [E301] 情形 B 时明确返回 LoadedReadOnly 并同步产出可展示的 1 件旧库快照");
    }
    printf("  PASS\n");
}

// ---------------------------------------------------------------- 测试组 4：一次性旧档升级与 64 组合半同步穷举

void testLegacyUpgradeAndAll64Combos() {
    printf("[4] 一次性旧档快乐路径升级（含 3 种检查点日志）、64 组合半同步穷举与 [E701] 脱困...\n");

    auto buildLegacyV2 = [](uint64_t vaultId, int count, int cpMode) {
        std::unordered_map<uint32_t, std::vector<uint8_t>> baseMap;
        for (int i = 1; i <= count; ++i) {
            std::vector<uint8_t> pay;
            require(encodeCompactPayload(makeSampleItem(static_cast<uint32_t>(i)), pay), "编码旧主档");
            baseMap[static_cast<uint32_t>(i)] = std::move(pay);
        }
        const uint64_t snap = generateRandom64();
        uint64_t hash = 0;
        auto mainBytes = buildGsv2Snapshot(baseMap, static_cast<uint32_t>(count + 1), vaultId, 7, snap, &hash);

        auto walBytes = makeEmptyWalV2Bytes(vaultId, 7, snap, hash, static_cast<uint32_t>(count),
                                            static_cast<uint32_t>(count + 1));
        uint32_t seq = 1;
        auto addFrame = [&](WalOp op, uint32_t id, const std::vector<uint8_t>& pay) {
            auto f = encodeWalRecordV2(seq++, op, id, pay);
            walBytes.insert(walBytes.end(), f.begin(), f.end());
        };
        auto addCpFrame = [&]() {
            WalCheckpointV2 cp{8, generateRandom64(), hash};
            std::vector<uint8_t> pay(sizeof(cp));
            memcpy(pay.data(), &cp, sizeof(cp));
            addFrame(kWalOpCheckpoint, 0, pay);
        };

        std::vector<uint8_t> pAdd1, pAdd2;
        require(encodeCompactPayload(makeSampleItem(901), pAdd1), "编码旧 WAL 新增 1");
        require(encodeCompactPayload(makeSampleItem(902), pAdd2), "编码旧 WAL 新增 2");

        if (cpMode == 0) {
            // 纯 ADD/REMOVE 无检查点
            addFrame(kWalOpAdd, static_cast<uint32_t>(count + 1), pAdd1);
            addFrame(kWalOpRemove, 1, {});
        } else if (cpMode == 1) {
            // 尾部单检查点
            addFrame(kWalOpAdd, static_cast<uint32_t>(count + 1), pAdd1);
            addFrame(kWalOpRemove, 1, {});
            addCpFrame();
        } else {
            // 中间多检查点 + 检查点后继续存取
            addFrame(kWalOpAdd, static_cast<uint32_t>(count + 1), pAdd1);
            addCpFrame();
            addFrame(kWalOpRemove, 1, {});
            addCpFrame();
            addFrame(kWalOpAdd, static_cast<uint32_t>(count + 2), pAdd2);
        }
        return std::make_pair(mainBytes, walBytes);
    };

    // 4.1 三种真实历史日志（无检查点 / 尾检查点 / 中间多检查点后继续存取）0 丢件升级
    for (int cpMode = 0; cpMode < 3; ++cpMode) {
        MemoryStore store;
        const uint64_t vid = 0x1122334455667788ULL + cpMode;
        auto [oldMain, oldWal] = buildLegacyV2(vid, 5, cpMode);
        store.kv["items.gsv"] = oldMain;
        store.kv["items.wal"] = oldWal;

        VaultEngine eng;
        auto items = reloadMemoryEngine(eng, store);
        const size_t expectedCount = (cpMode == 2) ? 6 : 5;
        require(eng.writable() && items.size() == expectedCount && eng.vaultId() == vid &&
                    eng.generation() == 2 && eng.activeSetForTest() == 0,
                "旧版 GSV2 + 完整匹配 WAL（含中间/尾部检查点）0 丢件升级");
        require(parseGsv2Strict(store.kv["vault_1.gsv"]).anchor.generation == 2 &&
                    parseGsv2Strict(store.kv["vault_2.gsv"]).anchor.generation == 1 &&
                    isUpgradeStubGsv2(store.kv["items.gsv"]) &&
                    detectUnsupportedMainVersion(store.kv["items.gsv"]) == 3,
                "升级后写出 gen=2 主档、gen=1 冗余主档、4 占位与 v3/0x5550 旧键标记");
        require(store.writeLog.front() == "vault_1.gsv" && store.writeLog.back() == "items.gsv",
                "升级写序严格遵守：先提交 vault_1.gsv，最后写旧键升级标记");
    }

    // 4.2 冗余槽或旧键写失败绝不阻塞已提交的新库；且写第 1 步（vault_1.gsv）中断留残片后重启自动续跑
    {
        MemoryStore store;
        auto [oldMain, oldWal] = buildLegacyV2(0xAA01ULL, 3, 0);
        store.kv["items.gsv"] = oldMain;
        store.kv["items.wal"] = oldWal;
        store.failWrites.insert("vault_2.gsv");
        VaultEngine eng;
        auto items = reloadMemoryEngine(eng, store);
        require(eng.writable() && items.size() == 3 && !isUpgradeStubGsv2(store.kv["items.gsv"]),
                "冗余槽失败不阻塞已提交的 vault_1.gsv，且不提前写旧键升级标记");

        // 写 vault_1.gsv 中途崩留残片，其余 5 槽 Missing → 重启自动续跑升级
        store = {};
        store.kv["items.gsv"] = oldMain;
        store.kv["items.wal"] = oldWal;
        store.failWrites.insert("vault_1.gsv");
        store.tornOnFail = true;
        reloadMemoryEngine(eng, store);
        require(!eng.writable() && eng.status().issue == StoreIssue::LocalRead,
                "写 vault_1.gsv 失败报读/写错重试，且未触碰旧 items.gsv");
        require(store.kv["items.gsv"] == oldMain, "首次提交失败原旧档 100% 完好");
        store.clearFaults();
        items = reloadMemoryEngine(eng, store);
        require(eng.writable() && items.size() == 3 && isUpgradeStubGsv2(store.kv["items.gsv"]),
                "Step 3.5 自动识别残片 vault_1.gsv + 5 缺失并无感续跑完成升级");
    }

    // 4.3 穷举全部 64 种 6 槽半同步到达组合（旧键已变成 v3 升级标记）
    {
        MemoryStore upgraded;
        auto [oldMain, oldWal] = buildLegacyV2(0xBB02ULL, 4, 0);
        upgraded.kv["items.gsv"] = oldMain;
        upgraded.kv["items.wal"] = oldWal;
        VaultEngine upEng;
        auto fullItems = reloadMemoryEngine(upEng, upgraded);
        require(fullItems.size() == 4 && isUpgradeStubGsv2(upgraded.kv["items.gsv"]), "准备标准升级后 6 槽样本");

        const char* kKeys[6] = {"vault_1.gsv", "vault_2.gsv",
                                "vault_1a.wal", "vault_1b.wal", "vault_2a.wal", "vault_2b.wal"};
        for (int mask = 0; mask < 64; ++mask) {
            MemoryStore sub;
            sub.kv["items.gsv"] = upgraded.kv["items.gsv"];  // v3 升级标记已同步到达
            for (int bit = 0; bit < 6; ++bit) {
                if ((mask >> bit) & 1) sub.kv[kKeys[bit]] = upgraded.kv[kKeys[bit]];
            }
            VaultEngine e;
            auto got = reloadMemoryEngine(e, sub);
            const bool hasAnyGsv = (mask & 0x03) != 0;
            if (!hasAnyGsv) {
                const auto st = e.status();
                require(!e.writable() && containsStr(messages::storeView(st).blockReason, "[E301]") &&
                            st.primaryAction == StoreRecoveryAction::RetryReload &&
                            st.secondaryAction == StoreRecoveryAction::None,
                        "64 组合无主档子集（仅到 0..4 个占位 + v3 标记）必须全部命中 [E301] 情形 A，禁重置/强开");
            } else {
                require(e.writable() && got.size() == 4 && !e.status().recoveredLog && !e.status().syncOff,
                        "64 组合任一主档到达子集均 0 丢件正常加载");
            }
        }
    }

    // 4.4 已有正代新 WAL（新库已用过）但双主档全失，哪怕旧 items.gsv 仍是完好 v2 也绝不重跑升级覆盖新 WAL
    {
        MemoryStore store;
        auto [oldMain, oldWal] = buildLegacyV2(0xCC03ULL, 2, 0);
        store.kv["items.gsv"] = oldMain;
        store.kv["vault_1a.wal"] = makeEmptyWalV2Bytes(0xCC03ULL, 5, generateRandom64(), 0x9999ULL, 50, 51);
        VaultEngine eng;
        reloadMemoryEngine(eng, store);
        require(!eng.writable() && eng.status().issue == StoreIssue::BrokenVault,
                "存在正代新 WAL 时绝不回退重跑旧档升级，走 [E308] 保护现场");
    }

    // 4.5 旧 items.wal 遇 IoError → [E208] 重试；旧 items.gsv 为真实未来 v3 → [E204]；坏旧 WAL 仅迁主档；坏旧主档/v1 → [E701] + ResetEmptyVault
    {
        MemoryStore store;
        auto [oldMain, oldWal] = buildLegacyV2(0xDD04ULL, 3, 0);
        store.kv["items.gsv"] = oldMain;
        store.kv["items.wal"] = oldWal;
        store.failReads.insert("items.wal");
        VaultEngine eng;
        reloadMemoryEngine(eng, store);
        require(!eng.writable() && eng.status().issue == StoreIssue::LocalRead &&
                    eng.status().primaryAction == StoreRecoveryAction::RetryReload,
                "旧 items.wal IoError 返回 [E208] 重试，绝不静默丢弃旧日志");

        // 真实未来 v3 主档（flags=0 非 0x5550 升级标记）→ [E204]
        store = {};
        auto futureV3 = oldMain;
        futureV3[8] = 3;
        futureV3[9] = 0;
        store.kv["items.gsv"] = futureV3;
        reloadMemoryEngine(eng, store);
        require(!eng.writable() && eng.status().issue == StoreIssue::NewerVersion,
                "非约定升级标记的真实 v3 旧主档报 [E204] 而非 [E701]");

        // 损坏旧 WAL → 忽略旧 WAL 正常升级主档（3 件）
        store = {};
        store.kv["items.gsv"] = oldMain;
        store.kv["items.wal"] = {0x11, 0x22, 0x33};
        auto items = reloadMemoryEngine(eng, store);
        require(eng.writable() && items.size() == 3, "损坏旧 WAL 自动降级忽略，完好旧主档 0 阻塞升级");

        // 远古 v1（GDIASV01）旧主档 → 保留原文件不动，报 [E701]，ResetEmptyVault 不碰旧文件且重启不再报 [E701]
        store = {};
        std::vector<uint8_t> v1Main(64 + 2048, 0);
        memcpy(v1Main.data(), "GDIASV01", 8);
        const uint32_t v1Ver = 1;
        memcpy(v1Main.data() + 8, &v1Ver, 4);
        store.kv["items.gsv"] = v1Main;
        reloadMemoryEngine(eng, store);
        const auto st = eng.status();
        require(!eng.writable() && st.issue == StoreIssue::BrokenLegacy &&
                    st.primaryAction == StoreRecoveryAction::None &&
                    st.secondaryAction == StoreRecoveryAction::ResetEmptyVault &&
                    store.kv["items.gsv"] == v1Main,
                "远古 v1 旧主档保护原件并报 [E701] + 跳过新建空库按钮");
        std::vector<ItemRecord> out;
        require(eng.runRecovery(StoreRecoveryAction::ResetEmptyVault, out) == StoreRecoveryResult::RecoveredWritable &&
                    eng.writable() && out.empty() &&
                    store.kv["items.gsv"] == v1Main,
                "ResetEmptyVault 建立有效 gen=1 空库且绝不覆写旧 items.gsv");
        items = reloadMemoryEngine(eng, store);
        require(eng.writable() && items.empty() && store.kv["items.gsv"] == v1Main,
                "跳过旧档重启后不再反复触发 [E701]");

        // C2c：[E701] 确认前用户修复了旧 items.gsv → 取消清空并自动升级旧档
        store = {};
        store.kv["items.gsv"] = v1Main;
        reloadMemoryEngine(eng, store);
        require(eng.status().secondaryAction == StoreRecoveryAction::ResetEmptyVault, "C2c：进入 [E701]");
        store.kv["items.gsv"] = oldMain;
        out.clear();
        require(eng.runRecovery(StoreRecoveryAction::ResetEmptyVault, out) ==
                        StoreRecoveryResult::CancelledReloadedWritable &&
                    eng.writable() && out.size() == 3,
                "C2c：修复旧 items.gsv 后点跳过旧档自动取消清空并无损升级 3 件");

        // D1：旧版 items.wal 先于 items.gsv 到达 → 禁止误判全新空库写入，补齐 items.gsv 后一次重试完整迁入 4 件
        auto [d1Main, d1Wal] = buildLegacyV2(0xDD05ULL, 3, 2);
        store = {};
        store.kv["items.wal"] = d1Wal;
        reloadMemoryEngine(eng, store);
        require(!eng.writable() && containsStr(messages::storeView(eng.status()).blockReason, "[E301]") &&
                    eng.status().primaryAction == StoreRecoveryAction::RetryReload &&
                    eng.status().secondaryAction == StoreRecoveryAction::None &&
                    store.writeLog.empty(),
                "D1：仅有有效旧 items.wal 时拦截建新库，进 [E301] 等待旧主档就位");
        store.kv["items.gsv"] = d1Main;
        out.clear();
        require(eng.runRecovery(StoreRecoveryAction::RetryReload, out) == StoreRecoveryResult::RecoveredWritable &&
                    eng.writable() && out.size() == 4,
                "D1：补齐旧主档 items.gsv 后一次 RetryReload 完整迁入全部 4 件（含旧 WAL 增量）");

        // D2：仅有声明 v3 的孤立高版本旧 items.wal → 触发 [E204] 且零写入
        store = {};
        auto futureLegacyWal = d1Wal;
        WalHeaderV2 fwh{};
        memcpy(&fwh, futureLegacyWal.data(), sizeof(fwh));
        fwh.version = 3;
        fwh.headerCrc = 0;
        fwh.headerCrc = crc32(reinterpret_cast<const uint8_t*>(&fwh), sizeof(fwh));
        memcpy(futureLegacyWal.data(), &fwh, sizeof(fwh));
        store.kv["items.wal"] = futureLegacyWal;
        reloadMemoryEngine(eng, store);
        require(!eng.writable() && eng.status().issue == StoreIssue::NewerVersion && store.writeLog.empty(),
                "D2：仅有高版本旧 items.wal 时进入 [E204] 且零写入");

        // D3：仅有 0 字节或损坏残留 items.wal 且无 items.gsv → 视为全新空库，不误锁新用户
        store = {};
        store.kv["items.wal"] = {0x01, 0x02};
        items = reloadMemoryEngine(eng, store);
        require(eng.writable() && items.empty() && !eng.committedForTest(),
                "D3：无旧主档且旧 items.wal 仅为垃圾残片时按全新空库放行");
    }
    printf("  PASS\n");
}

// ---------------------------------------------------------------- 测试组 5：本地/Steam 彻底隔离、[W113]、冲突切换与库锁

void testSteamIsolationAndModes(const std::string& workDir) {
    printf("[5] 本地/Steam 彻底隔离、Steam 关云 [W113] 可写闭环、冲突整体切换与库锁重试...\n");
    const std::string root = workDir + "\\isolation";
    makeDir(root);

    // 5.1 本地模式：零 Steam API 调用，直接落盘 vault_*.{gsv,wal}
    g_steam.reset(steam_cloud::Status::Ready);
    storeShutdown();
    std::vector<ItemRecord> items;
    std::string cacheDir = storeOpenAndLoad(root, GameCloudState::Disabled, items);
    require(items.empty() && storeWritable() && g_steam.connectCalls == 0 &&
                g_steam.readCalls == 0 && g_steam.writeCalls == 0,
            "关闭云存档时零 Steam API 调用");
    ItemRecord loc1 = makeSampleItem(10);
    require(storeAppend(loc1) == 1 && fileExists(root + "\\vault_1.gsv") &&
                fileExists(root + "\\vault_1a.wal") && g_steam.writeCalls == 0,
            "本地模式直接落磁盘 6 槽，零 Steam 写入");
    storeShutdown();

    // 5.2 游戏开云但未连 Steam → [E205] 只读，不触碰本地库
    g_steam.reset(steam_cloud::Status::Unavailable);
    cacheDir = storeOpenAndLoad(root, GameCloudState::Enabled, items);
    require(items.empty() && !storeWritable() && storeStatus().issue == StoreIssue::SteamUnavailable &&
                descPath().empty(),
            "开云但未连 Steam 精确报 [E205] 且清空描述库路径");
    storeShutdown();

    // 5.3 游戏云开关不可读 → [E202]
    cacheDir = storeOpenAndLoad(root, GameCloudState::Unknown, items);
    require(items.empty() && !storeWritable() && storeStatus().issue == StoreIssue::CloudUnknown &&
                descPath().empty(),
            "云开关 Unknown 精确报 [E202]");
    storeShutdown();

    // 5.4 游戏开云 + Steam 客户端关闭云同步（阶段 0 实机已证可写）→ 正常通过 Steam 接口存取 + [W113] + 零本地迁移
    g_steam.reset(steam_cloud::Status::Disabled);
    cacheDir = storeOpenAndLoad(root, GameCloudState::Enabled, items);
    require(items.empty() && storeWritable() &&
                storeStatus().syncOff,
            "本地库有装备时开云绝不自动搬迁，Steam 关同步正常可写并显示非阻塞 [W113]");
    storeDismissNotice();
    require(!storeStatus().recoveredLog && !storeStatus().syncOff, "非阻塞弱提示 [W113] 可关闭");

    ItemRecord st1 = makeSampleItem(501);
    require(storeAppend(st1) == 1 && storeCanRemove(1) &&
                g_steam.files.count("gdib/vault_1.gsv") == 1 &&
                g_steam.files.count("gdib/vault_1a.wal") == 1 &&
                !fileExists(cacheDir + "\\vault_1.gsv") && !fileExists(cacheDir + "\\items.gsv"),
            "Steam 模式只写 ISteamRemoteStorage，本机缓存目录零 .gsv/.wal 镜像");
    storeShutdown();

    // 重启验证持久化并支持取回
    cacheDir = storeOpenAndLoad(root, GameCloudState::Enabled, items);
    require(items.size() == 1 && items[0].seed == 501 &&
                storeCanRemove(1) && storeRemove(1),
            "Steam 关同步重启读回并支持取回移除");
    storeShutdown();

    // 5.5 Steam 冲突弹窗整体替换全部 6 键（切到另一台电脑的不同 vaultId）→ 零冲突弹窗 + 描述缓存自动重建
    g_steam.reset(steam_cloud::Status::Ready);
    cacheDir = storeOpenAndLoad(root, GameCloudState::Enabled, items);
    require(items.empty() && storeWritable(), "建立 Steam 版本 A");
    ItemRecord a1 = makeSampleItem(111);
    a1.lines = {{7, "版本A神剑"}};
    require(storeAppend(a1) == 1 && storeCheckpointNowForTest() && descUpsert(a1, "stampA"), "提交版本 A 与描述缓存");
    const auto vaultAId = storeVaultId();
    const auto steamFilesA = g_steam.files;
    storeShutdown();

    // 在另一虚拟电脑构造版本 B（完全不同的 vaultId，2 件不同装备）
    g_steam.files.clear();
    cacheDir = storeOpenAndLoad(root, GameCloudState::Enabled, items);
    require(items.empty() && storeWritable(), "建立 Steam 版本 B");
    ItemRecord b1 = makeSampleItem(222);
    ItemRecord b2 = makeSampleItem(333);
    require(storeAppend(b1) == 1 && storeAppend(b2) == 2 && storeCheckpointNowForTest(), "提交版本 B");
    const auto vaultBId = storeVaultId();
    require(vaultBId != vaultAId, "版本 B 拥有独立 vaultId");
    storeShutdown();

    // Steam 启动弹窗切回版本 A → 无感加载 1 件，零弹窗
    g_steam.files = steamFilesA;
    cacheDir = storeOpenAndLoad(root, GameCloudState::Enabled, items);
    require(items.size() == 1 && items[0].seed == 111 &&
                storeWritable() && storeStatus().issue == StoreIssue::None && !storeStatus().recoveredLog && !storeStatus().syncOff,
            "Steam 官方冲突切换版本后无感加载、零弹窗");
    std::string stampOut;
    descFill(items, stampOut);
    require(stampOut == "stampA", "同库版本 A 复用匹配描述缓存");
    storeShutdown();

    // 切回本地模式，确认原先本地 1 件装备丝毫未受影响
    cacheDir = storeOpenAndLoad(root, GameCloudState::Disabled, items);
    require(items.size() == 1 && items[0].seed == 10 && storeWritable(),
            "切回本地模式后原有本地装备完好独立");
    storeShutdown();

    // 5.6 library.lock 占用 → [E207]（本地）/ [E206]（Steam）→ 不触碰目标目录描述库 → 释放锁后 RetryReload 恢复
    {
        const std::string lockDir = workDir + "\\lock_test";
        makeDir(lockDir);
        const std::string targetDescDb = lockDir + "\\items.desc.db";
        HANDLE holder = CreateFileW(toWidePath(lockDir + "\\library.lock").c_str(),
                                    GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(holder != INVALID_HANDLE_VALUE, "占用本地 library.lock");

        // 5.6a 目标目录无 items.desc.db：锁占用打开 + descFill 绝不在无锁状态下新建 items.desc.db
        std::vector<ItemRecord> lockedItems;
        storeOpenAndLoad(lockDir, GameCloudState::Disabled, lockedItems);
        std::string lockedStamp;
        descFill(lockedItems, lockedStamp);
        require(lockedItems.empty() && !storeWritable() && storeStatus().issue == StoreIssue::LocalLocked &&
                    storeStatus().primaryAction == StoreRecoveryAction::RetryReload &&
                    descPath().empty() && !fileExists(targetDescDb),
                "本地锁占用报 [E207] + 清空描述库路径，绝不无锁创建目标目录 items.desc.db");

        descOpen({lockDir + "\\previous.desc.db", 17, true});
        require(storeRunRecovery(StoreRecoveryAction::RetryReload, lockedItems) == StoreRecoveryResult::Failed &&
                    descPath().empty(), "重试仍拿不到库锁时清空旧库路径");

        // 5.6b 目标目录已有旧格式/占坑 items.desc.db：锁占用打开 + descFill 绝不改写其字节
        const std::vector<uint8_t> legacyDescBytes = {'O', 'L', 'D', '_', 'D', 'E', 'S', 'C', '_', 'V', '1'};
        require(writeRawFile(targetDescDb, legacyDescBytes), "放置旧格式测试描述库");
        storeOpenAndLoad(lockDir, GameCloudState::Disabled, lockedItems);
        descFill(lockedItems, lockedStamp);
        std::vector<uint8_t> afterBytes;
        require(readRawFile(targetDescDb, afterBytes) && afterBytes == legacyDescBytes && descPath().empty(),
                "本地锁占用期间绝不覆盖或改写他人目录里的旧格式 items.desc.db");

        CloseHandle(holder);
        std::vector<ItemRecord> rec;
        require(storeRunRecovery(StoreRecoveryAction::RetryReload, rec) == StoreRecoveryResult::RecoveredWritable &&
                    storeWritable() && !descPath().empty(),
                "释放本地锁后 RetryReload 立即恢复可写并重新绑定描述库路径");
        storeShutdown();
    }

    // 5.7 E1/E2：同一账号切到全新空库时，自动清理旧 SQLite 缓存孤儿行，绝不串出幽灵装备
    {
        const std::string descRoot = workDir + "\\empty_desc_prune";
        makeDir(descRoot);
        g_steam.reset(steam_cloud::Status::Ready, 76561198000012345ULL);
        std::vector<ItemRecord> loaded;
        storeOpenAndLoad(descRoot, GameCloudState::Enabled, loaded);
        require(loaded.empty() && storeWritable(), "E1：初始空库");
        ItemRecord n1 = makeSampleItem(101, false);
        ItemRecord n2 = makeSampleItem(102, false);
        n1.lines = {{7, "旧普通剑一"}};
        n2.lines = {{7, "旧普通剑二"}};
        require(storeAppend(n1) == 1 && descUpsert(n1, "s1"), "E1：存入普通件 1");
        require(storeAppend(n2) == 2 && descUpsert(n2, "s1"), "E1：存入普通件 2");
        storeShutdown();

        // 清空 Steam 存档键模拟换到全新空库，保留同账号缓存目录下的 items.desc.db
        g_steam.files.clear();
        storeOpenAndLoad(descRoot, GameCloudState::Enabled, loaded);
        require(loaded.empty() && storeWritable(), "E1：空库干净就绪");
        std::string stampOut;
        descFill(loaded, stampOut);
        DescQueryParams qp;
        qp.hardcore = false;
        DescQueryIdsResult qr;
        require(descQueryIds(qp, qr) && qr.ok && qr.ids.empty() && qr.modeCount == 0,
                "E1：全新空库自动清理旧 SQLite 缓存行（0 幽灵行）");

        // E2：再只存入 1 件专家装备（ID=1），普通模式查询必须仍为 0 件
        ItemRecord hc1 = makeSampleItem(201, true);
        hc1.lines = {{7, "新专家锤"}};
        require(storeAppend(hc1) == 1 && descUpsert(hc1, "s2"), "E2：存入专家装备");
        DescQueryIdsResult qrNormal, qrHc;
        require(descQueryIds(qp, qrNormal) && qrNormal.ok && qrNormal.ids.empty() && qrNormal.modeCount == 0,
                "E2：重用 ID=1 存专家装备后，普通模式查询为 0 件（无残留旧 ID=2）");
        qp.hardcore = true;
        require(descQueryIds(qp, qrHc) && qrHc.ok && qrHc.ids.size() == 1 && qrHc.ids[0] == 1 &&
                    storeCanRemove(1) && !storeCanRemove(2),
                "E2：专家模式精确命中新装备 ID=1");
        storeShutdown();
    }

    // 5.8 并发切换描述库路径（descOpen）与查询/点查线程并发压测
    {
        const std::string cRootA = workDir + "\\conc_a";
        const std::string cRootB = workDir + "\\conc_b";
        makeDir(cRootA);
        makeDir(cRootB);
        auto seedDb = [&](const std::string& dir, uint32_t seed) {
            storeShutdown();
            std::vector<ItemRecord> tmp;
            storeOpenAndLoad(dir, GameCloudState::Disabled, tmp);
            require(storeWritable(), "并发压测建库");
            ItemRecord r = makeSampleItem(seed);
            r.lines = {{7, "并发测试装备" + std::to_string(seed)}};
            require(storeAppend(r) == 1 && descUpsert(r, "st"), "并发压测写缓存");
            storeShutdown();
        };
        seedDb(cRootA, 11);
        seedDb(cRootB, 22);
        const std::string dbA = cRootA + "\\items.desc.db";
        const std::string dbB = cRootB + "\\items.desc.db";
        descOpen({dbA, 0, true});

        std::atomic<bool> stop{false};
        std::thread queryThread([&]() {
            DescQueryParams p;
            while (!stop.load(std::memory_order_relaxed)) {
                DescQueryIdsResult r;
                descQueryIds(p, r);
            }
        });
        std::thread pointThread([&]() {
            std::vector<DescQueryRow> rows;
            std::vector<TextLine> lines;
            while (!stop.load(std::memory_order_relaxed)) {
                descFetchRows({1}, rows);
                descLoadLines(1, lines);
            }
        });
        for (int i = 0; i < 80; ++i) {
            descOpen({(i % 2 == 0) ? dbA : dbB, 0, true});
        }
        stop.store(true, std::memory_order_relaxed);
        queryThread.join();
        pointThread.join();
        descCloseQueryConn();
        std::vector<TextLine> finalLines;
        require(descPath() == dbB && descLoadLines(1, finalLines) && finalLines.size() == 1 &&
                    finalLines.front().text == "并发测试装备22", "并发切库后只返回最后一个库的详情");
        storeShutdown();
    }
    printf("  PASS\n");
}

// ---------------------------------------------------------------- 测试组 6：IAGD 批量导入（含空库断点与去重）

void testIagdImport(const std::string& workDir) {
    printf("[6] IAGD 批量导入（指纹去重、>600 直写对槽、空库断点容错与两端统一）...\n");

    // 6.1 准备 650 件含重复指纹的导入包（100% 超过 600 阈值，验证单文件直写对槽且 WAL=0）
    std::vector<ItemRecord> batch;
    batch.reserve(650);
    for (int i = 0; i < 650; ++i) {
        char h[33] = {};
        snprintf(h, sizeof(h), "IAGDFINGERPRINT%017d", i);
        batch.push_back(makeSampleItem(static_cast<uint32_t>(5000 + i), (i % 4) == 0, "imp", h));
    }
    const auto pkgBytes = buildIagdImportPackage(batch);

    // 6.2 全新空库首次导入：第 1 步（vault_1.gsv）失败 → 报 [E611]、0 发布、保留文件待重试；
    //     第 2 步（冗余槽）失败 → 导入仍成功且重启不进 [E308]；绝不写旧键 items.gsv 标记
    {
        const std::string impRoot = workDir + "\\iagd_mem";
        makeDir(impRoot);
        makeDir(impRoot + "\\import");
        require(writeRawFile(impRoot + "\\import\\iagd.wal", pkgBytes), "写入导入包");

        MemoryStore store;
        store.failWrites.insert("vault_1.gsv");
        VaultEngine eng;
        auto items = reloadMemoryEngine(eng, store, impRoot, true);
        require(items.empty() && eng.status().imported.issue == StoreIssue::ImportWrite &&
                    fileExists(impRoot + "\\import\\iagd.mem.wal") && !store.kv.count("items.gsv"),
                "空库首导入写 vault_1.gsv 失败：不发布、报 [E611]、保留认领包待重试");

        // 解除 vault_1.gsv 故障，注入冗余槽 vault_2.gsv 失败
        store.clearFaults();
        store.failWrites.insert("vault_2.gsv");
        items = reloadMemoryEngine(eng, store, impRoot, true);
        require(items.size() == 650 && eng.writable() && eng.walRecordCount() == 0 &&
                    !fileExists(impRoot + "\\import\\iagd.mem.wal") && !store.kv.count("items.gsv"),
                "空库首导入 vault_1.gsv 成功即提交（650 件 WAL=0、清理导入包、绝不写旧键 v3 标记）");

        store.clearFaults();
        items = reloadMemoryEngine(eng, store, impRoot, true);
        require(items.size() == 650 && eng.writable(), "冗余槽缺失状态下重启仍干净加载 650 件，绝不进 [E308]");

        // 再次导入相同包：全部 650 件按指纹抵扣跳过，0 重复
        require(writeRawFile(impRoot + "\\import\\iagd.wal", pkgBytes), "重投相同导入包");
        items = reloadMemoryEngine(eng, store, impRoot, true);
        require(items.size() == 650 && containsStr(messages::importText(eng.status()), "未重复添加"),
                "重复 IAGD 导入包 100% 幂等去重");

        // B2：非原子后端首导入写出 20B 残片后，[E611] 提示不绝对承诺自动重试，重开保持 [E308]+[E603] 且导入包保留
        const std::string tornRoot = workDir + "\\iagd_torn";
        makeDir(tornRoot);
        makeDir(tornRoot + "\\import");
        std::vector<ItemRecord> oneBatch(batch.begin(), batch.begin() + 1);
        require(writeRawFile(tornRoot + "\\import\\iagd.wal", buildIagdImportPackage(oneBatch)), "写入残片测试导入包");
        store = {};
        store.failOnWriteIndex = 1;
        store.tornOnFail = true;
        items = reloadMemoryEngine(eng, store, tornRoot, true);
        require(items.empty() && eng.status().imported.issue == StoreIssue::ImportWrite &&
                    containsStr(messages::importText(eng.status()), "确认装备库可写后"),
                "B2：首次导入写失败返回修正后的 [E611]");
        store.clearFaults();
        items = reloadMemoryEngine(eng, store, tornRoot, true);
        require(items.empty() && !eng.writable() && eng.status().issue == StoreIssue::BrokenVault &&
                    eng.status().imported.issue == StoreIssue::ImportBlocked &&
                    fileExists(tornRoot + "\\import\\iagd.mem.wal"),
                "B2：来源不明的残片主档仍受 [E308] 保护且导入包完整保留");
    }

    // 6.3 Steam 关同步状态下同样正常完成 IAGD 导入（通过 importTag=<SteamID> 定向认领）
    {
        const std::string impRoot = workDir + "\\iagd_steam";
        makeDir(impRoot);
        makeDir(impRoot + "\\import");
        std::vector<ItemRecord> smallBatch(batch.begin(), batch.begin() + 5);
        require(writeRawFile(impRoot + "\\import\\iagd.wal", buildIagdImportPackage(smallBatch)),
                "写入 Steam 端导入包");
        g_steam.reset(steam_cloud::Status::Disabled, 76561198000099999ULL);
        std::vector<ItemRecord> items;
        const std::string cacheDir = storeOpenAndLoad(impRoot, GameCloudState::Enabled, items);
        require(items.size() == 5 && storeWritable() &&
                    storeStatus().imported.added == 5 && storeStatus().imported.completed &&
                    containsStr(messages::importText(storeStatus()), "Steam 云库导入完成") &&
                    !fileExists(cacheDir + "\\vault_1.gsv") &&
                    !fileExists(impRoot + "\\import\\iagd.wal") &&
                    !fileExists(impRoot + "\\import\\iagd.76561198000099999.wal"),
                "Steam 关同步状态下 IAGD 导入照常成功、缓存目录零主档且自动清理认领文件");
        storeShutdown();
    }
    printf("  PASS\n");
}

// ---------------------------------------------------------------- 测试组 7：LocalFsBackend 与 SteamRemoteBackend 参数化 100% 等价验收

void runEquivalenceScenario(const std::string& root, GameCloudState cloudState, const char* tag) {
    makeDir(root);
    if (cloudState == GameCloudState::Enabled) g_steam.reset(steam_cloud::Status::Ready);
    else g_steam.reset(steam_cloud::Status::Unavailable);

    auto readBackendKey = [&](const char* key, std::vector<uint8_t>& out) -> bool {
        if (cloudState == GameCloudState::Enabled) {
            auto it = g_steam.files.find(std::string("gdib/") + key);
            if (it == g_steam.files.end()) return false;
            out = it->second;
            return true;
        }
        return readRawFile(root + "\\" + key, out);
    };
    auto writeBackendKey = [&](const char* key, const std::vector<uint8_t>& bytes) {
        if (cloudState == GameCloudState::Enabled) {
            g_steam.files[std::string("gdib/") + key] = bytes;
        } else {
            require(writeRawFile(root + "\\" + key, bytes), "写本地槽文件");
        }
    };
    auto deleteBackendKey = [&](const char* key) {
        if (cloudState == GameCloudState::Enabled) {
            g_steam.files.erase(std::string("gdib/") + key);
        } else {
            removeDiskFile(root + "\\" + key);
        }
    };

    auto openAndLoad = [&](std::vector<ItemRecord>& items) {
        storeShutdown();
        storeOpenAndLoad(root, cloudState, items);
    };

    // 1) 空库写入 605 件触发自动切代，再删 5 件，重启验证 600 件
    std::vector<ItemRecord> items;
    openAndLoad(items);
    require(items.empty() && storeWritable(), tag);
    for (uint32_t i = 1; i <= 605; ++i) {
        ItemRecord r = makeSampleItem(i);
        require(storeAppend(r) == i, tag);
    }
    for (uint32_t i = 1; i <= 5; ++i) require(storeRemove(i), tag);
    openAndLoad(items);
    require(items.size() == 600 && storeWritable() && !storeStatus().recoveredLog && !storeStatus().syncOff, tag);

    // 2) 损坏活跃主档（Set1 vault_2.gsv）→ Step 4 无损自愈重建
    deleteBackendKey("vault_2.gsv");
    openAndLoad(items);
    std::vector<uint8_t> healed;
    require(items.size() == 600 && storeWritable() && !storeStatus().recoveredLog && !storeStatus().syncOff &&
                readBackendKey("vault_2.gsv", healed) && parseGsv2Strict(healed).kind == Gsv2Kind::Valid,
            tag);

    // 3) 活跃双 WAL 同截断 → [W114] 且保持可写
    std::vector<uint8_t> wA, wB;
    require(readBackendKey("vault_2a.wal", wA) && readBackendKey("vault_2b.wal", wB), tag);
    wA.resize(wA.size() - 4);
    wB.resize(wB.size() - 4);
    writeBackendKey("vault_2a.wal", wA);
    writeBackendKey("vault_2b.wal", wB);
    openAndLoad(items);
    require(storeWritable() && storeStatus().recoveredLog && items.size() >= 600, tag);

    // 4) 双 GSV 同毁 → [E308] → ResetEmptyVault 恢复可写且重启干净
    writeBackendKey("vault_1.gsv", {1, 2, 3});
    writeBackendKey("vault_2.gsv", {4, 5, 6});
    deleteBackendKey("vault_1a.wal");
    deleteBackendKey("vault_1b.wal");
    openAndLoad(items);
    require(!storeWritable() && storeStatus().issue == StoreIssue::BrokenVault &&
                storeStatus().secondaryAction == StoreRecoveryAction::ResetEmptyVault,
            tag);
    std::vector<ItemRecord> resetItems;
    require(storeRunRecovery(StoreRecoveryAction::ResetEmptyVault, resetItems) ==
                    StoreRecoveryResult::RecoveredWritable &&
                storeWritable() && resetItems.empty(),
            tag);
    openAndLoad(items);
    require(storeWritable() && items.empty() && storeStatus().issue == StoreIssue::None, tag);
    storeShutdown();
}

void testLocalAtomicReplaceFailure(const std::string& workDir) {
    printf("[8] 本地 .tmp + MoveFileExW 原子替换失败不污染目标槽验证...\n");
    const std::string dir = workDir + "\\local_atomic_fail";
    makeDir(dir);
    storeShutdown();
    std::vector<ItemRecord> items;
    storeOpenAndLoad(dir, GameCloudState::Disabled, items);
    require(items.empty() && storeWritable(), "初始空库");

    // 1) 稳态新增：先存入 1 件（写 vault_1a.wal），再独占锁死 vault_1b.wal 让第 2 件的 MoveFileExW 失败
    ItemRecord r1 = makeSampleItem(1);
    require(storeAppend(r1) == 1, "首件入库成功");
    HANDLE lockWalB = CreateFileW(toWidePath(dir + "\\vault_1b.wal").c_str(),
                                  GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(lockWalB != INVALID_HANDLE_VALUE, "独占锁定目标槽 vault_1b.wal");
    ItemRecord r2 = makeSampleItem(2);
    require(storeAppend(r2) == 0 && !fileExists(dir + "\\vault_1b.wal.tmp"),
            "目标槽被锁导致替换失败时返回 0 并自动清理 .tmp");
    CloseHandle(lockWalB);
    storeShutdown();
    storeOpenAndLoad(dir, GameCloudState::Disabled, items);
    require(items.size() == 1 && items[0].seed == 1 && storeWritable(),
            "替换失败后重启与内存 100% 一致（仍为 1 件，零幽灵件）");

    // 2) 切代替换失败：存满 500 件后锁定 vault_2.gsv 使切代 MoveFileExW 失败，再存第 501 件并重启核对 501 件全在
    for (uint32_t i = 2; i <= 500; ++i) {
        ItemRecord r = makeSampleItem(i);
        require(storeAppend(r) == i, "存满 500 件");
    }
    HANDLE lockGsv2 = CreateFileW(toWidePath(dir + "\\vault_2.gsv").c_str(),
                                  GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(lockGsv2 != INVALID_HANDLE_VALUE, "独占锁定切代目标 vault_2.gsv");
    require(!storeCheckpointIfNeeded() && !fileExists(dir + "\\vault_2.gsv.tmp"),
            "切代替换失败返回 false 并清理 .tmp，不发布更高代主档");
    ItemRecord r501 = makeSampleItem(501);
    require(storeAppend(r501) == 501, "切代失败后继续写入第 501 件成功");
    CloseHandle(lockGsv2);
    storeShutdown();
    storeOpenAndLoad(dir, GameCloudState::Disabled, items);
    require(items.size() == 501 && globalVaultEngine().nextId() == 502 && storeWritable(),
            "切代替换失败后重开保留全部 501 件且 nextId=502");
    storeShutdown();
    printf("  PASS\n");
}

void testLocalSteamEquivalence(const std::string& workDir) {
    printf("[7] 参数化双端等价验收（LocalFsBackend 真实磁盘 vs SteamRemoteBackend）...\n");
    runEquivalenceScenario(workDir + "\\eq_local", GameCloudState::Disabled, "LocalFsBackend 等价用例");
    runEquivalenceScenario(workDir + "\\eq_steam", GameCloudState::Enabled, "SteamRemoteBackend 等价用例");
    printf("  PASS\n");
}

}  // namespace

int main(int argc, char** argv) {
    const std::string root = (argc >= 2) ? std::string(argv[1]) : ".";
    const std::string work = root + "\\store-v3-" + std::to_string(GetCurrentProcessId());
    makeDir(work);

    testStoreMessages();
    testBasicAndPingPong();
    testCheckpointAndMultiGen();
    testFaultsSelfHealAndRecovery();
    testLegacyUpgradeAndAll64Combos();
    testSteamIsolationAndModes(work);
    testIagdImport(work);
    testLocalSteamEquivalence(work);
    testLocalAtomicReplaceFailure(work);

    storeShutdown();
    printf("双槽存储引擎（2 GSV + 4 WAL）离线测试全部通过（共 %d 项断言）\n", g_checks);
    return 0;
}
