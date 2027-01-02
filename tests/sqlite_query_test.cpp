// SQLite schema=2 全量查询等价性、并发异步落盘与 50 万件压力离线测试。
// 核心目标：逐条比对 SQLite 查询结果与纯内存 panel::compute 参考实现，验证 0 漏查、0 误查、排序一致。
#include "core/panel_model.h"
#include "core/query.h"
#include "../tools/memory_query.h"
#include "core/query_port.h"
#include "core/store_port.h"
#include "core/text.h"
#include "platform/index/index_db.h"
#include "platform/log.h"
#include "platform/steam_cloud.h"
#include "platform/store_control.h"
#include "platform/store_internal.h"

#include <windows.h>
#include <psapi.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
namespace steam_cloud {
Status connect(uint64_t&) { return Status::Unavailable; }
bool enabled() { return false; }
ReadResult readFile(const char*, std::vector<uint8_t>&) { return ReadResult::IoError; }
bool writeFile(const char*, const std::vector<uint8_t>&) { return false; }
bool getQuota(uint64_t&, uint64_t&) { return false; }
bool beginBatch() { return true; }
bool endBatch() { return true; }
}  // namespace steam_cloud
}  // namespace gdia

namespace {

using Clock = std::chrono::steady_clock;

double msSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

void require(bool cond, const char* msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        exit(1);
    }
}

double privMemMiB() {
    PROCESS_MEMORY_COUNTERS_EX m{};
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof(m)))
        return 0.0;
    return m.PrivateUsage / (1024.0 * 1024.0);
}

uint64_t fileSizeOf(const std::string& p) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExA(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    return (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
}

void makeDir(const std::string& p) { CreateDirectoryA(p.c_str(), nullptr); }

gdia::ItemRecord makeItem(uint32_t id, bool hc, uint32_t lv, const std::string& base,
                          const std::string& prefix, const std::string& suffix,
                          const std::string& materia, const std::string& asc1, const std::string& asc2,
                          std::vector<gdia::TextLine> lines) {
    gdia::ItemRecord r;
    r.id = id;
    r.hardcore = hc;
    r.level = lv;
    r.baseRecord = base;
    r.prefixRecord = prefix;
    r.suffixRecord = suffix;
    r.materiaRecord = materia;
    r.ascendant1 = asc1;
    r.ascendant2 = asc2;
    r.lines = std::move(lines);
    r.name = gdia::text::displayName(r);
    return r;
}

// 构造高覆盖、含各种边界与陷阱词的等价测试集
std::vector<gdia::ItemRecord> buildAdversarialDataset() {
    std::vector<gdia::ItemRecord> items;
    uint32_t id = 1;

    // 1. 普通/魔法/稀有/史诗/传奇 + 圣物(cls=10) + 神器(cls=14) + 无文本骨架件
    items.push_back(makeItem(id++, false, 94, "records/items/gearweapons/swords1h/a12_SWORD001.dbr",
                             "records/items/lootaffixes/prefix/b001_fire.dbr", "",
                             "records/items/materia/comp_fire.dbr", "asc/a1.dbr", "",
                             {{7, "^b神话 ^r烈焰之剑"},
                              {19, "69-113 物理伤害"},
                              {19, "+145% ^b火焰^r伤害"},   // 颜色码拆分属性名！
                              {19, "+3.5% 攻击速度"}}));

    items.push_back(makeItem(id++, false, 84, "records/items/gearhead/a01_helm_01.dbr", "", "", "", "", "",
                             {{4, "魔法头盔"},
                              {19, "-20% 火焰抗性"},
                              {19, "转换为火焰伤害"}}));   // 无数字的属性行！

    items.push_back(makeItem(id++, false, 94, "records/items/gearhead/a02_helm_02.dbr", "", "",
                             "records/items/materia/m1.dbr", "", "asc/a2.dbr",
                             {{5, "^l稀有 寒冰头盔{^n}☆"},   // 多行名
                              {19, "134% 流血伤害 [131-151]"},  // 括号内浮动范围不得参与比较
                              {19, "+100% 穿透伤害"}}));

    items.push_back(makeItem(id++, false, 50, "records/items/geartorso/chest_100%_test.dbr", "", "", "", "", "",
                             {{6, "史诗胸甲"},
                              {19, "40 护甲值"},
                              {19, "+25% 火焰伤害"},
                              {19, "+12% 火焰抗性"}}));

    items.push_back(makeItem(id++, false, 1, "records/items/gearweapons/shields/b01_shield.dbr", "", "", "", "", "",
                             {{3, "普通盾牌"},
                              {19, "10-20 格挡伤害"}}));

    items.push_back(makeItem(id++, false, 75, "records/items/relics/relic_01.dbr", "", "", "", "", "",
                             {{10, "圣物·复仇"},
                              {19, "+80 火焰伤害"}}));

    items.push_back(makeItem(id++, false, 90, "records/items/artifacts/art_01.dbr", "", "", "", "", "",
                             {{14, "神器·余烬"},
                              {19, "+120 物理伤害"}}));

    // 无描述骨架件（level=0, lines 为空）
    items.push_back(makeItem(id++, false, 0, "records/items/rings/skeleton_ring_01.dbr",
                             "records/items/prefix/p_alpha.dbr", "records/items/suffix/s_beta.dbr",
                             "", "", "", {}));

    // 重名测试（同名称不同 id/等级，核对确定性排序）
    items.push_back(makeItem(id++, false, 94, "records/items/rings/ring_dup_a.dbr", "", "", "", "", "",
                             {{7, "重名戒指"}, {19, "+50% 火焰伤害"}}));
    items.push_back(makeItem(id++, false, 94, "records/items/rings/ring_dup_b.dbr", "", "", "", "", "",
                             {{7, "重名戒指"}, {19, "+500% 火焰伤害"}}));

    // 专家模式（HC）装备（验证模式完全隔离）
    items.push_back(makeItem(id++, true, 94, "records/items/gearweapons/swords1h/hc_sword.dbr", "", "",
                             "records/items/materia/hc_m.dbr", "asc/hc1.dbr", "",
                             {{7, "专家神剑"},
                              {19, "+200% 火焰伤害"},
                              {19, "90-150 物理伤害"}}));
    items.push_back(makeItem(id++, true, 65, "records/items/gearhead/hc_helm.dbr", "", "", "", "", "",
                             {{5, "专家头盔"},
                              {19, "+30% 火焰抗性"}}));

    // 批量生成 180 件混合组合，拉开各维度分布
    static const char* kFolders[] = {"gearhead", "geartorso", "gearhands", "gearfeet",
                                     "rings", "swords1h", "shields", "unknown_cat"};
    static const uint32_t kCls[] = {3, 4, 5, 6, 7};
    static const char* kStats[] = {"火焰伤害", "物理伤害", "流血伤害", "火焰抗性", "穿刺伤害", "攻击速度"};
    for (int i = 0; i < 180; ++i) {
        const bool hc = (i % 5) == 0;
        const uint32_t lv = (i % 10 == 0) ? 0 : (1 + (i * 7) % 100);
        const std::string base = std::string("records/items/") + kFolders[i % 8] + "/gen_" + std::to_string(i) + ".dbr";
        const std::string mat = (i % 3 == 0) ? "records/items/materia/m.dbr" : "";
        const std::string asc1 = (i % 4 == 0) ? "asc/1.dbr" : "";
        const std::string asc2 = (i % 7 == 0) ? "asc/2.dbr" : "";
        std::vector<gdia::TextLine> lines;
        lines.push_back({kCls[i % 5], std::string("测试装备_") + std::to_string(i)});
        lines.push_back({19, "+" + std::to_string(10 + (i * 13) % 400) + "% " + kStats[i % 6]});
        if (i % 2 == 0) {
            int lo = 20 + (i % 60);
            int hi = lo + 30;
            lines.push_back({19, std::to_string(lo) + "-" + std::to_string(hi) + " " + kStats[(i + 1) % 6]});
        }
        if (i % 9 == 0) {
            lines.push_back({19, "-" + std::to_string(5 + i % 35) + "% " + kStats[(i + 2) % 6]});
        }
        items.push_back(makeItem(id++, hc, lv, base, "", "", mat, asc1, asc2, std::move(lines)));
    }
    for (int k = 0; k < 3; ++k) {
        auto twin = items.front();
        twin.id = id++;
        twin.level = 80 + k;
        items.push_back(std::move(twin));
    }
    return items;
}

void assertQueryEquivalent(const std::vector<gdia::ItemRecord>& refItems,
                           const gdia::DescQueryParams& sqlParams,
                           const char* label) {
    const auto memRows = gdia::panel::compute(refItems, sqlParams);
    gdia::DescQueryIdsResult sqlRes;
    require(gdia::descQueryIds(sqlParams, sqlRes) && sqlRes.ok, label);

    if (sqlRes.ids.size() != memRows.size()) {
        fprintf(stderr, "MISMATCH COUNT [%s]: sql=%zu mem=%zu\n", label, sqlRes.ids.size(), memRows.size());
        std::set<uint32_t> sSet(sqlRes.ids.begin(), sqlRes.ids.end());
        std::set<uint32_t> mSet;
        for (const auto& r : memRows) mSet.insert(r.it->id);
        for (uint32_t id : mSet)
            if (!sSet.count(id)) fprintf(stderr, "  SQL MISSED id=%u\n", id);
        for (uint32_t id : sSet)
            if (!mSet.count(id)) fprintf(stderr, "  SQL EXTRA id=%u\n", id);
        exit(1);
    }

    for (size_t i = 0; i < sqlRes.ids.size(); ++i) {
        if (sqlRes.ids[i] != memRows[i].it->id) {
            fprintf(stderr, "MISMATCH ORDER [%s] at %zu: sql=%u mem=%u\n",
                    label, i, sqlRes.ids[i], memRows[i].it->id);
            exit(1);
        }
    }
}

void testEquivalenceSuite(const std::string& workDir) {
    printf("[1] 等价性测试（SQLite vs 内存 panel::compute，验证 0 漏查/0 误查）...\n");
    const std::string dir = workDir + "\\eq";
    makeDir(dir);
    require(gdia::store_detail::openLocalNoLockForTest(dir), "openLocalNoLockForTest(eq)");
    gdia::descSetTypeResolver(nullptr);

    auto items = buildAdversarialDataset();
    auto pinyinItem = items.back();
    pinyinItem.id = 8000;
    pinyinItem.hardcore = false;
    pinyinItem.level = 50;
    pinyinItem.name = "^K克鲁斯的护符";
    pinyinItem.baseRecord = "Records\\Items\\GearAccessories\\Amulets\\Synthetic_Pinyin_Amulet.dbr";
    pinyinItem.lines = {{5, pinyinItem.name}, {8, "+20% 火焰伤害"}};
    items.push_back(std::move(pinyinItem));
    gdia::ItemList list;
    list.reserve(items.size());
    for (const auto& r : items) list.push_back(std::make_shared<const gdia::ItemRecord>(r));
    require(gdia::descRebuild(list, "stamp-eq"), "descRebuild(eq)");

    // 校验类型表完全一致（普通 & 专家）
    for (bool hc : {false, true}) {
        std::vector<std::string> memTypes, sqlTypes;
        gdia::panel::buildTypes(items, hc, memTypes);
        size_t sqlModeCount = 0;
        require(gdia::descListTypes(hc, sqlTypes, &sqlModeCount), "descListTypes");
        require(memTypes == sqlTypes, "类型列表与内存版完全一致");
        size_t memModeCount = 0;
        for (const auto& r : items)
            if (r.hardcore == hc) ++memModeCount;
        require(sqlModeCount == memModeCount, "模式总数与内存版完全一致");
    }

    std::vector<std::string> normTypes;
    gdia::panel::buildTypes(items, false, normTypes);

    int casesRun = 0;
    auto runCase = [&](const gdia::DescQueryParams& p, const char* label) {
        assertQueryEquivalent(items, p, label);
        ++casesRun;
    };

    // 1) 普通 & 专家 × 5 种排序
    for (bool hc : {false, true}) {
        for (int sort = 0; sort < 5; ++sort) {
            gdia::DescQueryParams p;
            p.hardcore = hc;
            p.sort = sort;
            runCase(p, "全量排序");
        }
    }

    {
        gdia::DescQueryParams missing;
        missing.typeLabel = "不存在的装备类型";
        runCase(missing, "未知类型没有结果");
    }

    // 2) 等级区间（含 0 级骨架件、反转区间、单等级）
    for (auto [lmin, lmax] : std::vector<std::pair<int, int>>{{0, 100}, {1, 100}, {84, 94}, {94, 94}, {95, 50}}) {
        gdia::DescQueryParams p;
        p.levelMin = lmin;
        p.levelMax = lmax;
        runCase(p, "等级区间");
    }

    // 3) 全部 32 种稀有度组合掩码（含全选、全不选、单选）
    for (int mask = 0; mask < 32; ++mask) {
        gdia::DescQueryParams p;
        p.levelMin = 0;
        for (int b = 0; b < 5; ++b) p.rar[b] = ((mask >> b) & 1) != 0;
        runCase(p, "稀有度组合");
    }

    // 4) 每一种类型
    for (const auto& t : normTypes) {
        gdia::DescQueryParams p;
        p.levelMin = 0;
        p.typeLabel = t;
        runCase(p, "按类型筛选");
    }

    // 5) 镶嵌 / 飞升 + 固定件豁免
    for (bool sock : {false, true}) {
        for (bool asc : {false, true}) {
            for (uint32_t pin : {0u, 2u, 4u}) {
                gdia::DescQueryParams p;
                p.levelMin = 0;
                p.socketedOnly = sock;
                p.ascendedOnly = asc;
                p.pinnedId = pin;
                runCase(p, "镶嵌/飞升与固定豁免");
            }
        }
    }

    // 6) 关键词多词、大小写、%、_、多空格、无命中、路径匹配
    for (const char* kw : {"火焰", "  火焰   伤害 ", "sword", "SWORD001", "a12_sword", "100%",
                           "chest_100%_test", "p_alpha s_beta", "不存在的关键词xyz", "☆", "重名戒指"}) {
        for (int sort : {0, 2, 3}) {
            gdia::DescQueryParams p;
            p.levelMin = 0;
            p.search = kw;
            p.sort = sort;
            runCase(p, kw);
        }
    }

    for (const char* term : {"kelusi", "KLSdHF", "kelusi 火焰", "klsdhf 冰冷抗性", "kelusi klsdhf"}) {
        gdia::DescQueryParams p;
        p.search = term;
        runCase(p, term);
        gdia::DescQueryIdsResult result;
        require(gdia::descQueryIds(p, result), "拼音查询成功");
        const bool shouldMatch = p.search != "klsdhf 冰冷抗性";
        require((std::find(result.ids.begin(), result.ids.end(), 8000) != result.ids.end()) == shouldMatch,
                "拼音全拼、首字母、多条件与大小写正确");
    }

    // 7) 属性名 + 数值区间相交（颜色码拆分、无数字行、负值、小数、区间相交、排除括号浮动范围）
    {
        gdia::DescQueryParams p;
        p.levelMin = 0;
        p.statName = "火焰伤害";   // 无数值范围：应同时命中颜色码拆分的 id=1 与无数字行 id=2！
        runCase(p, "属性名无范围(含色标拆分与无数字行)");

        p.statMin = 100;
        p.statMax = 200;
        runCase(p, "属性名+范围[100,200]");

        p.statName = "火焰抗性";
        p.statMin = -30;
        p.statMax = -10;
        runCase(p, "负值属性[-30,-10]");

        p.statName = "物理伤害";
        p.statMin = 70;
        p.statMax = 75;   // 69-113 区间相交
        runCase(p, "区间相交[70,75]");

        p.statName = "流血伤害";
        p.statMin = 140;
        p.statMax = 155;  // 134% [131-151] 括号内不参与比较，id=3 不应误命中
        runCase(p, "忽略括号浮动范围[140,155]");

        p.statName = "攻击速度";
        p.statMin = 3;
        p.statMax = 4;    // +3.5% 小数
        runCase(p, "小数属性[3,4]");
    }

    // 8) 全条件叠加混合查询
    {
        gdia::DescQueryParams p;
        p.hardcore = false;
        p.levelMin = 50;
        p.levelMax = 100;
        p.rar[0] = false;
        p.rar[1] = false;
        p.rar[2] = true;
        p.rar[3] = true;
        p.rar[4] = true;
        p.typeLabel = normTypes.empty() ? "" : normTypes[0];
        p.socketedOnly = true;
        p.pinnedId = 4;
        p.search = "伤害";
        p.statName = "伤害";
        p.statMin = 50;
        p.statMax = 300;
        p.sort = 1;
        runCase(p, "全条件组合");
    }

    // 9) 校验 descFetchRows 与 descLoadLines 字段逐一一致
    {
        std::vector<uint32_t> checkIds = {1, 2, 3, 8, 11};
        std::vector<gdia::DescQueryRow> rows;
        require(gdia::descFetchRows(checkIds, rows) && rows.size() == checkIds.size(), "descFetchRows");
        for (size_t i = 0; i < checkIds.size(); ++i) {
            const auto& ref = items[checkIds[i] - 1];
            require(rows[i].id == ref.id && rows[i].level == ref.level &&
                        rows[i].name == ref.name && rows[i].rarityClass == gdia::text::rarityOf(ref),
                    "descFetchRows 元数据一致");
            std::vector<gdia::TextLine> backLines;
            require(gdia::descLoadLines(ref.id, backLines) && backLines.size() == ref.lines.size(),
                    "descLoadLines 行数一致");
            for (size_t k = 0; k < ref.lines.size(); ++k) {
                require(backLines[k].cls == ref.lines[k].cls && backLines[k].text == ref.lines[k].text,
                        "descLoadLines 内容逐字节一致");
            }
        }
        require(rows[2].name.find("{^n}") != std::string::npos, "多行名称保留换行");
    }

    gdia::descCloseQueryConn();
    printf("  PASS: %d 组等价查询全部 0 漏查、0 误查、排序与详情 100%% 一致\n", casesRun);
}

void testLegacyMigrationAndAsyncConcurrency(const std::string& workDir) {
    printf("[2] 测试 schema=1 自动升级、缺缓存骨架恢复与后台异步写盘并发替换...\n");
    const std::string dir = workDir + "\\mig";
    makeDir(dir);
    require(gdia::store_detail::openLocalNoLockForTest(dir), "openLocalNoLockForTest(mig)");

    // 手造一个旧版 schema=1 数据库
    const std::string dbPath = gdia::descPath();
    DeleteFileA(dbPath.c_str());
    {
        sqlite3* db = nullptr;
        require(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK,
                "建旧版 schema=1 库");
        sqlite3_exec(db, "CREATE TABLE meta(k TEXT PRIMARY KEY, v TEXT)", nullptr, nullptr, nullptr);
        sqlite3_exec(db, "CREATE TABLE item_desc(id INTEGER PRIMARY KEY, name TEXT, rarity INTEGER, level_req INTEGER, bitmap TEXT)",
                     nullptr, nullptr, nullptr);
        sqlite3_exec(db, "CREATE TABLE item_line(item_id INTEGER, ord INTEGER, cls INTEGER, text TEXT, PRIMARY KEY(item_id, ord))",
                     nullptr, nullptr, nullptr);
        sqlite3_exec(db, "INSERT INTO meta VALUES('schema','1'),('data_stamp','legacy-stamp')", nullptr, nullptr, nullptr);
        sqlite3_exec(db, "INSERT INTO item_desc VALUES(1,'旧版神剑',0,94,'bmp1.tex')", nullptr, nullptr, nullptr);
        sqlite3_exec(db, "INSERT INTO item_line VALUES(1,0,7,'旧版神剑'),(1,1,19,'+88% 火焰伤害')", nullptr, nullptr, nullptr);
        sqlite3_close(db);
    }

    std::vector<gdia::ItemRecord> items;
    items.push_back(makeItem(1, false, 0, "records/items/swords1h/s1.dbr", "", "", "", "", "", {}));
    std::string stamp;
    require(gdia::descFill(items, stamp) && stamp == "legacy-stamp", "旧版 schema=1 自动升级成功");
    require(items[0].name == "旧版神剑" && items[0].level == 94 && items[0].bitmapName == "bmp1.tex",
            "升级后轻量元数据已填充");
    require(items[0].lines.empty(), "升级后内存不常驻 lines");

    std::vector<gdia::TextLine> loadedLines;
    require(gdia::descLoadLines(1, loadedLines) && loadedLines.size() == 2 &&
                loadedLines[1].text == "+88% 火焰伤害",
            "按需点查旧版升级后的详情文本");
    const gdia::ItemList bareSnapshot{std::make_shared<const gdia::ItemRecord>(items[0])};
    require(!gdia::descRebuild(bareSnapshot, "current-stamp"), "拒绝用空快照覆盖已有属性");
    require(gdia::descLoadLines(1, loadedLines) && loadedLines.size() == 2 &&
                loadedLines[1].text == "+88% 火焰伤害", "拒绝空快照后保留原有属性");

    // 删掉缓存文件，验证缺失缓存时自动建骨架索引（不丢件）
    gdia::descCloseQueryConn();
    require(DeleteFileA(dbPath.c_str()) != 0, "删除缓存模拟换机");
    items[0].name.clear();
    items[0].level = 0;
    require(!gdia::descFill(items, stamp) && stamp.empty(), "缺缓存返回 stamp 为空");
    gdia::DescQueryParams qp;
    qp.levelMin = 0;
    gdia::DescQueryIdsResult qr;
    require(gdia::descQueryIds(qp, qr) && qr.ok && qr.ids.size() == 1 && qr.ids[0] == 1,
            "缺缓存骨架仍可查询出全部装备");

    // 模拟旧版错误地把当前数据指纹写进无属性的骨架缓存。
    {
        sqlite3* db = nullptr;
        require(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
                "打开骨架缓存");
        require(sqlite3_exec(db, "UPDATE meta SET v='current-stamp' WHERE k='data_stamp'",
                            nullptr, nullptr, nullptr) == SQLITE_OK, "模拟空详情缓存带有当前指纹");
        sqlite3_close(db);
    }
    require(!gdia::descFill(items, stamp) && stamp.empty(), "空详情必须提示刷新，即使已有数据指纹");
    require(gdia::descQueryIds(qp, qr) && qr.ids == std::vector<uint32_t>{1}, "空详情仍保留列表查询");

    // 并发测试：只读线程不断查 + 打断，同时后台异步 descRebuildStartAsync 写新库并原子替换
    gdia::ItemList newItems;
    for (uint32_t i = 1; i <= 5000; ++i) {
        newItems.push_back(std::make_shared<const gdia::ItemRecord>(
            makeItem(i, false, 1 + (i % 100), "records/items/swords1h/async.dbr", "", "", "", "", "",
                     {{7, "异步重建装备_" + std::to_string(i)}, {19, "+100% 火焰伤害"}})));
    }
    std::atomic<bool> stopReader{false};
    std::atomic<int> readerRuns{0};
    std::thread reader([&]() {
        gdia::DescQueryParams p;
        p.levelMin = 0;
        p.search = "火焰";
        while (!stopReader.load(std::memory_order_acquire)) {
            gdia::DescQueryIdsResult r;
            gdia::descQueryIds(p, r);
            ++readerRuns;
            if ((readerRuns.load() % 3) == 0) gdia::descInterruptQuery();
        }
    });

    require(gdia::descRebuildStartAsync(std::make_shared<const gdia::ItemList>(newItems), "stamp-async"),
            "启动后台异步重建");
    bool running = true, ok = false;
    double elapsedMs = 0.0;
    while (gdia::descRebuildPoll(running, ok, &elapsedMs) && running) {
        Sleep(5);
    }
    stopReader.store(true, std::memory_order_release);
    reader.join();
    require(ok, "并发读下后台异步重建并替换成功（无文件锁冲突）");

    // 替换后立即验证 5000 件全部可查，0 遗漏
    gdia::DescQueryParams pAll;
    pAll.levelMin = 0;
    pAll.search = "异步重建装备";
    gdia::DescQueryIdsResult resAll;
    require(gdia::descQueryIds(pAll, resAll) && resAll.ok && resAll.ids.size() == 5000,
            "异步替换后 5000 件全量命中，0 漏查");
    // 按真实重启路径，用重建时对应的装备回填。旧样例 #1 是另一底材。
    items[0] = *newItems.front();
    items[0].name.clear();
    items[0].lines.clear();
    require(gdia::descFill(items, stamp) && stamp == "stamp-async", "重建后恢复有效指纹");
    require(gdia::descLoadLines(1, loadedLines) && loadedLines.size() == 2 &&
                loadedLines[1].text == "+100% 火焰伤害", "重建后恢复属性详情");
    ++items[0].seed;
    require(!gdia::descFill(items, stamp) && stamp.empty() &&
            items[0].name.find("异步重建装备") == std::string::npos &&
            gdia::descLoadLines(1, loadedLines) && loadedLines.empty(),
            "D01 同底材种子变化时失效旧名称和详情");
    gdia::descCloseQueryConn();
    // 模拟无内容摘要的旧 v2 描述库，不应直接信任同号旧名称。
    sqlite3* oldDb = nullptr;
    require(sqlite3_open_v2(dbPath.c_str(), &oldDb, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK &&
            sqlite3_exec(oldDb, "ALTER TABLE item_desc DROP COLUMN content_key;"
                                "UPDATE item_desc SET name='旧缓存' WHERE id=1", nullptr, nullptr, nullptr) == SQLITE_OK,
            "D01 构造旧版 v2 描述库");
    sqlite3_close(oldDb);
    require(!gdia::descFill(items, stamp) && stamp.empty() && items[0].name != "旧缓存" &&
            gdia::descQueryIds(qp, qr) && qr.ids == std::vector<uint32_t>{1},
            "D01 无身份摘要时按主档重建可查骨架");
    items[0].lines = newItems.front()->lines;
    require(gdia::descUpsert(items[0], "stamp-async") && gdia::descLoadLines(1, loadedLines) &&
            loadedLines.size() == 2, "D01 重建后的库仍支持增量更新详情");
    // 正在重建时关闭，线程收尾后不能再向下一次打开的库发布结果。
    require(gdia::descRebuildStartAsync(std::make_shared<const gdia::ItemList>(newItems), "closing"),
            "关闭前启动后台重建");
    gdia::storeShutdown();
    require(gdia::descPath().empty() && !gdia::descRebuildPoll(running, ok) && !running &&
            !gdia::descQueryIds(qp, qr) && qr.error == gdia::DescQueryError::Missing, "关闭后不保留任务或查询连接");
    const std::string nextDir = workDir + "\\after-close";
    makeDir(nextDir);
    require(gdia::store_detail::openLocalNoLockForTest(nextDir) &&
            gdia::descUpsert(items.front(), "next") && gdia::descQueryIds(qp, qr) &&
            qr.ids == std::vector<uint32_t>{1}, "关闭期间的旧快照不能覆盖新库");
    gdia::storeShutdown();
    printf("  PASS: schema=1 自动升级、缺缓存骨架恢复、并发异步替换（%.1f ms，并发读 %d 次）全部通过\n",
           elapsedMs, readerRuns.load());
}

void testStressScale(const std::string& workDir, size_t count) {
    printf("[3] %zu 件压力与零漏查测试...\n", count);
    const std::string dir = workDir + "\\stress";
    makeDir(dir);
    require(gdia::store_detail::openLocalNoLockForTest(dir), "openLocalNoLockForTest(stress)");

    // 32 种多样模板，精确可预测各类查询的数学命中数
    static const char* kFolders[] = {"gearhead", "geartorso", "gearhands", "gearfeet",
                                     "rings", "swords1h", "shields", "waist"};
    std::vector<gdia::ItemRecord> tpls;
    for (int t = 0; t < 32; ++t) {
        const bool hc = (t % 8) == 7;       // 1/8 专家，7/8 普通
        const uint32_t lv = 50 + (t * 3) % 51;
        const uint32_t cls = 3 + (t % 5);   // 5 档稀有度均布
        std::vector<gdia::TextLine> lines;
        lines.push_back({cls, std::string("压测装备T") + std::to_string(t)});
        lines.push_back({19, "+" + std::to_string(20 + t * 10) + "% 火焰伤害"});
        lines.push_back({19, "60-120 物理伤害"});
        if (t % 4 == 0) lines.push_back({19, "+35% 闪电抗性"});
        if (t == 13) lines.push_back({19, "+999% 极罕见测试词条"});
        for (int pad = 0; pad < 24; ++pad) {
            lines.push_back({19, "+15 护甲与全属性补充行_" + std::to_string(pad)});
        }
        tpls.push_back(makeItem(0, hc, lv,
                                std::string("records/items/") + kFolders[t % 8] + "/s_" + std::to_string(t) + ".dbr",
                                "", "", (t % 4 == 0) ? "m.dbr" : "", (t % 6 == 0) ? "a.dbr" : "", "",
                                std::move(lines)));
    }

    auto items = std::make_shared<gdia::ItemList>();
    items->reserve(count);
    size_t expectNormal = 0, expectRareTerm = 0, expectFireHigh = 0, expectHeadLightning = 0;
    for (size_t i = 0; i < count; ++i) {
        const size_t t = i % 32;
        auto rec = std::make_shared<gdia::ItemRecord>(tpls[t]);
        rec->id = static_cast<uint32_t>(i + 1);
        items->push_back(rec);
        if (!rec->hardcore) {
            ++expectNormal;
            if (t == 13) ++expectRareTerm;
            if (20 + t * 10 >= 200 && 20 + t * 10 <= 300) ++expectFireHigh;
            if ((t % 8) == 0 && (t % 4) == 0) ++expectHeadLightning;
        }
    }

    const double memBefore = privMemMiB();
    require(gdia::descRebuildStartAsync(items, "stress-stamp"), "启动大规模异步重建");
    bool running = true, ok = false;
    double buildMs = 0.0;
    while (gdia::descRebuildPoll(running, ok, &buildMs) && running) {
        Sleep(10);
    }
    require(ok, "大规模异步重建成功");
    const uint64_t dbBytes = fileSizeOf(gdia::descPath());
    // 释放构造快照，模拟真实运行态（内存不常驻 1500 万行）
    items.reset();
    const double memAfterFree = privMemMiB();

    auto timedQuery = [&](const char* name, const gdia::DescQueryParams& p, size_t expectCount) {
        const auto t0 = Clock::now();
        gdia::DescQueryIdsResult res;
        require(gdia::descQueryIds(p, res) && res.ok, name);
        const double ms = msSince(t0);
        if (res.ids.size() != expectCount) {
            fprintf(stderr, "STRESS COUNT MISMATCH [%s]: got=%zu expect=%zu\n", name, res.ids.size(), expectCount);
            exit(1);
        }
        printf("    %-34s hits=%-7zu  time=%7.1f ms\n", name, res.ids.size(), ms);
    };

    printf("  [建库] %zu 件 后台异步重建=%.1f ms  DB体积=%.1f MiB  内存(前/释放后)=%.1f/%.1f MiB\n",
           count, buildMs, dbBytes / (1024.0 * 1024.0), memBefore, memAfterFree);

    {
        gdia::DescQueryParams p;
        p.hardcore = false;
        timedQuery("1. 全量默认(覆盖索引)", p, expectNormal);
    }
    {
        gdia::DescQueryParams p;
        p.hardcore = false;
        p.typeLabel = "头盔";
        p.search = "闪电抗性";
        timedQuery("2. 类型=头盔 + 关键词'闪电抗性'", p, expectHeadLightning);
    }
    {
        gdia::DescQueryParams p;
        p.hardcore = false;
        p.search = "极罕见测试词条";
        timedQuery("3. 全库裸搜冷门词(零漏查)", p, expectRareTerm);
    }
    {
        gdia::DescQueryParams p;
        p.hardcore = false;
        p.search = "绝对不存在的零命中词xyz";
        timedQuery("4. 全库裸搜 0 命中词", p, 0);
    }
    {
        gdia::DescQueryParams p;
        p.hardcore = false;
        p.statName = "火焰伤害";
        p.statMin = 200;
        p.statMax = 300;
        timedQuery("5. 全库属性数值 '火焰伤害'[200,300]", p, expectFireHigh);
    }
    {
        std::vector<uint32_t> slice(256);
        for (uint32_t i = 0; i < 256; ++i) slice[i] = i + 1;
        std::vector<gdia::DescQueryRow> rows;
        const auto t0 = Clock::now();
        require(gdia::descFetchRows(slice, rows) && rows.size() == 256, "descFetchRows(256)");
        printf("    %-34s rows=%-7zu  time=%7.2f ms\n", "6. 列表窗口分页 descFetchRows(256)", rows.size(), msSince(t0));
    }
    {
        std::vector<gdia::TextLine> lines;
        const auto t0 = Clock::now();
        require(gdia::descLoadLines(static_cast<uint32_t>(count / 2), lines) && lines.size() >= 27, "descLoadLines");
        printf("    %-34s lines=%-6zu  time=%7.2f ms\n", "7. 详情点查 descLoadLines(1件)", lines.size(), msSince(t0));
    }

    gdia::descCloseQueryConn();
    printf("  PASS: %zu 件压测与零漏查验证全部通过\n", count);
}

void testDeleteNoSyncVacuumAndResetStopsRebuild(const std::string& work) {
    printf("[4] 测试单件删除不触发主线程同步 VACUUM 及 descOpen(reset) 停后台重建...\n");
    const std::string dir = work + "\\delete-vacuum-reset";
    makeDir(dir);
    const std::string descPath = dir + "\\items.desc.db";
    DeleteFileA(descPath.c_str());

    gdia::store_detail::descOpen({descPath, 4242, true});
    std::vector<gdia::ItemRecord> items;
    items.reserve(240);
    for (uint32_t i = 1; i <= 240; ++i) {
        gdia::ItemRecord r;
        r.id = i;
        r.hardcore = false;
        r.level = 94;
        r.baseRecord = "records/items/gearhead/d001_helm.dbr";
        r.name = "长属性测试头盔 #" + std::to_string(i);
        for (int k = 0; k < 25; ++k) {
            r.lines.push_back({19, "+120% 火焰伤害 / 额外填充文本用于产生足够多的数据页 " + std::to_string(k)});
        }
        items.push_back(std::move(r));
    }

    auto snap = std::make_shared<gdia::ItemList>();
    snap->reserve(items.size());
    for (const auto& r : items) snap->push_back(std::make_shared<const gdia::ItemRecord>(r));
    require(gdia::descRebuild(*snap, "stamp-v4", false), "初始建库成功");

    // 删除 200 件（使 freelist_count >= 16 且占比过半），单件 descDelete 不应在主线程同步执行 VACUUM
    for (uint32_t i = 1; i <= 200; ++i) {
        require(gdia::descDelete(i), "单件删除成功");
    }
    auto queryFreelist = [&]() -> int64_t {
        sqlite3* db = nullptr;
        require(sqlite3_open_v2(descPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK, "只读打开检查页");
        sqlite3_stmt* st = nullptr;
        int64_t freePages = -1;
        if (sqlite3_prepare_v2(db, "PRAGMA freelist_count", -1, &st, nullptr) == SQLITE_OK &&
            sqlite3_step(st) == SQLITE_ROW) {
            freePages = sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
        sqlite3_close(db);
        return freePages;
    };
    const int64_t freeAfterDelete = queryFreelist();
    require(freeAfterDelete >= 16, "单件 descDelete 后不应同步 VACUUM（空闲页应留待启动整理）");

    // 启动加载 descFill 应对完整库执行空闲页回收
    std::vector<gdia::ItemRecord> remaining(items.begin() + 200, items.end());
    std::string stampOut;
    require(gdia::descFill(remaining, stampOut), "descFill 启动加载成功");
    const int64_t freeAfterFill = queryFreelist();
    require(freeAfterFill == 0, "descFill 启动加载应整理并回收全部空闲页");

    // 后台异步重建进行中调用 descOpen(..., reset=true) 必须先等待线程结束并干净删除旧文件与全部伴生文件
    require(gdia::descRebuildStartAsync(snap, "stamp-reset", false), "启动后台异步重建");
    auto writeGarbage = [](const std::string& p) {
        FILE* f = fopen(p.c_str(), "wb");
        require(f != nullptr, "写入伴生测试文件");
        fwrite("GARBAGE_SIDECAR", 1, 15, f);
        fclose(f);
    };
    writeGarbage(descPath + "-wal");
    writeGarbage(descPath + "-shm");
    writeGarbage(descPath + "-journal");
    gdia::store_detail::descOpen({descPath, 9999, true}, /*reset=*/true);
    require(GetFileAttributesA(descPath.c_str()) == INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesA((descPath + "-wal").c_str()) == INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesA((descPath + "-shm").c_str()) == INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesA((descPath + "-journal").c_str()) == INVALID_FILE_ATTRIBUTES,
            "descOpen(reset=true) 应等待后台重建退出并彻底删除旧缓存与全部 -wal/-shm/-journal 伴生文件");
    gdia::store_detail::descShutdown();
    printf("  PASS: 单件删除无同步 VACUUM（删除后空闲页=%lld → 启动整理后=%lld）与 reset 停重建全部通过\n",
           static_cast<long long>(freeAfterDelete), static_cast<long long>(freeAfterFill));
}

void testForcedRebuildSidecarAndDirtyLogicalCleanup(const std::string& work) {
    printf("[5] 测试 F5 强制重建清理 SQLite 伴生文件与逻辑脏数据...\n");
    const std::string dir = work + "\\force-rebuild-f5";
    makeDir(dir);
    const std::string dbPath = dir + "\\items.desc.db";
    DeleteFileA(dbPath.c_str());

    gdia::store_detail::descOpen({dbPath, 5151, true});
    gdia::ItemRecord item = makeItem(1, false, 94, "records/items/gearhead/f5_helm.dbr", "", "", "", "", "",
                                     {{7, "干净测试头盔"}, {19, "+50% 火焰伤害"}});
    auto snapWithLines = std::make_shared<gdia::ItemList>();
    snapWithLines->push_back(std::make_shared<const gdia::ItemRecord>(item));
    require(gdia::descRebuild(*snapWithLines, "f5-stamp", false), "初始写入正常缓存库");
    gdia::descCloseQueryConn();

    // 1) 在有效 SQLite 库中注入逻辑脏数据（合法数据库但名称与属性行已被错乱污染）
    {
        sqlite3* db = nullptr;
        require(sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "打开注入逻辑脏数据");
        require(sqlite3_exec(db, "UPDATE item_desc SET name='DIRTY_GARBAGE', search_text='dirty_garbage' WHERE id=1",
                             nullptr, nullptr, nullptr) == SQLITE_OK,
                "写入逻辑脏名称");
        sqlite3_close(db);
    }
    // 2) 同时植入损坏的 -wal / -shm / -journal 伴生文件
    for (const char* suf : {"-wal", "-shm", "-journal"}) {
        FILE* f = fopen((dbPath + suf).c_str(), "wb");
        require(f != nullptr, "植入损坏伴生文件");
        fwrite("CORRUPT_SIDECAR_DATA_1234567890", 1, 31, f);
        fclose(f);
    }

    // 3) 以内存无 lines 骨架执行 keepUnrefreshed=false 强制重建（模拟「强制重建索引」）
    gdia::ItemRecord bare = item;
    bare.name.clear();
    bare.lines.clear();
    auto snapBare = std::make_shared<gdia::ItemList>();
    snapBare->push_back(std::make_shared<const gdia::ItemRecord>(bare));
    require(gdia::descRebuild(*snapBare, "", /*keepUnrefreshed=*/false), "强制零复用重建成功");

    // 4) 验证伴生文件已 100% 清除、逻辑脏数据彻底消失、装备可正常查出
    for (const char* suf : {"-wal", "-shm", "-journal"}) {
        require(GetFileAttributesA((dbPath + suf).c_str()) == INVALID_FILE_ATTRIBUTES,
                "强制重建替换后不得残留任何 SQLite 伴生文件");
    }
    gdia::DescQueryParams pDirty;
    pDirty.search = "dirty_garbage";
    gdia::DescQueryIdsResult rDirty;
    require(gdia::descQueryIds(pDirty, rDirty) && rDirty.ok && rDirty.ids.empty(),
            "强制重建后旧库逻辑脏数据被彻底清除");
    gdia::DescQueryParams pAll;
    gdia::DescQueryIdsResult rAll;
    require(gdia::descQueryIds(pAll, rAll) && rAll.ok && rAll.ids == std::vector<uint32_t>{1},
            "强制重建后新库打开无错误且全部装备可正常查出");

    gdia::store_detail::descShutdown();
    printf("  PASS: F5 伴生文件清理与逻辑脏数据零复用清除全部通过\n");
}

}  // namespace

int main(int argc, char** argv) {
    require(sqlite3_threadsafe() != 0, "SQLite 必须开启 THREADSAFE=1");
    printf("SQLite version=%s threadsafe=%d\n", sqlite3_libversion(), sqlite3_threadsafe());

    const std::string root = (argc >= 2) ? std::string(argv[1]) : ".";
    const bool fullStress = (argc >= 3 && strcmp(argv[2], "--stress") == 0);
    const std::string work = root + "\\sqlite-query-" + std::to_string(GetCurrentProcessId());
    makeDir(work);

    testEquivalenceSuite(work);
    testLegacyMigrationAndAsyncConcurrency(work);
    testStressScale(work, fullStress ? 500000 : 10000);
    testDeleteNoSyncVacuumAndResetStopsRebuild(work);
    testForcedRebuildSidecarAndDirtyLogicalCleanup(work);

    printf("SQLite 全量查询等价性、异步落盘与压测全部通过\n");
    return 0;
}
