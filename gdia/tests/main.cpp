// 离线单元测试：只覆盖 core 层纯函数，不需要游戏、不需要 D3D。
// 由 build.ps1 -Test 编译并运行（退出码非 0 即失败）。
#include <cmath>
#include <cstdio>
#include <string>

#include "core/item.h"
#include "core/query.h"
#include "core/text.h"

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

bool near(double a, double b) { return std::fabs(a - b) < 1e-9; }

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

    CHECK(gdia::text::isNameClass(2));
    CHECK(gdia::text::isNameClass(6));
    CHECK(gdia::text::isNameClass(9));
    CHECK(gdia::text::isNameClass(0xD));
    CHECK(!gdia::text::isNameClass(1));
    CHECK(!gdia::text::isNameClass(7));

    gdia::ItemRecord named;
    named.lines = {{2, "普通"}, {4, "^l稀有 名称"}};
    CHECK(gdia::text::rarityOf(named) == 2);   // 取第一行名称类
    gdia::ItemRecord plain;
    plain.lines = {{1, "说明"}};
    CHECK(gdia::text::rarityOf(plain) == 2);   // 没有名称行 → 普通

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

    CHECK(parseLineValue("69-113 物理伤害", lo, hi) && near(lo, 69) && near(hi, 113));
    CHECK(parseLineValue("+134% 流血伤害 [131-151]", lo, hi) && near(lo, 134) && near(hi, 134));
    CHECK(parseLineValue("-20% 火焰抗性", lo, hi) && near(lo, -20) && near(hi, -20));
    CHECK(parseLineValue("每秒攻击 1.93 次", lo, hi) && near(lo, 1.93) && near(hi, 1.93));
    CHECK(parseLineValue("需要玩家等级：90", lo, hi) && near(lo, 90) && near(hi, 90));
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
    legendary.lines = {{6, "名字"}};
    CHECK(gdia::query::rarityIndex(legendary) == 4);
}

}  // namespace

int main() {
    testText();
    testQuery();
    std::printf("core 测试：%d 通过，%d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
