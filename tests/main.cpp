// 离线单元测试：只覆盖 core 层纯函数，不需要游戏、不需要 D3D。
// 由 build.ps1 -Test 编译并运行（退出码非 0 即失败）。
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/item.h"
#include "core/panel_model.h"
#include "core/query.h"
#include "core/session.h"
#include "core/text.h"
#include "game/replica.h"

namespace {

int g_fail = 0;
int g_pass = 0;

void check(bool cond, const char* expr, int line) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("FAIL  行 %d：%s\n", line, expr);
    }
}

#define CHECK(cond) check((cond), #cond, __LINE__)

bool almostEqual(double a, double b) { return std::fabs(a - b) < 1e-9; }

void testText() {
    CHECK(gdia::text::baseName("records/items/gearweapons/melee2h/a12_sword2h001.dbr") ==
          "a12_sword2h001");
    CHECK(gdia::text::baseName("a12_sword2h001") == "a12_sword2h001");
    CHECK(gdia::text::baseName("") == "(空)");

    gdia::ItemRecord r;
    r.baseRecord = "records/items/gearweapons/swords1h/d001_sword.dbr";
    r.prefixRecord = "records/items/lootaffixes/prefix/ao011c_acid_09.dbr";
    r.suffixRecord = "records/items/lootaffixes/suffix/a038d_off_dmg.dbr";
    CHECK(gdia::text::composeName(r) == "d001_sword +ao011c_acid_09 +a038d_off_dmg");

    CHECK(gdia::text::isNameClass(3));
    CHECK(gdia::text::isNameClass(6));
    CHECK(gdia::text::isNameClass(10));
    CHECK(gdia::text::isNameClass(14));
    CHECK(!gdia::text::isNameClass(1));
    CHECK(!gdia::text::isNameClass(2));
    CHECK(!gdia::text::isNameClass(8));
    CHECK(!gdia::text::isNameClass(19));
    CHECK(!gdia::text::isNameClass(66));

    gdia::ItemRecord named;
    named.lines = {{3, "普通"}, {5, "^l稀有 名称"}};
    CHECK(gdia::text::rarityOf(named) == 3);   // 取第一行名称类
    gdia::ItemRecord plain;
    plain.lines = {{1, "说明"}};
    CHECK(gdia::text::rarityOf(plain) == 3);   // 没有名称行 → 普通
    CHECK(gdia::text::displayName(r) == gdia::text::composeName(r));
    plain.name = "已有缓存名称";
    CHECK(gdia::text::displayName(plain) == "已有缓存名称");

    CHECK(gdia::text::stripColorCodes("^y士兵· ^l萨拉查的王者之剑 ^g·天神愤怒") ==
          "士兵· 萨拉查的王者之剑 ·天神愤怒");
    CHECK(gdia::text::stripColorCodes("  纯文本 \r\n") == "纯文本");
    CHECK(gdia::text::stripColorCodes("^n") == "");

    CHECK(gdia::text::containsCI("Sword of Doom", "sword"));
    CHECK(gdia::text::containsCI("物理伤害", "物理"));
    CHECK(!gdia::text::containsCI("abc", "abcd"));
    CHECK(gdia::text::containsCI("abc", ""));
}

void testQuery() {
    using gdia::query::parseLineValue;
    double lo = 0, hi = 0;

    CHECK(parseLineValue("69-113 物理伤害", lo, hi) && almostEqual(lo, 69) && almostEqual(hi, 113));
    CHECK(parseLineValue("+134% 流血伤害 [131-151]", lo, hi) && almostEqual(lo, 134) && almostEqual(hi, 134));
    CHECK(parseLineValue("-20% 火焰抗性", lo, hi) && almostEqual(lo, -20) && almostEqual(hi, -20));
    CHECK(parseLineValue("每秒攻击 1.93 次", lo, hi) && almostEqual(lo, 1.93) && almostEqual(hi, 1.93));
    CHECK(parseLineValue("需要玩家等级：90", lo, hi) && almostEqual(lo, 90) && almostEqual(hi, 90));
    CHECK(!parseLineValue("没有数字", lo, hi));

    gdia::ItemRecord r;
    r.baseRecord = "records/items/gearweapons/swords1h/d001_sword.dbr";
    CHECK(gdia::query::typeKeyOf(r) == "swords1h");

    gdia::ItemRecord shallow;
    shallow.baseRecord = "records/items/foo.dbr";
    CHECK(gdia::query::typeKeyOf(shallow) == "foo.dbr");

    gdia::ItemRecord odd;
    odd.baseRecord = "mods/foo/database/records/x.dbr";
    CHECK(gdia::query::typeKeyOf(odd) == "其他");

    // 路径里带 records/items/ 但后面没有第二段目录时，返回剩余部分（既有行为，钉住）
    gdia::ItemRecord leaf;
    leaf.baseRecord = "mods/foo/records/items/x.dbr";
    CHECK(gdia::query::typeKeyOf(leaf) == "x.dbr");

    gdia::ItemRecord legendary;
    legendary.lines = {{7, "名字"}};
    CHECK(gdia::query::rarityIndex(legendary) == 4);
}

void testCurrentGameTextClasses() {
    // 1.3.1.2 实际入库的飞升戒指：名称类为 7，后面是装备类别和属性行。
    gdia::ItemRecord ring;
    ring.id = 12;
    ring.level = 94;
    ring.baseRecord = "records/items/gearaccessories/rings/d211_ring.dbr";
    ring.name = "d211_ring";   // 旧版缓存中已经落下的错误名称
    ring.lines = {{7, "拜斯迈之权威"}, {66, "飞升 传奇戒指"}, {19, "+43% 宠物伤害"}};
    CHECK(gdia::text::displayName(ring) == "拜斯迈之权威");
    ring.name = gdia::text::displayName(ring);
    CHECK(gdia::text::isNameClass(7));
    CHECK(gdia::text::rarityOf(ring) == 7);
    CHECK(gdia::query::rarityIndex(ring) == 4);

    // 当前版本普通/魔法/稀有/史诗/传奇的名称类为 3..7。
    for (uint32_t cls = 3; cls <= 7; ++cls) {
        gdia::ItemRecord item;
        item.lines = {{cls, "名称"}};
        CHECK(gdia::query::rarityIndex(item) == (int)cls - 3);
    }

    std::vector<gdia::ItemRecord> items = {ring};
    std::vector<std::string> types;
    gdia::panel::buildTypes(items, false, types);
    gdia::panel::Query q;
    for (bool& enabled : q.rar) enabled = false;
    q.rar[4] = true;   // 仅显示传奇时，这枚戒指仍应出现
    const auto rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 1 && rows[0].rarityClass == 7);
    CHECK(rows.size() == 1 && rows[0].label.find("拜斯迈之权威") != std::string::npos);
    q.rar[4] = false;
    q.rar[0] = true;
    CHECK(gdia::panel::compute(items, types, q).empty());   // 不再误归类为普通
}

void testPanelModel() {
    std::vector<gdia::ItemRecord> items(3);
    items[0].id = 1;
    items[0].level = 100;
    items[0].baseRecord = "records/items/gearweapons/swords1h/a.dbr";
    items[0].name = "剑";
    items[0].lines = {{7, "剑"}, {19, "69-113 物理伤害"}};
    items[1].id = 2;
    items[1].level = 10;
    items[1].baseRecord = "records/items/geararmor/chest/b.dbr";
    items[1].name = "甲";
    items[1].lines = {{4, "甲"}, {19, "-20% 火焰抗性"}};
    items[2].id = 3;
    items[2].level = 50;
    items[2].baseRecord = "records/items/gearweapons/swords1h/c.dbr";
    items[2].name = "Sword";
    items[2].lines = {{5, "Sword"}, {19, "134% 流血伤害 [131-151]"}};

    std::vector<std::string> types;
    gdia::panel::buildTypes(items, false, types);
    CHECK(types.size() == 2 && types[0] == "chest" && types[1] == "swords1h");

    gdia::panel::Query q;
    auto rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 3);
    CHECK(rows[0].it->id == 1 && rows[1].it->id == 3 && rows[2].it->id == 2);   // 等级降序
    CHECK(rows[0].label == "Lv100 剑");
    CHECK(rows[0].rarityClass == 7);

    q.search = "SWORD";   // 大小写不敏感；命中 name 与 baseRecord（swords1h 也算）
    rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 2 && rows[0].it->id == 1 && rows[1].it->id == 3);

    q.search = "";
    q.levelMin = 40;
    q.levelMax = 100;
    rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 2);

    q.levelMin = 1;
    q.levelMax = 100;
    q.rar[4] = false;   // 排除传奇
    rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 2);

    q.rar[4] = true;
    q.type = 2;   // "全部" 是 0，>0 才是 types 下标+1
    rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 2);

    q.type = 0;
    q.statName = "物理伤害";
    q.statMin = 100;
    q.statMax = gdia::panel::kStatMaxDefault;
    rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 1);   // 69-113 与 100+ 有交集

    q.statMin = 200;
    rows = gdia::panel::compute(items, types, q);
    CHECK(rows.empty());

    q.statName = "火焰抗性";
    q.statMin = gdia::panel::kStatMinDefault;
    q.statMax = -15;
    rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 2);   // -20 落在 (-inf, -15]

    q.sort = 2;   // 名称升序：Sword / 剑 / 甲（UTF-8 字节序）
    q.statName = "";
    q.statMin = gdia::panel::kStatMinDefault;
    q.statMax = gdia::panel::kStatMaxDefault;
    rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 3 && rows[0].it->id == 3);
}

void testModeSplit() {
    std::vector<gdia::ItemRecord> items(2);
    items[0].id = 1;
    items[0].name = "普通剑";
    items[0].level = 10;
    items[0].baseRecord = "records/items/gearweapons/swords1h/a.dbr";
    items[1].id = 2;
    items[1].name = "专家甲";
    items[1].level = 10;
    items[1].baseRecord = "records/items/geararmor/chest/b.dbr";
    items[1].hardcore = true;

    std::vector<std::string> types;
    gdia::panel::buildTypes(items, false, types);
    CHECK(types.size() == 1 && types[0] == "swords1h");
    gdia::panel::buildTypes(items, true, types);
    CHECK(types.size() == 1 && types[0] == "chest");

    gdia::panel::Query q;
    q.hardcore = true;
    auto rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 2);   // 专家模式只看专家件

    q.hardcore = false;
    gdia::panel::buildTypes(items, false, types);
    rows = gdia::panel::compute(items, types, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 1);   // 普通模式只看普通件
}

void testReplica() {
    // MSVC std::string 的内联/堆两条路径：读回来必须一致
    gdia::MsvcString s{};
    gdia::writeMsvcString(s, "short");
    CHECK(s.size == 5 && s.cap == 15);
    CHECK(gdia::readMsvcString(s) == "short");

    const std::string longName(40, 'x');
    gdia::writeMsvcString(s, longName);
    CHECK(s.size == 40 && s.cap == 40);
    CHECK(gdia::readMsvcString(s) == longName);
    std::free(s.ptr);   // 测试自己释放；生产代码故意不释放（见 README）

    gdia::MsvcWString w{};
    w.size = 3;
    w.buf[0] = L'a';
    w.buf[1] = L'b';
    w.buf[2] = L'c';
    CHECK(gdia::toUtf8(w) == "abc");
}

void testSession() {
    using gdia::session::State;
    using gdia::session::World;
    using gdia::session::step;

    World inWorld;
    inWorld.engineReady = true;
    inWorld.playerAlive = true;

    State s;
    s = step(s, inWorld, true, false);   // F8 开
    CHECK(s.wanted && s.visible && s.paused);

    s = step(s, inWorld, true, false);   // F8 关
    CHECK(!s.wanted && !s.visible && !s.paused);

    World menu;   // 主菜单：不在世界里 → F8 无效、面板隐藏（意图保留）
    menu.engineReady = true;
    s = step(State{true, true, true}, menu, true, false);
    CHECK(s.wanted && !s.visible);

    // 仓库打开：面板强制隐藏，但用户意图保留；仓库关掉后自动回来
    World stash = inWorld;
    stash.stashOpen = true;
    s = step(State{true, true, true}, stash, false, false);
    CHECK(s.wanted && !s.visible);
    s = step(s, inWorld, false, false);
    CHECK(s.visible);

    // 重建期间：ESC 与 F8 都无效
    World busy = inWorld;
    busy.refreshBusy = true;
    s = step(State{true, true, true}, busy, false, true);
    CHECK(s.wanted);
    s = step(State{}, busy, true, false);
    CHECK(!s.wanted);

    // 正常 ESC 收起
    s = step(State{true, true, true}, inWorld, false, true);
    CHECK(!s.wanted && !s.visible && !s.paused);
}

}  // namespace

int main() {
    testText();
    testQuery();
    testCurrentGameTextClasses();
    testPanelModel();
    testModeSplit();
    testReplica();
    testSession();
    std::printf("core 测试：%d 通过，%d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
