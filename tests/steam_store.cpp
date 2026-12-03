#include "core/store_port.h"
#include "platform/steam_cloud.h"
#include "platform/store_control.h"

#include <windows.h>
#include <sqlite3.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>

namespace {

using gdia::steam_cloud::Status;
Status steamStatus = Status::Ready;
uint64_t steamAccount = 100000001ULL;
int connects = 0;
int writes = 0;
int mainWrites = 0;
int walWrites = 0;
int batchDepth = 0;
bool readFails = false;
bool readWalFails = false;
bool writeFails = false;
bool writeMainFails = false;
bool writeWalFails = false;
bool failWalResetOnce = false;
bool shrinkFails = false;
bool steamEnabled = true;
bool quiet = false;
std::vector<uint8_t> steamFile;
std::vector<uint8_t> steamWalFile;

void require(bool condition, const char* message) {
    if (condition) return;
    fprintf(stderr, "Steam/WAL 装备库测试失败：%s\n", message);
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

gdia::ItemRecord item(const char* record, uint32_t seed = 100) {
    gdia::ItemRecord r;
    r.baseRecord = record;
    r.seed = seed;
    r.stackSize = 1;
    return r;
}

bool openStore(const std::string& root, bool gameCloud, std::vector<gdia::ItemRecord>& items) {
    const auto dir = gdia::prepareStore(root, gameCloud);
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

size_t findRecordOffset(const std::vector<uint8_t>& wal, int targetIndex) {
    int seen = 0;
    for (size_t i = 64; i + 8 <= wal.size(); ++i) {
        if (memcmp(wal.data() + i, "GDIAWR01", 8) == 0) {
            if (seen == targetIndex) return i;
            ++seen;
        }
    }
    require(false, "未找到预期 WAL 记录偏移");
    return 0;
}

void testStoreChurn(const std::string& root, bool cloud) {
    constexpr size_t header = 64;
    constexpr size_t slot = 2048;
    constexpr uint32_t cycles = 96;
    createDir(root);
    steamFile.clear();
    steamWalFile.clear();
    std::vector<gdia::ItemRecord> items;
    require(openStore(root, cloud, items) && items.empty(), "打开循环测试库");
    const auto store = gdia::storePath();
    const auto wal = gdia::walPath();
    const auto desc = gdia::descPath();
    const auto iconDir = store.substr(0, store.find_last_of('\\')) + "\\icons";
    createDir(iconDir);
    auto gear = item("records/items/test/keep.dbr", 1234);
    for (int i = 0; i < 12; ++i) gear.lines.push_back({0, std::string(512, 'a' + i)});
    for (uint32_t id = 1; id <= 36; ++id) {
        require(gdia::storeAppend(gear) == id && gdia::descUpsert(gear, "test"), "批量入库");
    }
    // 显式合并建立满载主库，验证主库压缩与空槽回收
    require(gdia::storeCheckpointNow() && gdia::storeWalRecordCount() == 0, "合并建立主库");
    const size_t peak = fileSize(store);
    const size_t descPeak = fileSize(desc);
    require(peak == header + 36 * slot, "主库包含 36 个槽位");

    const auto remove = [cloud](uint32_t id) {
        require(gdia::storeBeginReturn(id) && gdia::storeRemove(id) && gdia::descDelete(id), "测试取回");
        if (cloud) gdia::storeFinishReturn();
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
    require(!gdia::storeCheckpointNow(), "压缩合并受阻应失败并保留 WAL");
    require(fileSize(store) == peak && gdia::storeWritable(), "压缩失败仍保留可用装备库");
    if (cloud) shrinkFails = false;
    else CloseHandle(blocker);
    require(openStore(root, cloud, items) && items.size() == 18,
            "重启保留 18 件装备（先前取回仍生效）");
    require(gdia::storeCheckpointNow() && fileSize(store) == header + 18 * slot,
            "解除阻塞后合并压缩成功");

    for (uint32_t id = 19; id <= 34; ++id) remove(id);
    require(gdia::storeCheckpointNow() && fileSize(store) <= header + 3 * slot &&
                openStore(root, cloud, items) && items.size() == 2 && items[0].id == 35 &&
                items[1].id == 36 && items[1].seed == gear.seed && items[1].baseRecord == gear.baseRecord,
            "稀疏库压缩后能重启，保留装备字段和 ID");
    require(!cloud || (fileBytes(store) == steamFile && fileBytes(wal) == steamWalFile),
            "Steam 压缩后主库和 WAL 与本机备份一致");

    auto orphan = gear;
    orphan.id = 99999;
    require(gdia::descUpsert(orphan, "test") && descRows(desc) == 3, "模拟写入中断后的孤儿描述");
    const auto oldIcon = iconDir + "\\99999.icon";
    const auto liveIcon = iconDir + "\\00035.icon";
    { std::ofstream(oldIcon) << "orphan"; }
    { std::ofstream(liveIcon) << "live"; }
    blocker = CreateFileA(oldIcon.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    require(blocker != INVALID_HANDLE_VALUE, "模拟孤儿图标被占用");
    std::string stamp;
    require(openStore(root, cloud, items) && !gdia::iconCacheWritable(), "图标清理受阻时暂停写入");
    require(gdia::descFill(items, stamp) && descRows(desc) == 2, "重启回收孤儿描述");
    CloseHandle(blocker);

    require(gdia::storeAppend(gear) == 37 && gdia::descUpsert(gear, "test") &&
                gdia::iconCacheWritable() && !exists(oldIcon) && exists(liveIcon),
            "释放图标后重试清理，保留有效图标和 nextId");
    sqlite3* writer = nullptr;
    require(sqlite3_open_v2(desc.c_str(), &writer, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK &&
                sqlite3_exec(writer, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK,
            "模拟描述库写入占用");
    require(gdia::storeBeginReturn(gear.id) && gdia::storeRemove(gear.id) && !gdia::descDelete(gear.id),
            "取回成功后记录描述清理失败");
    gdia::storeFinishReturn();
    sqlite3_close(writer);

    for (uint32_t cycle = 0; cycle < cycles; ++cycle) {
        require(gdia::storeAppend(gear) == 38 + cycle && gdia::descUpsert(gear, "test"), "固定库存循环入库");
        if (!cycle) require(descRows(desc) == 3, "写入新描述前清掉上次失败留下的条目");
        remove(gear.id);
        require(fileSize(store) <= header + 3 * slot && fileSize(desc) <= descPeak / 2,
                "固定库存反复存取时文件大小有界");
    }
    printf("%s %u 次循环：装备库 %zu → %zu 字节，WAL %zu 字节，描述库 %zu → %zu 字节\n",
           cloud ? "Steam" : "本地", cycles, peak, fileSize(store), fileSize(wal), descPeak, fileSize(desc));
    if (cloud) {
        const auto beforeDeleteWal = steamWalFile;
        writeFails = true;
        require(!gdia::storeRemove(35) && steamWalFile == beforeDeleteWal && fileBytes(wal) == beforeDeleteWal &&
                    gdia::storeWritable() && gdia::storeInterruptedReturn() == 0,
                "直接删除提交失败时保留装备和 WAL 备份，仍可重试");
        writeFails = false;
        require(fileBytes(wal) == steamWalFile, "Steam WAL 增量备份在多轮存取后与云快照一致");

        // 模拟本机 WAL 备份丢失或被截断：下次写入自动回退全量备份并恢复一致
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
    require(fileSize(store) == header && gdia::storeWalRecordCount() == 0 && descRows(desc) == 0 &&
                openStore(root, cloud, items) && items.empty(),
            "全部取回后装备库缩回文件头并清空 WAL");
    const uint32_t expectedNextId = cloud ? (39 + cycles) : (38 + cycles);
    require(gdia::storeAppend(gear) == expectedNextId, "空库重启也不复用历史 ID");
}

void testWalThresholds(const std::string& root, bool cloud) {
    createDir(root);
    steamFile.clear();
    steamWalFile.clear();
    std::vector<gdia::ItemRecord> items;
    require(openStore(root, cloud, items) && items.empty(), "打开 WAL 阈值测试库");

    const int mainWritesAtStart = mainWrites;
    auto gear = item("records/items/test/wal_gear.dbr", 42);
    for (uint32_t i = 1; i <= 1000; ++i) {
        gear.seed = i;
        require(gdia::storeAppend(gear) == i, "连续写入 1000 条到 WAL");
    }
    require(gdia::storeWalRecordCount() == 1000 && gdia::storeNeedsCheckpoint(),
            "满 1000 条标记待合并（关仓触发）");
    if (cloud) {
        // 首次空库建立主库头写 1 次，之后 1000 条全部走 WAL，不重写主库
        require(mainWrites == mainWritesAtStart + 1, "1000 条入库期间未重复写主库");
        require(steamWalFile.size() < 400u * 1024u, "1000 条变长帧 WAL 体积紧凑（< 400 KB）");
    }
    require(gdia::storeCheckpointIfNeeded() && gdia::storeWalRecordCount() == 0 && !gdia::storeNeedsCheckpoint(),
            "模拟关仓空闲触发合并成功");
    require(openStore(root, cloud, items) && items.size() == 1000 && items[0].seed == 1 && items[999].seed == 1000,
            "合并后重启完整读回 1000 件");

    // 连续写满硬阈值 1200 条不调 CheckpointIfNeeded：第 1200 条应自动强制合并
    for (uint32_t i = 1; i <= 1200; ++i) {
        gear.seed = 10000 + i;
        require(gdia::storeAppend(gear) == 1000 + i, "连续写入 1200 条验证硬阈值");
    }
    require(gdia::storeWalRecordCount() == 0 && !gdia::storeNeedsCheckpoint(),
            "满 1200 条硬阈值自动强制合并");
    require(openStore(root, cloud, items) && items.size() == 2200 && items[2199].seed == 11200,
            "硬阈值合并后重启完整读回 2200 件");
    printf("%s WAL 阈值测试通过：1000 软触发 + 1200 硬触发（共 %zu 件）\n",
           cloud ? "Steam" : "本地", items.size());
}

void testWalCorruptionAndCrash(const std::string& root, bool cloud) {
    createDir(root);
    const auto loadWal = [cloud](const std::string& walPath) {
        return cloud ? steamWalFile : fileBytes(walPath);
    };

    // 1) 单条载荷损坏：只丢第 3 条，其余 1,2,4,5 全部保住并自动合并自愈
    {
        const std::string dir = root + "\\payload-corrupt";
        createDir(dir);
        steamFile.clear();
        steamWalFile.clear();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items), "打开载荷损坏测试库");
        for (uint32_t i = 1; i <= 5; ++i) {
            auto g = item("records/items/test/p.dbr", i);
            require(gdia::storeAppend(g) == i, "写入 5 条 WAL");
        }
        const auto walPath = gdia::walPath();
        auto walBytes = loadWal(walPath);
        const size_t rec3 = findRecordOffset(walBytes, 2);
        walBytes[rec3 + 32] ^= 0xFF;   // 翻转第 3 条载荷内 1 字节
        if (cloud) {
            steamWalFile = walBytes;
        } else {
            gdia::prepareStore(dir + "\\release", false);
            writeRawFile(walPath, walBytes);
        }
        require(openStore(dir, cloud, items) && items.size() == 4, "载荷损坏只丢 1 条（保住 4 条）");
        require(items[0].id == 1 && items[1].id == 2 && items[2].id == 4 && items[3].id == 5,
                "保住的 4 条 ID 精确对应 1,2,4,5");
        require(exists(walPath + ".corrupt") && gdia::storeWalRecordCount() == 0,
                "保留坏 WAL 副本并自动合并自愈");
        require(openStore(dir, cloud, items) && items.size() == 4, "自愈后重启稳定载入 4 条");
    }

    // 2) 单条帧头损坏（魔数+长度+头CRC 全破坏）：应重同步跳到第 3 条，只丢第 2 条
    {
        const std::string dir = root + "\\header-resync";
        createDir(dir);
        steamFile.clear();
        steamWalFile.clear();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items), "打开帧头损坏测试库");
        for (uint32_t i = 1; i <= 5; ++i) {
            auto g = item("records/items/test/h.dbr", i);
            require(gdia::storeAppend(g) == i, "写入 5 条 WAL");
        }
        const auto walPath = gdia::walPath();
        auto walBytes = loadWal(walPath);
        const size_t rec2 = findRecordOffset(walBytes, 1);
        memset(walBytes.data() + rec2, 0xAA, 20);   // 彻底破坏第 2 条帧头
        if (cloud) {
            steamWalFile = walBytes;
        } else {
            gdia::prepareStore(dir + "\\release", false);
            writeRawFile(walPath, walBytes);
        }
        require(openStore(dir, cloud, items) && items.size() == 4, "帧头损坏重同步只丢第 2 条");
        require(items[0].id == 1 && items[1].id == 3 && items[2].id == 4 && items[3].id == 5,
                "重同步保住 1,3,4,5");
        require(gdia::storeWalRecordCount() == 0, "重同步后自动合并自愈");
    }

    // 3) 尾部截断（写入撕裂）：丢弃截断的最后 1 条，保住前面完好记录
    {
        const std::string dir = root + "\\tail-trunc";
        createDir(dir);
        steamFile.clear();
        steamWalFile.clear();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items), "打开尾部截断测试库");
        for (uint32_t i = 1; i <= 3; ++i) {
            auto g = item("records/items/test/t.dbr", i);
            require(gdia::storeAppend(g) == i, "写入 3 条 WAL");
        }
        const auto walPath = gdia::walPath();
        auto walBytes = loadWal(walPath);
        walBytes.resize(walBytes.size() - 12);   // 截断最后一条
        if (cloud) {
            steamWalFile = walBytes;
        } else {
            gdia::prepareStore(dir + "\\release", false);
            writeRawFile(walPath, walBytes);
        }
        require(openStore(dir, cloud, items) && items.size() == 2 && items[0].id == 1 && items[1].id == 2,
                "尾部撕裂只丢最后一条，保住前两条");
    }

    // 4) WAL 64 字节文件头损坏：仍按同步标记救回新增有效记录且不复活已删旧件
    {
        const std::string dir = root + "\\wal-head-corrupt";
        createDir(dir);
        steamFile.clear();
        steamWalFile.clear();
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
            gdia::prepareStore(dir + "\\release", false);
            writeRawFile(walPath, walBytes);
        }
        require(openStore(dir, cloud, items) && items.size() == 5 && items[4].id == 5,
                "WAL 文件头损坏时仍可安全救回全部 3 条新记录");
        require(gdia::storeWalRecordCount() == 0 && gdia::storeWritable(), "救回后自愈并保持可写");
    }

    // 5) 合并崩溃模拟：Step 1 成功但 Step 2 失败（主库未变），以及 Step 2 成功但 Step 3 失败（主库已更新、WAL 未清）
    {
        const std::string dir = root + "\\cp-crash";
        createDir(dir);
        steamFile.clear();
        steamWalFile.clear();
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, cloud, items), "打开合并崩溃测试库");
        for (uint32_t i = 1; i <= 4; ++i) {
            auto g = item("records/items/test/cp.dbr", i);
            require(gdia::storeAppend(g) == i, "入库 4 件");
        }
        require(gdia::storeRemove(2), "WAL 内删掉第 2 件");
        const auto walPath = gdia::walPath();
        const auto storePath = gdia::storePath();

        // 5a: 模拟 Step 2 写主库失败（已有 OP_CHECKPOINT 标记，但主库还是旧的）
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

        // 5b: 模拟 Step 2 成功但 Step 3 清 WAL 失败（重启时主库已含结果，WAL 仍带 OP_CHECKPOINT）
        auto g5 = item("records/items/test/cp5.dbr", 55);
        require(gdia::storeAppend(g5) == 5, "再入库第 5 件");
        require(gdia::storeRemove(3), "再删掉第 3 件");
        if (cloud) {
            failWalResetOnce = true;
            require(gdia::storeCheckpointNow(), "Steam Step 2 成功 Step 3 失败");
            failWalResetOnce = false;
            require(steamWalFile.size() > 64, "确认 WAL 尚未清空");
        } else {
            // 先让 Step 1 写入带 OP_CHECKPOINT 的 WAL：利用锁定 main 得到含标记的 WAL，再放开完成主库合并后把旧 WAL 放回
            HANDLE b2 = CreateFileA(storePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(b2 != INVALID_HANDLE_VALUE, "锁定主库抓取带标记的 WAL");
            require(!gdia::storeCheckpointNow(), "写完 Step 1 标记后于 Step 2 中止");
            const auto walWithMark = fileBytes(walPath);
            CloseHandle(b2);
            require(gdia::storeCheckpointNow(), "正常完成 Step 2 主库提交");
            gdia::prepareStore(dir + "\\release", false);
            writeRawFile(walPath, walWithMark);   // 恢复 Step 2 后、Step 3 前的现场
        }
        require(openStore(dir, cloud, items) && items.size() == 3 &&
                    items[0].id == 1 && items[1].id == 4 && items[2].id == 5 &&
                    gdia::storeWalRecordCount() == 0 && gdia::storeWritable(),
                "Step 2→3 崩溃重启：识别 OP_CHECKPOINT 直接清理旧 WAL，零重复、零复活");
    }

    // 6) 主库与 WAL 分叉（无匹配检查点）：只读载入主库并保护本机备份，提供「抢救新增」和「放弃冲突 WAL」两种恢复路径
    {
        // 6a: 抢救新增（同时验证：去重主库已有同件、忽略针对主库的删除、忽略同 WAL 内先增后删）
        const std::string dir = root + "\\divergence-rescue";
        createDir(dir);
        steamFile.clear();
        steamWalFile.clear();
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

        // 在旧主库基础上构造一份分支 WAL：删掉 g1、新增 g3(会进主库)、新增 g4(仅分支有)、先增后删 g5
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

        // 模拟另一端把 g3 合并进了主库（主库变成 {g1, g2, g3}，与 branchWal 分叉）
        if (cloud) {
            steamFile = baseMain;
            steamWalFile.clear();
        } else {
            gdia::prepareStore(dir + "\\release", false);
            writeRawFile(storePath, baseMain);
            DeleteFileA(walPath.c_str());
        }
        require(openStore(dir, cloud, items) && items.size() == 2, "回到初始主库");
        require(gdia::storeAppend(g3) == 3 && gdia::storeCheckpointNow(), "另一端把 g3 合并进主库");
        const auto goodMainBackup = fileBytes(storePath);

        // 注入分叉：主库={g1,g2,g3} + branchWal(含删 g1、增 g3、增 g4、增删 g5)
        if (cloud) {
            steamWalFile = branchWal;
        } else {
            gdia::prepareStore(dir + "\\release", false);
            writeRawFile(walPath, branchWal);
        }
        require(openStore(dir, cloud, items) && items.size() == 3 && !gdia::storeWritable(),
                "主库与 WAL 分叉时应只读载入主库 3 件并锁定写入");
        require(!cloud || fileBytes(storePath) == goodMainBackup, "Steam 冲突时不覆盖本机主库备份");
        const auto conflict = gdia::storeWalConflict();
        require(conflict.active && conflict.addCount == 1 && conflict.removeCount == 1,
                "冲突摘要精确识别：去重 g3 和先增后删 g5 后可抢救新增 1 件(g4)，待忽略删除 1 条(g1)");

        // 模拟解决冲突期间 Steam 写失败：必须保持只读与冲突状态，不丢件
        std::vector<gdia::ItemRecord> rescued;
        if (cloud) {
            writeFails = true;
            require(!gdia::storeResolveWalConflict(true, rescued) && rescued.empty() &&
                        !gdia::storeWritable() && gdia::storeWalConflict().active,
                    "冲突抢救提交失败时回滚并维持只读");
            writeFails = false;
        }
        require(gdia::storeResolveWalConflict(true, rescued) && rescued.size() == 1 &&
                    rescued[0].seed == 104 && gdia::storeWritable() && !gdia::storeWalConflict().active,
                "选择抢救新增：成功并入 g4 并恢复可写");
        require(exists(storePath + ".conflict") && exists(walPath + ".conflict"),
                "解决冲突前已自动保留本机 .conflict 备份");
        require(openStore(dir, cloud, items) && items.size() == 4 && gdia::storeWritable(),
                "抢救解决后重启包含全部 4 件（g1 未被误删，g3 未重复，g4 已救回）且恢复正常可写");

        // 6b: 放弃冲突 WAL（仅保留主存档并重置 WAL）
        const std::string dir2 = root + "\\divergence-discard";
        createDir(dir2);
        steamFile.clear();
        steamWalFile.clear();
        require(openStore(dir2, cloud, items), "打开分叉放弃测试库");
        require(gdia::storeAppend(g1) == 1 && gdia::storeCheckpointNow(), "建立初始主库");
        require(gdia::storeAppend(g2) == 2, "写 WAL 记录 g2");
        const auto walPath2 = gdia::walPath();
        const auto storePath2 = gdia::storePath();
        const auto staleWal2 = loadWal(walPath2);
        require(gdia::storeCheckpointNow(), "把 g2 合并进主库");
        if (cloud) {
            steamWalFile = staleWal2;
        } else {
            gdia::prepareStore(dir2 + "\\release", false);
            writeRawFile(walPath2, staleWal2);
        }
        require(openStore(dir2, cloud, items) && items.size() == 2 && !gdia::storeWritable() &&
                    gdia::storeWalConflict().active,
                "再次触发分叉只读锁定");
        require(gdia::storeResolveWalConflict(false, rescued) && rescued.empty() &&
                    gdia::storeWritable() && !gdia::storeWalConflict().active,
                "选择仅保留主存档后立刻恢复可写");
        require(openStore(dir2, cloud, items) && items.size() == 2 && gdia::storeWritable(),
                "放弃冲突 WAL 后重启正常可读可写");
    }
    printf("%s WAL 损坏与崩溃恢复测试通过\n", cloud ? "Steam" : "本地");
}

void testMainStoreAuditFixes(const std::string& root) {
    createDir(root);
    constexpr size_t header = 64;
    constexpr size_t slot = 2048;

    // M1: 本地主库文件头损坏（但槽位完好）→ 恢复全部装备并修复写回有效文件头
    {
        const std::string dir = root + "\\main-bad-header";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "创建主库头测试库");
        auto g1 = item("records/items/test/m1.dbr", 11);
        auto g2 = item("records/items/test/m2.dbr", 22);
        require(gdia::storeAppend(g1) == 1 && gdia::storeAppend(g2) == 2 && gdia::storeCheckpointNow(),
                "落盘 2 件到主库");
        const auto path = gdia::storePath();
        gdia::prepareStore(dir + "\\release", false);
        auto raw = fileBytes(path);
        raw[0] = 'X';   // 破坏 magic，使文件头失效
        writeRawFile(path, raw);

        require(openStore(dir, false, items) && items.size() == 2 && items[0].seed == 11 && items[1].seed == 22,
                "主库头损坏时仍完整救回 2 件装备");
        const auto repaired = fileBytes(path);
        require(memcmp(repaired.data(), "GDIASV01", 8) == 0, "载入后已自动重写并刷盘有效文件头");
        require(openStore(dir, false, items) && items.size() == 2 && gdia::storeWritable(),
                "修复头后再次重启正常");
    }

    // M2 + M3 + M4: 主库单块损坏 + 垃圾槽状态 + 尾部未对齐残片 → 只丢损坏块、截断尾片、其余完整
    {
        const std::string dir = root + "\\main-slot-tail";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "创建主库槽位测试库");
        for (uint32_t i = 1; i <= 4; ++i) {
            auto g = item("records/items/test/ms.dbr", i);
            require(gdia::storeAppend(g) == i, "入库 4 件");
        }
        require(gdia::storeCheckpointNow(), "合并 4 件进主库");
        const auto path = gdia::storePath();
        gdia::prepareStore(dir + "\\release", false);
        auto raw = fileBytes(path);
        raw[header + 1 * slot + 20] ^= 0xFF;                 // 破坏槽 1（id=2）的载荷
        const uint32_t badState = 0xDEADBEEFu;
        memcpy(raw.data() + header + 2 * slot, &badState, 4); // 破坏槽 2（id=3）的 state
        raw.insert(raw.end(), 77, 0xCC);                      // 追加 77 字节未对齐尾片
        writeRawFile(path, raw);

        require(openStore(dir, false, items) && items.size() == 2 &&
                    items[0].id == 1 && items[1].id == 4,
                "主库槽 1/2 损坏时只丢损坏槽，保住 id=1 和 id=4");
        require(fileSize(path) == header + 4 * slot, "主库尾部未对齐残片已截断清理");
    }

    // M5: 主库过短（< 64 字节）+ 本地 0 字节 WAL → 重建空头且仍可写
    {
        const std::string dir = root + "\\main-short-zero-wal";
        createDir(dir);
        writeRawFile(dir + "\\items.gsv", std::vector<uint8_t>(20, 0x55));
        writeRawFile(dir + "\\items.wal", {});
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items) && items.empty() && gdia::storeWritable(),
                "过短主库和 0 字节 WAL 能安全自愈并保持可写");
        auto g = item("records/items/test/after.dbr", 99);
        require(gdia::storeAppend(g) == 1, "自愈后可正常入库");
    }

    // M6: 主库出现重复 ID 槽位 → 载入自动去重，不返回双份相同 ID
    {
        const std::string dir = root + "\\main-dup-id";
        createDir(dir);
        std::vector<gdia::ItemRecord> items;
        require(openStore(dir, false, items), "创建重复 ID 测试库");
        auto g1 = item("records/items/test/dup1.dbr", 10);
        auto g2 = item("records/items/test/dup2.dbr", 20);
        require(gdia::storeAppend(g1) == 1 && gdia::storeAppend(g2) == 2 && gdia::storeCheckpointNow(),
                "合并 2 件进主库");
        const auto path = gdia::storePath();
        gdia::prepareStore(dir + "\\release", false);
        auto raw = fileBytes(path);
        // 把槽 0 整块复制到槽 1（制造两个合法但同 id=1 的槽）
        memcpy(raw.data() + header + slot, raw.data() + header, slot);
        writeRawFile(path, raw);

        require(openStore(dir, false, items) && items.size() == 1 && items[0].id == 1,
                "主库重复 ID 槽位自动去重，不会返回重复装备");
    }

    puts("主存档异常处理审计测试通过（M1~M6）");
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

namespace steam_cloud {

Status connect(uint64_t& account) {
    ++connects;
    account = steamAccount;
    return steamStatus;
}

bool enabled() { return steamEnabled; }

bool readFile(const char* name, std::vector<uint8_t>& bytes) {
    if (strcmp(name, kWalFile) == 0) {
        bytes = steamWalFile;
        return !readFails && !readWalFails;
    }
    bytes = steamFile;
    return !readFails;
}

bool writeFile(const char* name, const std::vector<uint8_t>& bytes) {
    ++writes;
    const bool isWal = strcmp(name, kWalFile) == 0;
    if (isWal) {
        ++walWrites;
        if (writeFails || writeWalFails) return false;
        if (failWalResetOnce && bytes.size() == 64) {
            failWalResetOnce = false;
            return false;
        }
        steamWalFile = bytes;
        return true;
    }
    ++mainWrites;
    if (writeFails || writeMainFails || (shrinkFails && bytes.size() < steamFile.size())) return false;
    steamFile = bytes;
    return true;
}

bool beginBatch() {
    ++batchDepth;
    return true;
}

bool endBatch() {
    if (batchDepth > 0) --batchDepth;
    return true;
}

}  // namespace steam_cloud
}  // namespace gdia

int main(int argc, char** argv) {
    require(argc == 2, "需要指定测试产物目录");
    const std::string root = std::string(argv[1]) + "\\steam-store-" +
                             std::to_string(GetCurrentProcessId()) + "-" +
                             std::to_string(GetTickCount64());
    createDir(root);
    const auto legacyPath = root + "\\items.gsv";
    std::vector<gdia::ItemRecord> items;

    require(openStore(root, false, items) && connects == 0, "游戏关闭云存档时跳过 Steam");
    auto legacy = item("records/items/test/legacy.dbr");
    require(gdia::storeAppend(legacy) == 1 && gdia::storeCheckpointNow(), "旧本地库入库并落主库");

    auto pickup = item("records/items/test/ground-pickup.dbr", 1234);
    pickup.cloudId = "pickup:{01234567-89AB-CDEF-0123-456789ABCDEF}";
    pickup.hardcore = true;
    pickup.materiaRecord = "records/items/test/component.dbr";
    gdia::ItemRecord recovered;
    require(gdia::storeReadPickup(recovered) == gdia::PickupFile::Missing &&
                gdia::storeStagePickup(pickup) && !gdia::storeStagePickup(pickup),
            "地面拾取先写独立副本，已有副本时拒绝再次写入");
    require(openStore(root, false, items) && items.size() == 1 &&
                gdia::storeReadPickup(recovered) == gdia::PickupFile::Readable &&
                recovered.id == 0 && recovered.baseRecord == pickup.baseRecord &&
                recovered.cloudId == pickup.cloudId && recovered.hardcore &&
                recovered.seed == pickup.seed && recovered.materiaRecord == pickup.materiaRecord,
            "重启可读取本地恢复副本，装备属性完整，正式库仍只有旧物品");
    require(gdia::storeClearPickup() && gdia::storeReadPickup(recovered) == gdia::PickupFile::Missing,
            "可以清理本地恢复副本");
    const auto localPickupPath = root + "\\pickup.pending";
    { std::ofstream(localPickupPath, std::ios::binary); }
    require(gdia::storeReadPickup(recovered) == gdia::PickupFile::Unreadable &&
                !gdia::storeStagePickup(pickup) && gdia::storeClearPickup(),
            "损坏的恢复副本可以识别并拒绝覆盖");

    require(openStore(root, true, items) && gdia::storeUsesSteam() && gdia::storeWritable(),
            "云库首次打开");
    const auto legacyBytes = fileBytes(legacyPath);
    const auto backupPath = gdia::storePath();
    require(mainWrites == 1 && steamFile == legacyBytes && fileBytes(backupPath) == steamFile &&
                items.size() == 1 && items[0].baseRecord == legacy.baseRecord,
            "无 Steam 文件时导入旧库并保留本地原件");

    steamEnabled = false;
    require(!gdia::storeStagePickup(pickup), "Steam 关闭时保留角色身上的装备");
    steamEnabled = true;
    require(gdia::storeStagePickup(pickup) && !exists(localPickupPath), "拾取副本按 Steam 账号隔离");
    writeFails = true;
    require(gdia::storeAppend(pickup) == 0 && steamFile == legacyBytes &&
                fileBytes(backupPath) == legacyBytes &&
                gdia::storeReadPickup(recovered) == gdia::PickupFile::Readable &&
                recovered.cloudId == pickup.cloudId,
            "Steam 入库失败保留已接受的 Steam 库与本机拾取恢复副本");
    writeFails = false;
    auto captured = recovered;
    require(gdia::storeAppend(captured) == 2, "从恢复副本重试入库到 WAL 后 ID 连续");
    const auto withCaptureMain = steamFile;
    const auto withCaptureWal = steamWalFile;
    require(openStore(root, true, items) && items.size() == 2 &&
                gdia::storeReadPickup(recovered) == gdia::PickupFile::Readable &&
                items[1].cloudId == recovered.cloudId && gdia::storeClearPickup() &&
                steamFile == withCaptureMain && steamWalFile == withCaptureWal,
            "正式入库（WAL）后重启可用拾取标识匹配同一件装备，清理副本不会改动 Steam 库");

    steamEnabled = false;
    require(!gdia::storeBeginReturn(captured.id) && gdia::storeWritable(), "Steam 关闭时拒绝开始取回");
    steamEnabled = true;
    require(gdia::storeBeginReturn(captured.id) && !gdia::storeWritable(), "先落盘 WAL 装备的取回记录");
    writeFails = true;
    require(!gdia::storeRemove(captured.id) && steamWalFile == withCaptureWal && !gdia::storeWritable(),
            "取回提交失败时保留库并锁定其他操作");
    writeFails = false;
    require(gdia::storeRemove(captured.id), "同一会话只补交清除");
    gdia::storeFinishReturn();
    require(gdia::storeWritable() && gdia::storeLoadAll(items) == 1 && items[0].id == legacy.id,
            "补交后清理取回记录");

    auto interrupted = item("records/items/test/interrupted.dbr");
    require(gdia::storeAppend(interrupted) == 3 && gdia::storeBeginReturn(interrupted.id),
            "记录下一次 WAL 装备的取回意图");
    const int writesBeforeRestart = writes;
    require(openStore(root, true, items) && items.size() == 2 &&
                gdia::storeInterruptedReturn() == interrupted.id && !gdia::storeWritable() &&
                writes == writesBeforeRestart,
            "未确认取回重启后禁止重复投递");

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
    createDir(accountDir + "\\icons");
    const auto oldDesc = accountDir + "\\items.desc.db";
    const auto oldIcon = accountDir + "\\icons\\3.icon";
    { std::ofstream(oldDesc) << "stale"; }
    { std::ofstream(oldIcon) << "stale"; }
    require(openStore(root, true, items) && gdia::storeWritable() && items.size() == 3 &&
                items[2].baseRecord == peer.baseRecord && writes == writesBeforeRestart &&
                fileBytes(backupPath) == selected && fileBytes(legacyPath) == legacyBytes,
            "以 Steam 已选副本为准，不覆盖它也不继承旧取回记录");
    require(!exists(oldDesc) && !exists(oldIcon), "Steam 副本不同后清理过期描述和图标");

    steamFile = selected;
    steamFile[70] ^= 0x80;
    require(!openStore(root, true, items) && !gdia::storeWritable() && writes == writesBeforeRestart &&
                fileBytes(backupPath) == selected,
            "损坏的 Steam 副本不覆盖本地备份");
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
    testStoreChurn(root + "\\churn-local", false);
    testStoreChurn(root + "\\churn-steam", true);
    testWalThresholds(root + "\\wal-thresh-local", false);
    testWalThresholds(root + "\\wal-thresh-steam", true);
    testWalCorruptionAndCrash(root + "\\wal-corrupt-local", false);
    testWalCorruptionAndCrash(root + "\\wal-corrupt-steam", true);
    testMainStoreAuditFixes(root + "\\main-audit");
    require(batchDepth == 0, "Steam 批处理嵌套必须成对关闭");
    puts("Steam/本地 WAL 与主库离线测试全部通过");
}
