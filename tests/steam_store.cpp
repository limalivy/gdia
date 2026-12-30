#include "core/store_port.h"
#include "platform/log.h"
#include "platform/steam_cloud.h"
#include "platform/store_control.h"
#include "platform/win_utf8.h"

#include <windows.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <unordered_map>
#include <vector>

namespace {

using gdia::steam_cloud::Status;
Status steamStatus = Status::Ready;
uint64_t steamAccount = 100000001ULL;  // 测试用虚拟账号 ID（非真实 SteamID）
int connects = 0;
int writes = 0;
int mainWrites = 0;
int walWrites = 0;
int batchDepth = 0;
int unmatchedEndBatch = 0;
bool readFails = false;
bool readWalFails = false;
bool writeFails = false;
bool writeMainFails = false;
bool writeWalFails = false;
bool failWalResetOnce = false;
bool failBatchBegin = false;
bool failBatchEnd = false;
bool shrinkFails = false;
bool steamEnabled = true;
bool quiet = false;
std::string steamCloudDiskDir;   // 非空时按完整键映射到磁盘文件，供双二进制真实 v1 交叉测试共用
std::set<std::string> failReadKeys;
std::set<std::string> failWriteKeys;
std::vector<std::string> steamWriteLog;
std::map<std::string, std::vector<uint8_t>> steamCloudMap = {
    {gdia::steam_cloud::kMainFile, {}},
    {gdia::steam_cloud::kWalFile, {}},
    {gdia::steam_cloud::kMigrationMetaFile, {}},
    {gdia::steam_cloud::kLegacyMainFile, {}},
    {gdia::steam_cloud::kLegacyWalFile, {}},
};
std::unordered_map<std::string, int64_t> steamCloudTimestamps;
std::vector<uint8_t>& steamFile = steamCloudMap[gdia::steam_cloud::kMainFile];
std::vector<uint8_t>& steamWalFile = steamCloudMap[gdia::steam_cloud::kWalFile];
std::vector<uint8_t>& steamMigrationMeta = steamCloudMap[gdia::steam_cloud::kMigrationMetaFile];

bool isRescueActive() {
    const auto rep = gdia::storeConflictReport();
    return rep.active && rep.kind == gdia::StoreConflictKind::DamagedRescue;
}

bool isWalConflictActive() {
    const auto rep = gdia::storeConflictReport();
    return rep.active &&
           (rep.kind == gdia::StoreConflictKind::WalMismatch ||
            rep.kind == gdia::StoreConflictKind::WalNewerThanMain);
}
std::vector<uint8_t>& steamLegacyMain = steamCloudMap[gdia::steam_cloud::kLegacyMainFile];
std::vector<uint8_t>& steamLegacyWal = steamCloudMap[gdia::steam_cloud::kLegacyWalFile];

void clearAllSteamCloudKeys() {
    for (auto& kv : steamCloudMap) kv.second.clear();
    failReadKeys.clear();
    failWriteKeys.clear();
    failBatchEnd = false;
    steamWriteLog.clear();
}

bool isKnownSteamKey(const char* name) {
    return name && steamCloudMap.find(name) != steamCloudMap.end();
}

std::string diskPathForSteamKey(const char* name) {
    std::string safe = name;
    for (char& ch : safe) {
        if (ch == '/' || ch == '\\') ch = '_';
    }
    return steamCloudDiskDir + "\\" + safe;
}

const uint8_t kGsv2HeaderMagic[8] = {0x89, 'G', 'D', 'S', 'V', 0x00, 0x0D, 0x0A};
const uint8_t kGsv2FooterMagic[8] = {0x89, 'G', 'D', 'E', 'N', 'D', 0x0D, 0x0A};
const uint8_t kFrameSync[4] = {0x89, 'G', 'I', 0x0A};

void require(bool condition, const char* message) {
    if (condition) return;
    fprintf(stderr, "Steam/GSV2 装备库测试失败：%s\n", message);
    std::exit(1);
}

void createDir(const std::string& path) {
    require(CreateDirectoryA(path.c_str(), nullptr), "创建测试目录");
}

bool exists(const std::string& path) {
    return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::vector<uint8_t> fileBytes(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.good(), "读取测试文件");
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void writeRawFile(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    require(file.good(), "写入测试文件");
    if (!bytes.empty()) file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.flush();
    require(file.good(), "刷盘测试文件");
}

uint32_t testCrc32(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    }
    return c ^ 0xFFFFFFFFu;
}

void putU32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
}

void putU64(std::vector<uint8_t>& v, uint64_t x) {
    putU32(v, static_cast<uint32_t>(x & 0xFFFFFFFFu));
    putU32(v, static_cast<uint32_t>(x >> 32));
}

void putV1Str(std::vector<uint8_t>& v, const std::string& s) {
    v.push_back(static_cast<uint8_t>(s.size()));
    v.insert(v.end(), s.begin(), s.end());
}

std::vector<uint8_t> encodeV1ItemPayload(const gdia::ItemRecord& r) {
    std::vector<uint8_t> v;
    putU32(v, r.id);
    putU32(v, (r.rawFlags & ~1u) | (r.hardcore ? 1u : 0u));
    putU32(v, r.seed);
    putU32(v, r.seedRerolls);
    putU32(v, r.affixRerolls);
    putU32(v, r.relicSeed);
    putU32(v, r.enchantmentSeed);
    putU32(v, r.enchantmentLevel);
    putU32(v, r.var1);
    putU32(v, r.stackSize);
    putU32(v, r.materiaCombines);
    putU32(v, r.prefixRarity);
    putU64(v, r.timeMs);
    putU32(v, r.reserved0);
    putU32(v, r.reserved1);
    for (const std::string* s : {&r.baseRecord, &r.prefixRecord, &r.suffixRecord, &r.modifierRecord,
                                 &r.materiaRecord, &r.relicBonus, &r.enchantmentRecord,
                                 &r.transmuteRecord, &r.ascendant1, &r.ascendant2, &r.mod, &r.cloudId}) {
        putV1Str(v, *s);
    }
    return v;
}

std::vector<uint8_t> makeV1Slot(uint32_t state, const std::vector<uint8_t>& payload, uint32_t* crcOut = nullptr) {
    std::vector<uint8_t> blk(2048, 0);
    memcpy(&blk[0], &state, 4);
    const uint32_t len = static_cast<uint32_t>(payload.size());
    memcpy(&blk[4], &len, 4);
    if (len) memcpy(&blk[12], payload.data(), len);
    const uint32_t crc = testCrc32(blk.data(), blk.size());
    memcpy(&blk[8], &crc, 4);
    if (crcOut) *crcOut = crc;
    return blk;
}

std::vector<uint8_t> makeV1MainFile(const std::vector<gdia::ItemRecord>& items, uint32_t nextId,
                                    uint64_t createTimeMs, std::vector<uint32_t>* slotCrcsOut = nullptr) {
    std::vector<uint8_t> out(64, 0);
    memcpy(out.data(), "GDIASV01", 8);
    const uint32_t ver = 1, blkSize = 2048, slots = static_cast<uint32_t>(items.size());
    memcpy(out.data() + 8, &ver, 4);
    memcpy(out.data() + 12, &blkSize, 4);
    memcpy(out.data() + 16, &slots, 4);
    const uint32_t hcrc = testCrc32(out.data(), 20);
    memcpy(out.data() + 20, &hcrc, 4);
    memcpy(out.data() + 24, &createTimeMs, 8);
    memcpy(out.data() + 32, &nextId, 4);
    for (const auto& it : items) {
        uint32_t scrc = 0;
        const auto blk = makeV1Slot(1, encodeV1ItemPayload(it), &scrc);
        if (slotCrcsOut) slotCrcsOut->push_back(scrc);
        out.insert(out.end(), blk.begin(), blk.end());
    }
    return out;
}

std::vector<uint8_t> makeV1WalHeader(uint64_t baseCreateMs, uint32_t baseCrc, uint32_t baseSlots, uint32_t baseNextId) {
    std::vector<uint8_t> h(64, 0);
    memcpy(h.data(), "GDIAWH01", 8);
    const uint32_t ver = 1;
    memcpy(h.data() + 8, &ver, 4);
    memcpy(h.data() + 16, &baseCreateMs, 8);
    memcpy(h.data() + 24, &baseCrc, 4);
    memcpy(h.data() + 28, &baseSlots, 4);
    memcpy(h.data() + 32, &baseNextId, 4);
    const uint32_t crc = testCrc32(h.data(), 64);
    memcpy(h.data() + 12, &crc, 4);
    return h;
}

void appendV1WalRecord(std::vector<uint8_t>& wal, uint32_t seq, uint8_t op, uint32_t itemId,
                       const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> hdr(28, 0);
    memcpy(hdr.data(), "GDIAWR01", 8);
    memcpy(hdr.data() + 8, &seq, 4);
    hdr[12] = op;
    hdr[13] = 0;
    const uint16_t len = static_cast<uint16_t>(payload.size());
    memcpy(hdr.data() + 14, &len, 2);
    memcpy(hdr.data() + 16, &itemId, 4);
    const uint32_t hcrc = testCrc32(hdr.data(), 20);
    const uint32_t pcrc = payload.empty() ? 0u : testCrc32(payload.data(), payload.size());
    memcpy(hdr.data() + 20, &hcrc, 4);
    memcpy(hdr.data() + 24, &pcrc, 4);
    wal.insert(wal.end(), hdr.begin(), hdr.end());
    wal.insert(wal.end(), payload.begin(), payload.end());
}

gdia::ItemRecord item(const char* record, uint32_t seed = 100) {
    gdia::ItemRecord r;
    r.baseRecord = record;
    r.seed = seed;
    r.stackSize = 1;
    return r;
}

bool openStore(const std::string& root, bool gameCloud, std::vector<gdia::ItemRecord>& items,
               const std::string& legacyRoot = {}) {
    const auto dir = gdia::prepareStore(
        root, gameCloud ? gdia::GameCloudState::Enabled : gdia::GameCloudState::Disabled, legacyRoot);
    const bool opened = gdia::storeInit(dir);
    gdia::storeLoadAll(items);
    return opened;
}

bool openStoreState(const std::string& root, gdia::GameCloudState state, std::vector<gdia::ItemRecord>& items,
                    const std::string& legacyRoot = {}) {
    const auto dir = gdia::prepareStore(root, state, legacyRoot);
    const bool opened = gdia::storeInit(dir);
    gdia::storeLoadAll(items);
    return opened;
}

size_t fileSize(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    require(GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data), "读取测试文件大小");
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

int descRows(const std::string& path) {
    sqlite3* db = nullptr;
    require(sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK, "读取测试描述库");
    sqlite3_stmt* st = nullptr;
    require(sqlite3_prepare_v2(db, "SELECT count(*) FROM item_desc", -1, &st, nullptr) == SQLITE_OK &&
                sqlite3_step(st) == SQLITE_ROW,
            "统计测试描述行");
    const int rows = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    sqlite3_close(db);
    return rows;
}

size_t findWalRecordOffset(const std::vector<uint8_t>& wal, int targetIndex) {
    int seen = 0;
    for (size_t i = 64; i + 8 <= wal.size(); ++i) {
        if (memcmp(wal.data() + i, "GDIAWR02", 8) == 0) {
            if (seen == targetIndex) return i;
            ++seen;
        }
    }
    require(false, "未找到预期 WAL v2 记录偏移");
    return 0;
}

size_t findGsv2FrameOffset(const std::vector<uint8_t>& mainBytes, int targetIndex) {
    int seen = 0;
    size_t pos = 64;
    const size_t end = mainBytes.size() >= 64 ? mainBytes.size() - 64 : 0;
    while (pos + 20 <= end) {
        if (memcmp(mainBytes.data() + pos, kFrameSync, 4) != 0) break;
        uint16_t payLen = 0;
        memcpy(&payLen, mainBytes.data() + pos + 6, 2);
        if (seen == targetIndex) return pos;
        ++seen;
        pos += 20u + payLen;
    }
    require(false, "未找到预期 GSV2 帧偏移");
    return 0;
}

bool isGsv2Bytes(const std::vector<uint8_t>& b) {
    if (b.size() < 128) return false;
    uint16_t hv = 0, fv = 0;
    memcpy(&hv, b.data() + 8, 2);
    memcpy(&fv, b.data() + b.size() - 64 + 8, 2);
    return memcmp(b.data(), kGsv2HeaderMagic, 8) == 0 && hv == 2 &&
           memcmp(b.data() + b.size() - 64, kGsv2FooterMagic, 8) == 0 && fv == 2;
}

void testLongWalAndIagd(const std::string& dir, bool cloud, const std::vector<uint8_t>& packet) {
    createDir(dir);
    createDir(dir + "\\import");
    const auto source = dir + "\\import\\iagd.wal";
    const auto pending = dir + "\\import\\iagd." + (cloud ? std::to_string(steamAccount) : "local") + ".wal";
    clearAllSteamCloudKeys();
    std::vector<gdia::ItemRecord> items;
    require(openStore(dir, cloud, items) && items.empty(), "准备旧阈值测试库");
    auto original = item("records/items/test/old.dbr", 42);
    require(gdia::storeAppend(original) == 1 && gdia::storeAppend(original) == 2 && gdia::storeRemove(2),
            "生成旧库存的新增和删除帧");
    const auto path = gdia::walPath();
    const auto initial = fileBytes(path);
    const auto add = [](std::vector<uint8_t>& wal, const std::vector<uint8_t>& frame, uint32_t seq, uint32_t id) {
        const auto off = wal.size();
        wal.insert(wal.end(), frame.begin(), frame.end());
        memcpy(wal.data() + off + 8, &seq, 4);
        memcpy(wal.data() + off + 16, &id, 4);
        const auto crc = testCrc32(wal.data() + off, 20);
        memcpy(wal.data() + off + 20, &crc, 4);
    };

    // 模拟升级前 510 条业务记录（超过 500 软阈值），保留已有 WAL 前缀，且最大历史 ID 已删除。
    auto oldWal = initial;
    const std::vector<uint8_t> oldAdd(initial.begin() + 64, initial.begin() + findWalRecordOffset(initial, 1));
    const std::vector<uint8_t> oldRemove(initial.begin() + findWalRecordOffset(initial, 2), initial.end());
    for (uint32_t id = 3; id <= 508; ++id) add(oldWal, oldAdd, id + 1, id);
    add(oldWal, oldRemove, 510, 508);
    gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
    if (cloud) steamWalFile = oldWal;
    else writeRawFile(path, oldWal);

    // 同一次启动还有 1001 件待导入。先让旧日志合并失败，验证未丢历史且没有提前消费导入包。
    auto large = packet;
    const std::vector<uint8_t> imported(packet.begin() + 64, packet.begin() + findWalRecordOffset(packet, 1));
    const uint32_t count = 1001;
    for (uint32_t i = 3; i <= count; ++i) add(large, imported, i, i);
    std::fill(large.begin() + 12, large.begin() + 16, 0);
    memcpy(large.data() + 48, &count, 4);
    const auto crc = testCrc32(large.data(), 64);
    memcpy(large.data() + 12, &crc, 4);
    writeRawFile(source, large);
    HANDLE lock = INVALID_HANDLE_VALUE;
    if (cloud) writeMainFails = true;
    else {
        lock = CreateFileA((dir + "\\items.gsv").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(lock != INVALID_HANDLE_VALUE, "阻止旧日志合并替换主库");
    }
    require(openStore(dir, cloud, items) && items.size() == 506 && gdia::storeWalRecordCount() == 510 &&
                gdia::storeNeedsCheckpoint() && fileBytes(pending) == large, "合并失败保留旧 WAL 和整批 IAGD");
    if (cloud) writeMainFails = false;
    else CloseHandle(lock);
    require(openStore(dir, cloud, items) && gdia::storeWritable() && items.size() == 1507 &&
                gdia::storeWalRecordCount() == 0 && fileSize(path) == 64 && !exists(pending),
            "重启先完整合并旧 WAL，再整批导入并合并超过硬阈值的 IAGD");
    for (size_t i = 0; i < items.size(); ++i) {
        const auto expected = i == 0 ? 1 : (i < 506 ? i + 2 : i + 3);
        require(items[i].id == expected && items[i].hardcore == (i >= 506), "保留删除历史并从 ID 509 开始导入");
    }
    const auto main = fileBytes(gdia::storePath());
    writeRawFile(source, large);
    require(openStore(dir, cloud, items) && items.size() == 1507 && !exists(pending) &&
                fileBytes(gdia::storePath()) == main && fileSize(path) == 64,
            "重复投递大批量 IAGD 不重复入库");
}

void testIagdInbox(const std::string& dir, bool cloud) {
    const auto checkNotice = [](const char* expected) {
        const auto& message = gdia::storeImportMessage();
        require(message.find(expected) != std::string::npos, "显示导入结果或处理建议");
        for (const char* term : {"IAGD", "GDIB", "WAL", "import", ".wal", " ID ", "MiB"})
            require(message.find(term) == std::string::npos, "导入提示不显示来源名称或内部格式");
    };
    createDir(dir);
    createDir(dir + "\\import");
    const auto source = dir + "\\import\\iagd.wal";
    const auto pending = dir + "\\import\\iagd." + (cloud ? std::to_string(steamAccount) : "local") + ".wal";
    std::vector<gdia::ItemRecord> items;
    // 用合成的 IAGD TLV 和两件相同装备构造导入包，包内序号与正式库已有 ID 重叠。
    const auto fixture = dir + "\\fixture";
    createDir(fixture);
    require(openStore(fixture, false, items), "生成 IAGD 测试帧");
    auto equip = item("records/items/test/iagd.dbr", 17);
    equip.hardcore = true;
    equip.unknownExt = {196, 142, 133, 202, 4, 36};
    equip.unknownExt.resize(42, 7);
    require(gdia::storeAppend(equip) == 1 && gdia::storeAppend(equip) == 2, "准备两件同指纹装备");
    auto packet = fileBytes(gdia::walPath());
    std::fill(packet.begin() + 12, packet.begin() + 64, 0);
    packet[48] = 2;
    memcpy(packet.data() + 56, "IAGDIMP1", 8);
    const auto crc = testCrc32(packet.data(), 64);
    memcpy(packet.data() + 12, &crc, 4);

    require(openStore(dir, cloud, items) && items.empty(), "准备导入目标");
    require(gdia::storeImportMessage().empty(), "没有任务时不显示导入提示");
    auto original = item("records/items/test/original.dbr");
    require(gdia::storeAppend(original) == 1 && gdia::storeAppend(original) == 2 &&
                gdia::storeRemove(2), "保留既有新增和删除历史");
    const auto before = fileBytes(gdia::walPath());
    writeRawFile(source, packet);
    require(gdia::storeLoadAll(items) == 1 && exists(source), "会话中重读不消费新文件");
    if (cloud) {
        steamStatus = Status::Disabled;
        require(openStore(dir, true, items) && !gdia::storeWritable() && items.size() == 1 &&
                    exists(pending), "只读云库保留待导入文件");
        checkNotice("导入暂缓");
        steamStatus = Status::Ready;
        require(openStore(dir, false, items) && items.empty() && exists(pending), "切换本地不误导入");
        require(gdia::storeImportMessage().empty(), "切换装备库后不残留上一次的提示");
        ++steamAccount;
        require(openStore(dir, true, items) && items.size() == 1 && exists(pending), "其他账号不能消费待导入文件");
        --steamAccount;
        writeWalFails = true;
        require(openStore(dir, true, items) && items.size() == 1 && steamWalFile == before &&
                    exists(pending), "Steam 批次提交失败不发布新增装备");
        checkNotice("重启游戏后会自动重试");
        writeWalFails = false;
    } else {
        // 遗留 return.pending 不再阻塞本地导入（仅靠文件锁定验证原子替换失败保留整批）
        writeRawFile(dir + "\\return.pending", {1});
        HANDLE lock = CreateFileA(gdia::walPath().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(lock != INVALID_HANDLE_VALUE && openStore(dir, false, items) && items.size() == 1 &&
                    fileBytes(gdia::walPath()) == before && exists(pending), "本地原子替换失败时保留整批");
        CloseHandle(lock);
    }

    const int writesBefore = walWrites;
    require(openStore(dir, cloud, items) && items.size() == 3 && items[0].id == 1 &&
                items[0].baseRecord == original.baseRecord && items[1].id == 3 && items[2].id == 4 &&
                items[1].hardcore && items[2].unknownExt == equip.unknownExt && !exists(pending) &&
                !exists(source), "重试由正式库分配新 ID，保留已有装备和专家堆叠");
    checkNotice(cloud ? "云端装备库导入完成" : "本地装备库导入完成");
    checkNotice("新增 2 件");
    require((gdia::storeImportMessage().find("等待 Steam 同步") != std::string::npos) == cloud,
            "仅云端导入后提醒同步");
    const auto after = fileBytes(gdia::walPath());
    require(after.size() > before.size() && std::equal(before.begin(), before.end(), after.begin()) &&
                (!cloud || (walWrites == writesBefore + 1 && steamWalFile == after)), "一次提交整批新增并保持 WAL 前缀");
    writeRawFile(pending, packet);
    require(openStore(dir, cloud, items) && items.size() == 3 && !exists(pending) &&
                fileBytes(gdia::walPath()) == after, "模拟已提交但未清理，重启只清理重复任务");
    checkNotice("未重复添加");
    require(gdia::storeRemove(3) && gdia::storeCheckpointNow(), "删除一件并合并");
    writeRawFile(source, packet);
    require(openStore(dir, cloud, items) && items.size() == 3 && items.back().id == 5,
            "合并后按数量只补缺少的一件");
    checkNotice("新增 1 件，跳过已有装备 1 件");
    auto broken = packet;
    broken.pop_back();
    writeRawFile(source, broken);
    require(openStore(dir, cloud, items) && items.size() == 3 && fileBytes(pending) == broken,
            "截断的导入包整批拒绝");
    checkNotice("文件损坏或版本不兼容");
    broken = packet;
    broken.resize(64);
    appendV1WalRecord(broken, 1, 2, 1, {});
    broken[71] = '2';
    const auto headerCrc = testCrc32(broken.data() + 64, 20);
    memcpy(broken.data() + 84, &headerCrc, 4);
    writeRawFile(pending, broken);
    require(openStore(dir, cloud, items) && items.size() == 3 && items.front().id == 1 &&
                exists(pending) && gdia::storeWritable(), "导入包不能删除装备，正式库存仍可写");
    testLongWalAndIagd(dir + "\\long", cloud, packet);
}

void testStoreChurn(const std::string& root, bool cloud) {
    constexpr size_t emptyGsv2Size = 128;
    constexpr uint32_t cycles = 96;
    createDir(root);
    clearAllSteamCloudKeys();
    std::vector<gdia::ItemRecord> items;
    require(openStore(root, cloud, items) && items.empty(), "打开循环测试库");
    const auto store = gdia::storePath();
    const auto wal = gdia::walPath();
    const auto desc = gdia::descPath();
    auto gear = item("records/items/gearweapons/swords1h/a12_sword001.dbr", 1234);
    for (int i = 0; i < 12; ++i) gear.lines.push_back({0, std::string(512, 'a' + i)});
    for (uint32_t id = 1; id <= 36; ++id) {
        require(gdia::storeAppend(gear) == id && gdia::descUpsert(gear, "test"), "批量入库");
    }
    require(gdia::storeCheckpointNow() && gdia::storeWalRecordCount() == 0, "合并建立 GSV2 主库");
    const size_t peak = fileSize(store);
    const size_t descPeak = fileSize(desc);
    require(isGsv2Bytes(fileBytes(store)) && peak < 4096, "36 件装备的 GSV2 主库高度紧凑（< 4 KiB，旧版为 74 KiB）");

    const auto remove = [](uint32_t id) {
        require(gdia::storeCanRemove(id) && gdia::storeRemove(id) && gdia::descDelete(id), "测试取回");
    };
    HANDLE blocker = INVALID_HANDLE_VALUE;
    if (cloud) {
        shrinkFails = true;
    } else {
        blocker = CreateFileA(store.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(blocker != INVALID_HANDLE_VALUE, "阻止本地文件替换");
    }
    for (uint32_t id = 1; id <= 18; ++id) remove(id);
    require(!gdia::storeCheckpointNow(), "合并受阻应失败并保留 WAL");
    require(fileSize(store) == peak && gdia::storeWritable(), "合并失败仍保留可用装备库");
    if (cloud) shrinkFails = false;
    else CloseHandle(blocker);
    require(openStore(root, cloud, items) && items.size() == 18, "重启保留 18 件装备（先前取回仍生效）");
    require(gdia::storeCheckpointNow() && fileSize(store) < peak, "解除阻塞后合并瘦身成功");

    for (uint32_t id = 19; id <= 34; ++id) remove(id);
    require(gdia::storeCheckpointNow() && fileSize(store) < 512 &&
                openStore(root, cloud, items) && items.size() == 2 && items[0].id == 35 &&
                items[1].id == 36 && items[1].seed == gear.seed && items[1].baseRecord == gear.baseRecord,
            "仅剩 2 件合并后能重启，保留装备字段和 ID");
    require(!cloud || (fileBytes(store) == steamFile && fileBytes(wal) == steamWalFile),
            "Steam 合并后主库和 WAL 与本机备份一致");

    auto orphan = gear;
    orphan.id = 99999;
    require(gdia::descUpsert(orphan, "test") && descRows(desc) == 3, "模拟写入中断后的孤儿描述");
    std::string stamp;
    require(openStore(root, cloud, items) && gdia::storeWritable(), "重启恢复可写");
    require(gdia::descFill(items, stamp) && descRows(desc) == 2, "重启回收孤儿描述");

    require(gdia::storeAppend(gear) == 37 && gdia::descUpsert(gear, "test"),
            "重启后保留有效 nextId 并正常写入");
    sqlite3* writer = nullptr;
    require(sqlite3_open_v2(desc.c_str(), &writer, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK &&
                sqlite3_exec(writer, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK,
            "模拟描述库写入占用");
    require(gdia::storeCanRemove(gear.id) && gdia::storeRemove(gear.id) && !gdia::descDelete(gear.id),
            "取回成功后记录描述清理失败");
    sqlite3_close(writer);

    for (uint32_t cycle = 0; cycle < cycles; ++cycle) {
        require(gdia::storeAppend(gear) == 38 + cycle && gdia::descUpsert(gear, "test"), "固定库存循环入库");
        if (!cycle) require(descRows(desc) == 3, "写入新描述前清掉上次失败留下的条目");
        remove(gear.id);
        require(fileSize(store) < 512 && fileSize(desc) <= descPeak / 2, "固定库存反复存取时文件大小有界");
    }
    printf("%s %u 次循环：GSV2 主库 %zu → %zu 字节，WAL %zu 字节，描述库 %zu → %zu 字节\n",
           cloud ? "Steam" : "本地", cycles, peak, fileSize(store), fileSize(wal), descPeak, fileSize(desc));
    if (cloud) {
        const auto beforeDeleteWal = steamWalFile;
        writeFails = true;
        require(!gdia::storeRemove(35) && steamWalFile == beforeDeleteWal && fileBytes(wal) == beforeDeleteWal &&
                    gdia::storeWritable(),
                "直接删除提交失败时保留装备和 WAL 备份，仍可重试");
        writeFails = false;
        require(fileBytes(wal) == steamWalFile, "Steam WAL 增量备份在多轮存取后与云快照一致");

        require(DeleteFileA(wal.c_str()), "删除本机 WAL 备份以验证回退");
        auto healed = item("records/items/test/healed.dbr");
        require(gdia::storeAppend(healed) == 38 + cycles && fileBytes(wal) == steamWalFile,
                "本机 WAL 备份缺失时自动全量重建并保持一致");
        { std::ofstream(wal, std::ios::binary | std::ios::trunc) << "short"; }
        require(gdia::storeRemove(healed.id) && fileBytes(wal) == steamWalFile,
                "本机 WAL 备份长度不符时自动全量重建并保持一致");
    }
    require(gdia::storeRemove(35) && gdia::descDelete(35) && !gdia::storeRemove(35) &&
                openStore(root, cloud, items) && items.size() == 1 && items[0].id == 36,
            "直接删除无需取回，重启后只保留未删除的装备");
    remove(36);
    require(fileSize(store) == emptyGsv2Size && gdia::storeWalRecordCount() == 0 && descRows(desc) == 0 &&
                openStore(root, cloud, items) && items.empty(),
            "全部取回后装备库缩回 128 字节空 GSV2 头尾并清空 WAL");
    const uint32_t expectedNextId = cloud ? (39 + cycles) : (38 + cycles);
    require(gdia::storeAppend(gear) == expectedNextId, "空库重启也不复用历史 ID");
}

void testWalThresholds(const std::string& root, bool cloud) {
    createDir(root);
    clearAllSteamCloudKeys();
    std::vector<gdia::ItemRecord> items;
    require(openStore(root, cloud, items) && items.empty(), "打开 WAL 阈值测试库");

    const int mainWritesAtStart = mainWrites;
    auto gear = item("records/items/gearweapons/swords1h/a12_sword001.dbr", 42);
    gear.prefixRecord = "records/items/lootaffixes/prefix/a001_prefix.dbr";
    gear.suffixRecord = "records/items/lootaffixes/suffix/a001_suffix.dbr";
    for (uint32_t i = 1; i <= 500; ++i) {
        gear.seed = i;
        require(gdia::storeAppend(gear) == i, "连续写入 500 条到 WAL");
        if (i == 499)
            require(gdia::storeWalRecordCount() == 499 && !gdia::storeNeedsCheckpoint(),
                    "499 条时尚未达到软阈值");
    }
    require(gdia::storeWalRecordCount() == 500 && gdia::storeNeedsCheckpoint(),
            "满 500 条标记待合并（关仓触发）");
    if (cloud) {
        require(mainWrites == mainWritesAtStart + 1, "500 条入库期间未重复写主库");
        require(steamWalFile.size() < 80u * 1024u, "500 条紧凑载荷 WAL 小于 80 KiB");
    }
    require(gdia::storeCheckpointIfNeeded() && gdia::storeWalRecordCount() == 0 && !gdia::storeNeedsCheckpoint(),
            "模拟关仓空闲触发合并成功");
    require(fileSize(gdia::storePath()) < 65u * 1024u, "500 件双词缀装备 GSV2 主库小于 65 KiB");
    require(openStore(root, cloud, items) && items.size() == 500 && items.front().seed == 1 && items.back().seed == 500,
            "合并后重启完整读回 500 件");

    for (uint32_t i = 1; i <= 600; ++i) {
        gear.seed = 10000 + i;
        require(gdia::storeAppend(gear) == 500 + i, "连续写入 600 条验证硬阈值");
        if (i == 599)
            require(gdia::storeWalRecordCount() == 599 && gdia::storeNeedsCheckpoint(),
                    "599 条时仍待合并，尚未强制合并");
    }
    require(gdia::storeWalRecordCount() == 0 && !gdia::storeNeedsCheckpoint(),
            "满 600 条硬阈值自动强制合并");
    require(openStore(root, cloud, items) && items.size() == 1100 && items.back().seed == 10600,
            "硬阈值合并后重启完整读回 1100 件");
    // 保持原有的 2200 件覆盖，验证连续多次强制合并后仍能重放尾部日志（1100 + 600 + 500 = 2200）。
    for (uint32_t id = 1101; id <= 2200; ++id) {
        gear.seed = id;
        require(gdia::storeAppend(gear) == id, "连续强制合并后 ID 仍递增");
    }
    require(gdia::storeWalRecordCount() == 500 && gdia::storeNeedsCheckpoint() &&
                openStore(root, cloud, items) && items.size() == 2200 && items.back().seed == 2200 &&
                gdia::storeWalRecordCount() == 0,
            "多次合并后重启完整重放并自动合并达到软阈值的末尾 500 条 WAL");
    printf("%s WAL 阈值测试通过：500 软触发 + 600 硬触发（共 %zu 件，主库 %zu 字节）\n",
           cloud ? "Steam" : "本地", items.size(), fileSize(gdia::storePath()));
}

void testWalCorruptionAndCrash(const std::string& root, bool cloud) {
    createDir(root);
    const auto loadWal = [cloud](const std::string& walPath) {
        return cloud ? steamWalFile : fileBytes(walPath);
    };

    // 1) 单条载荷损坏
    {
        const std::string dir = root + "\\payload-corrupt";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items), "打开载荷损坏测试库");
        for (uint32_t i = 1; i <= 5; ++i) {
            auto g = item("records/items/test/p.dbr", i);
            require(gdia::storeAppend(g) == i, "写入 5 条 WAL");
        }
        const auto walPath = gdia::walPath();
        auto walBytes = loadWal(walPath);
        const size_t rec3 = findWalRecordOffset(walBytes, 2);
        walBytes[rec3 + 32] ^= 0xFF;
        if (cloud) {
            DeleteFileA(walPath.c_str());   // 模拟无本机健康 WAL 备份，专测单条损坏隔离
            steamWalFile = walBytes;
        } else {
            gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
            writeRawFile(walPath, walBytes);
        }
        require(openStore(dir, cloud, items) && items.size() == 4, "载荷损坏只丢 1 条（保住 4 条）");
        require(items[0].id == 1 && items[1].id == 2 && items[2].id == 4 && items[3].id == 5,
                "保住的 4 条 ID 精确对应 1,2,4,5");
        require(exists(walPath + ".corrupt") && gdia::storeWalRecordCount() == 0,
                "保留坏 WAL 副本并自动合并自愈");
        require(openStore(dir, cloud, items) && items.size() == 4, "自愈后重启稳定载入 4 条");
    }

    // 2) 单条帧头损坏重同步
    {
        const std::string dir = root + "\\header-resync";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items), "打开帧头损坏测试库");
        for (uint32_t i = 1; i <= 5; ++i) {
            auto g = item("records/items/test/h.dbr", i);
            require(gdia::storeAppend(g) == i, "写入 5 条 WAL");
        }
        const auto walPath = gdia::walPath();
        auto walBytes = loadWal(walPath);
        const size_t rec2 = findWalRecordOffset(walBytes, 1);
        memset(walBytes.data() + rec2, 0xAA, 20);
        if (cloud) {
            DeleteFileA(walPath.c_str());
            steamWalFile = walBytes;
        } else {
            gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
            writeRawFile(walPath, walBytes);
        }
        require(openStore(dir, cloud, items) && items.size() == 4, "帧头损坏重同步只丢第 2 条");
        require(items[0].id == 1 && items[1].id == 3 && items[2].id == 4 && items[3].id == 5,
                "重同步保住 1,3,4,5");
        require(gdia::storeWalRecordCount() == 0, "重同步后自动合并自愈");
    }

    // 3) 尾部截断
    {
        const std::string dir = root + "\\tail-trunc";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items), "打开尾部截断测试库");
        for (uint32_t i = 1; i <= 3; ++i) {
            auto g = item("records/items/test/t.dbr", i);
            require(gdia::storeAppend(g) == i, "写入 3 条 WAL");
        }
        const auto walPath = gdia::walPath();
        auto walBytes = loadWal(walPath);
        walBytes.resize(walBytes.size() - 12);
        if (cloud) {
            DeleteFileA(walPath.c_str());
            steamWalFile = walBytes;
        } else {
            gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
            writeRawFile(walPath, walBytes);
        }
        require(openStore(dir, cloud, items) && items.size() == 2 && items[0].id == 1 && items[1].id == 2,
                "尾部撕裂只丢最后一条，保住前两条");
    }

    // 4) WAL 64 字节文件头损坏
    {
        const std::string dir = root + "\\wal-head-corrupt";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items), "打开 WAL 文件头损坏测试库");
        for (uint32_t i = 1; i <= 2; ++i) {
            auto g = item("records/items/test/base.dbr", i);
            require(gdia::storeAppend(g) == i, "写入主库基础 2 件");
        }
        require(gdia::storeCheckpointNow(), "合并基础 2 件进主库");
        for (uint32_t i = 3; i <= 5; ++i) {
            auto g = item("records/items/test/new.dbr", i);
            require(gdia::storeAppend(g) == i, "写入 WAL 新 3 件");
        }
        const auto walPath = gdia::walPath();
        auto walBytes = loadWal(walPath);
        walBytes[0] ^= 0xFF;
        walBytes[15] ^= 0xFF;
        if (cloud) {
            steamWalFile = walBytes;
        } else {
            gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
            writeRawFile(walPath, walBytes);
        }
        require(openStore(dir, cloud, items) && items.size() == 5 && items[4].id == 5,
                "WAL 文件头损坏时仍可安全救回全部 3 条新记录");
        require(gdia::storeWalRecordCount() == 0 && gdia::storeWritable(), "救回后自愈并保持可写");
    }

    // 5) 合并崩溃模拟（Step 2 失败重试沿用原 targetSnapshotId；Step 2 成功 Step 3 失败按检查点直接清理）
    {
        const std::string dir = root + "\\cp-crash";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items), "打开合并崩溃测试库");
        for (uint32_t i = 1; i <= 4; ++i) {
            auto g = item("records/items/test/cp.dbr", i);
            require(gdia::storeAppend(g) == i, "入库 4 件");
        }
        require(gdia::storeRemove(2), "WAL 内删掉第 2 件");
        const auto walPath = gdia::walPath();
        const auto storePath = gdia::storePath();

        HANDLE blocker = INVALID_HANDLE_VALUE;
        if (cloud) {
            writeMainFails = true;
        } else {
            blocker = CreateFileA(storePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(blocker != INVALID_HANDLE_VALUE, "锁定本地主库模拟 Step 2 失败");
        }
        require(!gdia::storeCheckpointNow(), "Step 2 失败应返回 false");
        if (cloud) writeMainFails = false;
        else CloseHandle(blocker);
        require(openStore(dir, cloud, items) && items.size() == 3 &&
                    items[0].id == 1 && items[1].id == 3 && items[2].id == 4,
                "Step 2 失败重启后完整重放 WAL，不丢件也不复活已删件");

        auto g5 = item("records/items/test/cp5.dbr", 55);
        require(gdia::storeAppend(g5) == 5, "再入库第 5 件");
        require(gdia::storeRemove(3), "再删掉第 3 件");
        if (cloud) {
            failWalResetOnce = true;
            require(gdia::storeCheckpointNow(), "Steam Step 2 成功 Step 3 失败");
            failWalResetOnce = false;
            require(steamWalFile.size() > 64, "确认 WAL 尚未清空");
        } else {
            HANDLE b2 = CreateFileA(storePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(b2 != INVALID_HANDLE_VALUE, "锁定主库抓取带标记的 WAL");
            require(!gdia::storeCheckpointNow(), "写完 Step 1 标记后于 Step 2 中止");
            const auto walWithMark = fileBytes(walPath);
            CloseHandle(b2);
            require(gdia::storeCheckpointNow(), "正常完成 Step 2 主库提交（沿用同一 targetSnapshotId）");
            gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
            writeRawFile(walPath, walWithMark);
        }
        require(openStore(dir, cloud, items) && items.size() == 3 &&
                    items[0].id == 1 && items[1].id == 4 && items[2].id == 5 &&
                    gdia::storeWalRecordCount() == 0 && gdia::storeWritable(),
                "Step 2→3 崩溃重启：识别 v2 OP_CHECKPOINT 直接清理旧 WAL，零重复、零复活");
    }

    // 6) 主库与 WAL 分叉冲突恢复
    {
        const std::string dir = root + "\\divergence-rescue";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items), "打开分叉抢救测试库");
        auto g1 = item("records/items/test/d1.dbr", 101);
        g1.timeMs = 1001;
        auto g2 = item("records/items/test/d2.dbr", 102);
        g2.timeMs = 1002;
        require(gdia::storeAppend(g1) == 1 && gdia::storeAppend(g2) == 2 && gdia::storeCheckpointNow(),
                "建立初始主库（2 件）");
        const auto walPath = gdia::walPath();
        const auto storePath = gdia::storePath();
        const auto baseMain = cloud ? steamFile : fileBytes(storePath);

        auto g3 = item("records/items/test/d3.dbr", 103);
        g3.timeMs = 1003;
        auto g4 = item("records/items/test/d4.dbr", 104);
        g4.timeMs = 1004;
        auto g5 = item("records/items/test/d5.dbr", 105);
        g5.timeMs = 1005;
        require(gdia::storeRemove(1) && gdia::storeAppend(g3) == 3 && gdia::storeAppend(g4) == 4 &&
                    gdia::storeAppend(g5) == 5 && gdia::storeRemove(5),
                "构造分支 WAL");
        const auto branchWal = loadWal(walPath);

        if (cloud) {
            steamFile = baseMain;
            steamWalFile.clear();
            DeleteFileA(walPath.c_str());   // 模拟另一台无本机未合并 WAL 的电脑回到初始主库
        } else {
            gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
            writeRawFile(storePath, baseMain);
            DeleteFileA(walPath.c_str());
        }
        require(openStore(dir, cloud, items) && items.size() == 2, "回到初始主库");
        require(gdia::storeAppend(g3) == 3 && gdia::storeCheckpointNow(), "另一端把 g3 合并进主库");
        const auto goodMainBackup = fileBytes(storePath);

        if (cloud) {
            steamWalFile = branchWal;
        } else {
            gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
            writeRawFile(walPath, branchWal);
        }
        require(openStore(dir, cloud, items) && items.size() == 3 && !gdia::storeWritable(),
                "主库与 WAL 分叉时应只读载入主库 3 件并锁定写入");
        require(!cloud || fileBytes(storePath) == goodMainBackup, "Steam 冲突时不覆盖本机主库备份");
        const auto conflict = gdia::storeConflictReport();
        require(conflict.active && conflict.kind == gdia::StoreConflictKind::WalMismatch &&
                    conflict.diff.mergeableCount == 1 && conflict.canMergeUniqueAdds,
                "冲突摘要精确识别：去重 g3 和先增后删 g5 后可合并新增 1 件(g4)");

        std::vector<gdia::ItemRecord> resolved;
        if (cloud) {
            writeFails = true;
            require(!gdia::storeResolveConflict(gdia::StoreConflictAction::MergeUniqueAdds, resolved) &&
                        resolved.empty() && !gdia::storeWritable() && isWalConflictActive(),
                    "冲突抢救提交失败时回滚并维持只读");
            writeFails = false;
        }
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::MergeUniqueAdds, resolved) &&
                    resolved.size() == 4 && gdia::storeWritable() && !isWalConflictActive(),
                "选择合并新增：成功并入 g4 并恢复可写");
        bool hasSeed104 = false;
        for (const auto& it : resolved) if (it.seed == 104) hasSeed104 = true;
        require(hasSeed104 && !gdia::storeListHistory().empty(),
                "合并结果包含 g4 且解决冲突前已自动归档历史备份");
        require(openStore(dir, cloud, items) && items.size() == 4 && gdia::storeWritable(),
                "抢救解决后重启包含全部 4 件且恢复正常可写");

        // 6b: 放弃冲突 WAL
        const std::string dir2 = root + "\\divergence-discard";
        createDir(dir2);
        clearAllSteamCloudKeys();
        require(openStore(dir2, cloud, items), "打开分叉放弃测试库");
        require(gdia::storeAppend(g1) == 1 && gdia::storeCheckpointNow(), "建立初始主库");
        require(gdia::storeAppend(g2) == 2, "写 WAL 记录 g2");
        const auto walPath2 = gdia::walPath();
        const auto staleWal2 = loadWal(walPath2);
        require(gdia::storeCheckpointNow(), "把 g2 合并进主库");
        if (cloud) {
            steamWalFile = staleWal2;
        } else {
            gdia::prepareStore(dir2 + "\\release", gdia::GameCloudState::Disabled);
            writeRawFile(walPath2, staleWal2);
        }
        require(openStore(dir2, cloud, items) && items.size() == 2 && !gdia::storeWritable() &&
                    isWalConflictActive(),
                "再次触发分叉只读锁定");
        const auto history = gdia::storePath().substr(0, gdia::storePath().find_last_of('\\')) + "\\history";
        writeRawFile(history, {1});
        require(!gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, resolved) &&
                !gdia::storeWritable() && isWalConflictActive() && loadWal(walPath2) == staleWal2,
                "冲突 WAL 归档失败不得直接重置");
        require(DeleteFileA(history.c_str()), "解除冲突归档目录占用");
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, resolved) && resolved.size() == 2 &&
                    gdia::storeWritable() && !isWalConflictActive(),
                "选择仅保留主存档后立刻恢复可写");
        require(openStore(dir2, cloud, items) && items.size() == 2 && gdia::storeWritable(),
                "放弃冲突 WAL 后重启正常可读可写");
    }
    printf("%s WAL 损坏与崩溃恢复测试通过\n", cloud ? "Steam" : "本地");
}

void testGsv2FidelityAndDesignReviewFixes(const std::string& root) {
    createDir(root);

    // 1) 全 27 项字段 + 未知 TLV 扩展 100% 比特级保真
    {
        const std::string dir = root + "\\fidelity";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "创建全字段保真测试库");

        gdia::ItemRecord full;
        full.rawFlags = 0xA5000001u;
        full.hardcore = true;
        full.seed = 0xDEADBEEFu;
        full.seedRerolls = 7;
        full.affixRerolls = 3;
        full.relicSeed = 0x11223344u;
        full.enchantmentSeed = 0x55667788u;
        full.enchantmentLevel = 9;
        full.var1 = 42;
        full.stackSize = 1;
        full.materiaCombines = 19;
        full.prefixRarity = 5;
        full.timeMs = 1765432109876ULL;
        full.reserved0 = 0xCAFEBABEu;
        full.reserved1 = 0x13579BDFu;
        full.baseRecord = "records/items/gearweapons/swords1h/a12_sword001.dbr";
        full.prefixRecord = "records/items/lootaffixes/prefix/b001a_prefix.dbr";
        full.suffixRecord = "records/items/lootaffixes/suffix/a012c_suffix.dbr";
        full.modifierRecord = "records/items/lootaffixes/crafting/ao302_craft.dbr";
        full.materiaRecord = "records/items/materia/compa_iron.dbr";
        full.relicBonus = "records/items/lootaffixes/completionrelics/bonus01.dbr";
        full.enchantmentRecord = "records/items/enchantments/ench_a.dbr";
        full.transmuteRecord = "records/items/awakened/gearweapons/illusion_01.dbr";
        full.ascendant1 = "records/items/lootaffixes/ascended/mastery/playerclass10/asc1.dbr";
        full.ascendant2 = "records/items/lootaffixes/ascended/asc2.dbr";
        full.mod = "custom-mod-v1";
        full.cloudId = "pickup:{11A97AF2-8424-4F81-9213-6BA96A3CC8C0}";
        // 合法扩展 TLV：tag=1, len=3, bytes={'x','y','z'}
        full.unknownExt = {0x01, 0x03, 'x', 'y', 'z'};

        // 同时验证 stackSize=0 / stackSize=5 以及非标准小写 cloudId 兜底无损保真
        auto stackZero = item("records/items/gearshoulders/a01_sh.dbr", 10);
        stackZero.stackSize = 0;
        stackZero.cloudId = "pickup:{11a97af2-8424-4f81-9213-6ba96a3cc8c0}";
        auto stackFive = item("records/items/upgraded/gearaccessories/necklaces/c01.dbr", 20);
        stackFive.stackSize = 5;
        stackFive.cloudId = "custom:cloud-id";

        require(gdia::storeAppend(full) == 1 && gdia::storeAppend(stackZero) == 2 &&
                    gdia::storeAppend(stackFive) == 3 && gdia::storeCheckpointNow(),
                "落盘全字段与边界编码装备");
        require(openStore(dir, false, items) && items.size() == 3, "重启读回全字段与边界编码装备");
        const auto& got = items[0];
        require(got.id == 1 && got.rawFlags == full.rawFlags && got.hardcore == full.hardcore &&
                    got.seed == full.seed && got.seedRerolls == full.seedRerolls &&
                    got.affixRerolls == full.affixRerolls && got.relicSeed == full.relicSeed &&
                    got.enchantmentSeed == full.enchantmentSeed && got.enchantmentLevel == full.enchantmentLevel &&
                    got.var1 == full.var1 && got.stackSize == full.stackSize &&
                    got.materiaCombines == full.materiaCombines && got.prefixRarity == full.prefixRarity &&
                    got.timeMs == full.timeMs && got.reserved0 == full.reserved0 &&
                    got.reserved1 == full.reserved1 && got.baseRecord == full.baseRecord &&
                    got.prefixRecord == full.prefixRecord && got.suffixRecord == full.suffixRecord &&
                    got.modifierRecord == full.modifierRecord && got.materiaRecord == full.materiaRecord &&
                    got.relicBonus == full.relicBonus && got.enchantmentRecord == full.enchantmentRecord &&
                    got.transmuteRecord == full.transmuteRecord && got.ascendant1 == full.ascendant1 &&
                    got.ascendant2 == full.ascendant2 && got.mod == full.mod &&
                    got.cloudId == full.cloudId && got.unknownExt == full.unknownExt,
                "全部 27 项字段、大写 GUID 16B 压缩与未知扩展 TLV 100% 比特级保真");
        require(items[1].stackSize == 0 && items[1].cloudId == stackZero.cloudId &&
                    items[1].baseRecord == stackZero.baseRecord &&
                    items[2].stackSize == 5 && items[2].cloudId == stackFive.cloudId &&
                    items[2].baseRecord == stackFive.baseRecord,
                "stackSize=0/5、小写 GUID 与自定义 cloudId 兜底无损保真");
    }

    // 2) 评审 §2.1 反例：两份等长不同种子快照（(10,11) vs (11,10)），snapshotId 与 contentHash 必须不同
    {
        const std::string dirA = root + "\\snap-a";
        const std::string dirB = root + "\\snap-b";
        createDir(dirA);
        createDir(dirB);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dirA, false, items), "建快照 A");
        auto a1 = item("records/items/test/x.dbr", 10);
        auto a2 = item("records/items/test/x.dbr", 11);
        require(gdia::storeAppend(a1) == 1 && gdia::storeAppend(a2) == 2 && gdia::storeCheckpointNow(), "提交 A");
        const auto rawA = fileBytes(gdia::storePath());

        require(openStore(dirB, false, items), "建快照 B");
        auto b1 = item("records/items/test/x.dbr", 11);
        auto b2 = item("records/items/test/x.dbr", 10);
        require(gdia::storeAppend(b1) == 1 && gdia::storeAppend(b2) == 2 && gdia::storeCheckpointNow(), "提交 B");
        const auto rawB = fileBytes(gdia::storePath());
        require(rawA.size() == rawB.size(), "确认两份快照等长");
        uint64_t snapA = 0, snapB = 0, hashA = 0, hashB = 0;
        memcpy(&snapA, rawA.data() + 32, 8);
        memcpy(&snapB, rawB.data() + 32, 8);
        memcpy(&hashA, rawA.data() + 40, 8);
        memcpy(&hashB, rawB.data() + 40, 8);
        require(snapA != snapB && hashA != hashB, "评审 §2.1 反例免疫：等长不同快照拥有不同 snapshotId 与 contentHash");
    }

    // 3) 评审 §2.3 真实样本场景：WAL 新增 5、新增 6、删除 6、删除 5 后重启，nextId 必须是 7
    {
        const std::string dir = root + "\\nextid-upper";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "建 nextId 上界测试库");
        for (uint32_t i = 1; i <= 4; ++i) {
            auto g = item("records/items/test/n.dbr", i);
            require(gdia::storeAppend(g) == i, "入库 1..4");
        }
        require(gdia::storeRemove(3) && gdia::storeRemove(4) && gdia::storeCheckpointNow(), "合并后活跃最大为 2，nextId=5");
        auto g5 = item("records/items/test/n5.dbr", 5);
        auto g6 = item("records/items/test/n6.dbr", 6);
        require(gdia::storeAppend(g5) == 5 && gdia::storeAppend(g6) == 6 &&
                    gdia::storeRemove(6) && gdia::storeRemove(5),
                "WAL 内新增 5,6 后又全删掉");
        require(openStore(dir, false, items) && items.size() == 2, "重启后库存仍为 1,2");
        auto g7 = item("records/items/test/n7.dbr", 7);
        require(gdia::storeAppend(g7) == 7, "重放后正确保留历史 ID 上界（下一个分配为 7，绝不复用 5/6）");
    }

    // 4) 评审 §2.3 同基线 WAL 分叉检测（Steam 模式下两台机器基于同一快照写出不同 WAL）
    {
        const std::string dir = root + "\\same-base-fork";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "建立同基线分叉测试库");
        auto g1 = item("records/items/test/base.dbr", 1);
        require(gdia::storeAppend(g1) == 1 && gdia::storeCheckpointNow(), "合并基础 1 件");
        const auto baseMain = steamFile;
        const auto baseWal = steamWalFile;
        const auto bakWalPath = gdia::walPath();

        // 本机先在 WAL 写入 g2（本机备份已同步）
        auto g2 = item("records/items/test/local_only.dbr", 222);
        g2.timeMs = 2002;
        require(gdia::storeAppend(g2) == 2, "本机 WAL 写入 g2");
        const auto localForkWal = steamWalFile;

        // 模拟另一台设备从同一 baseMain/baseWal 写入了不同的 g3
        steamFile = baseMain;
        steamWalFile = baseWal;
        const std::string peerDir = root + "\\same-base-peer";
        createDir(peerDir);
        require(openStore(peerDir, true, items), "模拟设备 B 打开同基线快照");
        auto g3 = item("records/items/test/remote_only.dbr", 333);
        g3.timeMs = 3003;
        require(gdia::storeAppend(g3) == 2, "设备 B 从同基线写入 g3（同 ID 不同装备）");
        const auto remoteForkWal = steamWalFile;

        // 切回本机，Steam 下发 remoteForkWal，而本机保留着 localForkWal 备份
        steamFile = baseMain;
        steamWalFile = remoteForkWal;
        require(openStore(dir, true, items) && gdia::storeWritable() && items.size() == 2,
                "同基线健康 WAL 分叉默认对齐 Steam 所选版本并保持可写");
        const auto rep = gdia::storeConflictReport();
        const auto histDir = gdia::storePath().substr(0, gdia::storePath().find_last_of('\\')) +
                             "\\history\\" + rep.historyArchiveId;
        require(rep.active && !rep.blocking && rep.kind == gdia::StoreConflictKind::VersionSwitched &&
                    !rep.historyArchiveId.empty() && fileBytes(histDir + "\\items.wal") == localForkWal &&
                    rep.diff.sameIdDiffCount == 1 && rep.diff.onlyInBCount == 1 && rep.canMergeUniqueAdds,
                "覆盖本机镜像前已将本机分叉 WAL 完整归档至 history 并准确报告同号异物差异");
        std::vector<gdia::ItemRecord> merged;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::MergeUniqueAdds, merged) &&
                    merged.size() == 3 && gdia::storeWritable(),
                "游戏内合并双端独有新增后保留基线 1 件与双端新增 2 件");
        require(openStore(dir, true, items) && items.size() == 3, "重启后基线 1 件 + 双端分叉 2 件全部保住");
    }

    puts("GSV2 全字段保真与评审关键机制测试通过");
}

void testGsv2CorruptionAndRescue(const std::string& root) {
    createDir(root);

    // C1: 仅 Header 损坏、Footer 与记录流 100% 完整 → 自动重建头，0 丢件
    {
        const std::string dir = root + "\\bad-header";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "建头损坏测试库");
        for (uint32_t i = 1; i <= 3; ++i) {
            auto g = item("records/items/test/bh.dbr", i);
            require(gdia::storeAppend(g) == i, "入库 3 件");
        }
        require(gdia::storeCheckpointNow(), "合并 3 件");
        const auto path = gdia::storePath();
        gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
        auto raw = fileBytes(path);
        raw[0] ^= 0xFF;
        raw[20] ^= 0x55;
        writeRawFile(path, raw);

        require(openStore(dir, false, items) && items.size() == 3 && gdia::storeWritable() &&
                    !isRescueActive(),
                "仅 Header 损坏且流完整：自动修复 0 丢件并保持可写");
        require(isGsv2Bytes(fileBytes(path)), "已自动重写有效 Header");
    }

    // C2: 仅 Footer 损坏、Header 与记录流 100% 完整 → 自动重建尾，0 丢件
    {
        const std::string dir = root + "\\bad-footer";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "建尾损坏测试库");
        for (uint32_t i = 1; i <= 3; ++i) {
            auto g = item("records/items/test/bf.dbr", i);
            require(gdia::storeAppend(g) == i, "入库 3 件");
        }
        require(gdia::storeCheckpointNow(), "合并 3 件");
        const auto path = gdia::storePath();
        gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
        auto raw = fileBytes(path);
        raw[raw.size() - 5] ^= 0xAA;
        writeRawFile(path, raw);

        require(openStore(dir, false, items) && items.size() == 3 && gdia::storeWritable() &&
                    !isRescueActive(),
                "仅 Footer 损坏且流完整：自动修复 0 丢件并保持可写");
        require(isGsv2Bytes(fileBytes(path)), "已自动重写有效 Footer");
    }

    // C3: 中间 1 件载荷位翻转 → 只丢该 1 件，进入只读抢救（不静默覆写原文件），确认后留 .corrupt 并恢复可写
    {
        const std::string dir = root + "\\single-bitflip";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "建位翻转测试库");
        for (uint32_t i = 1; i <= 5; ++i) {
            auto g = item("records/items/test/sf.dbr", i);
            require(gdia::storeAppend(g) == i, "入库 5 件");
        }
        require(gdia::storeCheckpointNow(), "合并 5 件");
        const auto path = gdia::storePath();
        gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
        auto raw = fileBytes(path);
        const size_t f3 = findGsv2FrameOffset(raw, 2);   // id=3
        raw[f3 + 20] ^= 0xFF;
        writeRawFile(path, raw);

        require(openStore(dir, false, items) && items.size() == 4 &&
                    items[0].id == 1 && items[1].id == 2 && items[2].id == 4 && items[3].id == 5,
                "单件位翻转精确隔离仅丢 1 件（id=3），保住 1,2,4,5");
        require(!gdia::storeWritable() && isRescueActive() &&
                    gdia::storeConflictReport().sideA.damagedFrames == 1 && fileBytes(path) == raw,
                "缺件未自动覆写原主档，进入只读抢救态");
        std::vector<gdia::ItemRecord> rescuedOut;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, rescuedOut) &&
                    gdia::storeWritable() && !isRescueActive() && !gdia::storeListHistory().empty(),
                "用户确认后归档损坏原件并发布新一代主档恢复可写");
        require(openStore(dir, false, items) && items.size() == 4 && gdia::storeWritable(),
                "确认抢救后重启稳定加载 4 件");
    }

    // C4: 载荷内部删减 3 字节造成偏移错位 → 绝不跨过下一帧，依然只丢该 1 件！
    {
        const std::string dir = root + "\\payload-shift";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "建载荷偏移错位测试库");
        for (uint32_t i = 1; i <= 5; ++i) {
            auto g = item("records/items/test/shift_item.dbr", i);
            require(gdia::storeAppend(g) == i, "入库 5 件");
        }
        require(gdia::storeCheckpointNow(), "合并 5 件");
        const auto path = gdia::storePath();
        gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
        auto raw = fileBytes(path);
        const size_t f2 = findGsv2FrameOffset(raw, 1);   // id=2
        raw.erase(raw.begin() + static_cast<ptrdiff_t>(f2 + 20),
                  raw.begin() + static_cast<ptrdiff_t>(f2 + 23));   // 载荷内部删 3 字节
        writeRawFile(path, raw);

        require(openStore(dir, false, items) && items.size() == 4 &&
                    items[0].id == 1 && items[1].id == 3 && items[2].id == 4 && items[3].id == 5,
                "载荷内部删字节错位仍精确只丢 id=2，紧随其后的 id=3 完整救回");
        require(!gdia::storeWritable() && isRescueActive(), "进入只读抢救待确认");
    }

    // C5: 帧头损坏 + 双端锚点全坏 → 仍裸扫救出其余全部装备，且因无法证明历史 nextId 上界强制只读抢救
    {
        const std::string dir = root + "\\both-anchors-bad";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "建双端锚点损坏测试库");
        for (uint32_t i = 1; i <= 4; ++i) {
            auto g = item("records/items/test/ba.dbr", i);
            require(gdia::storeAppend(g) == i, "入库 4 件");
        }
        require(gdia::storeCheckpointNow(), "合并 4 件");
        const auto path = gdia::storePath();
        gdia::prepareStore(dir + "\\release", gdia::GameCloudState::Disabled);
        auto raw = fileBytes(path);
        const size_t f2 = findGsv2FrameOffset(raw, 1);
        memset(raw.data(), 0xEE, 16);                        // 破坏 Header
        memset(raw.data() + raw.size() - 16, 0xEE, 16);      // 破坏 Footer
        memset(raw.data() + f2, 0xCC, 12);                   // 破坏第 2 帧头
        writeRawFile(path, raw);

        require(openStore(dir, false, items) && items.size() == 3 &&
                    items[0].id == 1 && items[1].id == 3 && items[2].id == 4,
                "头尾双坏 + 第 2 帧头损坏：仍裸扫救出 1,3,4 共 3 件");
        require(!gdia::storeWritable() && isRescueActive(),
                "头尾双坏强制进只读抢救态");
        std::vector<gdia::ItemRecord> rescuedOut;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, rescuedOut) && gdia::storeWritable(),
                "用户确认后发布新主档恢复可写");
    }

    // C6: Steam 云主档坏 1 帧，但本机留有同快照健康备份 → 自动 0 丢件还原并自愈！
    {
        const std::string dir = root + "\\steam-backup-heal";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "建 Steam 备份还原测试库");
        for (uint32_t i = 1; i <= 4; ++i) {
            auto g = item("records/items/test/sh.dbr", i);
            require(gdia::storeAppend(g) == i, "入库 4 件");
        }
        require(gdia::storeCheckpointNow(), "合并 4 件建立本机健康备份");
        const auto healthySnap = steamFile;
        const size_t f3 = findGsv2FrameOffset(steamFile, 2);
        steamFile[f3 + 20] ^= 0xFF;   // 损坏云端主档第 3 件

        require(openStore(dir, true, items) && items.size() == 4 && gdia::storeWritable() &&
                    !isRescueActive(),
                "云主档局部损坏时自动从同快照本机健康备份 0 丢件还原并自愈");
        require(exists(gdia::storePath() + ".corrupt") && openStore(dir, true, items) && items.size() == 4,
                "留存损坏云主档副本且自愈后重启稳定载入 4 件");
        (void)healthySnap;
    }

    puts("GSV2 单件隔离、错位重同步、备份还原与只读抢救测试通过（C1~C6）");
}

void testV1AutoUpgradeAndOneWay(const std::string& root, bool cloud) {
    createDir(root);
    clearAllSteamCloudKeys();

    // 1) 构造全字段 v1 主档 + 未合并 v1 WAL → 首次启动自动单向升级至 v2，27 项字段比特级保真
    {
        const std::string dir = root + "\\upgrade-basic";
        createDir(dir);
        auto v1Item1 = item("records/items/gearweapons/swords1h/a12_sword001.dbr", 0x12345678u);
        v1Item1.id = 1;
        v1Item1.rawFlags = 0x55000001u;
        v1Item1.hardcore = true;
        v1Item1.materiaCombines = 8;
        v1Item1.prefixRarity = 4;
        v1Item1.reserved0 = 777;
        v1Item1.reserved1 = 888;
        v1Item1.mod = "v1-mod";
        v1Item1.cloudId = "pickup:{AAAA-BBBB}";
        v1Item1.timeMs = 1700000000123ULL;

        auto v1Item2 = item("records/items/test/to_remove.dbr", 200);
        v1Item2.id = 2;

        const uint64_t createMs = 987654321ULL;
        const auto v1Main = makeV1MainFile({v1Item1, v1Item2}, 5, createMs);
        auto v1Wal = makeV1WalHeader(createMs, testCrc32(v1Main.data(), v1Main.size()), 2, 5);
        auto v1WalAdd = item("records/items/lootaffixes/prefix/wal_add.dbr", 300);
        v1WalAdd.id = 5;
        v1WalAdd.reserved0 = 999;
        appendV1WalRecord(v1Wal, 1, 1, 5, encodeV1ItemPayload(v1WalAdd));
        appendV1WalRecord(v1Wal, 2, 2, 2, {});   // 删除 id=2

        if (cloud) {
            steamFile = v1Main;
            steamWalFile = v1Wal;
        } else {
            writeRawFile(dir + "\\items.gsv", v1Main);
            writeRawFile(dir + "\\items.wal", v1Wal);
        }

        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items) && gdia::storeWritable() && items.size() == 2,
                "首次加载 v1 主档+v1 WAL 自动单向升级至 v2");
        require(items[0].id == 1 && items[0].rawFlags == 0x55000001u && items[0].hardcore &&
                    items[0].materiaCombines == 8 && items[0].prefixRarity == 4 &&
                    items[0].reserved0 == 777 && items[0].reserved1 == 888 &&
                    items[0].mod == "v1-mod" && items[0].cloudId == "pickup:{AAAA-BBBB}" &&
                    items[1].id == 5 && items[1].reserved0 == 999,
                "v1→v2 升级全部 27 项字段完整保真");

        const auto upgradedMain = cloud ? steamFile : fileBytes(gdia::storePath());
        const auto upgradedWal = cloud ? steamWalFile : fileBytes(gdia::walPath());
        require(isGsv2Bytes(upgradedMain), "升级后主档已变为 GSV2");
        require(upgradedWal.size() == 64 && memcmp(upgradedWal.data(), "GDIAWH02", 8) == 0,
                "升级后 WAL 已重置为 v2 空头（GDIAWH02）");
        require(exists(gdia::storePath() + ".v1.bak"), "本机已自动留存 .v1.bak 升级前备份");

        // 确认升级后写入绝不退回 v1，且 nextId 连续不复用
        auto g6 = item("records/items/test/after_v2.dbr", 600);
        require(gdia::storeAppend(g6) == 6 && gdia::storeCheckpointNow(), "升级后正常以 v2 入库并合并");
        const auto afterMain = cloud ? steamFile : fileBytes(gdia::storePath());
        require(isGsv2Bytes(afterMain) && openStore(dir, cloud, items) && items.size() == 3 && items[2].id == 6,
                "v2 持久化后重启稳定保持 v2，绝不退回 v1");
    }

    // 2) Steam 存在旧版 v1 return.pending 时：直接无视并正常自动升级到 GSV2
    if (cloud) {
        const std::string dir = root + "\\v1-legacy-return-ignored";
        createDir(dir);
        auto v1Item = item("records/items/test/ret.dbr", 99);
        v1Item.id = 1;
        std::vector<uint32_t> slotCrcs;
        const auto v1Main = makeV1MainFile({v1Item}, 2, 123456ULL, &slotCrcs);
        steamFile = v1Main;
        steamWalFile.clear();

        const std::string accDir = dir + "\\steam\\" + std::to_string(steamAccount);
        createDir(dir + "\\steam");
        createDir(accDir);
        struct { uint32_t id; uint32_t crc; } intent{1, slotCrcs[0]};
        std::vector<uint8_t> intentBytes(sizeof(intent));
        memcpy(intentBytes.data(), &intent, sizeof(intent));
        writeRawFile(accDir + "\\return.pending", intentBytes);

        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items) && items.size() == 1 && gdia::storeWritable() &&
                    isGsv2Bytes(steamFile),
                "存在旧版 v1 return.pending 时直接无视并正常升级到 GSV2");
    }

    printf("%s v1 自动单向升级测试通过\n", cloud ? "Steam" : "本地");
}

void testFutureVersionGuard(const std::string& root, bool cloud) {
    createDir(root);
    auto checkMainRejected = [&](const std::string& name, const std::vector<uint8_t>& futureMain, uint32_t expectVer) {
        const std::string dir = root + "\\" + name;
        createDir(dir);
        clearAllSteamCloudKeys();
        const std::string mainPath = dir + "\\items.gsv";
        if (cloud) steamFile = futureMain;
        else writeRawFile(mainPath, futureMain);

        std::vector<gdia::ItemRecord> items;
        require(!openStore(dir, cloud, items) && items.empty() && !gdia::storeWritable() &&
                    gdia::storeUnsupportedVersion() == expectVer,
                "高版本主档必须被拦截并报告准确版本号");
        const auto after = cloud ? steamFile : fileBytes(mainPath);
        require(after == futureMain, "高版本主档原文件必须一字节都不改（绝不判无效覆盖）");
    };

    // F1: GSV2 家族魔数 + formatVer = 3
    {
        std::vector<uint8_t> v3(128, 0x42);
        memcpy(v3.data(), kGsv2HeaderMagic, 8);
        const uint16_t ver = 3;
        memcpy(v3.data() + 8, &ver, 2);
        checkMainRejected("future-v3-header", v3, 3);
    }

    // F2: 头损坏但 Footer 为 formatVer = 4
    {
        std::vector<uint8_t> v4(128, 0x11);
        memcpy(v4.data() + 64, kGsv2FooterMagic, 8);
        const uint16_t ver = 4;
        memcpy(v4.data() + 64 + 8, &ver, 2);
        checkMainRejected("future-v4-footer", v4, 4);
    }

    // F3: 旧魔数升版 GDIASV05
    {
        std::vector<uint8_t> v5(64, 0);
        memcpy(v5.data(), "GDIASV05", 8);
        const uint32_t ver = 5;
        memcpy(v5.data() + 8, &ver, 4);
        checkMainRejected("future-v5-legacy-magic", v5, 5);
    }

    // F4: 未来版本 WAL（GDIAWH03, version=3）
    {
        const std::string dir = root + "\\future-wal-v3";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<uint8_t> walV3(64, 0);
        memcpy(walV3.data(), "GDIAWH03", 8);
        const uint32_t ver = 3;
        memcpy(walV3.data() + 8, &ver, 4);
        const std::string walPath = dir + "\\items.wal";
        if (cloud) steamWalFile = walV3;
        else writeRawFile(walPath, walV3);

        std::vector<gdia::ItemRecord> items;
        require(!openStore(dir, cloud, items) && !gdia::storeWritable() && gdia::storeUnsupportedVersion() == 3,
                "高版本 WAL 必须被拦截并报告准确版本号");
        const auto afterWal = cloud ? steamWalFile : fileBytes(walPath);
        require(afterWal == walV3, "高版本 WAL 原文件不得被覆盖");
    }

    printf("%s 未来新版本前向兼容拦截测试通过（v3/v4/v5）\n", cloud ? "Steam" : "本地");
}

// 附加破坏性场景独立执行，既有测试入口保持原样。夹具错误仍立即退出，行为断言则汇总。
int edgeFailures = 0;

void expectEdge(bool ok, const char* message) {
    if (!ok) {
        ++edgeFailures;
        printf("  失败：%s\n", message);
    }
}

uint32_t readU32(const std::vector<uint8_t>& bytes, size_t off) {
    require(off + 4 <= bytes.size(), "读取测试夹具 u32");
    uint32_t value = 0;
    memcpy(&value, bytes.data() + off, 4);
    return value;
}

uint16_t readU16(const std::vector<uint8_t>& bytes, size_t off) {
    require(off + 2 <= bytes.size(), "读取测试夹具 u16");
    uint16_t value = 0;
    memcpy(&value, bytes.data() + off, 2);
    return value;
}

template<class T>
T readBytes(const std::vector<uint8_t>& bytes, size_t off) {
    require(off + sizeof(T) <= bytes.size(), "读取测试夹具字段");
    T value{};
    memcpy(&value, bytes.data() + off, sizeof(T));
    return value;
}

template<class T>
void setBytes(std::vector<uint8_t>& bytes, size_t off, T value) {
    require(off + sizeof(T) <= bytes.size(), "修改测试夹具字段");
    memcpy(bytes.data() + off, &value, sizeof(T));
}

bool hasIds(const std::vector<gdia::ItemRecord>& items, const std::vector<uint32_t>& ids) {
    std::vector<uint32_t> actual;
    for (const auto& record : items) actual.push_back(record.id);
    std::sort(actual.begin(), actual.end());
    return actual == ids;
}

struct EdgeStore {
    std::string dir;
    bool cloud;
    std::vector<gdia::ItemRecord> items;

    EdgeStore(const std::string& path, bool cloudMode = false) : dir(path), cloud(cloudMode) {
        createDir(dir);
        clearAllSteamCloudKeys();
    }

    void open() {
        require(openStore(dir, cloud, items), "打开边界测试库");
    }

    std::vector<uint8_t> mainBytes() const {
        return cloud ? steamFile : fileBytes(dir + "\\items.gsv");
    }

    std::vector<uint8_t> walBytes() const {
        return cloud ? steamWalFile : fileBytes(dir + "\\items.wal");
    }

    void setMain(const std::vector<uint8_t>& bytes) {
        if (cloud) steamFile = bytes;
        else {
            gdia::prepareStore(dir, gdia::GameCloudState::Disabled);
            writeRawFile(dir + "\\items.gsv", bytes);
        }
    }

    void setWal(const std::vector<uint8_t>& bytes) {
        if (cloud) steamWalFile = bytes;
        else {
            gdia::prepareStore(dir, gdia::GameCloudState::Disabled);
            writeRawFile(dir + "\\items.wal", bytes);
        }
    }

    void makeMain(unsigned count = 3) {
        open();
        for (unsigned i = 1; i <= count; ++i) {
            auto entry = item("records/items/test/edge.dbr", 100 + i);
            require(gdia::storeAppend(entry) == i, "构造边界测试库存");
        }
        require(gdia::storeCheckpointNow(), "提交边界测试主档");
    }

    void makeV1WithWal() {
        auto first = item("records/items/test/v1-first.dbr", 41);
        first.id = 3;
        auto added = item("records/items/test/v1-wal.dbr", 90);
        added.id = 70;
        added.rawFlags = 0xFFFFFFFEu;
        added.reserved0 = 0xFFFFFFFFu;
        added.reserved1 = 0x80000000u;
        added.mod.assign(128, 'm');
        const auto main = makeV1MainFile({first}, 70, 15000);
        auto wal = makeV1WalHeader(15000, testCrc32(main.data(), main.size()), 1, 70);
        appendV1WalRecord(wal, 1, 1, added.id, encodeV1ItemPayload(added));
        appendV1WalRecord(wal, 2, 2, first.id, {});
        setMain(main);
        setWal(wal);
    }
};

struct EdgeCase {
    const char* id;
    void (*run)(const std::string&);
};

void edgeMainBitFlips(const std::string& path) {
    EdgeStore original(path);
    original.makeMain();
    const auto bytes = original.mainBytes();
    const size_t footer = bytes.size() - 64;
    const size_t second = findGsv2FrameOffset(bytes, 1);
    const size_t third = findGsv2FrameOffset(bytes, 2);
    size_t tested = 0, failed = 0;
    for (size_t at = 0; at < bytes.size(); ++at) {
        if (at == 8 || at == 9 || at == footer + 8 || at == footer + 9) continue;
        EdgeStore trial(path + "\\flip-" + std::to_string(at));
        auto damaged = bytes;
        damaged[at] ^= 1u << (at % 8);
        trial.setMain(damaged);
        trial.open();
        const bool anchorByte = at < 64 || at >= footer;
        std::vector<uint32_t> expected{1, 2, 3};
        if (!anchorByte) {
            const size_t index = at < second ? 0 : (at < third ? 1 : 2);
            expected.erase(expected.begin() + index);
        }
        const bool correct = hasIds(trial.items, expected) && gdia::storeWritable() == anchorByte &&
            isRescueActive() != anchorByte &&
            (anchorByte ? isGsv2Bytes(trial.mainBytes()) : trial.mainBytes() == damaged);
        ++tested;
        if (!correct && failed++ < 4) printf("  首批失败偏移：%zu\n", at);
    }
    printf("  单比特变体 %zu，失败 %zu（版本号字节交由现有高版本用例测试）\n", tested, failed);
    expectEdge(failed == 0, "锚点可自动修复，逐帧位损坏仅隔离所属装备");
}

void edgeMainTruncations(const std::string& path) {
    EdgeStore original(path);
    original.makeMain();
    const auto bytes = original.mainBytes();
    const size_t footer = bytes.size() - 64;
    size_t failed = 0;
    for (size_t end = 1; end < bytes.size(); ++end) {
        EdgeStore trial(path + "\\cut-" + std::to_string(end));
        const std::vector<uint8_t> truncated(bytes.begin(), bytes.begin() + end);
        trial.setMain(truncated);
        trial.open();
        std::vector<uint32_t> expected;
        for (int i = 0; i < 3; ++i) {
            const size_t frameEnd = i == 2 ? footer : findGsv2FrameOffset(bytes, i + 1);
            if (frameEnd <= end) expected.push_back(i + 1);
        }
        const bool footerOnly = end >= footer;
        const bool correct = hasIds(trial.items, expected) && gdia::storeWritable() == footerOnly &&
            isRescueActive() != footerOnly &&
            (footerOnly ? isGsv2Bytes(trial.mainBytes()) : trial.mainBytes() == truncated);
        if (!correct && failed++ < 4) printf("  首批失败截断长度：%zu\n", end);
    }
    printf("  非空真前缀 %zu，失败 %zu\n", bytes.size() - 1, failed);
    expectEdge(failed == 0, "逐字节截断只能恢复完整帧，纯文件尾缺失可自动修复");
}

void edgeInvalidCompactPayloads(const std::string& path) {
    EdgeStore original(path);
    original.makeMain();
    const auto bytes = original.mainBytes();
    const size_t second = findGsv2FrameOffset(bytes, 1);
    const size_t third = findGsv2FrameOffset(bytes, 2);
    const std::vector<uint8_t> common{0, 1, 0, 0, 0, 0, 0, 1, 'x'};
    std::vector<uint8_t> overflowTime{0, 1, 0, 0, 0};
    overflowTime.insert(overflowTime.end(), 9, 0x80);
    overflowTime.insert(overflowTime.end(), {2, 0, 1, 'x'});
    const std::vector<std::vector<uint8_t>> payloads{
        {0x80, 0x80, 0x80, 0x80, 0x10, 0, 0, 0, 0},    // u32 掩码溢出
        {0x80, 0x80, 0x80, 0x04, 1, 0, 0, 0, 0, 0, 1, 'x'}, // 保留 bit 23
        overflowTime,
        {0, 1, 0, 0, 0, 0, 0x7e, 1, 'x'},                  // 未知前缀
        {0, 1, 0, 0, 0, 0, 0x7f, 1, 2},                    // 截断的拾取 GUID
        {0, 1, 0, 0, 0, 0, 0, 255, 'x'},                   // 字符串长度超出剩余字节
        {0, 1, 0, 0, 0, 0, 0, 0, 'x'},                     // 空底材与剩余字节
        {0x80, 0x80, 0x80, 0x80, 8, 1, 0, 0, 0, 0, 0, 1, 'x', 1, 2, 0xbe},
        {0, 1, 0, 0, 0, 0, 0, 1, 'x', 0xbe},               // 多余尾字节
    };
    for (size_t i = 0; i < payloads.size(); ++i) {
        EdgeStore trial(path + "\\bad-" + std::to_string(i));
        auto damaged = bytes;
        auto payload = payloads[i];
        if (i == 5) {                                     // 解码后的长度大于 255
            payload = common;
            payload[6] = 0x80;
            payload[7] = 255;
            payload.resize(8 + 255, 'x');
        }
        std::vector<uint8_t> frame(bytes.begin() + second, bytes.begin() + second + 16);
        setBytes(frame, 6, static_cast<uint16_t>(payload.size()));
        setBytes(frame, 12, testCrc32(frame.data(), 12));
        frame.insert(frame.end(), payload.begin(), payload.end());
        putU32(frame, testCrc32(frame.data(), frame.size()));
        damaged.erase(damaged.begin() + second, damaged.begin() + third);
        damaged.insert(damaged.begin() + second, frame.begin(), frame.end());
        trial.setMain(damaged);
        trial.open();
        if (!hasIds(trial.items, {1, 3}) || gdia::storeWritable() || trial.mainBytes() != damaged) {
            printf("  非法载荷索引：%zu\n", i);
            expectEdge(false, "CRC 正确的非法载荷应被隔离并保留原文件");
        }
    }
    printf("  CRC 合法的非法载荷变体 %zu\n", payloads.size());
}

void edgePayloadLengthLimits(const std::string& path) {
    EdgeStore trial(path);
    trial.open();
    auto entry = item("x");
    entry.mod.assign(256, 'a');
    expectEdge(gdia::storeAppend(entry) == 0 && !exists(gdia::walPath()), "256 B 字符串应在写 WAL 前被拒绝");
    entry.mod.assign(255, 'a');
    require(gdia::storeAppend(entry) == 1, "255 B 字符串可入库");
    entry.mod.clear();
    entry.unknownExt = {1, 0xf0, 0x1f}; // TLV 长度 4080，加必选载荷和掩码总计 4096 B
    entry.unknownExt.resize(4083, 0x42);
    const auto ext = entry.unknownExt;
    require(gdia::storeAppend(entry) == 2, "4096 B 载荷可入库");
    const auto before = trial.walBytes();
    entry.unknownExt[1] = 0xf1;
    entry.unknownExt.push_back(0x42);
    expectEdge(gdia::storeAppend(entry) == 0 && trial.walBytes() == before, "4097 B 载荷应被拒绝且 WAL 不变");
    trial.open();
    expectEdge(hasIds(trial.items, {1, 2}) && trial.items[0].mod.size() == 255 &&
               trial.items[1].unknownExt == ext, "WAL 重放保留 255 B 字符串与 4096 B 载荷");
    require(gdia::storeCheckpointNow(), "提交最大合法载荷");
    const auto main = trial.mainBytes();
    expectEdge(readU16(main, findGsv2FrameOffset(main, 1) + 6) == 4096, "主档确实写入 4096 B 载荷");
    trial.open();
    expectEdge(hasIds(trial.items, {1, 2}) && trial.items[1].unknownExt == ext,
               "从主档重读后 TLV 原字节一致");
}

void edgeConflictingAnchors(const std::string& path) {
    EdgeStore trial(path);
    trial.makeMain();
    auto bytes = trial.mainBytes();
    const size_t footer = bytes.size() - 64;
    bytes[footer + 32] ^= 0x80;
    setBytes(bytes, footer + 60, testCrc32(bytes.data() + footer, 60));
    trial.setMain(bytes);
    trial.open();
    expectEdge(hasIds(trial.items, {1, 2, 3}) && isRescueActive() &&
               !gdia::storeWritable() && trial.mainBytes() == bytes, "两端 CRC 正常但快照 ID 矛盾时必须只读");
}

void edgeV1UpgradeSteamFailures(const std::string& path) {
    createDir(path);
    for (int step = 1; step <= 3; ++step) {
        const std::string label = "M0" + std::to_string(step);
        EdgeStore trial(path + "\\" + label, true);
        trial.makeV1WithWal();
        const auto main = trial.mainBytes();
        const auto wal = trial.walBytes();
        writeWalFails = step == 1;
        writeMainFails = step == 2;
        failWalResetOnce = step == 3;
        trial.open();
        writeWalFails = writeMainFails = failWalResetOnce = false;
        expectEdge(hasIds(trial.items, {70}), "失败当次仍展示重放后的库存");
        expectEdge(fileBytes(gdia::storePath() + ".v1.bak") == main &&
                   fileBytes(gdia::walPath() + ".v1.bak") == wal, "保留逐字节 v1 备份");
        if (step < 3) {
            expectEdge(!gdia::storeWritable() && trial.mainBytes() == main, "主档提交前失败保留 v1 且只读");
            expectEdge(step == 1 ? trial.walBytes() == wal : trial.walBytes().size() == wal.size() + 32,
                       "WAL 中只在标记提交成功后出现过渡检查点");
        } else {
            expectEdge(isGsv2Bytes(trial.mainBytes()) && trial.walBytes().size() == wal.size() + 32,
                       "重置失败时保留已提交 v2 和带过渡检查点的 v1 WAL");
        }
        trial.open();
        expectEdge(gdia::storeWritable() && hasIds(trial.items, {70}) && isGsv2Bytes(trial.mainBytes()) &&
                   trial.walBytes().size() == 64, "重开后完整升级且无重复、无删除复活");
        if (hasIds(trial.items, {70})) {
            const auto& record = trial.items[0];
            expectEdge(record.rawFlags == 0xFFFFFFFEu && record.reserved0 == 0xFFFFFFFFu &&
                       record.reserved1 == 0x80000000u && record.mod.size() == 128, "v1 WAL 非默认字段完整保留");
        }
        auto next = item("next");
        expectEdge(gdia::storeAppend(next) == 71, "升级恢复后沿用 WAL 中分配过的 ID 上界");
        expectEdge(batchDepth == 0, "三步升级失败与重试后 Steam 批次配对");
        printf("  %s 升级步骤 %d 故障注入已完成\n", label.c_str(), step);
    }
}

void edgeV1UpgradeLocalBlocked(const std::string& path) {
    EdgeStore trial(path);
    trial.makeV1WithWal();
    const auto v1 = trial.mainBytes();
    const auto temp = path + "\\items.gsv.tmp";
    createDir(temp);
    trial.open();
    expectEdge(hasIds(trial.items, {70}) && !gdia::storeWritable() && trial.mainBytes() == v1,
               "本地临时文件无法创建时保留 v1 主档和重放结果");
    require(RemoveDirectoryA(temp.c_str()), "解除对测试临时文件的阻塞");
    trial.open();
    expectEdge(gdia::storeWritable() && hasIds(trial.items, {70}) && isGsv2Bytes(trial.mainBytes()) &&
               trial.walBytes().size() == 64, "本地解除故障后可重新升级");
}

void edgeV1TruncatedMain(const std::string& path) {
    EdgeStore trial(path);
    auto first = item("first");
    first.id = 3;
    auto last = item("last");
    last.id = 30;
    auto v1 = makeV1MainFile({first, last}, 80, 15000);
    v1.resize(v1.size() - 1);
    trial.setMain(v1);
    trial.open();
    const auto observed = trial.mainBytes();
    printf("  观察：可见=%zu，可写=%d，已升级=%d，主档原样=%d\n", trial.items.size(),
           gdia::storeWritable(), isGsv2Bytes(observed), observed == v1);
    expectEdge(hasIds(trial.items, {3}) && isRescueActive() && !gdia::storeWritable() &&
               observed == v1, "v1 尾槽缺失 1 字节应先保留原档并等待抢救确认");
}

void edgeV1HeaderDamaged(const std::string& path) {
    EdgeStore trial(path);
    auto entry = item("one");
    entry.id = 3;
    auto v1 = makeV1MainFile({entry}, 80, 15000);
    v1[20] ^= 1;
    trial.setMain(v1);
    trial.open();
    if (isGsv2Bytes(trial.mainBytes()))
        printf("  观察：升级后的 nextId=%u（旧提示 80）\n", readU32(trial.mainBytes(), 12));
    expectEdge(hasIds(trial.items, {3}) && !gdia::storeWritable() && trial.mainBytes() == v1,
               "v1 头失信且无法证明历史 ID 上界时禁止自动升级");
}

void edgeV1OlderThanWal(const std::string& path) {
    EdgeStore trial(path, true);
    trial.makeMain(1);
    auto added = item("only-v2-wal");
    require(gdia::storeAppend(added) == 2, "创建待提交的 WAL v2 记录");
    const auto wal = trial.walBytes();
    auto first = item("old-main");
    first.id = 1;
    const auto olderMain = makeV1MainFile({first}, 2, 15000);
    trial.setMain(olderMain);
    trial.open();
    printf("  观察：可见=%zu，可写=%d，WAL %zu → %zu B\n", trial.items.size(),
           gdia::storeWritable(), wal.size(), trial.walBytes().size());
    expectEdge(!gdia::storeWritable() && trial.mainBytes() == olderMain && trial.walBytes() == wal,
               "v1 主档与含业务操作的 v2 WAL 混配应保留两份原件");
}

void edgeV1TransitionIdentity(const std::string& path) {
    createDir(path);
    EdgeStore trial(path + "\\transition", true);
    trial.makeV1WithWal();
    failWalResetOnce = true;
    trial.open();
    require(!failWalResetOnce && isGsv2Bytes(trial.mainBytes()), "构造已提交 GSV2 但尚未清 WAL v1 的过渡状态");
    const auto target = trial.mainBytes();
    const auto oldWal = trial.walBytes();

    EdgeStore other(path + "\\different-vault", true);
    other.makeV1WithWal();
    auto foreignItem = item("records/items/test/v1-wal.dbr", 91);
    foreignItem.id = 70;
    foreignItem.rawFlags = 0xFFFFFFFEu;
    foreignItem.reserved0 = 0xFFFFFFFFu;
    foreignItem.reserved1 = 0x80000000u;
    foreignItem.mod.assign(128, 'm');
    const auto foreignV1 = makeV1MainFile({foreignItem}, 71, 15001);
    other.setMain(foreignV1);
    other.setWal({});
    other.open();
    const auto replacement = other.mainBytes();
    require(replacement != target && replacement.size() == target.size(), "装载真实写入的等长异库快照");
    printf("  两主档 CRC32：%08X / %08X\n", testCrc32(target.data(), target.size()),
           testCrc32(replacement.data(), replacement.size()));
    trial.setMain(replacement);
    trial.setWal(oldWal);
    trial.open();
    printf("  观察：冲突=%d，可写=%d，WAL %zu → %zu B\n", isWalConflictActive(),
           gdia::storeWritable(), oldWal.size(), trial.walBytes().size());
    expectEdge(isWalConflictActive() && !gdia::storeWritable() && trial.walBytes() == oldWal,
               "旧过渡检查点不得将异库的等长 GSV2 当作目标主档并清 WAL");
}

void edgeV1BackupBlocked(const std::string& path) {
    EdgeStore trial(path);
    trial.makeV1WithWal();
    const auto main = trial.mainBytes();
    const auto wal = trial.walBytes();
    createDir(path + "\\items.gsv.v1.bak");
    createDir(path + "\\items.wal.v1.bak");
    trial.open();
    printf("  观察：无可用备份时已升级=%d，WAL=%zu B\n", isGsv2Bytes(trial.mainBytes()), trial.walBytes().size());
    expectEdge(!gdia::storeWritable() && trial.mainBytes() == main && trial.walBytes() == wal,
               "备份路径无法保存 v1 原件时暂停升级");
}

void edgeV1EmptySlots(const std::string& path) {
    EdgeStore trial(path);
    auto entry = item("filled");
    entry.id = 29;
    auto v1 = makeV1MainFile({entry}, 101, 15000);
    const auto freeSlot = makeV1Slot(0, {});
    v1.insert(v1.begin() + 64, freeSlot.begin(), freeSlot.end());
    v1.insert(v1.end(), freeSlot.begin(), freeSlot.end());
    setBytes(v1, 16, uint32_t{3});
    setBytes(v1, 20, testCrc32(v1.data(), 20));
    trial.setMain(v1);
    trial.open();
    expectEdge(hasIds(trial.items, {29}) && isGsv2Bytes(trial.mainBytes()) &&
               fileBytes(gdia::storePath() + ".v1.bak") == v1, "v1 空闲槽不会转成装备且原档逐字节备份");
    auto next = item("next");
    expectEdge(gdia::storeAppend(next) == 101, "升级保留高于现存最大装备 ID 的 nextId");
}

std::vector<uint8_t> checkpointTarget(const std::vector<uint8_t>& wal, int index) {
    const size_t offset = findWalRecordOffset(wal, index);
    require(wal[offset + 12] == 3 && readU16(wal, offset + 14) == 24 &&
            wal.size() >= offset + 52, "提取 WAL v2 检查点目标");
    return {wal.begin() + offset + 28, wal.begin() + offset + 52};
}

void edgeWalSameCheckpointOnRetry(const std::string& path) {
    EdgeStore trial(path, true);
    trial.makeMain(1);
    auto entry = item("checkpoint");
    require(gdia::storeAppend(entry) == 2, "创建检查点重试样本");
    writeMainFails = true;
    require(!gdia::storeCheckpointNow(), "第一次主档提交注入失败");
    const auto first = checkpointTarget(trial.walBytes(), 1);
    require(!gdia::storeCheckpointNow(), "同一会话再次注入失败");
    expectEdge(checkpointTarget(trial.walBytes(), 2) == first, "同一会话重试沿用原检查点目标");
    trial.open();
    require(!gdia::storeCheckpointNow(), "重启后再次注入失败");
    const auto restarted = checkpointTarget(trial.walBytes(), 3);
    printf("  观察：代数一致=%d，快照 ID 一致=%d，内容摘要一致=%d\n",
           memcmp(first.data(), restarted.data(), 8) == 0,
           memcmp(first.data() + 8, restarted.data() + 8, 8) == 0,
           memcmp(first.data() + 16, restarted.data() + 16, 8) == 0);
    expectEdge(restarted == first, "重启后同一次失败提交继续使用原检查点目标");
    writeMainFails = false;
    require(gdia::storeCheckpointNow(), "解除失败后提交");
    trial.open();
    expectEdge(hasIds(trial.items, {1, 2}) && trial.walBytes().size() == 64, "最终提交只有一份新增装备");
}

template<bool shorterRemote>
void edgeWalPrefix(const std::string& path) {
    EdgeStore trial(path, true);
    trial.makeMain(1);
    auto entry = item("prefix");
    require(gdia::storeAppend(entry) == 2, "写入 WAL 共同前缀");
    const auto shortWal = trial.walBytes();
    require(gdia::storeAppend(entry) == 3, "写入 WAL 后缀");
    const auto longWal = trial.walBytes();
    const auto backup = gdia::walPath();
    if (shorterRemote) trial.setWal(shortWal);
    else writeRawFile(backup, shortWal);
    trial.open();
    const bool allVisible = hasIds(trial.items, {1, 2, 3});
    if (!shorterRemote) {
        printf("  观察：可见=%zu，可写=%d，备份保留完整后缀=%d\n",
               trial.items.size(), gdia::storeWritable(), fileBytes(backup) == longWal);
        expectEdge(allVisible && gdia::storeWritable() && !isWalConflictActive() &&
                       fileBytes(backup) == longWal,
                   "云 WAL 扩展本机前缀应正常重放");
    } else {
        // P0-3 对齐 Steam 选择：完整短前缀先归档本机较长备份到 history，再采用 Steam 当前版本并提示可一键切回
        const auto rep = gdia::storeConflictReport();
        const auto histDir = gdia::storePath().substr(0, gdia::storePath().find_last_of('\\')) +
                             "\\history\\" + rep.historyArchiveId;
        const bool archivedIntact = !rep.historyArchiveId.empty() && fileBytes(histDir + "\\items.wal") == longWal;
        printf("  观察：可见=%zu，可写=%d，归档完整后缀=%d\n",
               trial.items.size(), gdia::storeWritable(), archivedIntact);
        expectEdge(hasIds(trial.items, {1, 2}) && gdia::storeWritable() && rep.active && !rep.blocking &&
                       rep.kind == gdia::StoreConflictKind::VersionSwitched && archivedIntact,
                   "Steam 交付健康短前缀时先归档本机完整后缀，再对齐 Steam 版本并支持游戏内切回");
        std::vector<gdia::ItemRecord> switched;
        expectEdge(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptB, switched) &&
                       hasIds(switched, {1, 2, 3}),
                   "游戏内选择切回存档 B 可完整恢复已归档后缀");
    }
}

void edgeWalHealthyBackup(const std::string& path) {
    EdgeStore trial(path, true);
    trial.makeMain(1);
    auto entry = item("backup-only");
    require(gdia::storeAppend(entry) == 2 && gdia::storeAppend(entry) == 3, "生成有健康备份的 WAL");
    const auto goodWal = trial.walBytes();
    const auto backup = gdia::walPath();
    auto damaged = goodWal;
    damaged[findWalRecordOffset(damaged, 0) + 28] ^= 1;
    trial.setWal(damaged);
    trial.open();
    const bool allVisible = hasIds(trial.items, {1, 2, 3});
    printf("  观察：可见=%zu，可写=%d，WAL %zu → %zu B，原健康备份保留=%d\n",
           trial.items.size(), gdia::storeWritable(), damaged.size(), trial.walBytes().size(),
           fileBytes(backup) == goodWal);
    expectEdge(allVisible || (!gdia::storeWritable() && fileBytes(backup) == goodWal),
               "坏云 WAL 有健康本机副本时必须能找回所有已确认新增");
}

void edgeWalForeignRemove(const std::string& path) {
    createDir(path);
    EdgeStore one(path + "\\local-vault");
    one.makeMain(2);
    const auto main = one.mainBytes();
    EdgeStore two(path + "\\foreign-vault");
    two.makeMain(2);
    require(gdia::storeRemove(1), "另一份库已完成取回");
    auto foreign = two.walBytes();
    foreign[12] ^= 1;
    one.setWal(foreign);
    one.open();
    printf("  观察：剩余=%zu，可写=%d，主档原样=%d\n",
           one.items.size(), gdia::storeWritable(), one.mainBytes() == main);
    expectEdge(hasIds(one.items, {1, 2}) && one.mainBytes() == main,
               "失去可信基线的异库 WAL 删除不得作用于本机同号装备");
}

void edgeWalBoundHashMismatch(const std::string& path) {
    EdgeStore trial(path);
    trial.makeMain(1);
    auto entry = item("not-on-base");
    require(gdia::storeAppend(entry) == 2, "写入 WAL 测试新增");
    auto wal = trial.walBytes();
    wal[40] ^= 1;
    setBytes(wal, 12, uint32_t{0});
    setBytes(wal, 12, testCrc32(wal.data(), 64));
    trial.setWal(wal);
    trial.open();
    expectEdge(hasIds(trial.items, {1}) && !gdia::storeWritable() && isWalConflictActive() &&
               gdia::storeConflictReport().diff.mergeableCount == 1 && trial.walBytes() == wal,
               "仅基线内容摘要不匹配也应锁住，保留待抢救新增");
}

void edgeWalTruncatedRemove(const std::string& path) {
    EdgeStore trial(path);
    trial.makeMain(2);
    auto entry = item("kept-add");
    require(gdia::storeAppend(entry) == 3 && gdia::storeRemove(1), "生成新增和已确认取回");
    auto wal = trial.walBytes();
    wal.resize(wal.size() - 1);
    trial.setWal(wal);
    trial.open();
    printf("  观察：取回的装备重新可见=%d，可写=%d，WAL 副本保留=%d\n",
           hasIds(trial.items, {1, 2, 3}), gdia::storeWritable(), exists(gdia::walPath() + ".corrupt"));
    expectEdge(!hasIds(trial.items, {1, 2, 3}) || !gdia::storeWritable(),
               "截断曾持久化的取回记录后，不能静默让原装备再次可取回");
}

void edgeWalSequenceOverflow(const std::string& path) {
    EdgeStore trial(path);
    trial.makeMain(1);
    auto added = item("seq");
    require(gdia::storeAppend(added) == 2, "写入 WAL 边界序号样本");
    auto wal = trial.walBytes();
    const size_t offset = findWalRecordOffset(wal, 0);
    setBytes(wal, offset + 8, uint32_t{0xFFFFFFFFu});
    setBytes(wal, offset + 20, testCrc32(wal.data() + offset, 20));
    trial.setWal(wal);
    trial.open();
    if (gdia::storeAppend(added) != 0) {
        const auto after = trial.walBytes();
        const uint32_t seq = readU32(after, findWalRecordOffset(after, after.size() > wal.size() ? 1 : 0) + 8);
        printf("  观察：后续入库成功，写入 seq=%u\n", seq);
        expectEdge(seq != 0, "WAL seq 不允许回绕并写入 0");
    }
}

void edgeWalPostCheckpointSuffix(const std::string& path) {
    EdgeStore trial(path, true);
    trial.makeMain(1);
    auto added = item("merged");
    require(gdia::storeAppend(added) == 2, "写入即将合并的新增");
    failWalResetOnce = true;
    require(gdia::storeCheckpointNow() && !failWalResetOnce, "构造新主档和未重置的旧 WAL");
    const auto oldWal = trial.walBytes();

    auto suffix = item("later");
    require(gdia::storeAppend(suffix) == 3, "生成一条合法的新增记录供混合文件夹具使用");
    const auto newWal = trial.walBytes();
    const size_t offset = findWalRecordOffset(newWal, 0);
    auto mixed = oldWal;
    const size_t suffixOffset = mixed.size();
    mixed.insert(mixed.end(), newWal.begin() + offset, newWal.end());
    setBytes(mixed, suffixOffset + 8, uint32_t{3});
    setBytes(mixed, suffixOffset + 20, testCrc32(mixed.data() + suffixOffset, 20));
    trial.setWal(mixed);
    trial.open();
    printf("  观察：可见=%zu，可写=%d，WAL %zu → %zu B\n",
           trial.items.size(), gdia::storeWritable(), mixed.size(), trial.walBytes().size());
    expectEdge(hasIds(trial.items, {1, 2, 3}) || (!gdia::storeWritable() && trial.walBytes() == mixed),
               "命中旧检查点只能确认其之前的业务操作，必须保护其后的有效新增");
}

void edgeWalRescueResetFailure(const std::string& path) {
    EdgeStore trial(path, true);
    trial.makeMain(3);
    auto entry = item("wal-add");
    require(gdia::storeAppend(entry) == 4, "在抢救前写入一条 WAL");
    auto damaged = trial.mainBytes();
    damaged[findGsv2FrameOffset(damaged, 1) + 16] ^= 1;
    require(DeleteFileA(gdia::storePath().c_str()), "测试夹具模拟缺少健康主档备份");
    trial.setMain(damaged);
    trial.open();
    require(isRescueActive() && hasIds(trial.items, {1, 3, 4}), "进入可见匹配 WAL 的抢救状态");
    failWalResetOnce = true;
    std::vector<gdia::ItemRecord> rescuedOut;
    require(!gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, rescuedOut) && !failWalResetOnce &&
                !gdia::storeWritable(),
            "发布抢救结果后注入 WAL 重置失败（P1-05 暂锁只读，待重启按检查点自动清 WAL）");
    trial.open();
    printf("  观察：可见=%zu，可写=%d，WAL 冲突=%d，WAL=%zu B\n",
           trial.items.size(), gdia::storeWritable(), isWalConflictActive(), trial.walBytes().size());
    expectEdge(hasIds(trial.items, {1, 3, 4}) && gdia::storeWritable() && trial.walBytes().size() == 64,
               "已确认抢救且主档交付后，重启应识别已合并 WAL 并重置");
}

void edgeCloudSnapshotRollback(const std::string& path) {
    EdgeStore trial(path, true);
    trial.makeMain(1);
    const auto older = trial.mainBytes();
    const auto olderWal = trial.walBytes();
    auto added = item("newer-remote");
    require(gdia::storeAppend(added) == 2 && gdia::storeCheckpointNow(), "生成同库更高代主档");
    const auto newer = trial.mainBytes();
    trial.setMain(older);
    trial.setWal(olderWal);
    trial.open();
    const auto rep = gdia::storeConflictReport();
    const auto histDir = gdia::storePath().substr(0, gdia::storePath().find_last_of('\\')) +
                         "\\history\\" + rep.historyArchiveId;
    const bool archivedIntact = !rep.historyArchiveId.empty() && fileBytes(histDir + "\\items.gsv") == newer;
    printf("  观察：可见=%zu，可写=%d，更新备份归档保留=%d\n",
           trial.items.size(), gdia::storeWritable(), archivedIntact);
    expectEdge(hasIds(trial.items, {1}) && gdia::storeWritable() && rep.active && !rep.blocking &&
                   rep.kind == gdia::StoreConflictKind::VersionSwitched && archivedIntact &&
                   rep.sideA.totalCount == 1 && rep.sideB.totalCount == 2,
               "Steam 主动切换较旧同库快照时，先归档较新本机备份到 history 再采用 Steam 当前版本");
    std::vector<gdia::ItemRecord> switched;
    expectEdge(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptB, switched) &&
                   hasIds(switched, {1, 2}),
               "玩家在游戏内选择切换回存档 B 时可完整还原较新版本");
}


void edgeDuplicateGsv2Id(const std::string& path) {
    EdgeStore trial(path);
    trial.makeMain();
    auto bytes = trial.mainBytes();
    const size_t first = findGsv2FrameOffset(bytes, 0);
    const size_t second = findGsv2FrameOffset(bytes, 1);
    const std::vector<uint8_t> duplicate(bytes.begin() + first, bytes.begin() + second);
    bytes.insert(bytes.begin() + second, duplicate.begin(), duplicate.end());
    trial.setMain(bytes);
    trial.open();
    expectEdge(hasIds(trial.items, {1, 2, 3}) && isRescueActive() &&
               !gdia::storeWritable() && trial.mainBytes() == bytes,
               "重复合法装备帧应被识别，原档在只读状态下受到保护");
}

template<bool cloud>
void edgeMixedOperations(const std::string& path) {
    EdgeStore trial(path, cloud);
    trial.open();
    std::map<uint32_t, uint32_t> model;
    std::minstd_rand random(61729);
    uint32_t nextId = 1;
    unsigned adds = 0, removes = 0, reloads = 0, checkpoints = 0;
    for (unsigned step = 1; step <= 180; ++step) {
        if (model.empty() || random() % 5 < 3) {
            const uint32_t seed = random();
            auto added = item("mixed", seed);
            const auto id = gdia::storeAppend(added);
            expectEdge(id == nextId, "重启与合并之间每次入库应继续递增 ID");
            model.emplace(nextId++, seed);
            ++adds;
        } else {
            auto selected = model.begin();
            std::advance(selected, random() % model.size());
            expectEdge(gdia::storeRemove(selected->first), "混合操作中的已存在装备应成功删除");
            model.erase(selected);
            ++removes;
        }
        if (step % 17 == 0) {
            expectEdge(gdia::storeCheckpointNow(), "混合操作的定期合并应成功");
            ++checkpoints;
        }
        if (step % 13 == 0 || step == 180) {
            trial.open();
            std::map<uint32_t, uint32_t> found;
            for (const auto& entry : trial.items) found.emplace(entry.id, entry.seed);
            if (found != model || found.size() != trial.items.size() || !gdia::storeWritable()) {
                printf("  首个不一致重启点=%u，期望=%zu，实际=%zu\n", step, model.size(), trial.items.size());
                expectEdge(false, "重启后库存 ID 和种子应与内存参考模型相同");
                break;
            }
            ++reloads;
        }
    }
    printf("  模型种子 61729，新增 %u、删除 %u、主动检查点 %u、重开核对 %u\n", adds, removes, checkpoints, reloads);
}

void edgeLegacyReturnPendingIgnored(const std::string& path) {
    EdgeStore trial(path, true);
    trial.makeMain(2);
    const auto accountDir = gdia::storePath().substr(0, gdia::storePath().find_last_of('\\'));
    const std::string pending = accountDir + "\\return.pending";
    // 写入损坏字节与伪造 8B 旧版 return.pending 均必须完全无视
    writeRawFile(pending, {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02});
    trial.open();
    expectEdge(hasIds(trial.items, {1, 2}) && gdia::storeWritable() && !gdia::storeConflictReport().active,
               "损坏的旧版 return.pending 必须完全无视且不影响可写");
    std::vector<uint8_t> v1Pending;
    putU32(v1Pending, 1);
    putU32(v1Pending, 0x12345678u);
    writeRawFile(pending, v1Pending);
    trial.open();
    expectEdge(hasIds(trial.items, {1, 2}) && gdia::storeWritable() && !gdia::storeConflictReport().active,
               "8 字节旧版 return.pending 必须完全无视且不影响可写");
}

int runEdgeCases(const std::string& root, const char* selected) {
    const EdgeCase cases[] = {
        {"G01", edgeMainBitFlips},
        {"G02", edgeMainTruncations},
        {"G03", edgeInvalidCompactPayloads},
        {"G04", edgePayloadLengthLimits},
        {"G05", edgeConflictingAnchors},
        {"G06", edgeDuplicateGsv2Id},
        {"G07", edgeMixedOperations<false>},
        {"G08", edgeMixedOperations<true>},
        {"M01-M03", edgeV1UpgradeSteamFailures},
        {"M04", edgeV1UpgradeLocalBlocked},
        {"M05", edgeV1TruncatedMain},
        {"M06", edgeV1HeaderDamaged},
        {"M07", edgeV1OlderThanWal},
        {"M08", edgeV1TransitionIdentity},
        {"M09", edgeV1BackupBlocked},
        {"M10", edgeV1EmptySlots},
        {"W01", edgeWalSameCheckpointOnRetry},
        {"W02", edgeWalPrefix<false>},
        {"W03", edgeWalPrefix<true>},
        {"W04", edgeWalHealthyBackup},
        {"W05", edgeWalForeignRemove},
        {"W06", edgeWalBoundHashMismatch},
        {"W07", edgeWalTruncatedRemove},
        {"W08", edgeWalSequenceOverflow},
        {"W09", edgeWalPostCheckpointSuffix},
        {"W10", edgeWalRescueResetFailure},
        {"W11", edgeCloudSnapshotRollback},
        {"W12", edgeLegacyReturnPendingIgnored},
    };

    quiet = true;
    unsigned passed = 0, failed = 0;
    for (const auto& test : cases) {
        if (selected && strcmp(test.id, selected) != 0) continue;
        printf("[%s] 开始\n", test.id);
        const int previous = edgeFailures;
        test.run(root + "\\" + test.id);
        expectEdge(batchDepth == 0, "模拟 Steam 批次应关闭");
        if (edgeFailures == previous) {
            ++passed;
            printf("[%s] PASS\n", test.id);
        } else {
            ++failed;
            printf("[%s] FAIL（%d 项断言）\n", test.id, edgeFailures - previous);
        }
    }

    require(passed + failed != 0, "未找到指定边界用例");
    printf("边界套件：%u 组通过，%u 组失败，%d 项断言失败\n", passed, failed, edgeFailures);
    return failed == 0 ? 0 : 1;
}

// ---------------------------------------------------------------- GDIA → GDIB 品牌升级与防覆盖专项测试

void testGdibRebrandAndMigration(const std::string& base) {
    createDir(base);

    // G1 + G2：Steam 旧 gdia/items.gsv (v1) → gdib/items.gsv + 64B gdib/items.wal + migration.meta + 128B GDIBTOMB(0xFFFE)
    //          且预置 1B 假 .v1.bak 绝不能欺骗归档校验（真实 v1 必须按摘要另存并回读一致）
    {
        const std::string dir = base + "\\g1-g2";
        const std::string gdibRoot = dir + "\\GDIB";
        const std::string gdiaRoot = dir + "\\GDIA";
        createDir(dir);
        createDir(gdibRoot);
        createDir(gdiaRoot);
        createDir(gdibRoot + "\\steam");
        createDir(gdibRoot + "\\steam\\" + std::to_string(steamAccount));
        clearAllSteamCloudKeys();

        // 预置 1 字节假备份，模拟评审表「已有 1B 无关 .v1.bak」场景
        const std::string fakeBak = gdibRoot + "\\steam\\" + std::to_string(steamAccount) + "\\items.gsv.v1.bak";
        writeRawFile(fakeBak, {0x42});

        auto a = item("records/items/gearweapons/swords1h/mig_a.dbr", 701);
        a.id = 10;
        a.prefixRecord = "records/items/lootaffixes/prefix/mig_pre.dbr";
        a.suffixRecord = "records/items/lootaffixes/suffix/mig_suf.dbr";
        a.rawFlags = 0x12345679u;
        a.hardcore = true;
        a.materiaCombines = 3;
        a.prefixRarity = 2;
        a.mod = "mig-mod";
        a.cloudId = "pickup:{ABCDEF01-2345-6789-ABCD-EF0123456789}";
        a.reserved0 = 0xCAFEBABEu;
        a.reserved1 = 0xDEADBEEFu;
        auto b = item("records/items/gearaccessories/rings/mig_b.dbr", 702);
        b.id = 25;
        b.stackSize = 4;
        const auto v1Main = makeV1MainFile({a, b}, 99, 55555);
        steamLegacyMain = v1Main;

        std::vector<gdia::ItemRecord> items;
        require(openStore(gdibRoot, true, items, gdiaRoot) && gdia::storeWritable(), "G1: Steam v1 自动迁移到 GDIB 成功");
        require(items.size() == 2 && items[0].id == 10 && items[1].id == 25, "G1: ID 与件数完整保留");
        require(items[0].rawFlags == a.rawFlags && items[0].reserved0 == a.reserved0 &&
                    items[0].reserved1 == a.reserved1 && items[0].mod == a.mod &&
                    items[0].cloudId == a.cloudId && items[1].stackSize == 4,
                "G1: v1 全字段无损迁移");
        require(!steamFile.empty() && memcmp(steamFile.data(), kGsv2HeaderMagic, 8) == 0, "G1: 新主档写入 gdib/items.gsv");
        require(steamWalFile.size() == 64 && memcmp(steamWalFile.data(), "GDIAWH02", 8) == 0,
                "G1: 新空 WAL 为 64 B 有效 GDIAWH02 头");
        require(steamMigrationMeta.size() == 128 && memcmp(steamMigrationMeta.data(), "GDIBMIG1", 8) == 0,
                "G1: 同步写入 128 B migration.meta");
        require(steamLegacyMain.size() == 128 && memcmp(steamLegacyMain.data(), kGsv2HeaderMagic, 8) == 0 &&
                    readBytes<uint16_t>(steamLegacyMain, 8) == 0xFFFEu &&
                    memcmp(steamLegacyMain.data() + 16, "GDIBTOMB", 8) == 0,
                "G1: 旧云键 gdia/items.gsv 已写入 128 B GDIBTOMB(formatVer=0xFFFE) 墓碑");
        require(!gdia::storeLegacyGuardInfo().active, "G1: 迁移完成后旧云键守护状态正常");
        // 验证 1B 假备份未被覆盖，且真实 v1 已被另存为摘要后缀 .v1.bak
        require(fileBytes(fakeBak) == std::vector<uint8_t>{0x42}, "G2: 原有 1B 假 .v1.bak 保持不动");
        WIN32_FIND_DATAA fd{};
        const std::string accDir = gdibRoot + "\\steam\\" + std::to_string(steamAccount);
        HANDLE find = FindFirstFileA((accDir + "\\items.gsv.*.v1.bak").c_str(), &fd);
        require(find != INVALID_HANDLE_VALUE, "G2: 真实 v1 原件已按摘要另存为新 .v1.bak");
        const std::string realBak = accDir + "\\" + fd.cFileName;
        FindClose(find);
        require(fileBytes(realBak) == v1Main, "G2: 摘要后缀 .v1.bak 与真实 v1 逐字节一致");
        // 下一个新装备 ID 必须 >= 99
        auto c = item("records/items/test/next_after_mig.dbr", 703);
        require(gdia::storeAppend(c) == 99, "G1: 迁移后 nextId 单调不回退");
    }

    // G3：云端 v1 损坏（ID 2、3，尾槽截断 1B）+ 本机旧镜像（ID 1、2，相同 createTimeMs）
    //     绝不能凭 createTimeMs 自动发布本机旧镜像（防止 ID 1 复活、ID 3 丢失）
    {
        const std::string dir = base + "\\g3-no-createtime-replace";
        const std::string gdibRoot = dir + "\\GDIB";
        const std::string gdiaRoot = dir + "\\GDIA";
        createDir(dir);
        createDir(gdibRoot);
        createDir(gdiaRoot);
        createDir(gdiaRoot + "\\steam");
        createDir(gdiaRoot + "\\steam\\" + std::to_string(steamAccount));
        clearAllSteamCloudKeys();

        auto i1 = item("records/items/test/deleted_id1.dbr", 1); i1.id = 1;
        auto i2 = item("records/items/test/keep_id2.dbr", 2); i2.id = 2;
        auto i3 = item("records/items/test/new_id3.dbr", 3); i3.id = 3;
        const auto staleMirror = makeV1MainFile({i1, i2}, 3, 88888);
        auto damagedCloud = makeV1MainFile({i2, i3}, 4, 88888);
        damagedCloud.pop_back();   // 尾槽截断 1 字节
        writeRawFile(gdiaRoot + "\\steam\\" + std::to_string(steamAccount) + "\\items.gsv", staleMirror);
        steamLegacyMain = damagedCloud;

        std::vector<gdia::ItemRecord> items;
        require(openStore(gdibRoot, true, items, gdiaRoot) && !gdia::storeWritable(),
                "G3: 云端 v1 损坏时绝不凭 createTimeMs 自动发布旧镜像");
        require(isRescueActive(), "G3: 进入只读抢救态");
        require(items.size() == 1 && items[0].id == 2, "G3: 只展示云原件完好槽位（ID 1 绝不复活）");
        require(steamFile.empty(), "G3: 未自动提交新 gdib/items.gsv");
        const std::string accDir = gdibRoot + "\\steam\\" + std::to_string(steamAccount);
        require(exists(accDir + "\\legacy_source_main.corrupt") && exists(accDir + "\\legacy_mirror.bak"),
                "G3: 损坏云原件与候选本机旧镜像均独立保全");
    }

    // G4：部分成功重启恢复协议（a: 缺 WAL 按凭据补 64B 空头；b: 缺墓碑由第三台无备份电脑幂等补锁；c: 先收到墓碑缺新主档拒绝建空库；d: 归档后重试复用同一目标身份）
    {
        const std::string dir = base + "\\g4-partial";
        const std::string pcA = dir + "\\pcA_GDIB";
        const std::string pcC = dir + "\\pcC_GDIB";
        const std::string gdiaRoot = dir + "\\GDIA";
        createDir(dir);
        createDir(pcA);
        createDir(pcC);
        createDir(gdiaRoot);
        clearAllSteamCloudKeys();

        auto x = item("records/items/test/partial_x.dbr", 801); x.id = 5;
        const auto v1Src = makeV1MainFile({x}, 20, 12345);
        steamLegacyMain = v1Src;

        // 4d: 首次迁移写主档失败 → 已写 migration.receipt(Archived)，重试应复用同一 targetVaultId/snapshotId
        failWriteKeys.insert(gdia::steam_cloud::kMainFile);
        std::vector<gdia::ItemRecord> items;
        require(openStore(pcA, true, items, gdiaRoot) && !gdia::storeWritable(), "G4d: 写主档失败暂停且保留凭据");
        const std::string receiptPath = pcA + "\\steam\\" + std::to_string(steamAccount) + "\\migration.receipt";
        require(exists(receiptPath), "G4d: 已落盘 migration.receipt");
        const auto receiptBytes1 = fileBytes(receiptPath);
        const uint64_t plannedVaultId = readBytes<uint64_t>(receiptBytes1, 48);
        const uint64_t plannedSnapId = readBytes<uint64_t>(receiptBytes1, 64);

        // 4b: 放行新库写入，但故意让写旧键墓碑失败（模拟写完新库后在写墓碑前崩溃）
        failWriteKeys.clear();
        failWriteKeys.insert(gdia::steam_cloud::kLegacyMainFile);
        require(openStore(pcA, true, items, gdiaRoot) && gdia::storeWritable(), "G4b: 重试提交新库成功");
        require(readBytes<uint64_t>(steamFile, 16) == plannedVaultId &&
                    readBytes<uint64_t>(steamFile, 32) == plannedSnapId,
                "G4d: 重试严格复用了首次凭据的目标 vaultId/snapshotId");
        require(steamLegacyMain == v1Src, "G4b: 模拟崩溃点——旧云键仍是原始 v1");

        // 4a: 模拟 WAL 尚未抵达（清空 gdib/items.wal）+ 第三台完全无本地备份的 PC C 接入
        failWriteKeys.clear();
        steamWalFile.clear();
        require(openStore(pcC, true, items, gdiaRoot) && gdia::storeWritable() && items.size() == 1,
                "G4a/b: 第三台无备份电脑 PC C 接入成功");
        require(steamWalFile.size() == 64 && memcmp(steamWalFile.data(), "GDIAWH02", 8) == 0,
                "G4a: 按 migration.meta 自动补写 64 B 有效空 WAL");
        require(steamLegacyMain.size() == 128 && memcmp(steamLegacyMain.data() + 16, "GDIBTOMB", 8) == 0,
                "G4b: 第三台无备份电脑凭 migration.meta 幂等补写 GDIBTOMB 墓碑");

        // 4c: 另一台机器先收到墓碑、新主档尚未抵达 → 必须拒绝建空库并暂停
        const auto savedMain = steamFile;
        const auto savedWal = steamWalFile;
        steamFile.clear();
        steamWalFile.clear();
        const std::string pcD = dir + "\\pcD_GDIB";
        createDir(pcD);
        require(!openStore(pcD, true, items, gdiaRoot) && !gdia::storeWritable() && steamFile.empty() &&
                    gdia::storeBlockReason() != nullptr,
                "G4c: 先收到墓碑但缺新主档时拒绝建空库并给出阻塞提示");
        steamFile = savedMain;
        steamWalFile = savedWal;
    }

    // G5：旧云键后续缺失 / 被活跃旧版 v1 覆写 / 重锁前再次变更的竞态防护
    {
        const std::string dir = base + "\\g5-legacy-guard";
        const std::string gdibRoot = dir + "\\GDIB";
        const std::string gdiaRoot = dir + "\\GDIA";
        createDir(dir);
        createDir(gdibRoot);
        createDir(gdiaRoot);
        clearAllSteamCloudKeys();

        auto a = item("records/items/test/g5_a.dbr", 901); a.id = 1;
        steamLegacyMain = makeV1MainFile({a}, 2, 22222);
        std::vector<gdia::ItemRecord> items;
        require(openStore(gdibRoot, true, items, gdiaRoot) && gdia::storeWritable(), "G5: 初始迁移成功");
        const auto intactMain = steamFile;

        // 5a: 旧云键被删（有 migration.meta → 自动恢复墓碑）
        steamLegacyMain.clear();
        require(openStore(gdibRoot, true, items, gdiaRoot) && !gdia::storeLegacyGuardInfo().active &&
                    steamLegacyMain.size() == 128 && memcmp(steamLegacyMain.data() + 16, "GDIBTOMB", 8) == 0,
                "G5a: 有凭据时旧云键消失自动恢复墓碑");

        // 5a2-pure: 无迁移凭据且旧云键缺失 → 视同纯 GDIB 用户，绝不误报 TombstoneMissing
        const auto savedMigMeta = steamMigrationMeta;
        steamLegacyMain.clear();
        steamMigrationMeta.clear();
        DeleteFileA((gdibRoot + "\\steam\\" + std::to_string(steamAccount) + "\\migration.receipt").c_str());
        require(openStore(gdibRoot, true, items, gdiaRoot) && gdia::storeWritable() &&
                    !gdia::storeLegacyGuardInfo().active,
                "G5a2-pure: 无迁移凭据且旧云键为空时不误报 TombstoneMissing");

        // 5a2-migrated: 存在迁移凭据且旧云键缺失、同时 Steam 写保护标记失败 → 标记 TombstoneMissing 待核对
        steamMigrationMeta = savedMigMeta;
        steamLegacyMain.clear();
        failWriteKeys.insert(gdia::steam_cloud::kLegacyMainFile);
        require(openStore(gdibRoot, true, items, gdiaRoot) && gdia::storeLegacyGuardInfo().active &&
                    gdia::storeLegacyGuardInfo().kind == gdia::LegacyGuardKind::TombstoneMissing,
                "G5a2-migrated: 有迁移凭据且无法自动补写墓碑时标记 TombstoneMissing");
        failWriteKeys.erase(gdia::steam_cloud::kLegacyMainFile);
        require(gdia::storeRelockLegacyTombstone() && !gdia::storeLegacyGuardInfo().active &&
                    steamLegacyMain.size() == 128,
                "G5a2-migrated: 确认后重锁墓碑成功");

        // 5b: 旧云键被活跃旧版 v1 会话覆盖为 2 件（新增 b）
        auto b = item("records/items/test/g5_b_old_v1.dbr", 902); b.id = 2;
        steamLegacyMain = makeV1MainFile({a, b}, 3, 22222);
        require(openStore(gdibRoot, true, items, gdiaRoot) && steamFile == intactMain,
                "G5b: 旧云键被改写时 GDIB 主档 100% 完好未受影响");
        const auto guard1 = gdia::storeLegacyGuardInfo();
        require(guard1.active && guard1.kind == gdia::LegacyGuardKind::LegacyChanged &&
                    guard1.addedCount == 1 && guard1.missingCount == 0 && !guard1.backupPath.empty() &&
                    exists(guard1.backupPath),
                "G5b: 精准检出旧档多出 1 件并保全冲突副本");

        // 5c: 重锁前竞态——旧云键又被另一台旧机改写（新增 c）→ 重锁必须中止、另存第二份副本并刷新 diff
        auto c = item("records/items/test/g5_c_race.dbr", 903); c.id = 3;
        steamLegacyMain = makeV1MainFile({a, b, c}, 4, 22222);
        require(!gdia::storeRelockLegacyTombstone(), "G5c: 重锁前复读发现旧云键二次变更必须中止写回");
        const auto guard2 = gdia::storeLegacyGuardInfo();
        require(guard2.active && guard2.addedCount == 2 && guard2.backupPath != guard1.backupPath &&
                    exists(guard1.backupPath) && exists(guard2.backupPath),
                "G5c: 两次冲突版本均独立保全且刷新 diff 为 2 件");
        // 用户再次核对后无进一步变化 → 重锁成功
        require(gdia::storeRelockLegacyTombstone() && !gdia::storeLegacyGuardInfo().active &&
                    steamLegacyMain.size() == 128 && memcmp(steamLegacyMain.data() + 16, "GDIBTOMB", 8) == 0,
                "G5c: 再次确认后成功重锁为 GDIBTOMB");
    }

    // G6：旧云键为开发版 GSV2 + 业务 WAL（含 ADD/REMOVE/unknownExt TLV）成对迁移
    {
        const std::string dir = base + "\\g6-legacy-gsv2-wal";
        const std::string devRoot = dir + "\\dev";
        const std::string gdibRoot = dir + "\\GDIB";
        const std::string gdiaRoot = dir + "\\GDIA";
        createDir(dir);
        createDir(devRoot);
        createDir(gdibRoot);
        createDir(gdiaRoot);
        clearAllSteamCloudKeys();

        std::vector<gdia::ItemRecord> items;
        require(openStore(devRoot, false, items), "G6: 构造旧开发版 GSV2+WAL");
        auto i1 = item("records/items/test/g6_keep.dbr", 11);
        i1.unknownExt = {0x09, 0x03, 0xAA, 0xBB, 0xCC};
        auto i2 = item("records/items/test/g6_del.dbr", 22);
        require(gdia::storeAppend(i1) == 1 && gdia::storeAppend(i2) == 2 && gdia::storeCheckpointNow(),
                "G6: 落旧 GSV2 主档");
        auto i3 = item("records/items/test/g6_wal_add.dbr", 33);
        i3.unknownExt = {0x0A, 0x02, 0x11, 0x22};
        require(gdia::storeAppend(i3) == 3 && gdia::storeRemove(2), "G6: 在旧 WAL 中追加 ADD(3) 与 REMOVE(2)");
        gdia::prepareStore(dir + "\\rel", gdia::GameCloudState::Disabled);
        const auto oldGsv2Main = fileBytes(devRoot + "\\items.gsv");
        const auto oldGsv2Wal = fileBytes(devRoot + "\\items.wal");

        clearAllSteamCloudKeys();
        steamLegacyMain = oldGsv2Main;
        steamLegacyWal = oldGsv2Wal;
        require(openStore(gdibRoot, true, items, gdiaRoot) && gdia::storeWritable(),
                "G6: 旧 GSV2 + 业务 WAL 成对迁移到 GDIB 成功");
        require(items.size() == 2 && hasIds(items, {1, 3}), "G6: WAL 中的 ADD 与 REMOVE 均准确生效（未复活 2，未丢 3）");
        for (const auto& it : items) {
            if (it.id == 1) require(it.unknownExt == i1.unknownExt, "G6: 主档 unknownExt TLV 完整保留");
            if (it.id == 3) require(it.unknownExt == i3.unknownExt, "G6: WAL unknownExt TLV 完整保留");
        }
        auto i4 = item("records/items/test/g6_next.dbr", 44);
        require(gdia::storeAppend(i4) == 4, "G6: 迁移后 nextId 单调递增");
    }

    // G7 + G8：pickup.pending 绝不自动合入；旧版 return.pending 直接无视且不阻塞迁移
    {
        const std::string dir = base + "\\g7-g8-pending";
        const std::string gdibRoot = dir + "\\GDIB";
        const std::string gdiaRoot = dir + "\\GDIA";
        createDir(dir);
        createDir(gdibRoot);
        createDir(gdiaRoot);
        const std::string oldAccDir = gdiaRoot + "\\steam\\" + std::to_string(steamAccount);
        createDir(gdiaRoot + "\\steam");
        createDir(oldAccDir);
        clearAllSteamCloudKeys();

        auto baseItem = item("records/items/test/g7_base.dbr", 501); baseItem.id = 7;
        uint32_t baseSlotCrc = 0;
        const auto slot = makeV1Slot(1, encodeV1ItemPayload(baseItem), &baseSlotCrc);
        std::vector<uint8_t> v1File(64, 0);
        memcpy(v1File.data(), "GDIASV01", 8);
        setBytes<uint32_t>(v1File, 8, 1);
        setBytes<uint32_t>(v1File, 12, 2048);
        setBytes<uint32_t>(v1File, 16, 1);
        setBytes<uint32_t>(v1File, 20, testCrc32(v1File.data(), 20));
        setBytes<uint64_t>(v1File, 24, 9999);
        setBytes<uint32_t>(v1File, 32, 8);
        v1File.insert(v1File.end(), slot.begin(), slot.end());
        steamLegacyMain = v1File;

        // 同时放置旧版 return.pending 与 pickup.pending：return.pending 直接无视，pickup.pending 不自动合入
        std::vector<uint8_t> retIntent(8, 0);
        setBytes<uint32_t>(retIntent, 0, baseItem.id);
        setBytes<uint32_t>(retIntent, 4, baseSlotCrc);
        writeRawFile(oldAccDir + "\\return.pending", retIntent);
        auto staged = item("records/items/test/g7_pickup.dbr", 502);
        staged.id = 1;
        staged.cloudId = "pickup:{11111111-2222-3333-4444-555555555555}";
        const auto v1PickupBlk = makeV1Slot(1, encodeV1ItemPayload(staged));
        writeRawFile(oldAccDir + "\\pickup.pending", v1PickupBlk);

        std::vector<gdia::ItemRecord> items;
        const std::string newAccDir = gdibRoot + "\\steam\\" + std::to_string(steamAccount);
        require(openStore(gdibRoot, true, items, gdiaRoot) && gdia::storeWritable(),
                "G7/G8: 旧目录存在 return.pending 与 pickup.pending 时仍正常迁移并可写");
        require(items.size() == 1 && items[0].id == 7, "G7: pickup.pending 绝不自动合入正式库（防复制装备）");
        require(exists(oldAccDir + "\\pickup.pending"), "G7: 旧目录保持只读未删除");
        require(!exists(newAccDir + "\\pickup.pending") && !exists(newAccDir + "\\return.pending"),
                "G7/G8: 不再复制或生成已废弃的 pickup.pending 与 return.pending");
        require(openStore(gdibRoot, true, items, gdiaRoot) && items.size() == 1 && gdia::storeWritable(),
                "G7/G8: 重启后仍只含 1 件且保持可写");
    }

    // G9：全新空库首次入库，若空主档成功但首条 ADD 写 WAL 失败，绝不提前写墓碑；重试成功后才写墓碑
    {
        const std::string dir = base + "\\g9-fresh-first-commit";
        const std::string gdibRoot = dir + "\\GDIB";
        const std::string gdiaRoot = dir + "\\GDIA";
        createDir(dir);
        createDir(gdibRoot);
        createDir(gdiaRoot);
        clearAllSteamCloudKeys();

        std::vector<gdia::ItemRecord> items;
        require(openStore(gdibRoot, true, items, gdiaRoot) && gdia::storeWritable() && items.empty(),
                "G9: 打开全新空库");
        writeWalFails = true;
        auto first = item("records/items/test/g9_first.dbr", 601);
        require(gdia::storeAppend(first) == 0 && steamLegacyMain.empty(),
                "G9: 首条 ADD 写 WAL 失败时绝不提前给旧云键写墓碑");
        writeWalFails = false;
        require(gdia::storeAppend(first) == 1 && steamLegacyMain.size() == 128 &&
                    memcmp(steamLegacyMain.data() + 16, "GDIBTOMB", 8) == 0,
                "G9: 首条真实业务提交成功后才为旧云键写入 GDIBTOMB");
    }

    // G10 + G11 + G12：旧账号镜像防回落、双本地库冲突、GameCloudState::Unknown、Status::Disabled、本地迁移与 library.lock、双账号 legacy-owner
    {
        const std::string dir = base + "\\g10-g12";
        const std::string gdibRoot = dir + "\\GDIB";
        const std::string gdiaRoot = dir + "\\GDIA";
        createDir(dir);
        createDir(gdibRoot);
        createDir(gdiaRoot);
        clearAllSteamCloudKeys();

        // GameCloudState::Unknown 禁止回落本地
        std::vector<gdia::ItemRecord> items;
        require(!openStoreState(gdibRoot, gdia::GameCloudState::Unknown, items, gdiaRoot) &&
                    !gdia::storeWritable() && gdia::storeBlockReason() != nullptr,
                "G10: 游戏云接口缺失（Unknown）时拒绝静默回落本地库");

        // 本地库迁移 + 旧 GDIA\library.lock 占用拦截
        auto locItem = item("records/items/test/g11_local.dbr", 777); locItem.id = 4;
        const auto localV1 = makeV1MainFile({locItem}, 12, 33333);
        writeRawFile(gdiaRoot + "\\items.gsv", localV1);
        HANDLE oldLock = CreateFileA((gdiaRoot + "\\library.lock").c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                     nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(oldLock != INVALID_HANDLE_VALUE, "G11: 模拟旧 GDIA 持有 library.lock");
        require(!openStore(gdibRoot, false, items, gdiaRoot) && !gdia::storeWritable(),
                "G11: 旧 GDIA 运行中占用锁时暂停本地迁移");
        CloseHandle(oldLock);
        require(openStore(gdibRoot, false, items, gdiaRoot) && gdia::storeWritable() &&
                    items.size() == 1 && items[0].id == 4,
                "G11: 旧 GDIA 退出后本地自动迁移到 GDIB 成功");
        require(fileBytes(gdiaRoot + "\\items.gsv") == localV1, "G11: 旧 GDIA 本地文件只读未改动");

        // 双账号 legacy-owner：在 GDIA\steam\legacy-owner 记为账号 A，账号 B 绝不能认领旧本地库
        const std::string gdibRoot2 = dir + "\\GDIB2";
        createDir(gdibRoot2);
        createDir(gdiaRoot + "\\steam");
        const uint64_t accA = steamAccount;
        const uint64_t accB = steamAccount + 100;
        std::vector<uint8_t> ownerA(8, 0);
        memcpy(ownerA.data(), &accA, 8);
        writeRawFile(gdiaRoot + "\\steam\\legacy-owner", ownerA);
        steamAccount = accB;
        clearAllSteamCloudKeys();
        require(openStore(gdibRoot2, true, items, gdiaRoot) && gdia::storeWritable() && items.empty(),
                "G12: 账号 B 绝不盗领已归属账号 A 的旧本地库");

        // 云端为空但存在旧账号镜像 GDIA\steam\<accB>\items.gsv → 保护之，绝不误导入共享本地库
        const std::string oldMirrorDir = gdiaRoot + "\\steam\\" + std::to_string(accB);
        createDir(oldMirrorDir);
        writeRawFile(oldMirrorDir + "\\items.gsv", localV1);
        const std::string gdibRoot3 = dir + "\\GDIB3";
        createDir(gdibRoot3);
        clearAllSteamCloudKeys();
        require(!openStore(gdibRoot3, true, items, gdiaRoot) && !gdia::storeWritable(),
                "G10: 云端无存档但存在旧账号镜像时暂停保护");

        // Steam Cloud Disabled 且存在旧账号镜像 → 只读展示旧镜像，不回落本地共享库
        steamStatus = Status::Disabled;
        require(openStore(gdibRoot3, true, items, gdiaRoot) && gdia::storeUsesSteam() &&
                    !gdia::storeWritable() && items.size() == 1 && items[0].id == 4,
                "G10: Steam Cloud 关闭时只读展示旧账号镜像");
        steamStatus = Status::Ready;
        steamAccount = accA;
    }

    puts("GDIA → GDIB 品牌升级、防覆盖迁移与多机边界测试（G1-G12）全部通过");
}

// 清空 WAL 失败后继续写入，不能继承已合并日志的序号。
void testCheckpointContinue(const std::string& dir) {
    createDir(dir);
    clearAllSteamCloudKeys();
    std::vector<gdia::ItemRecord> items;
    auto a = item("records/items/test/checkpoint-a.dbr");
    auto b = item("records/items/test/checkpoint-b.dbr");
    require(openStore(dir, true, items) && gdia::storeAppend(a) == 1, "建立检查点测试库");
    failWalResetOnce = true;
    require(gdia::storeCheckpointNow() && !failWalResetOnce, "注入一次空 WAL 写入失败");
    require(gdia::storeAppend(b) == 2 && readBytes<uint32_t>(steamWalFile, 64 + 8) == 1,
            "主档提交后下一条 ADD 从 1 开始");
    require(openStore(dir, true, items) && gdia::storeWritable() && hasIds(items, {1, 2}),
            "继续写入后重开不误判断档");
    failWalResetOnce = true;
    require(gdia::storeCheckpointNow() && !failWalResetOnce && gdia::storeRemove(1) &&
            readBytes<uint32_t>(steamWalFile, 64 + 8) == 1, "重置失败后首条 REMOVE 从 1 开始");
    require(openStore(dir, true, items) && gdia::storeWritable() && hasIds(items, {2}) &&
            openStore(dir, true, items) && gdia::storeWritable() && hasIds(items, {2}),
            "连续重启保留正确的剩余记录");
}

void testPureMemoryReturnAndLegacyPendingIgnored(const std::string& dir) {
    createDir(dir);
    std::vector<gdia::ItemRecord> items;
    auto a = item("records/items/test/return.dbr");
    require(openStore(dir, false, items) && gdia::storeAppend(a) == 1 && gdia::storeCheckpointNow(),
            "建立本地纯内存取回测试库");
    const auto mainBefore = fileBytes(gdia::storePath());
    const auto walBefore = fileBytes(gdia::walPath());
    bool cloudDisabled = true;
    require(gdia::storeCanRemove(1, &cloudDisabled) && !cloudDisabled && gdia::storeWritable(),
            "只读前置校验通过且不修改可写状态");
    require(!exists(dir + "\\return.pending") && fileBytes(gdia::storePath()) == mainBefore &&
                fileBytes(gdia::walPath()) == walBefore,
            "取回前前置校验不写盘、不创建 return.pending");
    require(gdia::storeRemove(1) && !gdia::storeCanRemove(1) && gdia::storeWritable(),
            "真实转移成功后移除记录并保持可写");
    require(openStore(dir, false, items) && gdia::storeWritable() && items.empty(),
            "重启后保持空库可写");
}

// 两个目录复用一份模拟云端，固定同库分叉、确认与发布的先后顺序。
void testDuplicateMerge(const std::string& base) {
    using namespace gdia;
    for (uint32_t removed : {1u, 2u, 3u}) {
        clearAllSteamCloudKeys();
        const auto dir = base + std::to_string(removed);
        createDir(dir);
        createDir(dir + "-peer");
        std::vector<ItemRecord> rows;
        auto x = item("records/items/test/dup.dbr", 10);
        auto y = item("records/items/test/extra.dbr", 20);
        require(openStore(dir, true, rows) && storeAppend(x) == 1 && storeAppend(x) == 2 &&
                storeAppend(x) == 3 && storeCheckpointNow(), "S01 共同起点三件同载荷");
        const auto main = steamFile, wal = steamWalFile;
        require(storeAppend(y) == 4 && storeCheckpointNow(), "S01 B 仅新增 Y");
        steamFile = main;
        steamWalFile = wal;
        require(openStore(dir + "-peer", true, rows) && storeRemove(removed) && storeCheckpointNow() &&
                openStore(dir, true, rows), "S01 A 分别删除首、中、末件");
        const auto diff = storeConflictReport().diff;
        require(diff.removedInACount == 1 && diff.skippedOldCount == 1 && diff.mergeableCount == 1,
                "S01 已删除编号不能占用仍存在的同号同物");
        require(storeResolveConflict(StoreConflictAction::MergeUniqueAdds, rows) &&
                openStore(dir, true, rows) && rows.size() == 3 &&
                std::count_if(rows.begin(), rows.end(), [](const auto& r) { return r.seed == 10; }) == 2 &&
                rows.back().seed == 20, "S01 合并再重启只补 Y");
        storeShutdown();
    }
}

void testMirrorIntegrity(const std::string& dir, bool archive) {
    using namespace gdia;
    using Action = StoreConflictAction;
    clearAllSteamCloudKeys();
    createDir(dir);
    createDir(dir + "-peer");
    std::vector<ItemRecord> rows;
    auto x = item("records/items/test/common.dbr", 10);
    auto y = item("records/items/test/local.dbr", 20);
    auto z = item("records/items/test/cloud.dbr", 30);
    require(openStore(dir, true, rows) && storeAppend(x) == 1 && storeCheckpointNow(), "S03/S04 共同起点");
    const auto main = steamFile, wal = steamWalFile;
    const auto folder = storePath().substr(0, storePath().find_last_of("\\/"));
    require(storeAppend(y) == 2 && storeCheckpointNow() && storeRemove(1), "S03/S04 B 只在日志中删除 X");
    steamFile = main;
    steamWalFile = wal;
    require(openStore(dir + "-peer", true, rows) && storeAppend(z) == 2 && storeCheckpointNow(),
            "S03/S04 A 为另一版本");
    if (!archive) {
        auto broken = fileBytes(folder + "\\items.wal");
        broken.pop_back();
        writeRawFile(folder + "\\items.wal", broken);
    }
    require(openStore(dir, true, rows), "S03/S04 对齐健康 A");
    const auto rep = storeConflictReport();
    if (!archive) {
        require(rep.sideB.valid && rep.sideB.damagedFrames && !rep.canAdoptB && !rep.canMergeUniqueAdds,
                "S03 损坏镜像只允许查看");
        auto extra = item("records/items/test/more.dbr", 40);
        require(storeAppend(extra) == 3 && !storeConflictReport().canMergeUniqueAdds &&
                !storeResolveConflict(Action::MergeUniqueAdds, rows) && !storeResolveConflict(Action::AdoptB, rows),
                "S03 刷新差异和直接执行都不能放行");
    } else {
        const auto id = rep.historyArchiveId;
        const auto path = folder + "\\history\\" + id + "\\items.wal";
        const auto good = fileBytes(path);
        StoreConflictReport cmp;
        require(good.size() > 64 && storeBuildHistoryCompare(id, cmp) && cmp.canAdoptB &&
                cmp.sideB.totalCount == 1, "S04 健康历史可恢复");
        auto blocked = [&]() {
            return storeBuildHistoryCompare(id, cmp) && !cmp.canAdoptB && !cmp.canMergeUniqueAdds &&
                   !storeApplyHistoryAction(id, Action::AdoptB, rows) &&
                   !storeApplyHistoryAction(id, Action::MergeUniqueAdds, rows);
        };
        writeRawFile(path, {});
        require(blocked(), "S04 日志清零不能恢复");
        require(DeleteFileA(path.c_str()) && blocked(), "S04 日志缺失不能恢复");
        writeRawFile(path, std::vector<uint8_t>(good.begin(), good.begin() + 64));
        require(blocked(), "S04 仅剩合法文件头不能恢复");
        writeRawFile(path, good);
        const auto metaPath = folder + "\\history\\" + id + "\\meta.txt";
        const auto meta = fileBytes(metaPath);
        const auto firstLine = std::find(meta.begin(), meta.end(), '\n');
        require(firstLine != meta.end(), "S04 归档元数据存在");
        writeRawFile(metaPath, std::vector<uint8_t>(firstLine + 1, meta.end()));
        require(storeBuildHistoryCompare(id, cmp) && cmp.canAdoptB, "S04 兼容只有业务帧数的旧元数据");
        writeRawFile(path, {});
        require(blocked(), "S04 旧元数据仍可拦截整份日志丢失");
        writeRawFile(path, good);
        writeRawFile(metaPath, meta);
        require(storeApplyHistoryAction(id, Action::AdoptB, rows) && rows.size() == 1 && rows[0].seed == 20,
                "S04 恢复完整日志后重新允许采用");
    }
    storeShutdown();
}

void testDescriptionIdentity(const std::string& dir) {
    using namespace gdia;
    createDir(dir);
    std::vector<ItemRecord> rows;
    auto x = item("records/items/gearlegs/x.dbr", 10);
    auto a = item("records/items/gearlegs/a.dbr", 30);
    auto b = item("records/items/gearlegs/b.dbr", 20);
    x.lines = {{3, "共同装备"}};
    a.lines = {{3, "错名装备"}, {8, "+5 AHealth"}};
    a.bitmapName = "stale.tex";
    require(openStore(dir, false, rows) && storeAppend(x) == 1 && storeCheckpointNow(), "D01 本地共同起点");
    const auto path = storePath(), walPath = dir + "\\items.wal";
    const auto main = fileBytes(path), wal = fileBytes(walPath);
    require(storeAppend(b) == 2 && storeCheckpointNow(), "D01 B 分支");
    const auto bm = fileBytes(path), bw = fileBytes(walPath);
    storeShutdown();
    writeRawFile(path, main);
    writeRawFile(walPath, wal);
    require(openStore(dir, false, rows) && storeAppend(a) == 2 && storeCheckpointNow() &&
            descUpsert(x, "stamp") && descUpsert(a, "stamp"), "D01 A 分支同号异物");
    std::string stamp;
    require(openStore(dir, false, rows) && descFill(rows, stamp) && rows[1].name == "错名装备",
            "D01 原分支正常命中缓存");
    storeShutdown();
    writeRawFile(path, bm);
    writeRawFile(walPath, bw);
    require(openStore(dir, false, rows) && !descFill(rows, stamp) && stamp.empty() &&
            rows[0].name == "共同装备" && rows[1].seed == 20 && rows[1].name != "错名装备" &&
            rows[1].bitmapName.empty(), "D01 同库同号换物只失效不匹配的缓存");
    std::vector<TextLine> lines;
    DescQueryParams q;
    q.search = "AHealth";
    DescQueryIdsResult ids;
    require(descLoadLines(2, lines) && lines.empty() && descQueryIds(q, ids) && ids.ids.empty(),
            "D01 旧详情和搜索字段一并失效");
    storeShutdown();
}

void testUnifiedConflictAndHistory(const std::string& base) {
    createDir(base);
    constexpr uint64_t kWallBase = 1766000000000ULL;   // 2025-12-17 合成 Unix 毫秒时间戳

    // 1) P0-1：云主档在、云 WAL 缺失，但本机留有绑定当前主档的未合并 WAL → 锁定只读，绝不删本机 WAL
    {
        const std::string dir = base + "\\p0-1-cloud-wal-missing";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "P0-1: 打开云库");
        auto i1 = item("records/items/test/p01_base.dbr", 101); i1.timeMs = kWallBase + 1000;
        require(gdia::storeAppend(i1) == 1 && gdia::storeCheckpointNow(), "P0-1: 提交主档");
        auto i2 = item("records/items/test/p01_wal_hc.dbr", 102); i2.hardcore = true; i2.timeMs = kWallBase + 2000;
        require(gdia::storeAppend(i2) == 2, "P0-1: 写入未合并 WAL");
        const auto savedLocalWal = fileBytes(gdia::walPath());
        require(!savedLocalWal.empty(), "P0-1: 本机 WAL 镜像已落盘");

        // 模拟云端 WAL 缺失
        steamWalFile.clear();
        require(openStore(dir, true, items) && !gdia::storeWritable() && items.size() == 1,
                "P0-1: 云端 WAL 缺失但本机有未合并 WAL 时锁定只读");
        require(fileBytes(gdia::walPath()) == savedLocalWal, "P0-1: 绝不删除本机未合并 WAL 备份");
        const auto rep = gdia::storeConflictReport();
        require(rep.active && rep.blocking && rep.kind == gdia::StoreConflictKind::CloudWalMissing &&
                    rep.canWaitForSync && rep.canAdoptA && rep.canAdoptB &&
                    rep.sideA.totalCount == 1 && rep.sideB.totalCount == 2 &&
                    rep.sideB.hardcoreCount == 1 && !rep.sideB.lastItems.empty() &&
                    rep.sideB.lastItems.front().id == 2 && rep.sideB.lastItemTimeMs == kWallBase + 2000 &&
                    rep.diff.onlyInBCount == 1,
                "P0-1: 冲突报告准确给出 A/B 件数、分模式统计、最后存入装备与真实时间");

        // 选择 AdoptB 补回本机未合并日志
        std::vector<gdia::ItemRecord> resolved;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptB, resolved) &&
                    gdia::storeWritable() && resolved.size() == 2 && hasIds(resolved, {1, 2}) &&
                    openStore(dir, true, items) && items.size() == 2,
                "P0-1: AdoptB 完整补回未合并日志并恢复可写");
    }

    // 2) P0-2：旧主档（gen=1）配更新代数 64 B 空 WAL（gen=2）→ 锁定只读且推荐等同步，绝不放行复写
    {
        const std::string dir = base + "\\p0-2-newer-empty-wal";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "P0-2: 创建空库");
        auto g1 = item("records/items/test/p02_a.dbr", 201); g1.timeMs = kWallBase + 3000;
        require(gdia::storeAppend(g1) == 1 && gdia::storeCheckpointNow(), "P0-2: 生成 gen=2");
        const auto gen2Main = steamFile;
        const auto gen2EmptyWal = steamWalFile;
        require(gen2EmptyWal.size() == 64, "P0-2: gen=2 空 WAL 为 64 字节");

        // 构造同 vaultId 的 gen=1 旧主档 + gen=2 空 WAL（模拟新空 WAL 先到达、新主档尚未同步）
        auto gen1Main = gen2Main;
        const uint64_t g1Val = 1;
        memcpy(gen1Main.data() + 24, &g1Val, 8);
        const uint32_t hCrc = testCrc32(gen1Main.data(), 60);
        memcpy(gen1Main.data() + 60, &hCrc, 4);
        const size_t fOff = gen1Main.size() - 64;
        memcpy(gen1Main.data() + fOff + 24, &g1Val, 8);
        const uint32_t fCrc = testCrc32(gen1Main.data() + fOff, 60);
        memcpy(gen1Main.data() + fOff + 60, &fCrc, 4);

        const std::string pcB = base + "\\p0-2-pcB";
        createDir(pcB);
        steamFile = gen1Main;
        steamWalFile = gen2EmptyWal;
        require(openStore(pcB, true, items) && !gdia::storeWritable(),
                "P0-2: 旧主档配更新代数 64 B 空 WAL 必须锁只读，禁止基于旧主档写入");
        const auto rep = gdia::storeConflictReport();
        require(rep.active && rep.blocking && rep.kind == gdia::StoreConflictKind::WalNewerThanMain &&
                    rep.canWaitForSync,
                "P0-2: 精准报告 WalNewerThanMain 并推荐等待 Steam 同步");
        std::vector<gdia::ItemRecord> resolved;
        const auto blockedHistory = gdia::storePath().substr(0, gdia::storePath().find_last_of('\\')) + "\\history";
        writeRawFile(blockedHistory, {1});
        require(!gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, resolved) &&
                !gdia::storeWritable() && steamFile == gen1Main && steamWalFile == gen2EmptyWal &&
                gdia::storeConflictReport().blocking, "归档失败时不改主档或日志，仍可重试");
        require(DeleteFileA(blockedHistory.c_str()), "解除合成的归档目录占用");
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, resolved) &&
                    gdia::storeWritable() && readBytes<uint64_t>(steamFile, 24) == 3,
                "P0-2: 玩家显式选择 AdoptA 时安全推进到 gen=3 并恢复可写");
    }

    // 3) P0-3 + 多集合 MergeUniqueAdds（不复活已删旧 ID + 不吞同载荷多件）
    {
        const std::string dir = base + "\\p0-3-merge-multiset";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "P0-3: 创建共享基线库");
        auto old1 = item("records/items/test/base1.dbr", 1); old1.timeMs = kWallBase + 10;
        auto old2 = item("records/items/test/del_in_a.dbr", 2); old2.timeMs = kWallBase + 20;
        require(gdia::storeAppend(old1) == 1 && gdia::storeAppend(old2) == 2 && gdia::storeCheckpointNow(),
                "P0-3: 建立共同基线 #1 #2");
        const auto commonMain = steamFile;
        const auto commonWal = steamWalFile;

        // 构造本机分支 B：保留 #1 #2，新增 #3(Y) + 3 件同载荷装备 #4 #5 #6
        auto y = item("records/items/test/branch_y.dbr", 302); y.timeMs = kWallBase + 30;
        auto dup = item("records/items/test/dup_ring.dbr", 777); dup.timeMs = kWallBase + 40;
        require(gdia::storeAppend(y) == 3 && gdia::storeAppend(dup) == 4 &&
                    gdia::storeAppend(dup) == 5 && gdia::storeAppend(dup) == 6 &&
                    gdia::storeCheckpointNow(),
                "P0-3: 本机分支 B 生成 6 件（含 3 件同载荷）");

        // 另起分支 A（Steam 当前选定版本）：基于共同基线删除 #2，新增 #3(X) + 2 件同载荷 #4 #5
        const std::string dirA = base + "\\p0-3-branch-a";
        createDir(dirA);
        steamFile = commonMain;
        steamWalFile = commonWal;
        require(openStore(dirA, true, items), "P0-3: 载入分支 A 起点");
        auto x = item("records/items/test/branch_x.dbr", 301); x.timeMs = kWallBase + 50;
        require(gdia::storeRemove(2) && gdia::storeAppend(x) == 3 &&
                    gdia::storeAppend(dup) == 4 && gdia::storeAppend(dup) == 5 &&
                    gdia::storeCheckpointNow(),
                "P0-3: Steam 分支 A 删 #2 并新增 #3(X) + 2 件 dup");

        // 回到原机 dir 打开：Steam 为同代异快照 A，本机镜像为 B
        require(openStore(dir, true, items) && gdia::storeWritable() && items.size() == 4,
                "P0-3: 同代异快照默认对齐 Steam A 且可写");
        const auto rep = gdia::storeConflictReport();
        require(rep.active && !rep.blocking && rep.kind == gdia::StoreConflictKind::VersionSwitched &&
                    !rep.historyArchiveId.empty() && rep.sideA.totalCount == 4 && rep.sideB.totalCount == 6 &&
                    rep.diff.sameIdDiffCount == 1 && rep.diff.removedInACount == 1 &&
                    rep.diff.onlyInBCount == 3 && rep.diff.mergeableCount == 2 && rep.diff.skippedOldCount == 1 && rep.canMergeUniqueAdds,
                "P0-3: 自动归档 B 并准确识别同号异物(1)、A 删除旧号(1)、多集合 B 独有(3)");

        std::vector<gdia::ItemRecord> merged;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::MergeUniqueAdds, merged) &&
                    gdia::storeWritable(),
                "P0-3: 执行 MergeUniqueAdds 合并 B 独有新增成功");
        // 期望：A 原有 4 件(#1, #3 X, #4 dup, #5 dup) + B 新增 #3(Y) + B 多出的第 3 件 dup = 6 件；绝不复活 #2！
        size_t cntDel = 0, cntX = 0, cntY = 0, cntDup = 0;
        for (const auto& it : merged) {
            if (it.baseRecord == old2.baseRecord) ++cntDel;
            if (it.baseRecord == x.baseRecord) ++cntX;
            if (it.baseRecord == y.baseRecord) ++cntY;
            if (it.baseRecord == dup.baseRecord) ++cntDup;
        }
        require(merged.size() == 6 && cntDel == 0 && cntX == 1 && cntY == 1 && cntDup == 3,
                "P0-3: 合并保留 A 的删除(#2 不复活)、同时保留 X 与 Y、且完整保留 3 件同载荷 dup");
    }

    // 4) P0-4 & P0-5：WAL 序号断档、6 字节魔数残片、短本机镜像不得抹掉坏尾 REMOVE
    {
        // 4a: 序号断档（seq 1 -> 3，中间整条丢失）
        const std::string dirGap = base + "\\p0-4-seq-gap";
        createDir(dirGap);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dirGap, false, items), "P0-4a: 打开本地库");
        auto a = item("records/items/test/gap.dbr", 11);
        require(gdia::storeAppend(a) == 1 && gdia::storeAppend(a) == 2 && gdia::storeAppend(a) == 3,
                "P0-4a: 写入 3 条 WAL");
        const auto walPath = gdia::walPath();
        auto w = fileBytes(walPath);
        const size_t off2 = findWalRecordOffset(w, 1);
        const size_t off3 = findWalRecordOffset(w, 2);
        for (uint32_t bad : {0u, 1u, 2u}) {
            auto changed = w;
            setBytes(changed, off3 + 8, bad);
            setBytes(changed, off3 + 20, testCrc32(changed.data() + off3, 20));
            gdia::storeShutdown();
            writeRawFile(walPath, changed);
            require(openStore(dirGap, false, items) && !gdia::storeWritable() &&
                    isRescueActive() && fileBytes(walPath) == changed,
                    "零、回退和重复序号均应只读并保留原日志");
        }
        w.erase(w.begin() + static_cast<ptrdiff_t>(off2), w.begin() + static_cast<ptrdiff_t>(off3));
        gdia::storeShutdown();
        writeRawFile(walPath, w);
        require(openStore(dirGap, false, items) && !gdia::storeWritable() &&
                    gdia::storeConflictReport().kind == gdia::StoreConflictKind::DamagedRescue,
                "P0-4a: WAL 序号断档必须锁定只读抢救，防止静默丢弃整条 REMOVE");

        // 4b: 6 字节截断魔数残片 "GDIAWR"
        const std::string dirFrag = base + "\\p0-4-short-frag";
        createDir(dirFrag);
        clearAllSteamCloudKeys();
        require(openStore(dirFrag, false, items), "P0-4b: 打开本地库");
        require(gdia::storeAppend(a) == 1 && gdia::storeCheckpointNow(), "P0-4b: 写主档");
        require(gdia::storeRemove(1), "P0-4b: 准备含 2 件的主档"); // 空库会自动合并，再写入 2 件
        require(gdia::storeAppend(a) == 2 && gdia::storeAppend(a) == 3 && gdia::storeCheckpointNow(), "P0-4b: 2 件主档");
        require(gdia::storeRemove(2), "P0-4b: 写 1 条 REMOVE");
        auto wf = fileBytes(gdia::walPath());
        wf.resize(64 + 6);   // 仅剩前 6 字节 "GDIAWR"
        gdia::storeShutdown();
        writeRawFile(gdia::walPath(), wf);
        require(openStore(dirFrag, false, items) && !gdia::storeWritable() &&
                    gdia::storeConflictReport().kind == gdia::StoreConflictKind::DamagedRescue,
                "P0-4b: 仅剩 6 字节魔数残片必须锁定只读抢救，防止已取回装备复活");

        // 4c: P0-5 两次 REMOVE，第 2 条少 1 字节，本机镜像只有第 1 条 → 绝不能拿短镜像覆盖坏尾
        const std::string dirP05 = base + "\\p0-5-short-mirror";
        createDir(dirP05);
        clearAllSteamCloudKeys();
        require(openStore(dirP05, true, items), "P0-5: 打开云库");
        require(gdia::storeAppend(a) == 1 && gdia::storeAppend(a) == 2 && gdia::storeAppend(a) == 3 &&
                    gdia::storeCheckpointNow(), "P0-5: 写入 3 件主档");
        require(gdia::storeRemove(1), "P0-5: 第 1 条 REMOVE");
        const auto mirror1 = steamWalFile;
        require(gdia::storeRemove(2), "P0-5: 第 2 条 REMOVE");
        auto trunc2 = steamWalFile;
        trunc2.pop_back();
        writeRawFile(gdia::walPath(), mirror1);
        steamWalFile = trunc2;
        require(openStore(dirP05, true, items) && !gdia::storeWritable(),
                "P0-5: 本机短镜像不得覆盖尾部受损的更长云 WAL，必须锁定只读保护");
    }

    // 5) P0-7：滚动 history 上限（10 份）、列表倒序、对比与从历史恢复
    {
        const std::string dir = base + "\\p0-7-rolling-history";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "P0-7: 打开云库");
        auto baseGear = item("records/items/test/hist_base.dbr", 10); baseGear.timeMs = kWallBase + 100;
        require(gdia::storeAppend(baseGear) == 1 && gdia::storeCheckpointNow(), "P0-7: 生成 gen=2");
        const auto snapA = steamFile;
        const auto walA = steamWalFile;
        auto extra = item("records/items/test/hist_extra.dbr", 20); extra.timeMs = kWallBase + 200;
        require(gdia::storeAppend(extra) == 2 && gdia::storeCheckpointNow(), "P0-7: 生成 gen=3");
        const auto snapB = steamFile;
        const auto walB = steamWalFile;

        // 24 轮交替（12 次 gen3→gen2 回退触发归档，12 次 gen2→gen3 正常前进不归档）
        for (int round = 0; round < 24; ++round) {
            steamFile = (round % 2 == 0) ? snapA : snapB;
            steamWalFile = (round % 2 == 0) ? walA : walB;
            require(openStore(dir, true, items) && gdia::storeWritable(), "P0-7: 交替切换触发滚动归档");
        }
        const auto hist = gdia::storeListHistory();
        require(hist.size() == 10, "P0-7: 滚动历史备份严格控制在最近 10 份");
        gdia::StoreConflictReport cmp;
        require(gdia::storeBuildHistoryCompare(hist.front().id, cmp) && cmp.active &&
                    cmp.sideA.valid && cmp.sideB.valid && cmp.canAdoptB,
                "P0-7: 只读对比指定历史备份成功");
        std::vector<gdia::ItemRecord> restored;
        require(gdia::storeApplyHistoryAction(hist.front().id, gdia::StoreConflictAction::AdoptB, restored) &&
                    gdia::storeWritable() && restored.size() == cmp.sideB.totalCount,
                "P0-7: 从历史备份一键恢复成功");
    }

    // 6) CloudMainMissing 游戏内一键恢复 + 云/本地热切换（storeShutdown）
    {
        const std::string dir = base + "\\p0-8-and-hotswitch";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "CloudMainMissing: 打开云库");

        // CloudMainMissing 游戏内一键恢复（即使存在旧版 return.pending 也直接无视，不阻断恢复）
        auto c2 = item("records/items/test/cloud_keep.dbr", 502); c2.timeMs = kWallBase + 600;
        require(gdia::storeAppend(c2) == 1 && gdia::storeCheckpointNow(), "CloudMainMissing: 落盘 1 件");
        const std::string accDir = gdia::storePath().substr(0, gdia::storePath().find_last_of("\\/"));
        writeRawFile(accDir + "\\return.pending", {0x01, 0x02, 0x03, 0x04});
        steamFile.clear();
        steamWalFile.clear();
        require(!openStore(dir, true, items) && !gdia::storeWritable() &&
                    gdia::storeConflictReport().kind == gdia::StoreConflictKind::CloudMainMissing &&
                    gdia::storeConflictReport().canAdoptB && gdia::storeConflictReport().sideB.totalCount == 1,
                "CloudMainMissing: 云主档丢失时保留本机备份并生成游戏内恢复报告");
        std::vector<gdia::ItemRecord> repPublished;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptB, repPublished) &&
                    gdia::storeWritable() && repPublished.size() == 1 && !steamFile.empty(),
                "CloudMainMissing: 忽略遗留 return.pending，直接 AdoptB 恢复云端");

        // 模拟主菜单热切换：Steam 云库 → 本地库 → Steam 云库
        gdia::storeShutdown();
        require(openStore(dir, false, items) && !gdia::storeUsesSteam() && items.empty(),
                "热切: 切到本地库成功且与云库隔离");
        auto l1 = item("records/items/test/local_only.dbr", 601); l1.timeMs = kWallBase + 700;
        require(gdia::storeAppend(l1) == 1, "热切: 本地库写入 1 件");
        gdia::storeShutdown();
        require(openStore(dir, true, items) && gdia::storeUsesSteam() && items.size() == 1 &&
                    items[0].baseRecord == c2.baseRecord,
                "热切: 切回云库完整保留云端装备且零锁泄漏");
        gdia::storeShutdown();
        require(openStore(dir, false, items) && !gdia::storeUsesSteam() && items.size() == 1 &&
                    items[0].baseRecord == l1.baseRecord,
                "热切: 再次切回本地库完整保留本地装备");
    }

    puts("统一冲突裁决、Steam 选择对齐、滚动历史归档与主菜单热切换离线测试全部通过");
}

void testReviewRegressions20261218(const std::string& base) {
    createDir(base);
    constexpr uint64_t kWallBase = 1760000000000ULL;

    auto hasSeeds = [](const std::vector<gdia::ItemRecord>& items, std::vector<uint32_t> expected) {
        std::vector<uint32_t> got;
        got.reserve(items.size());
        for (const auto& x : items) got.push_back(x.seed);
        std::sort(got.begin(), got.end());
        std::sort(expected.begin(), expected.end());
        return got == expected;
    };

    // 1) P0-02：非阻塞 VersionSwitched 提示后继续存取，再合并必须保留新增 40、不复活已删 10，且合并前备份同样保留最新状态
    {
        const std::string dir = base + "\\p0-02-stale-merge";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "P0-02: 打开云库");
        auto s10 = item("records/items/test/p02_common.dbr", 10); s10.timeMs = kWallBase + 10;
        require(gdia::storeAppend(s10) == 1 && gdia::storeCheckpointNow(), "P0-02: 基线 {10}");
        const auto baseMain = steamFile;
        const auto baseWal = steamWalFile;

        // 分支 B（本机镜像）：{10, 20}
        auto s20 = item("records/items/test/p02_b.dbr", 20); s20.timeMs = kWallBase + 20;
        require(gdia::storeAppend(s20) == 2 && gdia::storeCheckpointNow(), "P0-02: 本机 B {10,20}");

        // 分支 A（另一设备提交同代不同快照）：{10, 30}
        const std::string peerDir = base + "\\p0-02-peer";
        createDir(peerDir);
        steamFile = baseMain;
        steamWalFile = baseWal;
        require(openStore(peerDir, true, items), "P0-02: 另一设备打开基线");
        auto s30 = item("records/items/test/p02_a.dbr", 30); s30.timeMs = kWallBase + 30;
        require(gdia::storeAppend(s30) == 2 && gdia::storeCheckpointNow(), "P0-02: 云端 A {10,30}");
        const auto cloudA = steamFile;
        const auto cloudAWal = steamWalFile;

        // 本机启动收到云端 A → 非阻塞 VersionSwitched
        steamFile = cloudA;
        steamWalFile = cloudAWal;
        require(openStore(dir, true, items) && gdia::storeWritable() && hasSeeds(items, {10, 30}),
                "P0-02: 收到同代分叉 A 进入非阻塞提示");
        auto rep0 = gdia::storeConflictReport();
        require(rep0.active && !rep0.blocking && rep0.kind == gdia::StoreConflictKind::VersionSwitched,
                "P0-02: VersionSwitched 提示激活");

        // 提示后玩家继续操作：新增 40，删除 10 → 实时 A 应为 {30, 40}
        auto s40 = item("records/items/test/p02_new.dbr", 40); s40.timeMs = kWallBase + 40;
        require(gdia::storeAppend(s40) == 3 && gdia::storeRemove(1), "P0-02: 提示后新增 40 并删除 10");
        auto repLive = gdia::storeConflictReport();
        require(repLive.sideA.totalCount == 2 && repLive.canMergeUniqueAdds,
                "P0-02: 报告自动刷新到最新实时 A（2 件）");

        std::vector<gdia::ItemRecord> merged;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::MergeUniqueAdds, merged) &&
                    gdia::storeWritable() && hasSeeds(merged, {20, 30, 40}),
                "P0-02: 合并保留新增 40 且不复活已删 10，并入 B 独有 20 -> {20,30,40}");

        // 重启复核
        require(openStore(dir, true, items) && gdia::storeWritable() && hasSeeds(items, {20, 30, 40}),
                "P0-02: 重启后库存严格保持 {20,30,40}");

        // 检查合并前自动备份（merge_bak_a）同样保存了最新 {30, 40}，恢复它必须保留 40 且不含 10
        const auto hist = gdia::storeListHistory();
        std::string preMergeId;
        for (const auto& h : hist) {
            if (h.id.find("merge_bak_a") != std::string::npos) {
                preMergeId = h.id;
                break;
            }
        }
        require(!preMergeId.empty(), "P0-02: 存在合并前 A 的最新归档");
        std::vector<gdia::ItemRecord> rolledBack;
        require(gdia::storeApplyHistoryAction(preMergeId, gdia::StoreConflictAction::AdoptB, rolledBack) &&
                    hasSeeds(rolledBack, {30, 40}),
                "P0-02: 恢复合并前备份保留 40 且未复活 10");
    }

    // 2) P0-03：CloudMainMissing 忽略旧版 return.pending，直接允许恢复本机备份
    {
        const std::string dir = base + "\\p0-03-missing-main-ignore-pending";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "P0-03: 打开云库");
        auto g1 = item("records/items/test/p03_ret.dbr", 301); g1.timeMs = kWallBase + 100;
        auto g2 = item("records/items/test/p03_keep.dbr", 302); g2.timeMs = kWallBase + 110;
        require(gdia::storeAppend(g1) == 1 && gdia::storeAppend(g2) == 2 && gdia::storeCheckpointNow(),
                "P0-03: 落盘 2 件并建立检查点");
        const std::string retFile = gdia::storePath().substr(0, gdia::storePath().find_last_of("\\/")) + "\\return.pending";
        writeRawFile(retFile, {0x01, 0x00, 0x00, 0x00, 0xAA, 0xBB, 0xCC, 0xDD});

        steamFile.clear();
        steamWalFile.clear();
        require(!openStore(dir, true, items) && !gdia::storeWritable(), "P0-03: 云主档缺失进入只读");
        auto rep = gdia::storeConflictReport();
        require(rep.active && rep.blocking && rep.kind == gdia::StoreConflictKind::CloudMainMissing && rep.canAdoptB,
                "P0-03: 镜像恢复路径忽略旧版 return.pending，直接允许 AdoptB");
        std::vector<gdia::ItemRecord> tmp;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptB, tmp) &&
                    gdia::storeWritable() && hasSeeds(tmp, {301, 302}),
                "P0-03: 直接 AdoptB 恢复 2 件并恢复可写");
    }

    // 3) P0-04：WAL 末帧 REMOVE 的操作码 / 长度 / 校验 / 魔数损坏（分别验证空主档与非空主档，无本地镜像）
    for (int nonEmptyMain = 0; nonEmptyMain <= 1; ++nonEmptyMain) {
        for (int corruptKind = 0; corruptKind < 4; ++corruptKind) {
            const std::string dirA = base + "\\p0-04-a-" + std::to_string(nonEmptyMain) + "-" + std::to_string(corruptKind);
            const std::string dirB = base + "\\p0-04-b-" + std::to_string(nonEmptyMain) + "-" + std::to_string(corruptKind);
            createDir(dirA);
            createDir(dirB);
            clearAllSteamCloudKeys();
            std::vector<gdia::ItemRecord> items;
            require(openStore(dirA, true, items), "P0-04: 设备 A 打开云库");
            if (nonEmptyMain) {
                auto baseIt = item("records/items/test/p04_main.dbr", 400);
                require(gdia::storeAppend(baseIt) == 1 && gdia::storeCheckpointNow(), "P0-04: 建立非空主档");
            }
            auto a1 = item("records/items/test/p04_1.dbr", 401);
            auto a2 = item("records/items/test/p04_2.dbr", 402);
            const uint32_t id1 = gdia::storeAppend(a1);
            const uint32_t id2 = gdia::storeAppend(a2);
            require(id1 > 0 && id2 > id1 && gdia::storeRemove(id1), "P0-04: 顺序写入 ADD1 -> ADD2 -> REMOVE1");
            auto wal = steamWalFile;
            const size_t lastOff = findWalRecordOffset(wal, 2);
            if (corruptKind == 0) wal[lastOff + 12] ^= 0x80u;      // 操作码高位翻转
            else if (corruptKind == 1) wal[lastOff + 16] ^= 0x01u; // payloadLen 损坏
            else if (corruptKind == 2) wal[lastOff + 20] ^= 0xFFu; // headerCrc 损坏
            else wal[lastOff + 0] ^= 0xFFu;                        // 魔数损坏
            steamWalFile = wal;

            // 设备 B 无本地镜像，必须锁定只读并上报阻塞冲突，绝不放行写入复活 id1
            require(openStore(dirB, true, items) && !gdia::storeWritable() &&
                        gdia::storeConflictReport().active && gdia::storeConflictReport().blocking &&
                        exists(gdia::walPath() + ".corrupt"),
                    "P0-04: 末帧 REMOVE 任意损坏均须锁定只读并保留诊断副本");
        }
    }

    // 4) P1-04：历史备份的 WAL 截断为 3 字节时，对比必须报损且禁止常规恢复
    {
        const std::string dir = base + "\\p1-04-trunc-hist-wal";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "P1-04: 打开云库");
        auto h1 = item("records/items/test/p14_1.dbr", 141); h1.timeMs = kWallBase + 100;
        require(gdia::storeAppend(h1) == 1 && gdia::storeCheckpointNow(), "P1-04: 主档 1 件");
        const auto main1 = steamFile;
        const auto wal1 = steamWalFile;
        auto h2 = item("records/items/test/p14_2.dbr", 142); h2.timeMs = kWallBase + 200;
        require(gdia::storeAppend(h2) == 2, "P1-04: WAL 追加第 2 件");

        // Steam 切回较早空 WAL 版本，迫使含 2 件（主档 1 + WAL 1）的本机镜像归档到 history
        steamFile = main1;
        steamWalFile = wal1;
        require(openStore(dir, true, items) && gdia::storeWritable(), "P1-04: 触发归档");
        const auto hist = gdia::storeListHistory();
        require(!hist.empty(), "P1-04: 已生成历史归档");
        const std::string storeDirPath = gdia::storePath().substr(0, gdia::storePath().find_last_of("\\/"));
        const std::string histWal = storeDirPath + "\\history\\" + hist.front().id + "\\items.wal";
        auto truncWal = fileBytes(histWal);
        require(truncWal.size() > 64, "P1-04: 历史备份包含非空 WAL");
        truncWal.resize(3);
        writeRawFile(histWal, truncWal);

        gdia::StoreConflictReport cmp;
        require(gdia::storeBuildHistoryCompare(hist.front().id, cmp) &&
                    cmp.sideB.damagedFrames > 0 && !cmp.canAdoptB && !cmp.canMergeUniqueAdds,
                "P1-04: 3 字节截断历史 WAL 报告损坏并禁用常规恢复");
        std::vector<gdia::ItemRecord> restored;
        require(!gdia::storeApplyHistoryAction(hist.front().id, gdia::StoreConflictAction::AdoptB, restored) &&
                    gdia::storeWritable(),
                "P1-04: 拒绝发布残缺历史版本并保留原活跃库");
    }

    // 5) P1-05：发布新主档后重置 WAL 失败，必须返回失败并当场锁定只读，重试/重启后可安全恢复
    {
        const std::string dir = base + "\\p1-05-wal-reset-fail";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "P1-05: 打开云库");
        auto i1 = item("records/items/test/p15_1.dbr", 151); i1.timeMs = kWallBase + 100;
        require(gdia::storeAppend(i1) == 1 && gdia::storeCheckpointNow(), "P1-05: gen=2");
        const auto snapOld = steamFile;
        const auto walOld = steamWalFile;
        auto i2 = item("records/items/test/p15_2.dbr", 152); i2.timeMs = kWallBase + 200;
        require(gdia::storeAppend(i2) == 2 && gdia::storeCheckpointNow(), "P1-05: gen=3");

        steamFile = snapOld;
        steamWalFile = walOld;
        require(openStore(dir, true, items) && gdia::storeWritable(), "P1-05: 触发 VersionSwitched");
        auto i3 = item("records/items/test/p15_3.dbr", 153); i3.timeMs = kWallBase + 300;
        require(gdia::storeAppend(i3) == 2, "P1-05: 在当前 A 侧产生非空 WAL");

        failWalResetOnce = true;
        std::vector<gdia::ItemRecord> outB;
        require(!gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptB, outB) && !failWalResetOnce &&
                    !gdia::storeWritable() && gdia::storeConflictReport().active &&
                    gdia::storeConflictReport().blocking,
                "P1-05: 主档提交后 WAL 重置失败不得报成功，必须当场锁定只读并暴露阻塞报告");
        // 故障恢复后，玩家在会话内点击 AdoptA 重试重置 WAL 即可安全恢复一致
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, outB) &&
                    gdia::storeWritable() && hasSeeds(outB, {151, 152}),
                "P1-05: 重试重置 WAL 成功后立刻恢复可写且保留已发布的新主档");
        require(openStore(dir, true, items) && gdia::storeWritable() && hasSeeds(items, {151, 152}),
                "P1-05: 重启复核可写且库存完整");
    }

    // 6) P1-06：CloudWalMissing 忽略旧版 return.pending，直接采用本机备份 B 恢复
    {
        const std::string dir = base + "\\p1-06-wal-missing-ignore-pending";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "P1-06: 打开云库");
        auto k1 = item("records/items/test/p16_1.dbr", 161); k1.timeMs = kWallBase + 100;
        require(gdia::storeAppend(k1) == 1 && gdia::storeCheckpointNow(), "P1-06: 主档 1 件");
        auto k2 = item("records/items/test/p16_2.dbr", 162); k2.timeMs = kWallBase + 200;
        require(gdia::storeAppend(k2) == 2, "P1-06: 本地 WAL 新增 2 号");
        const std::string retFile = gdia::storePath().substr(0, gdia::storePath().find_last_of("\\/")) + "\\return.pending";
        writeRawFile(retFile, {0x01, 0x00, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44});
        steamWalFile.clear(); // 模拟云端 WAL 缺失

        require(openStore(dir, true, items) && !gdia::storeWritable(), "P1-06: 进入 CloudWalMissing 只读");
        auto rep = gdia::storeConflictReport();
        require(rep.active && rep.blocking && rep.kind == gdia::StoreConflictKind::CloudWalMissing && rep.canAdoptB,
                "P1-06: 忽略旧版 return.pending 并直接暴露 CloudWalMissing 恢复选项");

        std::vector<gdia::ItemRecord> resolved;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptB, resolved) &&
                    gdia::storeWritable() && hasSeeds(resolved, {161, 162}),
                "P1-06: 采用本机备份 B 完整恢复 2 件并恢复可写");
        require(openStore(dir, true, items) && gdia::storeWritable() && hasSeeds(items, {161, 162}),
                "P1-06: 重启后完整可写");
    }

    // 7) P1-07：采用另一版本后，同号同类异种子装备绝不套用旧 SQLite 描述/图标
    {
        const std::string dir = base + "\\p1-07-stale-desc";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "P1-07: 打开云库");
        auto base1 = item("records/items/test/p17_base.dbr", 10); base1.timeMs = kWallBase + 10;
        require(gdia::storeAppend(base1) == 1 && gdia::storeCheckpointNow(), "P1-07: 基线 1 件");
        const auto baseMain = steamFile;
        const auto baseWal = steamWalFile;

        // 本机 B：ID 2 = seed 20
        auto b2 = item("records/items/test/p17_gear.dbr", 20); b2.timeMs = kWallBase + 20;
        require(gdia::storeAppend(b2) == 2 && gdia::storeCheckpointNow(), "P1-07: 本机 B (id=2 seed=20)");

        // 云端 A：ID 2 = seed 30（同底材/同模式/同标志，不同种子）
        const std::string peerDir = base + "\\p1-07-peer";
        createDir(peerDir);
        steamFile = baseMain;
        steamWalFile = baseWal;
        require(openStore(peerDir, true, items), "P1-07: 另一设备打开基线");
        auto a2 = item("records/items/test/p17_gear.dbr", 30); a2.timeMs = kWallBase + 30;
        require(gdia::storeAppend(a2) == 2 && gdia::storeCheckpointNow(), "P1-07: 云端 A (id=2 seed=30)");
        const auto cloudA = steamFile;
        const auto cloudAWal = steamWalFile;

        steamFile = cloudA;
        steamWalFile = cloudAWal;
        require(openStore(dir, true, items) && gdia::storeWritable() && items.size() == 2,
                "P1-07: 本机加载云端 A 并触发 VersionSwitched");

        // 为 A 侧 ID 2 (seed=30) 写入 SQLite 描述与图标缓存 gear_30.tex
        gdia::ItemList listA;
        for (auto it : items) {
            if (it.id == 2) {
                it.name = "OldSeed30Name";
                it.bitmapName = "gear_30.tex";
                it.lines.push_back({1, "OldSeed30Name"});
            } else {
                it.name = "Base10Name";
                it.bitmapName = "base_10.tex";
                it.lines.push_back({1, "Base10Name"});
            }
            listA.push_back(std::make_shared<const gdia::ItemRecord>(std::move(it)));
        }
        require(gdia::descRebuild(listA, "stamp-a"), "P1-07: 写入 A 侧 SQLite 描述缓存");

        // 切回 B（ID 2 变为 seed=20），并执行 descFill（与 lib::replaceAll 同一路径）
        std::vector<gdia::ItemRecord> switchedB;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptB, switchedB) && switchedB.size() == 2,
                "P1-07: AdoptB 切回 B 侧");
        std::string stampOut;
        gdia::descFill(switchedB, stampOut);
        const gdia::ItemRecord* rec2 = nullptr;
        const gdia::ItemRecord* rec1 = nullptr;
        for (const auto& x : switchedB) {
            if (x.id == 1) rec1 = &x;
            if (x.id == 2) rec2 = &x;
        }
        require(rec1 && rec2 && rec2->seed == 20, "P1-07: ID 2 已切换为 seed=20");
        require(rec2->bitmapName != "gear_30.tex" && rec2->name != "OldSeed30Name" && stampOut.empty(),
                "P1-07: 同号异种子装备不再套用旧 SQLite 描述与图标");
        require(rec1->bitmapName == "base_10.tex", "P1-07: 未变更的 ID 1 仍可安全保留缓存");
    }

    // 8) P2-04：v1 残损主档进入抢救状态时，必须构建统一阻塞报告且可通过统一面板确认恢复
    {
        const std::string dir = base + "\\p2-04-v1-rescue-ui";
        createDir(dir);
        clearAllSteamCloudKeys();
        auto v1a = item("records/items/test/p24_a.dbr", 241); v1a.id = 1;
        auto v1b = item("records/items/test/p24_b.dbr", 242); v1b.id = 2;
        std::vector<uint8_t> v1Main = makeV1MainFile({v1a, v1b}, 3, kWallBase);
        v1Main.pop_back(); // 截去末尾 1 字节
        writeRawFile(dir + "\\items.gsv", v1Main);

        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items) && !gdia::storeWritable() && isRescueActive(),
                "P2-04: 残损 v1 主档进入只读抢救态");
        auto rep = gdia::storeConflictReport();
        require(rep.active && rep.blocking && rep.kind == gdia::StoreConflictKind::DamagedRescue &&
                    rep.canAdoptA && rep.sideA.valid && rep.sideA.totalCount == 1,
                "P2-04: 统一面板报告已激活并展示可救回件数");
        std::vector<gdia::ItemRecord> recovered;
        writeRawFile(dir + "\\history", {1});
        require(!gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, recovered) &&
                isRescueActive() && !gdia::storeWritable() && fileBytes(gdia::storePath()) == v1Main,
                "损坏原件归档失败必须保留原件");
        require(DeleteFileA((dir + "\\history").c_str()), "解除损坏原件归档目录占用");
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, recovered) &&
                    gdia::storeWritable() && hasSeeds(recovered, {241}),
                "P2-04: 通过统一面板 AdoptA 成功归档原档并升级为可写 v2");
        require(!gdia::storeListHistory().empty(), "P2-04: 损坏 v1 原档已归档到 history");
    }

    puts("2026-12-18 审查缺陷存储层回归测试（P0-02/03/04、P1-04/05/06/07、P2-04）全部通过");
}

// 供双二进制真实 origin/main v1 交叉测试调用的 CLI 探针模式
int runInteropCli(int argc, char** argv) {
    // --interop <cloudDir> <gdibRoot> <gdiaRoot> <mode:steam|local|disabled|unknown> <account> <action> [arg]
    require(argc >= 8, "interop 参数不足");
    steamCloudDiskDir = argv[2];
    const std::string gdibRoot = argv[3];
    const std::string gdiaRoot = argv[4];
    const std::string mode = argv[5];
    steamAccount = std::strtoull(argv[6], nullptr, 10);
    const std::string action = argv[7];
    quiet = true;
    clearAllSteamCloudKeys();

    gdia::GameCloudState state = gdia::GameCloudState::Enabled;
    steamStatus = Status::Ready;
    if (mode == "local") state = gdia::GameCloudState::Disabled;
    else if (mode == "unknown") state = gdia::GameCloudState::Unknown;
    else if (mode == "disabled") {
        state = gdia::GameCloudState::Enabled;
        steamStatus = Status::Disabled;
    }

    std::vector<gdia::ItemRecord> items;
    const bool opened = openStoreState(gdibRoot, state, items, gdiaRoot == "-" ? std::string() : gdiaRoot);
    if (action == "append" && gdia::storeWritable()) {
        auto it = item(argc >= 9 ? argv[8] : "records/items/test/gdib_interop.dbr", 4242);
        gdia::storeAppend(it);
        gdia::storeLoadAll(items);
    } else if (action == "relock") {
        const bool ok = gdia::storeRelockLegacyTombstone();
        printf("RELOCK=%d\n", ok ? 1 : 0);
    }

    const auto guard = gdia::storeLegacyGuardInfo();
    const bool rescueActive = isRescueActive();
    printf("OPENED=%d WRITABLE=%d STEAM=%d COUNT=%zu RESCUE=%d GUARD=%d GUARD_KIND=%d GUARD_ADD=%zu GUARD_MISS=%zu WRITES=%d\n",
           opened ? 1 : 0, gdia::storeWritable() ? 1 : 0, gdia::storeUsesSteam() ? 1 : 0, items.size(),
           rescueActive ? 1 : 0, guard.active ? 1 : 0,
           static_cast<int>(guard.kind), guard.addedCount, guard.missingCount, writes);
    printf("IDS=");
    for (size_t i = 0; i < items.size(); ++i) printf("%s%u", i ? "," : "", items[i].id);
    printf("\n");
    if (!guard.backupPath.empty()) printf("GUARD_BACKUP=%s\n", guard.backupPath.c_str());
    return 0;
}

// 2026-12-19 审查回归：P1-05 非 ASCII / 多语言 Unicode 路径读写 + P2-02 beginBatch 失败不失配调用 endBatch
void testUnicodeAndBatchRegressions20261219(const std::string& base) {
    createDir(base);
    // 1) 构造含中文、日文与希腊字母的 UTF-8 路径（覆盖不同系统 ACP 无法表示的字符）
    const std::string uniDir = base + "\\GDIB_\xE6\xB5\x8B\xE8\xAF\x95_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E_\xCE\xB1\xCE\xB2";
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, uniDir.c_str(), static_cast<int>(uniDir.size()), nullptr, 0);
    require(wlen > 0, "Unicode 路径宽字符转换");
    std::wstring wdir(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, uniDir.c_str(), static_cast<int>(uniDir.size()), &wdir[0], wlen);
    CreateDirectoryW(wdir.c_str(), nullptr);

    std::vector<gdia::ItemRecord> items;
    require(openStore(uniDir, false, items) && gdia::storeWritable() && items.empty(),
            "P1-05: 非 ASCII Unicode 路径打开本地装备库成功");

    auto a = item("records/items/test/unicode_a.dbr", 5001);
    a.lines.push_back({1, "Unicode \xE6\xB5\x8B\xE8\xAF\x95\xE8\xA3\x85\xE5\xA4\x87"});
    require(gdia::storeAppend(a) == 1, "P1-05: Unicode 路径 WAL 写入成功");
    require(gdia::descUpsert(a, "stamp_uni"), "P1-05: Unicode 路径 SQLite 描述写入成功");
    require(gdia::storeCheckpointNow(), "P1-05: Unicode 路径主库合并成功");

    std::vector<gdia::ItemRecord> reloaded;
    require(openStore(uniDir, false, reloaded) && reloaded.size() == 1 &&
                reloaded[0].baseRecord == a.baseRecord,
            "P1-05: Unicode 路径重启回读 GSV2 成功");
    std::string stamp;
    std::vector<gdia::TextLine> loadedLines;
    require(gdia::descFill(reloaded, stamp) && stamp == "stamp_uni" &&
                gdia::descLoadLines(1, loadedLines) &&
                loadedLines.size() == 1 && loadedLines[0].text == a.lines[0].text,
            "P1-05: Unicode 路径 SQLite 描述回读成功");

    // 2) P2-02：Steam beginBatch() 返回 false 时不得失配调用 endBatch()
    const std::string steamDir = base + "\\steam-batch-guard";
    createDir(steamDir);
    clearAllSteamCloudKeys();
    unmatchedEndBatch = 0;
    failBatchBegin = true;
    require(openStore(steamDir, true, items) && gdia::storeWritable(), "P2-02: 打开 Steam 装备库");
    auto b = item("records/items/test/batch_guard.dbr", 5002);
    require(gdia::storeAppend(b) == 1, "P2-02: beginBatch=false 时仍可安全提交首次写入");
    require(gdia::storeCheckpointNow(), "P2-02: beginBatch=false 时仍可安全执行合并检查点");
    failBatchBegin = false;
    require(unmatchedEndBatch == 0 && batchDepth == 0,
            "P2-02: beginBatch 返回 false 时未失配调用 endBatch");

    // 3) platform::win_utf8 统一编码转换与安全路径段校验
    {
        const std::string zh = "中文Mod_测试-01";
        const std::wstring wzh = gdia::platform::win_utf8::toWide(zh);
        require(!wzh.empty() && gdia::platform::win_utf8::toUtf8(wzh) == zh,
                "win_utf8 UTF-8 <-> UTF-16 往返一致");
        require(gdia::platform::win_utf8::toWide("").empty() &&
                    gdia::platform::win_utf8::toUtf8(L"").empty(),
                "win_utf8 空串安全返回空");
        require(gdia::platform::win_utf8::isSafePathSegment("grimarillion"), "合法 Mod 名通过");
        require(!gdia::platform::win_utf8::isSafePathSegment(""), "空段拒绝");
        require(!gdia::platform::win_utf8::isSafePathSegment("."), "单点段拒绝");
        require(!gdia::platform::win_utf8::isSafePathSegment(".."), "父目录穿越拒绝");
        require(!gdia::platform::win_utf8::isSafePathSegment("a/b"), "正斜杠拒绝");
        require(!gdia::platform::win_utf8::isSafePathSegment("a\\b"), "反斜杠拒绝");
        require(!gdia::platform::win_utf8::isSafePathSegment("c:mod"), "盘符冒号拒绝");
    }

    // 4) steam_cloud::WriteBatchGuard RAII：正常提交、提前返回自动收尾、beginBatch 失败不失配
    {
        unmatchedEndBatch = 0;
        batchDepth = 0;
        {
            gdia::steam_cloud::WriteBatchGuard guard;
            require(guard.active() && batchDepth == 1, "WriteBatchGuard 构造自动进入批次");
            require(guard.finish() && !guard.active() && batchDepth == 0, "WriteBatchGuard 显式 finish 提交并幂等");
        }
        require(batchDepth == 0 && unmatchedEndBatch == 0, "WriteBatchGuard 析构不重复调用 endBatch");

        {
            gdia::steam_cloud::WriteBatchGuard guard;
            require(guard.active() && batchDepth == 1, "WriteBatchGuard 提前返回前保持开启");
        }
        require(batchDepth == 0 && unmatchedEndBatch == 0, "WriteBatchGuard 提前返回由析构自动收尾");

        failBatchBegin = true;
        {
            gdia::steam_cloud::WriteBatchGuard guard;
            require(!guard.active() && batchDepth == 0, "beginBatch 失败时 guard.active()==false");
            require(guard.finish(), "未激活 guard 调用 finish 安全返回 true");
        }
        failBatchBegin = false;
        require(batchDepth == 0 && unmatchedEndBatch == 0, "beginBatch 失败时 WriteBatchGuard 零失配");
    }
}

}  // namespace

namespace gdia {

void logf(const char* format, ...) {
    if (quiet) return;
    va_list args;
    va_start(args, format);
    vfprintf(stdout, format, args);
    va_end(args);
    fputc('\n', stdout);
}

bool sampleProcessMemory(ProcessMemSample&) { return false; }

void logPerfMem(const char*, double, const char*) {}

namespace steam_cloud {

Status connect(uint64_t& account) {
    ++connects;
    account = steamAccount;
    return steamStatus;
}

bool enabled() { return steamEnabled; }

bool readFile(const char* name, std::vector<uint8_t>& bytes) {
    bytes.clear();
    require(isKnownSteamKey(name), "Steam 替身拒绝未知读键");
    const std::string key(name);
    if (readFails || (key == kWalFile && readWalFails) || failReadKeys.count(key)) return false;
    if (!steamCloudDiskDir.empty()) {
        const std::string p = diskPathForSteamKey(name);
        if (!exists(p)) {
            steamCloudMap[key].clear();
            return true;
        }
        bytes = fileBytes(p);
        steamCloudMap[key] = bytes;
        return true;
    }
    bytes = steamCloudMap[key];
    return true;
}

bool writeFile(const char* name, const std::vector<uint8_t>& bytes) {
    require(isKnownSteamKey(name), "Steam 替身拒绝未知写键");
    const std::string key(name);
    ++writes;
    steamWriteLog.push_back(key);
    if (key == kWalFile) {
        ++walWrites;
        if (writeFails || writeWalFails || failWriteKeys.count(key)) return false;
        if (failWalResetOnce && bytes.size() == 64) {
            failWalResetOnce = false;
            return false;
        }
    } else if (key == kMainFile) {
        ++mainWrites;
        if (writeFails || writeMainFails || failWriteKeys.count(key) ||
            (shrinkFails && bytes.size() < steamCloudMap[key].size()))
            return false;
    } else {
        if (writeFails || failWriteKeys.count(key)) return false;
    }
    steamCloudMap[key] = bytes;
    steamCloudTimestamps[key] = static_cast<int64_t>(std::time(nullptr));
    if (!steamCloudDiskDir.empty()) {
        writeRawFile(diskPathForSteamKey(name), bytes);
    }
    return true;
}

int64_t fileTimestamp(const char* name) {
    if (!name || !name[0]) return 0;
    const std::string key(name);
    auto it = steamCloudMap.find(key);
    if (it == steamCloudMap.end() || it->second.empty()) return 0;
    auto tit = steamCloudTimestamps.find(key);
    return tit != steamCloudTimestamps.end() ? tit->second : 0;
}

bool beginBatch() {
    if (failBatchBegin) return false;
    ++batchDepth;
    return true;
}

bool endBatch() {
    if (batchDepth > 0) --batchDepth;
    else ++unmatchedEndBatch;
    return !failBatchEnd;
}

}  // namespace steam_cloud
}  // namespace gdia

void testReviewRegressions20261227(const std::string& root) {
    createDir(root);
    using Action = gdia::StoreConflictAction;
    std::vector<gdia::ItemRecord> rows;

    auto lockFile = [](const std::string& path, DWORD share) -> HANDLE {
        HANDLE f = CreateFileA(path.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, 0, nullptr);
        require(f != INVALID_HANDLE_VALUE, "20261227: 占用测试文件");
        return f;
    };
    auto makeMismatchWal = [](const std::string& walPath) {
        auto raw = fileBytes(walPath);
        raw.at(40) ^= 1;
        std::fill(raw.begin() + 12, raw.begin() + 16, 0);
        const uint32_t crc = testCrc32(raw.data(), 64);
        memcpy(raw.data() + 12, &crc, 4);
        writeRawFile(walPath, raw);
    };

    // S01：短暂 WAL 读失败禁止采用 A 清空健康 WAL，解除占用重开后完整恢复
    {
        const std::string dir = root + "\\s01";
        createDir(dir);
        require(openStore(dir, false, rows), "S01: 新建库");
        auto g = item("records/items/test/s01.dbr", 101);
        require(gdia::storeAppend(g) == 1, "S01: 写入唯一新增");
        const std::string wal = gdia::walPath();
        gdia::storeShutdown();
        const auto walBefore = fileBytes(wal);
        HANDLE blocker = lockFile(wal, 0);
        require(openStore(dir, false, rows) && !gdia::storeWritable(), "S01: 占用期间只读");
        CloseHandle(blocker);
        const auto rep = gdia::storeConflictReport();
        require(rep.active && !rep.canAdoptA && !rep.canAdoptB && !rep.canMergeUniqueAdds,
                "S01: WAL 读失败期间界面禁用全部覆盖按钮");
        require(!gdia::storeResolveConflict(Action::AdoptA, rows), "S01: 后端拒绝 AdoptA 覆盖未知 WAL");
        require(fileBytes(wal) == walBefore, "S01: 健康 WAL 逐字节保持不变");
        gdia::storeShutdown();
        require(openStore(dir, false, rows) && rows.size() == 1 && rows[0].seed == 101 && gdia::storeWritable(),
                "S01: 解除占用重开后完整重放唯一新增");
        gdia::storeShutdown();
    }

    // S02：WAL 头损坏抢救后首次主档替换失败时，落盘前禁止任何新写入，重试合并成功后才恢复可写
    {
        const std::string dir = root + "\\s02";
        createDir(dir);
        require(openStore(dir, false, rows), "S02: 新建库");
        auto g1 = item("records/items/test/s02.dbr", 201);
        require(gdia::storeAppend(g1) == 1, "S02: 写入首件");
        const std::string mainFile = gdia::storePath();
        const std::string wal = gdia::walPath();
        gdia::storeShutdown();
        auto raw = fileBytes(wal);
        raw.at(12) ^= 1;
        writeRawFile(wal, raw);
        HANDLE blocker = lockFile(mainFile, FILE_SHARE_READ | FILE_SHARE_WRITE);
        require(openStore(dir, false, rows) && rows.size() == 1 && rows[0].seed == 201, "S02: 抢救出首件");
        require(gdia::storeNeedsCheckpoint() && !gdia::storeWritable(), "S02: 修复未落盘前禁止业务写入但允许合并重试");
        CloseHandle(blocker);
        auto g2 = item("records/items/test/s02.dbr", 202);
        require(gdia::storeAppend(g2) == 0, "S02: 修复未落盘前拒绝新入库");
        require(gdia::storeCheckpointIfNeeded() && gdia::storeWritable(), "S02: 解除占用后内部合并完成并恢复可写");
        require(gdia::storeAppend(g2) == 2, "S02: 修复完成后正常写入第二件");
        gdia::storeShutdown();
        require(openStore(dir, false, rows) && rows.size() == 2 && rows[0].seed == 201 && rows[1].seed == 202 &&
                gdia::storeWritable(), "S02: 重启后两件同时完整恢复且保持可写");
        gdia::storeShutdown();
    }

    // S03：云主档单端可自修复 + 缺失云 WAL → 仍必须保护本机未合并删除日志，绝不覆写清空
    {
        clearAllSteamCloudKeys();
        const std::string dir = root + "\\s03";
        createDir(dir);
        require(openStore(dir, true, rows), "S03: 新建云库");
        auto a = item("records/items/test/s03.dbr", 301);
        auto b = item("records/items/test/s03.dbr", 302);
        require(gdia::storeAppend(a) == 1 && gdia::storeAppend(b) == 2 &&
                gdia::storeCheckpointNow() && gdia::storeRemove(1), "S03: 合并 2 件并删除 1 号");
        const std::string wal = gdia::walPath();
        const auto localWalBefore = fileBytes(wal);
        gdia::storeShutdown();
        steamWalFile.clear();
        steamFile.at(0) ^= 1;  // 仅破坏云主档首字节（单端可自修复）
        require(openStore(dir, true, rows), "S03: 重开单端损坏且缺云 WAL 的库");
        require(!gdia::storeWritable() && gdia::storeConflictReport().active &&
                gdia::storeConflictReport().kind == gdia::StoreConflictKind::CloudWalMissing,
                "S03: 必须触发缺云 WAL 冲突只读保护");
        require(fileBytes(wal) == localWalBefore && steamWalFile.empty(),
                "S03: 本机健康删除日志逐字节保留且未回写空云 WAL");
        gdia::storeShutdown();
    }

    // S04a：坏 ADD 与独立序号缺口（丢失 REMOVE）并存 → 必须锁定只读，禁止已删装备复活
    {
        const std::string dir = root + "\\s04a";
        createDir(dir);
        require(openStore(dir, false, rows), "S04a: 新建库");
        auto g1 = item("records/items/test/s04.dbr", 401);
        auto g2 = item("records/items/test/s04.dbr", 402);
        auto g3 = item("records/items/test/s04.dbr", 403);
        require(gdia::storeAppend(g1) == 1 && gdia::storeAppend(g2) == 2 &&
                gdia::storeRemove(1) && gdia::storeAppend(g3) == 3, "S04a: 写 4 帧");
        const std::string wal = gdia::walPath();
        gdia::storeShutdown();
        auto raw = fileBytes(wal);
        raw.erase(raw.begin() + findWalRecordOffset(raw, 2), raw.begin() + findWalRecordOffset(raw, 3));
        raw.at(findWalRecordOffset(raw, 1) + 28) ^= 1;
        writeRawFile(wal, raw);
        require(openStore(dir, false, rows), "S04a: 重开复合损坏库");
        require(!gdia::storeWritable() && gdia::storeConflictReport().active && isRescueActive(),
                "S04a: 坏 ADD 不得掩盖独立序号缺口，必须锁定只读抢救");
        gdia::storeShutdown();
    }

    // S04b：已存在的 0 字节 WAL → 必须锁定只读抢救，禁止静默复活已删装备
    {
        const std::string dir = root + "\\s04b";
        createDir(dir);
        require(openStore(dir, false, rows), "S04b: 新建库");
        auto g1 = item("records/items/test/s04b.dbr", 411);
        auto g2 = item("records/items/test/s04b.dbr", 412);
        require(gdia::storeAppend(g1) == 1 && gdia::storeAppend(g2) == 2 &&
                gdia::storeCheckpointNow() && gdia::storeRemove(1), "S04b: 合并并删除 1 号");
        const std::string wal = gdia::walPath();
        gdia::storeShutdown();
        writeRawFile(wal, {});
        require(openStore(dir, false, rows), "S04b: 重开 0 字节 WAL 库");
        require(!gdia::storeWritable() && gdia::storeConflictReport().active && isRescueActive(),
                "S04b: 0 字节现存 WAL 必须触发只读抢救");
        gdia::storeShutdown();
    }

    // S05：遗留旧版 return.pending 的本地库首次切空云库 → 直接无视旧文件并正常上云
    {
        clearAllSteamCloudKeys();
        const std::string dir = root + "\\s05";
        createDir(dir);
        require(openStore(dir, false, rows), "S05: 新建本地库");
        auto g = item("records/items/test/s05.dbr", 501);
        require(gdia::storeAppend(g) == 1, "S05: 本地入库 1 件");
        writeRawFile(dir + "\\return.pending", {0x01, 0x00, 0x00, 0x00, 0xDE, 0xAD, 0xBE, 0xEF});
        gdia::storeShutdown();
        require(openStore(dir, true, rows) && gdia::storeWritable() && rows.size() == 1 && !steamFile.empty(),
                "S05: 无视遗留本地 return.pending，正常上传至云端并保持可写");
        gdia::storeShutdown();
    }

    // S06：切回合法历史前当前 WAL 不可读 → 必须中止切换、不生成少件备份、也不修改主档；解除占用后可正常切换且备份完整保留 2 件
    {
        const std::string dir = root + "\\s06";
        createDir(dir);
        require(openStore(dir, false, rows), "S06: 新建库");
        auto g1 = item("records/items/test/s06.dbr", 601);
        require(gdia::storeAppend(g1) == 1 && gdia::storeCheckpointNow(), "S06: 写入并合并 1 件");
        const std::string mainFile = gdia::storePath();
        const std::string wal = gdia::walPath();
        const auto main1 = fileBytes(mainFile);
        const auto wal1 = fileBytes(wal);
        const std::string hist = "20261227_100000_snap_gen2_00000001";
        createDir(dir + "\\history");
        const std::string histDir = dir + "\\history\\" + hist;
        createDir(histDir);
        writeRawFile(histDir + "\\items.gsv", main1);
        writeRawFile(histDir + "\\items.wal", wal1);
        const std::string filesCheck =
            std::to_string(main1.size()) + "-" + std::to_string(testCrc32(main1.data(), main1.size())) + "/" +
            std::to_string(wal1.size()) + "-" + std::to_string(testCrc32(wal1.data(), wal1.size()));
        const std::string meta = "files_v1=" + filesCheck + "\nreason=合法历史\narchived_ms=1700000000000\n"
                                 "total=1\nnormal=1\nhardcore=0\ngeneration=2\nnext_id=2\nwal_count=0\ndamaged=0\n";
        writeRawFile(histDir + "\\meta.txt", std::vector<uint8_t>(meta.begin(), meta.end()));

        auto g2 = item("records/items/test/s06.dbr", 602);
        require(gdia::storeAppend(g2) == 2, "S06: 追加第二件进 WAL");
        gdia::storeShutdown();
        require(openStore(dir, false, rows) && rows.size() == 2, "S06: 重开确认 2 件");
        gdia::StoreConflictReport preCmp{};
        require(gdia::storeBuildHistoryCompare(hist, preCmp) && preCmp.canAdoptB, "S06: 目标历史本身完整可恢复");

        const auto mainBefore = fileBytes(mainFile);
        HANDLE blocker = lockFile(wal, FILE_SHARE_DELETE);
        require(!gdia::storeApplyHistoryAction(hist, Action::AdoptB, rows),
                "S06: 当前 WAL 不可读时必须中止历史切换");
        CloseHandle(blocker);
        require(gdia::storeListHistory().size() == 1, "S06: 失败时不生成残缺少件备份");
        require(fileBytes(mainFile) == mainBefore, "S06: 原主档保持原样未切换");
        // 解除占用后重试切换：应成功切回 1 件，并生成完整保留 2 件的反悔备份
        require(gdia::storeApplyHistoryAction(hist, Action::AdoptB, rows) && rows.size() == 1 && gdia::storeWritable(),
                "S06: 解除占用后可正常切换回历史");
        const auto afterList = gdia::storeListHistory();
        require(afterList.size() == 2, "S06: 成功切换后生成当前库 A 的自动备份");
        for (const auto& entry : afterList) {
            if (entry.id == hist) continue;
            gdia::StoreConflictReport backCmp{};
            require(gdia::storeBuildHistoryCompare(entry.id, backCmp) && backCmp.sideB.totalCount == 2 &&
                    backCmp.canAdoptB, "S06: 切换前自动备份完整保留 2 件且可完整撤销恢复");
        }
        gdia::storeShutdown();
    }

    // S07：历史轮换绝不删除手工目录或带额外文件的伪装目录（全走公开冲突归档触发 12 次轮换）
    {
        const std::string dir = root + "\\s07";
        createDir(dir);
        require(openStore(dir, false, rows), "S07: 新建库");
        const std::string wal = gdia::walPath();
        createDir(dir + "\\history");
        const std::string manualDir = dir + "\\history\\000_manual";
        createDir(manualDir);
        writeRawFile(manualDir + "\\test.txt", {1, 2, 3});
        const std::string disguisedDir = dir + "\\history\\20200101_000000_fake_gen1_00000001";
        createDir(disguisedDir);
        writeRawFile(disguisedDir + "\\extra.txt", {9, 8});
        for (int i = 0; i < 12; ++i) {
            auto g = item("records/items/test/s07.dbr", static_cast<uint32_t>(700 + i));
            require(gdia::storeAppend(g) != 0, "S07: 写入测试条目");
            gdia::storeShutdown();
            makeMismatchWal(wal);
            require(openStore(dir, false, rows) && gdia::storeResolveConflict(Action::AdoptA, rows) &&
                    gdia::storeWritable(), "S07: 通过公开裁决触发历史归档与轮换");
        }
        require(exists(manualDir + "\\test.txt"), "S07: 轮换保留手工目录及文件");
        require(exists(disguisedDir + "\\extra.txt"), "S07: 轮换保留含未知文件的伪装目录");
        gdia::storeShutdown();
    }

    // S08：WAL 冲突且磁盘存在遗留 return.pending → 直接无视旧文件并允许直接采用 B 解锁
    {
        const std::string dir = root + "\\s08";
        createDir(dir);
        require(openStore(dir, false, rows), "S08: 新建库");
        auto g1 = item("records/items/test/s08.dbr", 801);
        require(gdia::storeAppend(g1) == 1, "S08: WAL 写入 1 件");
        writeRawFile(dir + "\\return.pending", {0x01, 0x00, 0x00, 0x00, 0x12, 0x34, 0x56, 0x78});
        const std::string wal = gdia::walPath();
        gdia::storeShutdown();
        makeMismatchWal(wal);
        require(openStore(dir, false, rows) && !gdia::storeWritable(), "S08: 重开进入 WAL 冲突");
        const auto rep = gdia::storeConflictReport();
        require(rep.active && rep.blocking && rep.canAdoptB, "S08: 忽略遗留 return.pending 直接暴露 AdoptB");
        require(gdia::storeResolveConflict(Action::AdoptB, rows) && rows.size() == 1 && gdia::storeWritable(),
                "S08: 直接采用 B 解锁无死锁");
        gdia::storeShutdown();
    }

    // S09：找回候选保留两件不同 ID 的相同装备，不按内容压成一件
    {
        const std::string dir = root + "\\s09";
        createDir(dir);
        require(openStore(dir, false, rows), "S09: 新建库");
        auto g1 = item("records/items/test/s09.dbr", 907);
        auto g2 = item("records/items/test/s09.dbr", 907);
        require(gdia::storeAppend(g1) == 1 && gdia::storeAppend(g2) == 2, "S09: 写入两件同载荷不同 ID");
        const std::string wal = gdia::walPath();
        gdia::storeShutdown();
        makeMismatchWal(wal);
        require(openStore(dir, false, rows), "S09: 重开进入冲突");
        const auto rep = gdia::storeConflictReport();
        require(rep.diff.onlyInBCount == 2, "S09: 找回预览必须保留 2 份相同装备");
        require(gdia::storeResolveConflict(Action::AdoptB, rows) && rows.size() == 2 && gdia::storeWritable(),
                "S09: 采用 B 后完整恢复 2 件");
        gdia::storeShutdown();
    }

    // S10：最后一帧 ADD 载荷损坏时，重启不得复用已分配的 ID
    {
        const std::string dir = root + "\\s10";
        createDir(dir);
        require(openStore(dir, false, rows), "S10: 新建库");
        auto g1 = item("records/items/test/s10.dbr", 1001);
        auto g2 = item("records/items/test/s10.dbr", 1002);
        require(gdia::storeAppend(g1) == 1 && gdia::storeAppend(g2) == 2, "S10: 写入 ID 1,2");
        const std::string wal = gdia::walPath();
        gdia::storeShutdown();
        auto raw = fileBytes(wal);
        raw.back() ^= 1;
        writeRawFile(wal, raw);
        require(openStore(dir, false, rows) && rows.size() == 1 && gdia::storeWritable(), "S10: 重开丢弃坏尾帧");
        auto g3 = item("records/items/test/s10.dbr", 1003);
        require(gdia::storeAppend(g3) == 3, "S10: 新分配 ID 必须严格递增为 3，不复用 2");
        gdia::storeShutdown();
    }

    // C01 + C02：后台描述重建不在工作线程调用类型回调，且重建期间发生增量写入时旧快照不得覆盖新索引
    {
        const std::string dir = root + "\\c01_c02";
        createDir(dir);
        require(openStore(dir, false, rows), "C01/C02: 新建库");
        auto g1 = item("records/items/test/c01.dbr", 1101);
        g1.lines = {{3, "item1"}};
        require(gdia::storeAppend(g1) == 1 && gdia::descUpsert(g1, "S1"), "C01/C02: 写入第 1 件");

        static DWORD mainTid = GetCurrentThreadId();
        static bool calledOnWorker = false;
        calledOnWorker = false;
        gdia::descSetTypeResolver([](const gdia::ItemRecord&) -> std::string_view {
            if (GetCurrentThreadId() != mainTid) calledOnWorker = true;
            return "戒指";
        });
        auto snap = std::make_shared<gdia::ItemList>();
        snap->push_back(std::make_shared<gdia::ItemRecord>(g1));
        require(gdia::descRebuildStartAsync(snap, "S1", false), "C01/C02: 启动后台重建");
        // 立刻在前台追加第 2 件并写描述增量
        auto g2 = item("records/items/test/c02.dbr", 1102);
        g2.lines = {{3, "item2"}};
        require(gdia::storeAppend(g2) == 2 && gdia::descUpsert(g2, "S1"), "C02: 并发增量写第 2 件");
        bool running = true, ok = false;
        while (running) {
            gdia::descRebuildPoll(running, ok);
            if (running) Sleep(1);
        }
        gdia::descSetTypeResolver(nullptr);
        require(!calledOnWorker, "C01: 后台描述重建工作线程绝不调用可变类型回调");
        gdia::DescQueryIdsResult qres;
        require(gdia::descQueryIds({}, qres) &&
                std::find(qres.ids.begin(), qres.ids.end(), 2u) != qres.ids.end(),
                "C02: 旧快照重建结束后第 2 件增量仍在索引中");
        gdia::storeShutdown();
    }

    // C03：已有旧描述行时，单件增量写入不得把全库 data_stamp 提前覆盖成新指纹
    {
        const std::string dir = root + "\\c03";
        createDir(dir);
        require(openStore(dir, false, rows), "C03: 新建库");
        auto g1 = item("records/items/test/c03.dbr", 1201);
        g1.lines = {{3, "old_text"}};
        require(gdia::storeAppend(g1) == 1 && gdia::descUpsert(g1, "old_stamp"), "C03: 写入旧指纹首件");
        auto g2 = item("records/items/test/c03.dbr", 1202);
        g2.lines = {{3, "new_text"}};
        require(gdia::storeAppend(g2) == 2 && gdia::descUpsert(g2, "new_stamp"), "C03: 新指纹增量写入第二件");
        gdia::storeShutdown();
        require(openStore(dir, false, rows) && rows.size() == 2, "C03: 重开 2 件");
        std::string stamp;
        gdia::descFill(rows, stamp);
        require(stamp == "old_stamp", "C03: 全库指纹仍保留 old_stamp，不误消旧装备刷新提示");
        gdia::storeShutdown();
    }

    puts("2026-12-27 审查缺陷回归（S01-S10、C01-C03）全部通过");
}

void testUxAndPureGdibRegressions20261230(const std::string& base) {
    createDir(base);

    // U1：纯 GDIB 用户在 Steam 云模式下绝不受旧版 GDIA 迁移/保护逻辑误伤
    {
        const std::string dir = base + "\\u1-pure-gdib-steam";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;

        // 1a: 纯 GDIB 首次开启 Steam，旧云键为空且旧云键读取瞬时失败也不得阻断或告警
        failReadKeys.insert(gdia::steam_cloud::kLegacyMainFile);
        require(openStore(dir, true, items) && gdia::storeWritable() && !gdia::storeLegacyGuardInfo().active &&
                    gdia::storeBlockReason() == nullptr,
                "U1a: 纯 GDIB 用户旧云键瞬时读失败不误阻断也不报 LegacyGuard");
        auto it1 = item("records/items/test/u1_item.dbr", 77);
        require(gdia::storeAppend(it1) == 1 && gdia::storeCheckpointNow(), "U1a: 纯 GDIB 正常写入并合并");
        failReadKeys.clear();

        // 1b: 重开时即使旧云键为同账号不同 targetVaultId 的真实 GDIBTOMB，也不应误触发告警且不产生多余写操作
        const auto savedMain = steamFile;
        const auto savedWal = steamWalFile;
        const uint64_t vault1 = gdia::storeVaultId();
        gdia::storeShutdown();
        clearAllSteamCloudKeys();
        const std::string dirOther = base + "\\u1-pure-gdib-other-vault";
        createDir(dirOther);
        require(openStore(dirOther, true, items) && gdia::storeAppend(it1) == 1 && gdia::storeVaultId() != vault1 &&
                    steamLegacyMain.size() == 128 && memcmp(steamLegacyMain.data() + 16, "GDIBTOMB", 8) == 0,
                "U1b: 用另一份同账号新库生成不同 targetVaultId 的真实 GDIBTOMB");
        const auto otherTomb = steamLegacyMain;
        gdia::storeShutdown();

        clearAllSteamCloudKeys();
        steamFile = savedMain;
        steamWalFile = savedWal;
        steamLegacyMain = otherTomb;
        const int writesBeforeU1b = writes;
        require(openStore(dir, true, items) && gdia::storeWritable() && !gdia::storeLegacyGuardInfo().active &&
                    writes == writesBeforeU1b,
                "U1b: 同账号不同 targetVaultId 的旧墓碑静默兼容，不写云键也不向纯 GDIB 用户弹窗告警");
        gdia::storeShutdown();
    }

    // U2：旧版或损坏的 return.pending（无论单独存在还是与 WAL 冲突并存）均完全无视，绝不阻断也不生成未决取回弹窗
    {
        const std::string dir = base + "\\u2-legacy-pending-ignored";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "U2: 初始化本地库");
        auto it = item("records/items/test/u2_item.dbr", 88);
        require(gdia::storeAppend(it) == 1 && gdia::storeCheckpointNow(), "U2: 写入测试装备");
        gdia::storeShutdown();

        // 2a: 单独残留损坏的 return.pending → 完全无视，正常可写
        writeRawFile(dir + "\\return.pending", {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02});
        require(openStore(dir, false, items) && gdia::storeWritable() && !gdia::storeConflictReport().active &&
                    items.size() == 1,
                "U2a: 损坏的旧版 return.pending 完全无视，库正常可写");
        gdia::storeShutdown();

        // 2b: 损坏的 return.pending 与 WAL 冲突并存 → 仅按 WAL 冲突处理，直接允许 AdoptA 解锁
        const auto mainA = fileBytes(dir + "\\items.gsv");
        require(openStore(dir, false, items), "U2b: 重开本地库以构造分叉 WAL");
        auto it2 = item("records/items/test/u2_wal.dbr", 89);
        require(gdia::storeAppend(it2) == 2 && gdia::storeCheckpointNow(), "U2b: 升代主档");
        auto it3 = item("records/items/test/u2_wal3.dbr", 90);
        require(gdia::storeAppend(it3) == 3, "U2b: 产生新版 WAL");
        const auto walNew = fileBytes(dir + "\\items.wal");
        gdia::storeShutdown();
        writeRawFile(dir + "\\items.gsv", mainA);
        writeRawFile(dir + "\\items.wal", walNew);
        writeRawFile(dir + "\\return.pending", {0x00, 0x11, 0x22});

        require(openStore(dir, false, items) && !gdia::storeWritable(), "U2b: 仅由 WAL 冲突进入只读");
        const auto rep2 = gdia::storeConflictReport();
        require(rep2.active && rep2.blocking && rep2.kind == gdia::StoreConflictKind::WalNewerThanMain &&
                    rep2.canAdoptA,
                "U2b: 直接暴露 WalNewerThanMain 冲突且不被遗留 return.pending 锁死");
        gdia::StoreResolveMeta meta{};
        std::vector<gdia::ItemRecord> resolved;
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, resolved, &meta) &&
                    gdia::storeWritable() && !gdia::storeConflictReport().active,
                "U2b: 直接采用存档 A 完成冲突处理");
        gdia::storeShutdown();
    }

    // U3：本地模式 WAL 读取失败（E309）不得把 canWaitForSync 设为 true
    {
        const std::string dir = base + "\\u3-local-wal-read-err";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "U3: 初始化本地库");
        auto it = item("records/items/test/u3_item.dbr", 91);
        require(gdia::storeAppend(it) == 1, "U3: 写入一条 WAL");
        gdia::storeShutdown();

        HANDLE lockWal = CreateFileA((dir + "\\items.wal").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(lockWal != INVALID_HANDLE_VALUE, "U3: 独占锁定本地 items.wal");
        require(openStore(dir, false, items) && !gdia::storeWritable(), "U3: WAL 读取受阻时进入只读");
        const auto rep = gdia::storeConflictReport();
        require(rep.active && rep.blocking && !rep.canWaitForSync &&
                    rep.title.find("[E309]") != std::string::npos,
                "U3: 本地模式 WAL 读失败带 [E309] 且绝不显示 Steam 同步等待按钮");
        CloseHandle(lockWal);
        gdia::storeShutdown();
    }

    // U4：冲突裁决半提交（新主档写入成功但重置 WAL 失败 → E312）必须回报 meta.mainCommitted=true 与最新库存
    {
        const std::string dir = base + "\\u4-half-commit-e312";
        createDir(dir);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "U4: 初始化 Steam 库");
        auto a = item("records/items/test/u4_a.dbr", 101);
        require(gdia::storeAppend(a) == 1 && gdia::storeCheckpointNow(), "U4: 提交 gen1");
        const auto mainGen1 = steamFile;
        auto b = item("records/items/test/u4_b.dbr", 102);
        require(gdia::storeAppend(b) == 2 && gdia::storeCheckpointNow(), "U4: 提交 gen2");
        auto c = item("records/items/test/u4_c.dbr", 103);
        require(gdia::storeAppend(c) == 3, "U4: 生成 gen2 WAL");
        const auto walGen2 = steamWalFile;

        // 构造 gen1 主档 + gen2 WAL 的半同步冲突，并让后续重设 WAL 失败
        steamFile = mainGen1;
        steamWalFile = walGen2;
        require(openStore(dir, true, items) && isWalConflictActive(), "U4: 进入 WAL 冲突");
        failWriteKeys.insert(gdia::steam_cloud::kWalFile);
        std::vector<gdia::ItemRecord> outItems;
        gdia::StoreResolveMeta meta{};
        const bool ok = gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, outItems, &meta);
        failWriteKeys.clear();
        const auto rep = gdia::storeConflictReport();
        require(!ok && meta.mainCommitted && outItems.size() == 1 && rep.active && rep.blocking &&
                    rep.title.find("[E312]") != std::string::npos,
                "U4: 主档已切但重置 WAL 失败时返回 mainCommitted=true、最新库存和 [E312] 报告");
        gdia::storeShutdown();
    }

    // U5：descRebuild(keepUnrefreshed=true) 保留健康属性行与有效 data_stamp，并正确填写 DescRebuildInfo
    {
        const std::string dir = base + "\\u5-desc-repair-preserve";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "U5: 初始化本地库");
        auto i1 = item("records/items/test/u5_one.dbr", 201);
        i1.name = "测试火剑";
        i1.level = 94;
        i1.lines = {{7, "测试火剑"}, {0, "+120% 火焰伤害"}};
        auto i2 = item("records/items/test/u5_two.dbr", 202);
        i2.name = "测试冰盾";
        i2.level = 94;
        i2.lines = {{6, "测试冰盾"}, {0, "+80% 冰冷抗性"}};
        require(gdia::storeAppend(i1) == 1 && gdia::storeAppend(i2) == 2, "U5: 写入 2 件装备");

        gdia::ItemList fullList = {std::make_shared<const gdia::ItemRecord>(i1),
                                   std::make_shared<const gdia::ItemRecord>(i2)};
        gdia::DescRebuildInfo initInfo;
        require(gdia::descRebuild(fullList, "stamp_healthy_v1", false, &initInfo) &&
                    initInfo.allDetailsPresent && initInfo.effectiveStamp == "stamp_healthy_v1",
                "U5: 写入完整描述缓存与健康指纹");

        // 模拟内存仅含轻量元数据（lines 为空）时触发索引修复（keepUnrefreshed=true）
        auto light1 = i1; light1.lines.clear();
        auto light2 = i2; light2.lines.clear();
        gdia::ItemList lightList = {std::make_shared<const gdia::ItemRecord>(light1),
                                    std::make_shared<const gdia::ItemRecord>(light2)};
        gdia::DescRebuildInfo repairInfo;
        require(gdia::descRebuild(lightList, "", true, &repairInfo) &&
                    repairInfo.allDetailsPresent && repairInfo.effectiveStamp == "stamp_healthy_v1",
                "U5: keepUnrefreshed=true 完整保留旧属性并保留有效 data_stamp");
        std::vector<gdia::TextLine> loadedLines;
        require(gdia::descLoadLines(1, loadedLines) && loadedLines.size() == 2 &&
                    loadedLines[1].text == "+120% 火焰伤害",
                "U5: 修复索引后既有装备的完整属性行未丢失");

        // 再新增第 3 件缺属性的装备 → allDetailsPresent=false 且不伪造 stamp
        auto i3 = item("records/items/test/u5_three.dbr", 203);
        require(gdia::storeAppend(i3) == 3, "U5: 写入第 3 件无描述装备");
        lightList.push_back(std::make_shared<const gdia::ItemRecord>(i3));
        gdia::DescRebuildInfo partialInfo;
        require(gdia::descRebuild(lightList, "", true, &partialInfo) &&
                    !partialInfo.allDetailsPresent && partialInfo.effectiveStamp.empty(),
                "U5: 存在缺失详情的装备时 allDetailsPresent=false 且不保留旧全库 stamp");
        loadedLines.clear();
        require(gdia::descLoadLines(1, loadedLines) && loadedLines.size() == 2,
                "U5: 部分缺失时健康装备的属性行依然完整保留");
        gdia::storeShutdown();
    }

    // U6（Fix #1）：Steam 副本切换时 items.desc.db 被外部独占锁定，绝不锁死 Steam 装备库
    auto lockExclusive = [](const std::string& path) -> HANDLE {
        return CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    {
        const std::string dir = base + "\\u6-desc-lock-no-ro";
        const std::string peer = base + "\\u6-peer";
        createDir(dir);
        createDir(peer);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "U6: 初始化库");
        auto a = item("records/items/test/u6_a.dbr", 601);
        require(gdia::storeAppend(a) == 1 && gdia::storeCheckpointNow(), "U6: 提交 v1");
        const std::string accDir = gdia::storePath().substr(0, gdia::storePath().find_last_of("\\/"));
        gdia::storeShutdown();

        // 另一台电脑推进到新版本
        require(openStore(peer, true, items), "U6: 另一台电脑打开");
        auto b = item("records/items/test/u6_b.dbr", 602);
        require(gdia::storeAppend(b) == 2 && gdia::storeCheckpointNow(), "U6: 提交 v2");
        gdia::storeShutdown();

        const std::string descDb = accDir + "\\items.desc.db";
        writeRawFile(descDb, {'l', 'o', 'c', 'k'});
        HANDLE descLock = lockExclusive(descDb);
        require(descLock != INVALID_HANDLE_VALUE, "U6: 独占锁定 items.desc.db");
        require(openStore(dir, true, items) && items.size() == 2 && gdia::storeWritable(),
                "U6: items.desc.db 被占用时 Steam 装备库仍保持可写，不锁只读");
        CloseHandle(descLock);
        gdia::storeShutdown();
    }

    // U7（Fix #2a）：本机 Steam 镜像 items.wal 异常为 0 字节时，版本切换不触发永久 E311 零按钮死锁
    {
        const std::string dir = base + "\\u7-zero-mirror-wal";
        const std::string peer = base + "\\u7-peer";
        createDir(dir);
        createDir(peer);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "U7: 初始化库");
        auto a = item("records/items/test/u7_a.dbr", 701);
        require(gdia::storeAppend(a) == 1 && gdia::storeCheckpointNow(), "U7: 提交公共基线");
        const auto commonMain = steamFile, commonWal = steamWalFile;
        auto b = item("records/items/test/u7_b.dbr", 702);
        require(gdia::storeAppend(b) == 2 && gdia::storeCheckpointNow(), "U7: 本机推进 gen2");
        const std::string accDir = gdia::storePath().substr(0, gdia::storePath().find_last_of("\\/"));
        gdia::storeShutdown();

        // 另一台电脑基于公共基线推进不同分支
        steamFile = commonMain;
        steamWalFile = commonWal;
        require(openStore(peer, true, items), "U7: 另一台电脑打开");
        auto c = item("records/items/test/u7_c.dbr", 703);
        require(gdia::storeAppend(c) == 2 && gdia::storeCheckpointNow(), "U7: 另一台电脑推进不同分支");
        gdia::storeShutdown();

        // 模拟断电导致本机镜像 items.wal 变成 0 字节
        writeRawFile(accDir + "\\items.wal", {});
        require(openStore(dir, true, items) && items.size() == 2 && gdia::storeWritable(),
                "U7: 0 字节本机镜像 WAL 不阻断健康 Steam 存档且保持可写");
        const auto rep = gdia::storeConflictReport();
        require(rep.active && !rep.blocking && rep.kind == gdia::StoreConflictKind::VersionSwitched &&
                    rep.sideB.damagedFrames > 0 && !rep.canAdoptB && !rep.canMergeUniqueAdds,
                "U7: 0 字节镜像 WAL 仅以非阻塞 VersionSwitched 展示且标记 B 侧不可恢复");
        gdia::storeShutdown();
    }

    // U8（Fix #2b）：history 目录受阻（E311）与本机 WAL 被占用（E337）均允许解除后点「采用存档 A」直接解锁
    {
        // 8a: history 被占用 → E311 → 解除占用后点 AdoptA 立刻归档并解锁
        const std::string dir = base + "\\u8a-history-e311";
        const std::string peer = base + "\\u8a-peer";
        createDir(dir);
        createDir(peer);
        clearAllSteamCloudKeys();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, true, items), "U8a: 初始化库");
        auto a = item("records/items/test/u8a_a.dbr", 801);
        require(gdia::storeAppend(a) == 1 && gdia::storeCheckpointNow(), "U8a: gen1");
        const auto commonMain = steamFile, commonWal = steamWalFile;
        auto b = item("records/items/test/u8a_b.dbr", 802);
        require(gdia::storeAppend(b) == 2 && gdia::storeCheckpointNow(), "U8a: 本机 gen2");
        const std::string accDir = gdia::storePath().substr(0, gdia::storePath().find_last_of("\\/"));
        gdia::storeShutdown();

        steamFile = commonMain;
        steamWalFile = commonWal;
        require(openStore(peer, true, items), "U8a: 另一台电脑");
        auto c = item("records/items/test/u8a_c.dbr", 803);
        require(gdia::storeAppend(c) == 2 && gdia::storeCheckpointNow(), "U8a: 另一台电脑 gen2");
        gdia::storeShutdown();

        const std::string histBlocker = accDir + "\\history";
        writeRawFile(histBlocker, {1});
        require(openStore(dir, true, items) && !gdia::storeWritable(), "U8a: history 受阻时进入只读保护");
        const auto rep = gdia::storeConflictReport();
        require(rep.active && rep.blocking && rep.title.find("[E311]") != std::string::npos && rep.canAdoptA,
                "U8a: history 受阻报 [E311] 且允许点「采用存档 A」重试");
        gdia::StoreResolveMeta failMeta{};
        std::vector<gdia::ItemRecord> outItems;
        require(!gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, outItems, &failMeta) &&
                    failMeta.errorMessage.find("[E328]") != std::string::npos && !gdia::storeWritable(),
                "U8a: 未解除占用前点 AdoptA 返回 [E328] 且保护原备份");
        require(DeleteFileA(histBlocker.c_str()), "U8a: 解除 history 占用");
        gdia::StoreResolveMeta okMeta{};
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, outItems, &okMeta) &&
                    gdia::storeWritable() && !gdia::storeListHistory().empty(),
                "U8a: 解除占用后点 AdoptA 补归档并立刻恢复可写");
        gdia::storeShutdown();

        // 8b: 本机镜像 WAL 被占用 → E337 → 解锁后点 AdoptA 立刻归档并解锁
        const std::string dirB = base + "\\u8b-wal-lock-e337";
        const std::string peerB = base + "\\u8b-peer";
        createDir(dirB);
        createDir(peerB);
        clearAllSteamCloudKeys();
        require(openStore(dirB, true, items), "U8b: 初始化库");
        require(gdia::storeAppend(a) == 1 && gdia::storeCheckpointNow(), "U8b: gen1");
        const auto cMain2 = steamFile, cWal2 = steamWalFile;
        require(gdia::storeAppend(b) == 2 && gdia::storeCheckpointNow(), "U8b: 本机 gen2");
        const std::string accDirB = gdia::storePath().substr(0, gdia::storePath().find_last_of("\\/"));
        gdia::storeShutdown();

        steamFile = cMain2;
        steamWalFile = cWal2;
        require(openStore(peerB, true, items), "U8b: 另一台电脑");
        require(gdia::storeAppend(c) == 2 && gdia::storeCheckpointNow(), "U8b: 另一台电脑 gen2");
        gdia::storeShutdown();

        HANDLE walLock = lockExclusive(accDirB + "\\items.wal");
        require(walLock != INVALID_HANDLE_VALUE, "U8b: 独占锁定本机镜像 WAL");
        require(openStore(dirB, true, items) && !gdia::storeWritable(), "U8b: 镜像 WAL 不可读时只读保护");
        const auto repB = gdia::storeConflictReport();
        require(repB.active && repB.blocking && repB.title.find("[E337]") != std::string::npos && repB.canAdoptA,
                "U8b: 镜像 WAL 不可读精准报 [E337] 且开放重试按钮");
        failMeta = {};
        require(!gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, outItems, &failMeta) &&
                    failMeta.errorMessage.find("[E336]") != std::string::npos,
                "U8b: 仍被占用时重试精准报 [E336]");
        CloseHandle(walLock);
        okMeta = {};
        require(gdia::storeResolveConflict(gdia::StoreConflictAction::AdoptA, outItems, &okMeta) &&
                    gdia::storeWritable() && !gdia::storeListHistory().empty(),
                "U8b: 解除镜像 WAL 占用后点 AdoptA 立刻解锁");
        gdia::storeShutdown();
    }

    // U9（Fix #4）：descFill 路径 1 遇到只读 items.desc.db 就地同步失败时自动回退路径 3 重建并清只读
    {
        const std::string dir = base + "\\u9-desc-readonly-fallback";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "U9: 初始化本地库");
        auto i1 = item("records/items/test/u9_one.dbr", 901);
        i1.name = "测试只读回退剑";
        i1.level = 94;
        i1.lines = {{7, "测试只读回退剑"}, {0, "+100% 物理伤害"}};
        require(gdia::storeAppend(i1) == 1, "U9: 写入第 1 件");
        gdia::ItemList list1 = {std::make_shared<const gdia::ItemRecord>(i1)};
        require(gdia::descRebuild(list1, "u9_stamp", false), "U9: 写入完整描述缓存");
        // 追加第 2 件但不更新 desc.db，使重启时路径 1 必须写盘补齐缺失行
        auto i2 = item("records/items/test/u9_two.dbr", 902);
        require(gdia::storeAppend(i2) == 2, "U9: 写入第 2 件（缺描述）");
        const std::string descDb = gdia::descPath();
        gdia::storeShutdown();

        require(SetFileAttributesA(descDb.c_str(), FILE_ATTRIBUTE_READONLY) != 0, "U9: 将 items.desc.db 设为只读");
        require(openStore(dir, false, items) && items.size() == 2, "U9: 重新加载主档");
        std::string loadedStamp;
        gdia::descFill(items, loadedStamp);
        gdia::DescQueryParams qp;
        gdia::DescQueryIdsResult qr;
        require(gdia::descQueryIds(qp, qr) && qr.ok && qr.ids.size() == 2,
                "U9: 只读 items.desc.db 触发路径 1 回退路径 3 重建后查询正常返回全部 2 件");
        std::vector<gdia::TextLine> lines1;
        require(gdia::descLoadLines(1, lines1) && lines1.size() == 2 && lines1[1].text == "+100% 物理伤害",
                "U9: 路径 1 回退重建后既有装备的健康属性行完整保留");
        gdia::storeShutdown();
    }

    // U10（Fix #5）：library.lock 误带 FILE_ATTRIBUTE_READONLY 时自动清只读并正常可写，不误报 E206/E207
    {
        const std::string dirLocal = base + "\\u10-lock-ro-local";
        createDir(dirLocal);
        writeRawFile(dirLocal + "\\library.lock", {});
        require(SetFileAttributesA((dirLocal + "\\library.lock").c_str(), FILE_ATTRIBUTE_READONLY) != 0,
                "U10: 设置本地 library.lock 为只读");
        std::vector<gdia::ItemRecord> items;
        require(openStore(dirLocal, false, items) && gdia::storeWritable(),
                "U10: 本地只读 library.lock 自动恢复并可写");
        gdia::storeShutdown();

        const std::string dirSteam = base + "\\u10-lock-ro-steam";
        createDir(dirSteam);
        clearAllSteamCloudKeys();
        require(openStore(dirSteam, true, items) && gdia::storeWritable(), "U10: 首次建立 Steam 目录");
        const std::string steamLock =
            gdia::storePath().substr(0, gdia::storePath().find_last_of("\\/")) + "\\library.lock";
        gdia::storeShutdown();
        require(SetFileAttributesA(steamLock.c_str(), FILE_ATTRIBUTE_READONLY) != 0,
                "U10: 设置 Steam library.lock 为只读");
        require(openStore(dirSteam, true, items) && gdia::storeWritable(),
                "U10: Steam 只读 library.lock 自动恢复并可写");

        // U11：Steam 客户端关闭云同步且存在本机镜像时，storeBlockReason 精准返回 [E220]
        auto s1 = item("records/items/test/u11_s1.dbr", 1101);
        require(gdia::storeAppend(s1) == 1 && gdia::storeCheckpointNow(), "U11: 写入并生成本机镜像");
        gdia::storeShutdown();
        steamStatus = Status::Disabled;
        require(openStore(dirSteam, true, items) && !gdia::storeWritable() &&
                    gdia::storeBlockReason() != nullptr &&
                    std::string(gdia::storeBlockReason()).find("[E220]") != std::string::npos,
                "U11: Steam 客户端关闭云同步只读展示时精准返回 [E220]");
        steamStatus = Status::Ready;
        gdia::storeShutdown();
    }

    puts("2026-12-30 纯 GDIB 隔离、遗留 return.pending 忽略、E312 半提交、保留属性索引修复与五项辅助锁死回归全部通过");
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "--interop") == 0) return runInteropCli(argc, argv);
    const bool edge = argc >= 3 && strcmp(argv[2], "--edge") == 0;
    require(argc == 2 || (edge && argc <= 4), "需要指定测试产物目录，可追加 --edge [用例编号]");
    const std::string root = std::string(argv[1]) + "\\steam-store-" +
                             std::to_string(GetCurrentProcessId()) + "-" +
                             std::to_string(GetTickCount64());
    createDir(root);
    if (edge) return runEdgeCases(root, argc == 4 ? argv[3] : nullptr);
    const auto legacyPath = root + "\\items.gsv";
    std::vector<gdia::ItemRecord> items;

    require(openStore(root, false, items) && connects == 0, "游戏关闭云存档时跳过 Steam");
    auto legacy = item("records/items/test/legacy.dbr");
    require(gdia::storeAppend(legacy) == 1 && gdia::storeCheckpointNow(), "本地库入库并落 GSV2 主库");

    require(openStore(root, true, items) && gdia::storeUsesSteam() && gdia::storeWritable(),
            "云库首次打开");
    const auto legacyBytes = fileBytes(legacyPath);
    const auto backupPath = gdia::storePath();
    const auto migratedCloudMain = steamFile;
    require(mainWrites == 1 && !migratedCloudMain.empty() && fileBytes(backupPath) == migratedCloudMain &&
                items.size() == 1 && items[0].baseRecord == legacy.baseRecord &&
                steamLegacyMain.size() == 128 && memcmp(steamLegacyMain.data() + 16, "GDIBTOMB", 8) == 0,
            "无 Steam 文件时迁移旧本地库并保留本地原件，同时锁定旧云键");

    auto captured = item("records/items/test/ground-pickup.dbr", 1234);
    captured.cloudId = "pickup:{01234567-89AB-CDEF-0123-456789ABCDEF}";
    captured.hardcore = true;
    captured.materiaRecord = "records/items/test/component.dbr";
    writeFails = true;
    require(gdia::storeAppend(captured) == 0 && steamFile == migratedCloudMain &&
                fileBytes(backupPath) == migratedCloudMain,
            "Steam 入库失败保留已接受的 Steam 库");
    writeFails = false;
    require(gdia::storeAppend(captured) == 2, "直存入库到 WAL 后 ID 连续");
    const auto withCaptureMain = steamFile;
    const auto withCaptureWal = steamWalFile;
    require(openStore(root, true, items) && items.size() == 2 &&
                items[1].cloudId == captured.cloudId && items[1].hardcore &&
                items[1].seed == captured.seed && items[1].materiaRecord == captured.materiaRecord &&
                steamFile == withCaptureMain && steamWalFile == withCaptureWal,
            "正式入库（WAL）后重启完整保留字段且不改动 Steam 库");

    steamEnabled = false;
    bool cloudDisabledFlag = false;
    require(!gdia::storeCanRemove(captured.id, &cloudDisabledFlag) && cloudDisabledFlag && gdia::storeWritable(),
            "Steam 云同步中途关闭时只读前置校验拒绝取回，且不改动存档与可写状态");
    steamEnabled = true;
    cloudDisabledFlag = true;
    require(gdia::storeCanRemove(captured.id, &cloudDisabledFlag) && !cloudDisabledFlag && gdia::storeWritable(),
            "Steam 云开启时前置校验通过且不写 return.pending");
    writeFails = true;
    require(!gdia::storeRemove(captured.id) && steamWalFile == withCaptureWal && gdia::storeWritable(),
            "取回提交失败时保留原库，不锁定磁盘凭据");
    writeFails = false;
    require(gdia::storeRemove(captured.id), "同一会话重试移除成功");
    require(gdia::storeWritable() && gdia::storeLoadAll(items) == 1 && items[0].id == legacy.id,
            "移除后重载只剩剩余装备");

    auto extraItem = item("records/items/test/interrupted.dbr");
    require(gdia::storeAppend(extraItem) == 3, "追加第 3 件测试装备");
    const int writesBeforeRestart = writes;
    require(openStore(root, true, items) && items.size() == 2 && gdia::storeWritable() &&
                writes == writesBeforeRestart,
            "正常重启保留 2 件且零额外写操作");

    const auto peerRoot = root + "\\peer";
    createDir(peerRoot);
    require(openStore(peerRoot, false, items), "准备 Steam 冲突解决后选中的另一份库");
    auto peer = item("records/items/test/peer.dbr");
    require(gdia::storeAppend(peer) == 1 && gdia::storeAppend(peer) == 2 && gdia::storeAppend(peer) == 3 &&
                gdia::storeCheckpointNow(),
            "构造同 ID 不同装备的另一份主库");
    const auto selected = fileBytes(gdia::storePath());
    steamFile = selected;
    steamWalFile.clear();

    const std::string accountDir = root + "\\steam\\" + std::to_string(steamAccount);
    const auto oldDesc = accountDir + "\\items.desc.db";
    { std::ofstream(oldDesc) << "stale"; }
    require(openStore(root, true, items) && gdia::storeWritable() && items.size() == 3 &&
                items[2].baseRecord == peer.baseRecord && writes == writesBeforeRestart &&
                fileBytes(backupPath) == selected && fileBytes(legacyPath) == legacyBytes,
            "切换分支后直接对齐 Steam 已选副本并可写，不产生多余云写");
    require(!exists(oldDesc), "Steam 副本不同后清理过期描述缓存");

    // 陌生快照损坏且无同快照本机健康备份 → 只读抢救，不覆盖本机备份也不自动提交
    auto foreignDamaged = selected;
    foreignDamaged[20] ^= 0xFF;   // 改变 vaultId，使其不属于当前本机快照
    foreignDamaged[60] ^= 0xFF;   // 同时破坏 Header CRC
    foreignDamaged[foreignDamaged.size() - 4] ^= 0xFF;   // 破坏 Footer CRC
    steamFile = foreignDamaged;
    require(openStore(root, true, items) && !gdia::storeWritable() && isRescueActive() &&
                writes == writesBeforeRestart && fileBytes(backupPath) == selected,
            "无匹配健康备份的损坏 Steam 副本进入只读抢救，不覆盖本地备份");

    steamFile.clear();
    require(!openStore(root, true, items) && !gdia::storeWritable() && writes == writesBeforeRestart &&
                fileBytes(backupPath) == selected,
            "Steam 文件丢失时保留备份，不重新导入旧库");
    steamWalFile = {1, 2, 3};
    require(!openStore(root, true, items) && !gdia::storeWritable() && writes == writesBeforeRestart,
            "存在 Steam WAL 但缺少主库时暂停装备操作");
    steamWalFile.clear();
    readFails = true;
    require(!openStore(root, true, items) && !gdia::storeWritable() && writes == writesBeforeRestart,
            "Steam 读取失败时暂停装备操作");
    readFails = false;

    ++steamAccount;
    clearAllSteamCloudKeys();
    require(openStore(root, true, items) && gdia::storeWritable() && items.empty() &&
                writes == writesBeforeRestart,
            "另一个 Steam 账号不会导入已归属首个账号的旧库");
    steamStatus = Status::Disabled;
    require(openStore(root, true, items) && !gdia::storeUsesSteam() &&
                items.size() == 1 && items[0].baseRecord == legacy.baseRecord,
            "Steam 客户端关闭云存档且没有云库历史时使用本地库");
    --steamAccount;
    steamFile = selected;
    steamWalFile.clear();
    require(openStore(root, true, items) && gdia::storeUsesSteam() && !gdia::storeWritable() &&
                !gdia::storeRemove(3) && items.size() == 3 && writes == writesBeforeRestart,
            "Steam 客户端关闭云存档时保留既有云库为只读，避免回退到旧库");
    steamStatus = Status::Unavailable;
    require(!openStore(root, true, items) && !gdia::storeWritable() && writes == writesBeforeRestart,
            "Steam 接口无法访问时不切换到可写本地库");
    steamStatus = Status::Ready;

    quiet = true;
    clearAllSteamCloudKeys();
    testIagdInbox(root + "\\iagd-local", false);
    clearAllSteamCloudKeys();
    testIagdInbox(root + "\\iagd-steam", true);
    clearAllSteamCloudKeys();
    testStoreChurn(root + "\\churn-local", false);
    clearAllSteamCloudKeys();
    testStoreChurn(root + "\\churn-steam", true);
    clearAllSteamCloudKeys();
    testWalThresholds(root + "\\wal-thresh-local", false);
    clearAllSteamCloudKeys();
    testWalThresholds(root + "\\wal-thresh-steam", true);
    clearAllSteamCloudKeys();
    testWalCorruptionAndCrash(root + "\\wal-corrupt-local", false);
    clearAllSteamCloudKeys();
    testWalCorruptionAndCrash(root + "\\wal-corrupt-steam", true);
    clearAllSteamCloudKeys();
    testGsv2FidelityAndDesignReviewFixes(root + "\\gsv2-fidelity");
    clearAllSteamCloudKeys();
    testGsv2CorruptionAndRescue(root + "\\gsv2-corrupt");
    clearAllSteamCloudKeys();
    testV1AutoUpgradeAndOneWay(root + "\\v1-upgrade-local", false);
    clearAllSteamCloudKeys();
    testV1AutoUpgradeAndOneWay(root + "\\v1-upgrade-steam", true);
    clearAllSteamCloudKeys();
    testFutureVersionGuard(root + "\\future-local", false);
    clearAllSteamCloudKeys();
    testFutureVersionGuard(root + "\\future-steam", true);
    clearAllSteamCloudKeys();
    testGdibRebrandAndMigration(root + "\\gdib-migration");
    clearAllSteamCloudKeys();
    testCheckpointContinue(root + "\\continue-after-reset");
    testPureMemoryReturnAndLegacyPendingIgnored(root + "\\return-local");
    testUnifiedConflictAndHistory(root + "\\unified-conflict");
    clearAllSteamCloudKeys();
    testReviewRegressions20261218(root + "\\review-regressions-20261218");
    clearAllSteamCloudKeys();
    testUnicodeAndBatchRegressions20261219(root + "\\unicode-batch-20261219");
    testDuplicateMerge(root + "\\dup-merge");
    testMirrorIntegrity(root + "\\mirror-integrity", false);
    testMirrorIntegrity(root + "\\history-integrity", true);
    testDescriptionIdentity(root + "\\desc-identity");
    puts("S01-S04 和 D01 存档复审回归通过");
    clearAllSteamCloudKeys();
    testReviewRegressions20261227(root + "\\review-20261227");
    clearAllSteamCloudKeys();
    testUxAndPureGdibRegressions20261230(root + "\\ux-pure-gdib-20261230");
    require(batchDepth == 0 && unmatchedEndBatch == 0, "Steam 批处理嵌套必须成对关闭");
    puts("GSV2 主库、WAL v2、v1 自动升级、高版本拦截与 GDIA→GDIB 迁移离线测试全部通过");
    return 0;
}
