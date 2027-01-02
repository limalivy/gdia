// 离线单元测试：只覆盖 core 层逻辑，不需要游戏、不需要 D3D。
// 由 build.ps1 -Test 编译并运行（退出码非 0 即失败）。
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "core/item.h"
#include "core/compare.h"
#include "core/library.h"
#include "core/loot_filter.h"
#include "core/panel_model.h"
#include "core/pinyin.h"
#include "core/query.h"
#include "core/session.h"
#include "../tools/memory_query.h"
#include "core/query_port.h"
#include "core/store_port.h"
#include "core/text.h"
#include "game/abi/msvc_abi.h"

#include "memory_store.h"

namespace {

void reloadFakeLibrary() {
    std::string stamp;
    std::vector<gdia::ItemRecord> copy = g_fakeStored;
    gdia::lib::replaceAll(std::move(copy), stamp);
}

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
    CHECK(gdia::text::stripColorCodes("{^L}☆火焰之心^-★ ^^ &&{^N}&b数值&s ^0保留") ==
          "☆火焰之心★ ^ &\n数值 保留");

    gdia::text::GameText gameText("^y健壮· ^l火焰使者^j☆^L★ ^g·疯狂^-基础色");
    auto span = gameText.next();
    CHECK(span.text == "健壮· " && span.color && span.color->r == 1.0f && span.color->g == 0.871f);
    span = gameText.next();
    CHECK(span.text == "火焰使者" && span.color && span.color->r == 0.570f &&
          span.color->g == 0.797f && span.color->b == 0.0f);
    const auto* lime = span.color;
    span = gameText.next();
    CHECK(span.text == "☆" && span.color == lime);   // 未定义的 ^j 维持颜色
    span = gameText.next();
    CHECK(span.text == "★ " && span.color == lime);  // ^L 与 ^l 相同
    span = gameText.next();
    CHECK(span.text == "·疯狂" && span.color && span.color->g == 0.918f);
    span = gameText.next();
    CHECK(span.text == "基础色" && !span.color);     // ^- 恢复行的默认颜色
    CHECK(!gameText.next());

    CHECK(gdia::text::containsCI("Sword of Doom", "sword"));
    CHECK(gdia::text::containsCI("物理伤害", "物理"));
    CHECK(!gdia::text::containsCI("abc", "abcd"));
    CHECK(gdia::text::containsCI("abc", ""));
}

void testQuery() {
    using gdia::query::parseLineValue;
    using gdia::query::typeLabelOf;
    double lo = 0, hi = 0;

    CHECK(parseLineValue("69-113 物理伤害", lo, hi) && almostEqual(lo, 69) && almostEqual(hi, 113));
    CHECK(parseLineValue("1,050 生命", lo, hi) && almostEqual(lo, 1050) && almostEqual(hi, 1050));
    CHECK(parseLineValue("10% - 20% 火焰伤害", lo, hi) && almostEqual(lo, 10) && almostEqual(hi, 20));
    CHECK(parseLineValue("+12,345.5 ~ 15,000.5 伤害", lo, hi) && almostEqual(lo, 12345.5) && almostEqual(hi, 15000.5));
    CHECK(parseLineValue("[冰弹] +45% 冰霜伤害 [40-50]", lo, hi) && almostEqual(lo, 45) && almostEqual(hi, 45));
    CHECK(parseLineValue("+134% 流血伤害 [131-151]", lo, hi) && almostEqual(lo, 134) && almostEqual(hi, 134));
    CHECK(parseLineValue("-20% 火焰抗性", lo, hi) && almostEqual(lo, -20) && almostEqual(hi, -20));
    CHECK(parseLineValue("每秒攻击 1.93 次", lo, hi) && almostEqual(lo, 1.93) && almostEqual(hi, 1.93));
    CHECK(parseLineValue("需要玩家等级：90", lo, hi) && almostEqual(lo, 90) && almostEqual(hi, 90));
    CHECK(!parseLineValue("没有数字", lo, hi));

    // C05：descUpsert 失败时主库仍成功但登记索引缺口计数
    {
        g_fakeStored.clear();
        g_fakeNextId = 1;
        g_fakeDescUpsertFails = true;
        reloadFakeLibrary();
        gdia::ItemRecord item;
        item.baseRecord = "records/items/gearaccessories/rings/c05.dbr";
        CHECK(gdia::lib::add(item, "s1") && gdia::lib::descIndexFailedCount() == 1);
        gdia::lib::clearDescIndexFailed();
        CHECK(gdia::lib::descIndexFailedCount() == 0);
        g_fakeDescUpsertFails = false;
    }

    gdia::ItemRecord r;
    r.baseRecord = "records/items/gearweapons/swords1h/d001_sword.dbr";
    CHECK(typeLabelOf(r) == "单手剑");
    CHECK(typeLabelOf(r, "WeaponMelee_Dagger") == "匕首");   // 实际装备类优先于目录

    gdia::ItemRecord upgraded;
    upgraded.baseRecord = "records/items/upgraded/gearaccessories/rings/a.dbr";
    CHECK(typeLabelOf(upgraded) == "戒指");

    const struct { const char* path; const char* recordClass; const char* label; } types[] = {
        {"records/storyelements/signs/signt.dbr", "ArmorProtective_Chest", "胸甲"},
        {"records/storyelements/signs/signf.dbr", "ArmorProtective_Feet", "靴子"},
        {"records/storyelements/signs/signs.dbr", "ArmorProtective_Shoulders", "护肩"},
        {"records/storyelements/signs/signh.dbr", "ArmorProtective_Head", "头盔"},
        {"records/endlessdungeon/items/a001_ring.dbr", "ArmorJewelry_Ring", "戒指"},
    };
    for (const auto& type : types) {
        gdia::ItemRecord item;
        item.baseRecord = type.path;
        CHECK(typeLabelOf(item, type.recordClass) == type.label);
    }

    gdia::ItemRecord shallow;
    shallow.baseRecord = "records/items/foo.dbr";
    CHECK(typeLabelOf(shallow) == "其他");

    gdia::ItemRecord odd;
    odd.baseRecord = "mods/foo/database/records/x.dbr";
    CHECK(typeLabelOf(odd, "未知类") == "其他");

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
    gdia::DescQueryParams q;
    for (bool& enabled : q.rar) enabled = false;
    q.rar[4] = true;   // 仅显示传奇时，这枚戒指仍应出现
    const auto rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 1 && rows[0].rarityClass == 7);
    CHECK(rows.size() == 1 && rows[0].label.find("拜斯迈之权威") != std::string::npos);
    q.rar[4] = false;
    q.rar[0] = true;
    CHECK(gdia::panel::compute(items, q).empty());   // 不再误归类为普通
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
    CHECK(types.size() == 2 && types[0] == "单手剑" && types[1] == "胸甲");

    gdia::DescQueryParams q;
    auto rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 3);
    CHECK(rows[0].it->id == 1 && rows[1].it->id == 3 && rows[2].it->id == 2);   // 等级降序
    CHECK(rows[0].label == "Lv100 剑");
    CHECK(rows[0].rarityClass == 7);

    q.search = "SWORD";   // 大小写不敏感；命中 name 与 baseRecord（swords1h 也算）
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 2 && rows[0].it->id == 1 && rows[1].it->id == 3);

    q.search = "";
    q.levelMin = 40;
    q.levelMax = 100;
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 2);

    q.levelMin = 1;
    q.levelMax = 100;
    q.rar[4] = false;   // 排除传奇
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 2);

    q.rar[4] = true;
    q.typeLabel = types.front();
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 2);

    q.typeLabel.clear();
    q.statName = "物理伤害";
    q.statMin = 100;
    q.statMax = gdia::panel::kStatMaxDefault;
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 1);   // 69-113 与 100+ 有交集

    q.statMin = 200;
    rows = gdia::panel::compute(items, q);
    CHECK(rows.empty());

    q.statName = "火焰抗性";
    q.statMin = gdia::panel::kStatMinDefault;
    q.statMax = -15;
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 2);   // -20 落在 (-inf, -15]

    q.sort = 2;   // 名称升序：Sword / 剑 / 甲（UTF-8 字节序）
    q.statName = "";
    q.statMin = gdia::panel::kStatMinDefault;
    q.statMax = gdia::panel::kStatMaxDefault;
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 3 && rows[0].it->id == 3);
}

void testEquipmentPropertyFilters() {
    std::vector<gdia::ItemRecord> items(4);
    for (size_t i = 0; i < items.size(); ++i) {
        items[i].id = (uint32_t)i + 1;
        items[i].level = 10;
    }
    items[0].level = 1;
    items[0].enchantmentRecord = "augment.dbr";   // 增幅与镶嵌是独立字段
    items[1].materiaRecord = "component.dbr";
    items[2].ascendant1 = "ascendant.dbr";
    items[3].materiaRecord = "component.dbr";
    items[3].ascendant2 = "ascendant2h.dbr";

    gdia::DescQueryParams q;
    CHECK(gdia::panel::compute(items, q).size() == 4);

    q.socketedOnly = true;
    auto rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 2 && rows[0].it->id == 4 && rows[1].it->id == 2);

    q.socketedOnly = false;
    q.ascendedOnly = true;
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 2 && rows[0].it->id == 4 && rows[1].it->id == 3);

    q.socketedOnly = true;
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 4);   // 两项都勾选时同时满足

    q.pinnedId = 1;
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 2 && rows[0].it->id == 4 && rows[1].it->id == 1);

    q.levelMin = 2;
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 4);   // 固定件继续参与等级筛选

    q.levelMin = 1;
    q.pinnedId = 0;
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 4);   // 取消固定后重新参与两项筛选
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
    CHECK(types.size() == 1 && types[0] == "单手剑");
    gdia::panel::buildTypes(items, true, types);
    CHECK(types.size() == 1 && types[0] == "胸甲");

    gdia::DescQueryParams q;
    q.hardcore = true;
    auto rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 2);   // 专家模式只看专家件

    q.hardcore = false;
    gdia::panel::buildTypes(items, false, types);
    rows = gdia::panel::compute(items, q);
    CHECK(rows.size() == 1 && rows[0].it->id == 1);   // 普通模式只看普通件
}

void testLibraryNotifications() {
    g_fakeStored.clear();
    g_fakeRemoveFails = false;
    reloadFakeLibrary();
    gdia::ItemRecord item;
    item.name = "测试戒指";
    item.level = 94;
    item.baseRecord = "records/items/gearaccessories/rings/d211_ring.dbr";
    CHECK(gdia::lib::add(item, "offline"));
    const auto availableSnapshot = gdia::lib::snapshot(nullptr);
    const auto before = gdia::lib::version();
    CHECK(gdia::lib::enqueueInsert(item.id));
    CHECK(gdia::lib::version() > before);   // 点击后，UI 快照必须立即失效
    const auto queuedSnapshot = gdia::lib::snapshot(nullptr);
    CHECK(queuedSnapshot->size() == 1 && queuedSnapshot->front()->returnState == gdia::ReturnState::Queued);
    CHECK(gdia::panel::itemLabel(*queuedSnapshot->front()).find("[待入仓] ") == 0);
    CHECK(availableSnapshot->front()->returnState == gdia::ReturnState::Available);   // 旧快照仍不可变
    CHECK(availableSnapshot->front().get() != queuedSnapshot->front().get());         // 变更条目写时复制，互不污染
    CHECK(!gdia::lib::enqueueInsert(item.id) && gdia::lib::pendingCount() == 1);
    CHECK(!gdia::lib::enqueueInsert(99999));
    gdia::ItemRecord current;
    CHECK(gdia::lib::updateDisplay(item.id, item.level, "更新后的戒指名称", {}));
    CHECK(gdia::lib::read(item.id, current) && current.returnState == gdia::ReturnState::Queued);
    CHECK(gdia::lib::markReturned(item.id));   // 模拟游戏 AddItem 确认成功
    CHECK(gdia::lib::pendingCount() == 0 && !gdia::lib::enqueueInsert(item.id));
    CHECK(gdia::lib::remove(item.id));
    CHECK(gdia::lib::count() == 0 && gdia::lib::snapshot(nullptr)->empty() && gdia::lib::ids().empty());
    CHECK(!gdia::lib::read(item.id, current) && g_fakeStored.empty());
    const auto returnedSnapshot = gdia::lib::snapshot(nullptr);
    CHECK(returnedSnapshot->empty());   // 成功后直接从列表移除，不保留历史行
    CHECK(!gdia::lib::enqueueInsert(item.id));
    std::vector<std::string> types;
    gdia::panel::buildTypes(*queuedSnapshot, false, types);
    gdia::DescQueryParams q;
    auto rows = gdia::panel::compute(*queuedSnapshot, q);
    CHECK(rows.size() == 1 && rows.front().label.find("[待入仓] ") == 0);
    q.hardcore = true;
    CHECK(gdia::panel::compute(*queuedSnapshot, q).empty());
    reloadFakeLibrary();
    CHECK(gdia::lib::snapshot(nullptr)->empty());   // 重启不把已回填的装备重新加载进来

    auto legacyStack = item;
    legacyStack.stackSize = 4;
    CHECK(gdia::lib::add(legacyStack, "offline"));
    CHECK(!gdia::lib::enqueueInsert(legacyStack.id) && gdia::lib::pendingCount() == 0);
    CHECK(gdia::lib::read(legacyStack.id, current) && current.stackSize == 4 &&
          current.returnState == gdia::ReturnState::Available);
    CHECK(gdia::lib::remove(legacyStack.id));

    CHECK(gdia::lib::add(item, "offline") && gdia::lib::enqueueInsert(item.id));
    gdia::lib::pendingDrop(item.id);
    CHECK(gdia::lib::read(item.id, current) && current.returnState == gdia::ReturnState::Available);
    CHECK(gdia::lib::enqueueInsert(item.id) && gdia::lib::pendingCount() == 1);
    gdia::lib::pendingPop();
    CHECK(!gdia::lib::pendingCount() && gdia::lib::enqueueInsert(item.id));
    reloadFakeLibrary();   // 未回填的装备仍在本地，重启后恢复可取回
    CHECK(gdia::lib::read(item.id, current) && current.returnState == gdia::ReturnState::Available);
    CHECK(gdia::lib::snapshot(nullptr)->size() == 1);
    CHECK(gdia::lib::enqueueInsert(item.id));
    CHECK(gdia::lib::markReturned(item.id));
    g_fakeRemoveFails = true;
    CHECK(!gdia::lib::remove(item.id));   // 游戏已收到装备，但本地清块失败
    gdia::lib::pendingDrop(item.id);
    CHECK(gdia::lib::read(item.id, current) && current.returnState == gdia::ReturnState::Returned);
    CHECK(!gdia::lib::enqueueInsert(item.id) && gdia::lib::pendingCount() == 0);
    CHECK(gdia::lib::count() == 1 && g_fakeStored.size() == 1);   // 不静默删掉磁盘对应的记录
    CHECK(gdia::lib::updateDisplay(item.id, item.level, "更新后的戒指名称", {}));
    CHECK(gdia::lib::read(item.id, current) && current.returnState == gdia::ReturnState::Returned);
    g_fakeRemoveFails = false;
    CHECK(gdia::lib::remove(item.id));
    CHECK(gdia::lib::snapshot(nullptr)->empty());
    CHECK(!gdia::lib::remove(item.id));

    // 二分查找、只读元信息、原地更新文本与模式统计
    gdia::ItemRecord n1 = item;
    n1.hardcore = false;
    n1.lines = {{7, "普通剑"}, {19, "+10 伤害"}};
    gdia::ItemRecord h1 = item;
    h1.hardcore = true;
    h1.lines = {{7, "专家盾"}};
    CHECK(gdia::lib::add(n1, "offline") && gdia::lib::add(h1, "offline"));
    const auto sharedBefore = gdia::lib::snapshot(nullptr);
    CHECK(gdia::lib::enqueueInsert(n1.id));
    const auto sharedAfter = gdia::lib::snapshot(nullptr);
    // 不可变共享快照：修改 n1 时只替换 n1 的指针，未修改的 h1 与旧快照共享同一对象地址（零深拷贝）
    CHECK(sharedBefore->size() == 2 && sharedAfter->size() == 2);
    CHECK((*sharedBefore)[0].get() != (*sharedAfter)[0].get());
    CHECK((*sharedBefore)[1].get() == (*sharedAfter)[1].get());
    size_t nNormal = 0, nHard = 0;
    gdia::lib::countByMode(nNormal, nHard);
    CHECK(nNormal == 1 && nHard == 1);
    CHECK(gdia::lib::contains(n1.id) && gdia::lib::contains(h1.id) && !gdia::lib::contains(999999));

    gdia::ItemRecord noLines;
    CHECK(gdia::lib::read(n1.id, noLines, false));
    CHECK(noLines.id == n1.id && noLines.baseRecord == n1.baseRecord && noLines.lines.empty());
    CHECK(gdia::lib::updateDisplay(n1.id, 100, "刷新后名称", {{7, "刷新后名称"}}));
    CHECK(gdia::lib::read(n1.id, current));
    CHECK(current.level == 100 && current.name == "刷新后名称" && current.lines.size() == 1 &&
          current.returnState == gdia::ReturnState::Queued);
    const auto refreshedSnapshot = gdia::lib::snapshot(nullptr);
    CHECK((*sharedAfter)[0]->level == n1.level && (*sharedAfter)[0]->lines.size() == 2);
    CHECK((*refreshedSnapshot)[0]->level == 100 && (*refreshedSnapshot)[0]->lines.size() == 1 &&
          (*refreshedSnapshot)[0]->lines[0].text == "刷新后名称");

    gdia::lib::clearAllLines();
    const auto released = gdia::lib::snapshot(nullptr);
    CHECK((*released)[0]->lines.capacity() == 0 && (*released)[1]->lines.capacity() == 0);
    CHECK((*released)[0]->name == "刷新后名称" && (*released)[0]->returnState == gdia::ReturnState::Queued);
    CHECK((*refreshedSnapshot)[0]->lines.size() == 1 && (*refreshedSnapshot)[1]->lines.size() == 1);

    CHECK(gdia::lib::enqueueInsert(h1.id) && gdia::lib::pendingCount() == 2);
    CHECK(gdia::lib::remove(h1.id) && gdia::lib::pendingContains(n1.id));
    CHECK(!gdia::lib::pendingContains(h1.id) && gdia::lib::pendingCount() == 1);

    gdia::ItemRecord replacedItem = item;
    replacedItem.id = 99;
    replacedItem.name = "替换装备";
    std::string stampOut;
    gdia::lib::replaceAll({replacedItem}, stampOut);
    CHECK(gdia::lib::contains(99) && gdia::lib::read(99, current) && current.name == "替换装备");
    reloadFakeLibrary();
}

void testLibraryCapacityLimit() {
    CHECK(gdia::lib::kMaxItems == 500000);
    CHECK(gdia::lib::maxItems() == 500000);

    g_fakeStored.clear();
    g_fakeRemoveFails = false;
    gdia::lib::setMaxItemsForTest(3);
    reloadFakeLibrary();
    CHECK(gdia::lib::count() == 0 && !gdia::lib::isFull());

    gdia::ItemRecord item;
    item.name = "上限测试装备";
    item.level = 94;
    item.baseRecord = "records/items/gearaccessories/rings/d211_ring.dbr";

    // 普通 + 专家共享总上限：第 1、2、3 件正常存入，第 3 件后立即满上限
    gdia::ItemRecord a = item;
    gdia::ItemRecord b = item;
    b.hardcore = true;
    gdia::ItemRecord c = item;
    CHECK(gdia::lib::add(a, "offline") && !gdia::lib::isFull());
    CHECK(gdia::lib::add(b, "offline") && !gdia::lib::isFull());
    CHECK(gdia::lib::add(c, "offline") && gdia::lib::count() == 3 && gdia::lib::isFull());

    // 达到上限后继续存入被拒，不写盘、不增加版本
    const uint64_t verAtFull = gdia::lib::version();
    gdia::ItemRecord overflow = item;
    CHECK(!gdia::lib::add(overflow, "offline"));
    CHECK(gdia::lib::count() == 3 && g_fakeStored.size() == 3 && gdia::lib::version() == verAtFull);

    // 取回/移除 1 件使总数小于上限后，立即恢复可存入
    CHECK(gdia::lib::remove(b.id));
    CHECK(gdia::lib::count() == 2 && !gdia::lib::isFull());
    gdia::ItemRecord d = item;
    CHECK(gdia::lib::add(d, "offline") && gdia::lib::count() == 3 && gdia::lib::isFull());

    // 已有超限存档初始化时不截断数据，只禁止新增；降回上限以下后自动恢复
    gdia::ItemRecord extra = item;
    extra.id = 1000;
    g_fakeStored.push_back(extra);
    reloadFakeLibrary();
    CHECK(gdia::lib::count() == 4 && gdia::lib::isFull());
    CHECK(!gdia::lib::add(overflow, "offline"));
    CHECK(gdia::lib::remove(extra.id) && gdia::lib::count() == 3 && gdia::lib::isFull());
    CHECK(gdia::lib::remove(a.id) && gdia::lib::count() == 2 && !gdia::lib::isFull());
    gdia::ItemRecord e = item;
    CHECK(gdia::lib::add(e, "offline") && gdia::lib::count() == 3 && gdia::lib::isFull());

    gdia::lib::setMaxItemsForTest(0);
    CHECK(gdia::lib::maxItems() == 500000);
    g_fakeStored.clear();
    reloadFakeLibrary();
}

void testStatusLabels() {
    gdia::ItemRecord item;
    item.level = 94;
    for (int i = 0; i < 160; ++i) item.name += "超长名称";
    item.returnState = gdia::ReturnState::Returned;
    const auto pinned = gdia::panel::itemLabel(item, true);
    CHECK(pinned.find("[已固定] [已取回] ") == 0);
    CHECK(pinned.find(item.name) != std::string::npos);   // 不再用 300 字节数组截断 UTF-8 名称
    CHECK(gdia::panel::itemLabel(item).find("[已取回] ") == 0);
    item.returnState = gdia::ReturnState::Queued;
    CHECK(gdia::panel::itemLabel(item, true).find("[已固定] [待入仓] ") == 0);
    CHECK(gdia::panel::itemLabel(item).find("[待入仓] ") == 0);
    item.returnState = gdia::ReturnState::Available;
    CHECK(gdia::panel::itemLabel(item, true).find("[已固定] Lv94") == 0);
    CHECK(gdia::panel::itemLabel(item).find('[') == std::string::npos);

    // 列表和详情使用同一行原始名称，包括每段颜色和名称类。
    const std::string coloredName = "^y健壮· ^l火焰使者 ^g·疯狂";
    gdia::ItemRecord rare;
    rare.level = 94;
    rare.name = "旧缓存名称";
    rare.lines = {{3, ""}, {5, coloredName}, {66, "稀有匕首"}};
    const std::vector<gdia::ItemRecord> items = {rare};
    const auto rows = gdia::panel::compute(items, {});
    CHECK(rows.size() == 1 && rows[0].label == "Lv94  " + coloredName);
    CHECK(rows.size() == 1 && rows[0].rarityClass == 5);
    CHECK(gdia::panel::itemLabel(rare, true) == "[已固定] Lv94  " + coloredName);
    rare.lines[1].text += "{^n}☆";
    const std::vector<gdia::ItemRecord> multiline = {rare};
    const auto splitRows = gdia::panel::compute(multiline, {});
    CHECK(splitRows.size() == 1 && splitRows[0].labelLines == 2);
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
    gdia::freeMsvcString(s);
    CHECK(s.size == 0 && s.cap == 15);
    gdia::freeMsvcString(s);   // 重复释放应安全无副作用

    // >= 4096 B 大块（MSVC _Allocate<16> 32 字节对齐头）分配与释放
    const std::string hugeStr(5000, 'h');
    gdia::writeMsvcString(s, hugeStr);
    CHECK(s.size == 5000 && s.cap == 5000 && (reinterpret_cast<uintptr_t>(s.ptr) & 0x1Fu) == 0);
    gdia::freeMsvcString(s);
    CHECK(s.size == 0 && s.cap == 15);

    gdia::Replica rep{};
    gdia::initReplica(rep);
    CHECK(rep.baseRecord.cap == 15 && rep.ascendant2.cap == 15);
    gdia::writeMsvcString(rep.baseRecord, longName);
    gdia::writeMsvcString(rep.prefixRecord, "short");
    gdia::freeReplica(rep);
    CHECK(rep.baseRecord.size == 0 && rep.baseRecord.cap == 15 &&
          rep.prefixRecord.size == 0 && rep.prefixRecord.cap == 15);

    gdia::MsvcWString w{};
    w.size = 3;
    w.cap = 7;
    w.buf[0] = L'a';
    w.buf[1] = L'b';
    w.buf[2] = L'c';
    CHECK(gdia::toUtf8(w) == "abc");

    // mem::vector<GameTextLine>（>= 64 槽即 >= 4096 B，命中 MSVC 大块对齐路径）复用与彻底释放
    constexpr size_t kCap = 80;
    auto* buf = static_cast<gdia::GameTextLineW*>(gdia::msvcAllocate(kCap * sizeof(gdia::GameTextLineW)));
    CHECK(buf != nullptr && (reinterpret_cast<uintptr_t>(buf) & 0x1Fu) == 0);
    std::memset(buf, 0, kCap * sizeof(gdia::GameTextLineW));
    gdia::MsvcGameTextVector vec{buf, buf + 2, buf + kCap};
    buf[0].textClass = 1;
    buf[0].text.cap = 7;
    buf[0].text.size = 2;
    buf[0].text.buf[0] = L'O';
    buf[0].text.buf[1] = L'K';
    buf[1].textClass = 2;
    buf[1].text.cap = 64;
    buf[1].text.size = 16;
    buf[1].text.ptr = static_cast<wchar_t*>(gdia::msvcAllocate((buf[1].text.cap + 1) * sizeof(wchar_t)));
    CHECK(buf[1].text.ptr != nullptr);
    for (size_t i = 0; i < 16; ++i) buf[1].text.ptr[i] = L'Z';
    buf[1].text.ptr[16] = 0;
    CHECK(gdia::toUtf8(buf[1].text) == std::string(16, 'Z'));

    gdia::clearGameTextVector(vec);
    CHECK(vec.begin == buf && vec.end == buf && vec.capEnd == buf + kCap);
    CHECK(buf[1].text.size == 0 && buf[1].text.cap == 7);
    gdia::freeGameTextVector(vec);
    CHECK(vec.begin == nullptr && vec.end == nullptr && vec.capEnd == nullptr);
    gdia::freeGameTextVector(vec);   // 重复释放安全
}

void testSession() {
    using gdia::session::State;
    using gdia::session::World;
    using gdia::session::step;

    World inWorld;
    inWorld.playerAlive = true;

    State s;
    s = step(s, inWorld, true, false);   // F8 开
    CHECK(s.wanted && s.visible);

    s = step(s, inWorld, true, false);   // F8 关
    CHECK(!s.wanted && !s.visible);

    World menu;   // 主菜单：不在世界里 → F8 无效、面板隐藏（意图保留）
    s = step(State{true, true}, menu, true, false);
    CHECK(s.wanted && !s.visible);

    // 仓库打开：面板强制隐藏，但用户意图保留；仓库关掉后自动回来
    World stash = inWorld;
    stash.stashOpen = true;
    s = step(State{true, true}, stash, false, false);
    CHECK(s.wanted && !s.visible);
    s = step(s, inWorld, false, false);
    CHECK(s.visible);

    // 重建期间（P3）：ESC 与 F8 均不受阻塞，允许玩家随时开关面板存取装备
    World busy = inWorld;
    busy.refreshBusy = true;
    s = step(State{true, true}, busy, false, true);
    CHECK(!s.wanted && !s.visible);
    s = step(State{}, busy, true, false);
    CHECK(s.wanted && s.visible);

    // 正常 ESC 收起
    s = step(State{true, true}, inWorld, false, true);
    CHECK(!s.wanted && !s.visible);
}

}  // namespace

static void testGroupedView() {
    gdia::ItemRecord first;
    first.id = 1;
    first.level = 75;
    first.stackSize = 1;
    first.baseRecord = "records/items/test_sword.dbr";
    first.lines = {{8, "-3% 火焰抗性 [1-5]"}, {8, "+6% 冰冷抗性"}, {8, "+9% 冰冷抗性"}};
    gdia::ItemRecord second = first;
    second.id = 2;
    second.seed = 10009;
    second.lines = {{8, "+2% 火焰抗性 [1-5]"}, {8, "+7% 冰冷抗性"}, {8, "+5% 冰冷抗性"}};
    gdia::ItemRecord third = first;
    third.id = 3;
    third.materiaRecord = "records/items/test_materia.dbr";
    third.returnState = gdia::ReturnState::Queued;
    gdia::ItemList items;
    for (const auto* r : {&first, &second, &third}) items.push_back(std::make_shared<const gdia::ItemRecord>(*r));
    const auto groups = gdia::panel::groupMatches(items, {3, 2, 1}, 0, true);
    CHECK(groups.ids == std::vector<uint32_t>({2, 3}));
    CHECK(groups.members.at(2) == std::vector<uint32_t>({2, 1}));
    CHECK(gdia::panel::groupMatches(items, {3, 2, 1}, 1, false).members.empty());
    CHECK(gdia::panel::groupMatches(items, {1, 3}, 0, false).members.empty());

    // stackSize 0 与 1 视作非堆叠单件合并；按数量排序优先按 memberCount 降序
    gdia::ItemRecord zeroStack = first;
    zeroStack.id = 4;
    zeroStack.stackSize = 0;
    gdia::ItemRecord bigStack;
    bigStack.id = 5;
    bigStack.baseRecord = "records/items/test_stack.dbr";
    bigStack.stackSize = 99;
    gdia::ItemList mixItems = items;
    mixItems.push_back(std::make_shared<const gdia::ItemRecord>(zeroStack));
    mixItems.push_back(std::make_shared<const gdia::ItemRecord>(bigStack));
    const auto gNorm = gdia::panel::groupMatches(mixItems, {5, 4, 2, 1}, 0, true);
    CHECK(gNorm.members.count(4) == 1 && gNorm.members.at(4).size() == 3);  // id 4(stack=0), 2(stack=1), 1(stack=1) 合并为同组
    CHECK(!gNorm.ids.empty() && gNorm.ids.front() == 4);  // 3 件单装排在 1 条 99 堆叠前

    // 列表模式不合并同类装备：全部单独显示且 members 为空
    const auto uPlain = gdia::panel::ungroupedMatches(mixItems, {5, 4, 2, 1}, false);
    CHECK(uPlain.ids == std::vector<uint32_t>({5, 4, 2, 1}));
    CHECK(uPlain.members.empty());
    const auto uByCount = gdia::panel::ungroupedMatches(mixItems, {5, 4, 2, 1}, true);
    CHECK(uByCount.ids == std::vector<uint32_t>({4, 2, 1, 5}));
    CHECK(uByCount.members.empty());

    // 同款装备进入 Queued（待入仓）后仍保留在原分组内，不拆组、不改变代表件与数量排序；
    // 仅 Returned（[E505] 补删中）独立显示，避免已物理入仓的残留混入同款组。
    gdia::ItemRecord queuedCopy = first;
    queuedCopy.id = 6;
    queuedCopy.returnState = gdia::ReturnState::Queued;
    gdia::ItemRecord returnedCopy = first;
    returnedCopy.id = 7;
    returnedCopy.returnState = gdia::ReturnState::Returned;
    gdia::ItemList stateItems;
    for (const auto* r : {&first, &second, &queuedCopy, &returnedCopy})
        stateItems.push_back(std::make_shared<const gdia::ItemRecord>(*r));
    const auto gQueued = gdia::panel::groupMatches(stateItems, {6, 2, 1, 7}, 0, true);
    CHECK(gQueued.ids == std::vector<uint32_t>({6, 7}));
    CHECK(gQueued.members.size() == 1 && gQueued.members.at(6) == std::vector<uint32_t>({6, 2, 1}));
    const auto uQueuedByCount = gdia::panel::ungroupedMatches(stateItems, {6, 2, 1, 7}, true);
    CHECK(uQueuedByCount.ids == std::vector<uint32_t>({6, 2, 1, 7}));

    const auto rows = gdia::compare::buildRows({&first, &second});
    CHECK(rows.size() == 3);
    if (rows.size() == 3) {
        using gdia::compare::ValueMark;
        CHECK(rows[0].marks == std::vector<ValueMark>({ValueMark::Min, ValueMark::Max}));
        CHECK(gdia::compare::sortColumns(rows, 1, true) == std::vector<int>({1, 0}));
        CHECK(gdia::compare::sortColumns(rows, 2, true) == std::vector<int>({0, 1}));
    }
    double value = 0;
    CHECK(gdia::compare::rankValue(first.lines[0].text, value) && value == -3);
}

static void testComparison() {
    using gdia::compare::ValueMark;
    gdia::ItemRecord first, second;
    first.id = 11;
    second.id = 22;
    first.lines = {
        {7, "测试装备甲"},
        {17, "10 - 30 火焰伤害 [8-45]"},
        {22, "+4% 施法速度"},
        {32, "-6% 闪电抗性"},
        {19, "+6% 冰冷抗性 [5-8]"},
        {19, "需要玩家等级：70"},
        {19, "+9% 冰冻抗性"},
        {19, "获得测试技能"},
    };
    second.lines = {
        {7, "测试装备乙"},
        {17, "20-25 火焰伤害 [18-50]"},
        {22, "+7% 施法速度"},
        {32, "-2% 闪电抗性"},
        {19, "+6% 冰冷抗性 [4-9]"},
        {19, "需要玩家等级：71"},
        {19, "+9% 冰冻抗性"},
        {19, "+12 体格"},
    };
    const auto rows = gdia::compare::buildRows({&first, &second});
    const auto summary = gdia::compare::summarize(rows);
    CHECK(rows.size() == 8);
    // 火焰伤害 / 施法速度 / 闪电抗性 / 玩家等级 4 项存在数值差异；冰冷抗性同值不标；2 项单件独有；冰冻抗性一致
    CHECK(summary.differences == 7 && summary.exclusive == 2 && summary.ranked == 4);

    const auto rowOf = [&](const char* label) {
        return std::find_if(rows.begin(), rows.end(), [&](const auto& row) { return row.label == label; });
    };
    const auto damage = rowOf("火焰伤害");
    const auto speed = rowOf("施法速度 (%)");
    const auto resistance = rowOf("闪电抗性 (%)");
    const auto reqLevel = rowOf("需要玩家等级：");
    const auto tied = rowOf("冰冷抗性 (%)");
    const auto same = rowOf("冰冻抗性 (%)");
    CHECK(damage != rows.end() && damage->marks == std::vector<ValueMark>({ValueMark::Min, ValueMark::Max}));
    CHECK(speed != rows.end() && speed->marks == std::vector<ValueMark>({ValueMark::Min, ValueMark::Max}));
    CHECK(resistance != rows.end() && resistance->marks == std::vector<ValueMark>({ValueMark::Min, ValueMark::Max}));
    CHECK(reqLevel != rows.end() && reqLevel->marks == std::vector<ValueMark>({ValueMark::Min, ValueMark::Max}));
    CHECK(tied != rows.end() && !tied->consistent &&
          tied->marks == std::vector<ValueMark>({ValueMark::None, ValueMark::None}));
    CHECK(same != rows.end() && same->consistent);
    if (damage != rows.end() && speed != rows.end()) {
        const auto index = static_cast<size_t>(damage - rows.begin());
        CHECK(gdia::compare::sortColumns(rows, index, true) == std::vector<int>({1, 0}));
        CHECK(gdia::compare::sortColumns(rows, index, false) == std::vector<int>({0, 1}));
    }

    // 三件及并列极值回归：仅最大标 Max、仅最小标 Min、中间值不标；并列极值均标注
    gdia::ItemRecord rNeg1, rPos, rNeg2, rPosTie;
    rNeg1.lines = {{19, "-6% 闪电抗性"}};
    rPos.lines = {{19, "+2% 闪电抗性"}};
    rNeg2.lines = {{19, "-10% 闪电抗性"}};
    rPosTie.lines = {{19, "+2% 闪电抗性"}};
    const auto pairRows = gdia::compare::buildRows({&rNeg1, &rPos});
    const auto trioRows = gdia::compare::buildRows({&rNeg1, &rPos, &rNeg2});
    const auto tieRows = gdia::compare::buildRows({&rNeg1, &rPos, &rNeg2, &rPosTie});
    CHECK(pairRows.size() == 1 && pairRows[0].marks == std::vector<ValueMark>({ValueMark::Min, ValueMark::Max}));
    CHECK(trioRows.size() == 1 &&
          trioRows[0].marks == std::vector<ValueMark>({ValueMark::None, ValueMark::Max, ValueMark::Min}));
    CHECK(tieRows.size() == 1 &&
          tieRows[0].marks ==
              std::vector<ValueMark>({ValueMark::None, ValueMark::Max, ValueMark::Min, ValueMark::Max}));

    // 百分比与平值不混行；千分位逗号、中置浮动区间与多语言纯数值提取（零语言关键词硬编码）
    CHECK(gdia::compare::alignKey("+10% 攻击能力") != gdia::compare::alignKey("+10 攻击能力"));
    double value = 0;
    CHECK(gdia::compare::alignKey("-8 ~ -3 伤害") == gdia::compare::alignKey("4-8 伤害"));
    CHECK(gdia::compare::alignKey("5%-8% 伤害") == gdia::compare::alignKey("6 - 9% 伤害"));
    CHECK(gdia::compare::alignKey("+3 [冰弹] 技能等级") != gdia::compare::alignKey("+3 [火弹] 技能等级"));
    CHECK(gdia::compare::rankValue("-8 ~ -3 伤害 [-10--1]", value) && almostEqual(value, -5.5));
    CHECK(gdia::compare::rankValue("+3.5% 伤害 [1.5-4.5]", value) && almostEqual(value, 3.5));
    CHECK(gdia::compare::rankValue("+3.5% 伤害 [1.5%-4.5%]", value) && almostEqual(value, 3.5));
    CHECK(gdia::compare::rankValue("+1,050 生命值", value) && almostEqual(value, 1050.0));
    CHECK(gdia::compare::rankValue("+15% [10-20] 火焰抗性", value) && almostEqual(value, 15.0));
    CHECK(gdia::compare::rankValue("300 火焰持续伤害（3 秒）", value) && almostEqual(value, 300.0));
    CHECK(gdia::compare::rankValue("300 Burn Damage over 3 Seconds", value) && almostEqual(value, 300.0));
    CHECK(gdia::compare::rankValue("300 Verbrennungsschaden über 3 Sekunden", value) && almostEqual(value, 300.0));
    CHECK(gdia::compare::rankValue("300 ед. урона горением за 3 сек.", value) && almostEqual(value, 300.0));
    CHECK(gdia::compare::rankValue("10 - 20 Burn Damage over 3 Seconds", value) && almostEqual(value, 15.0));
    CHECK(gdia::compare::rankValue("Required Player Level: 70", value) && almostEqual(value, 70.0));
    CHECK(gdia::compare::rankValue("要求：体格 500", value) && almostEqual(value, 500.0));
    CHECK(gdia::compare::rankValue("保留 50 能量", value) && almostEqual(value, 50.0));
    CHECK(gdia::compare::rankValue("2.5 秒技能冷却", value) && almostEqual(value, 2.5));
    CHECK(!gdia::compare::rankValue("每 2 秒造成 4 点伤害", value));
    CHECK(!gdia::compare::rankValue("Every 2 seconds deal 4 damage", value));
    CHECK(!gdia::compare::rankValue("每 2-3 秒造成 4 点伤害", value));

    // 小标题行识别（仅看差异时保留分组语义，36=ItemSkillHeading）
    gdia::ItemRecord h1, h2;
    h1.lines = {{36, "赐予技能：火球"}, {19, "+10% 火焰伤害"}};
    h2.lines = {{36, "赐予技能：火球"}, {19, "+15% 火焰伤害"}};
    const auto hRows = gdia::compare::buildRows({&h1, &h2});
    CHECK(hRows.size() == 2 && hRows[0].isHeader && !hRows[1].isHeader);

    // 跨语言纯数值极值标记与升降序排序（不猜测语义方向，大值标 Max、小值标 Min）
    {
        gdia::ItemRecord cd1, cd2;
        cd1.lines = {
            {19, "10% 冷却时间缩短"},
            {19, "10% Cooldown Reduction"},
            {19, "-10% 冷却时间"},
            {19, "2.0 秒盾牌恢复时间"},
            {19, "10% 縮短冷卻時間"},
            {19, "-12% Ziel-Elementarwiderstand"},
            {19, "10% 冷却"},
        };
        cd2.lines = {
            {19, "20% 冷却时间缩短"},
            {19, "20% Cooldown Reduction"},
            {19, "-20% 冷却时间"},
            {19, "1.5 秒盾牌恢复时间"},
            {19, "20% 縮短冷卻時間"},
            {19, "-20% Ziel-Elementarwiderstand"},
            {19, "20% 冷却"},
        };
        const auto cdRows = gdia::compare::buildRows({&cd1, &cd2});
        const auto cdSum = gdia::compare::summarize(cdRows);
        CHECK(cdRows.size() == 7);
        CHECK(cdRows[0].marks == std::vector<ValueMark>({ValueMark::Min, ValueMark::Max}));  // 20 > 10
        CHECK(cdRows[1].marks == std::vector<ValueMark>({ValueMark::Min, ValueMark::Max}));  // 20 > 10
        CHECK(cdRows[2].marks == std::vector<ValueMark>({ValueMark::Max, ValueMark::Min}));  // -10 > -20
        CHECK(cdRows[3].marks == std::vector<ValueMark>({ValueMark::Max, ValueMark::Min}));  // 2.0 > 1.5
        CHECK(cdRows[4].marks == std::vector<ValueMark>({ValueMark::Min, ValueMark::Max}));  // 繁中 20 > 10
        CHECK(cdRows[5].marks == std::vector<ValueMark>({ValueMark::Max, ValueMark::Min}));  // 德文 -12 > -20
        CHECK(cdRows[6].marks == std::vector<ValueMark>({ValueMark::Min, ValueMark::Max}));  // 纯数值 20 > 10
        CHECK(cdSum.ranked == 7);
        CHECK(gdia::compare::sortColumns(cdRows, 3, false) == std::vector<int>({1, 0}));     // 升序：1.5s 在前
        CHECK(gdia::compare::sortColumns(cdRows, 3, true) == std::vector<int>({0, 1}));      // 降序：2.0s 在前
    }
}

static void testPinyin() {
    using gdia::py::matches;
    // 多音字与 ü(v/u) 兼容（含 0x6CC4 泄 / 0x6CCA 泊 严格升序表回归）
    CHECK(matches("泊船", "bo"));
    CHECK(matches("泊船", "po"));
    CHECK(matches("泄漏", "xie"));
    CHECK(matches("泄漏", "yi"));
    CHECK(matches("长剑", "changjian"));
    CHECK(matches("长剑", "cj"));
    CHECK(matches("长老", "zhanglao"));
    CHECK(matches("血腥收割者", "xue"));
    CHECK(matches("血腥收割者", "xie"));
    CHECK(matches("绿色特绿", "lvse"));
    CHECK(matches("绿色特绿", "luse"));
    CHECK(matches("重甲", "zhongjia"));
    CHECK(matches("重铸", "chongzhu"));
    // 全拼+首字母混排 & 颜色码内联跳过
    CHECK(matches("火焰术", "huoys"));
    CHECK(matches("^l火焰^y之剑", "hyzj"));
    CHECK(matches("^l火焰^y之剑", "huoyan"));
    // 禁止跨音节伪命中与纯 ASCII 快速拒绝（纯英文由 containsCI 负责）
    CHECK(!matches("火焰", "oyan"));
    CHECK(!matches("Iron Sword", "huo"));
    CHECK(!matches("Iron Sword", "sword"));
    CHECK(matches("火焰 Sword", "hy"));
    CHECK(matches("火焰 Sword", "sword"));
}

static void testLootFilter() {
    using namespace gdia::loot_filter;

    // 1) 配置默认、钳制与空规则短路
    Config def;
    CHECK(!def.enabled && def.maxOwnedToShow == 5);
    CHECK(!def.showMonsterInfrequent && def.showEpic && def.showLegendary);
    CHECK(def.miAffixMode == AffixMatchMode::BaseAndAffixes);
    CHECK(def.forceShowUniqueAffix && def.forceShowAscendant);
    CHECK(!hasAnyActiveRule(def) && !needsVaultCounts(def));

    Config bad = def;
    bad.enabled = true;
    bad.maxOwnedToShow = 0;
    CHECK(sanitizeConfig(bad).maxOwnedToShow == kMinOwnedThreshold);
    bad.maxOwnedToShow = 999;
    CHECK(sanitizeConfig(bad).maxOwnedToShow == kMaxOwnedThreshold);

    Config emptyRule = def;
    emptyRule.enabled = true;
    emptyRule.showMonsterInfrequent = false;
    emptyRule.showEpic = false;
    emptyRule.showLegendary = false;
    emptyRule.forceShowUniqueAffix = false;
    emptyRule.forceShowAscendant = false;
    CHECK(!hasAnyActiveRule(emptyRule));
    emptyRule.forceShowAscendant = true;
    CHECK(hasAnyActiveRule(emptyRule) && !needsVaultCounts(emptyRule));

    // 2) 底材分类与地面元数据筛选（破损/非装备/绑定/堆叠/白黄普通绿短路不存串）
    CHECK(classifyBaseRecord("Rare") == BaseRarity::MonsterInfrequent);
    CHECK(classifyBaseRecord("Epic") == BaseRarity::Epic);
    CHECK(classifyBaseRecord("Legendary") == BaseRarity::Legendary);
    CHECK(classifyBaseRecord("Common") == BaseRarity::Other);
    CHECK(classifyBaseRecord("Magical") == BaseRarity::Other);
    CHECK(classifyBaseRecord("Broken") == BaseRarity::Other);

    gdia::ItemRecord probe;
    probe.baseRecord = "Records\\Items\\GearWeapons\\Swords1h\\A01_Sword.dbr";
    probe.stackSize = 1;
    CHECK(!buildGroundItemMeta(probe, false, false, "Legendary").eligible);  // 非装备
    CHECK(!buildGroundItemMeta(probe, true, true, "Legendary").eligible);    // 灵魂绑定
    CHECK(!buildGroundItemMeta(probe, true, false, "Broken").eligible);      // 破损灰装
    CHECK(!buildGroundItemMeta(probe, true, false, "Common").eligible);      // 白装/普通绿装无特殊词缀
    probe.stackSize = 2;
    CHECK(!buildGroundItemMeta(probe, true, false, "Legendary").eligible);   // 可堆叠
    probe.stackSize = 1;

    // 普通底材若带 FoA 飞升词缀：OR 强制显示仍可命中
    gdia::ItemRecord ascCommon = probe;
    ascCommon.ascendant1 = "records/items/lootaffixes/ascended/test_asc01.dbr";
    const GroundItemMeta ascCommonMeta = buildGroundItemMeta(ascCommon, true, false, "Common");
    CHECK(ascCommonMeta.eligible && ascCommonMeta.rarity == BaseRarity::Other && ascCommonMeta.hasAscendant);

    // 3) 仓库计数索引：特绿（仅底材 vs 底材+词缀）、史诗、传奇、SC/HC、Mod、非 Available 排除
    const std::string kMiBase = "records/items/gearweapons/swords1h/b001_mi_sword.dbr";
    const std::string kEpicBase = "records/items/geartorso/c001_epic_chest.dbr";
    const std::string kLegBase = "records/items/gearhead/d001_leg_helm.dbr";
    const std::string kCommonBase = "records/items/gearweapons/swords1h/a001_white.dbr";

    auto classify = [&](const std::string& p) -> std::string {
        const std::string n = normalizeRecord(p);
        if (n == kMiBase) return "Rare";
        if (n == kEpicBase) return "Epic";
        if (n == kLegBase) return "Legendary";
        return "Common";
    };

    auto makeRec = [](uint32_t id, std::string base, std::string pfx, std::string sfx,
                      bool hc = false, std::string mod = {},
                      gdia::ReturnState st = gdia::ReturnState::Available) {
        auto r = std::make_shared<gdia::ItemRecord>();
        r->id = id;
        r->baseRecord = std::move(base);
        r->prefixRecord = std::move(pfx);
        r->suffixRecord = std::move(sfx);
        r->hardcore = hc;
        r->mod = std::move(mod);
        r->returnState = st;
        return r;
    };

    gdia::ItemList items;
    // 特绿：同底材 2 件不同词缀（SC 原版），外加 1 件 HC、1 件 Mod、1 件 Queued、1 件普通绿装
    items.push_back(makeRec(1, kMiBase, "pfx/a.dbr", "sfx/1.dbr"));
    items.push_back(makeRec(2, kMiBase, "pfx/b.dbr", "sfx/2.dbr"));
    items.push_back(makeRec(3, kMiBase, "pfx/a.dbr", "sfx/1.dbr", true));
    items.push_back(makeRec(4, kMiBase, "pfx/a.dbr", "sfx/1.dbr", false, "custom_mod"));
    items.push_back(makeRec(5, kMiBase, "pfx/a.dbr", "sfx/1.dbr", false, "", gdia::ReturnState::Queued));
    items.push_back(makeRec(6, kCommonBase, "pfx/rare_x.dbr", ""));
    // 史诗：2 件（其中 1 件带大写反斜杠，验证规范化合并计数）
    items.push_back(makeRec(7, kEpicBase, "", ""));
    items.push_back(makeRec(8, "Records\\Items\\GearTorso\\C001_Epic_Chest.dbr", "", ""));
    // 传奇：5 件（已达默认阈值 5）
    for (uint32_t i = 0; i < 5; ++i) items.push_back(makeRec(10 + i, kLegBase, "", ""));

    VaultCountIndex idx;
    idx.rebuild(items, 1, false, "", classify);
    CHECK(idx.matches(1, false, "") && !idx.matches(2, false, "") && !idx.matches(1, true, ""));
    CHECK(idx.indexedItemCount() == 9);  // 2 特绿 + 2 史诗 + 5 传奇（跳过 HC/Mod/Queued/普通底材）

    Config cfg;
    cfg.enabled = true;
    cfg.maxOwnedToShow = 2;
    cfg.showMonsterInfrequent = true;
    cfg.showEpic = true;
    cfg.showLegendary = true;
    cfg.miAffixMode = AffixMatchMode::BaseOnly;
    cfg.forceShowUniqueAffix = false;
    cfg.forceShowAscendant = false;

    gdia::ItemRecord dropMi;
    dropMi.baseRecord = kMiBase;
    dropMi.prefixRecord = "pfx/a.dbr";
    dropMi.suffixRecord = "sfx/1.dbr";
    dropMi.stackSize = 1;
    const GroundItemMeta miMeta = buildGroundItemMeta(dropMi, true, false, "Rare");
    // 仅底材模式：仓库已有 2 件同底材特绿，不小于 2 → 不强制显示
    CHECK(idx.countFor(miMeta, cfg) == 2 && !shouldForceShow(miMeta, cfg, idx));
    // 底材+词缀模式：仓库仅 1 件 (pfx/a + sfx/1)，小于 2 → 强制显示
    cfg.miAffixMode = AffixMatchMode::BaseAndAffixes;
    CHECK(idx.countFor(miMeta, cfg) == 1 && shouldForceShow(miMeta, cfg, idx));

    // 史诗 2 件：阈值 2 不显示，阈值 3 显示
    gdia::ItemRecord dropEpic;
    dropEpic.baseRecord = kEpicBase;
    dropEpic.stackSize = 1;
    const GroundItemMeta epicMeta = buildGroundItemMeta(dropEpic, true, false, "Epic");
    CHECK(!shouldForceShow(epicMeta, cfg, idx));
    cfg.maxOwnedToShow = 3;
    CHECK(shouldForceShow(epicMeta, cfg, idx));

    // 传奇 5 件：阈值 5 不显示，但带蓝/紫专属词缀或飞升词缀时 OR 强制显示
    cfg.maxOwnedToShow = 5;
    gdia::ItemRecord dropLeg;
    dropLeg.baseRecord = kLegBase;
    dropLeg.stackSize = 1;
    const GroundItemMeta legMeta = buildGroundItemMeta(dropLeg, true, false, "Legendary");
    CHECK(!shouldForceShow(legMeta, cfg, idx));

    gdia::ItemRecord dropLegUniq = dropLeg;
    dropLegUniq.prefixRecord = "records/items/lootaffixes/prefixunique/d002_eyeofdominion_01.dbr";
    const GroundItemMeta legUniqMeta = buildGroundItemMeta(dropLegUniq, true, false, "Legendary");
    CHECK(legUniqMeta.hasUniqueAffix && !shouldForceShow(legUniqMeta, cfg, idx));
    cfg.forceShowUniqueAffix = true;
    CHECK(shouldForceShow(legUniqMeta, cfg, idx));  // 即使 5 >= 5 也因专属词缀 OR 放行

    cfg.forceShowAscendant = true;
    CHECK(shouldForceShow(ascCommonMeta, cfg, idx));  // 飞升词缀跨品级 OR 放行

    // 4) L1 两级缓存：epoch 切换仅清决策表，保留静态 L1-Meta；超限自动清理
    GroundFilterCache cache;
    FilterEpoch ep1{1, 1, false, ""};
    FilterEpoch ep2{2, 1, false, ""};
    cache.putMeta(1001, legMeta);
    cache.putDecision(1001, ep1, true);
    bool cachedVal = false;
    CHECK(cache.tryGetDecision(1001, ep1, cachedVal) && cachedVal);
    CHECK(!cache.tryGetDecision(1001, ep2, cachedVal));  // epoch 变化后决策失效
    CHECK(cache.findMeta(1001) != nullptr);              // 静态 L1-Meta 仍保留
    CHECK(!cache.tryGetDecision(0, ep2, cachedVal));     // oid==0 不入缓存
    for (uint32_t i = 1; i <= kMaxCachedGroundObjects + 5; ++i) cache.putMeta(i, legMeta);
    CHECK(cache.metaSize() <= kMaxCachedGroundObjects);
}

static void testModNormalization() {
    // 1) normalizeModName / sameModName 覆盖 Crucible 各形态与第三方 Mod 保留
    CHECK(gdia::normalizeModName("").empty());
    CHECK(gdia::normalizeModName("survivalmode").empty());
    CHECK(gdia::normalizeModName("SurvivalMode").empty());
    CHECK(gdia::normalizeModName("/survivalmode/").empty());
    CHECK(gdia::normalizeModName("\\SurvivalMode\\").empty());
    CHECK(gdia::normalizeModName("mods/survivalmode").empty());
    CHECK(gdia::normalizeModName("mods\\SurvivalMode\\").empty());
    CHECK(gdia::normalizeModName("mods/mods/survivalmode").empty());
    CHECK(gdia::normalizeModName("/mods\\mods/SurvivalMode/").empty());
    CHECK(gdia::normalizeModName("mods/mods/other") == "other");
    CHECK(gdia::normalizeModName(gdia::normalizeModName("mods/mods/other")) == "other");
    CHECK(gdia::normalizeModName(gdia::normalizeModName("mods/mods/survivalmode")).empty());
    CHECK(gdia::sameModName("", "survivalmode"));
    CHECK(gdia::sameModName("SurvivalMode", ""));
    CHECK(gdia::sameModName("mods/survivalmode", ""));

    CHECK(gdia::normalizeModName("Grimarillion") == "Grimarillion");
    CHECK(gdia::normalizeModName("/Grimarillion/") == "Grimarillion");
    CHECK(gdia::normalizeModName("mods/Grimarillion") == "Grimarillion");
    CHECK(gdia::normalizeModName("survivalmode_custom") == "survivalmode_custom");
    CHECK(!gdia::sameModName("", "Grimarillion"));
    CHECK(!gdia::sameModName("survivalmode", "Grimarillion"));
    CHECK(!gdia::sameModName("survivalmode", "survivalmode_custom"));

    // 2) 面板同类合组：原版 "" 与历史 "survivalmode" 合并为同一组，第三方 Mod 保持独立
    gdia::ItemList groupedItems;
    auto mk = [](uint32_t id, const char* mod) {
        auto r = std::make_shared<gdia::ItemRecord>();
        r->id = id;
        r->name = "测试传奇剑";
        r->baseRecord = "records/items/gearweapons/swords1h/d001_leg.dbr";
        r->mod = mod;
        r->stackSize = 1;
        r->level = 94;
        return r;
    };
    groupedItems.push_back(mk(1, ""));
    groupedItems.push_back(mk(2, "survivalmode"));
    groupedItems.push_back(mk(3, "custom_mod"));
    const auto grouped = gdia::panel::groupMatches(groupedItems, {1, 2, 3}, 0, false);
    CHECK(grouped.ids.size() == 2);
    CHECK(grouped.members.size() == 1 && grouped.members.count(1) == 1 &&
          grouped.members.at(1).size() == 2);

    // 3) 地面过滤库存索引：原版 "" 与历史 "survivalmode" 合并计数，不受第三方 Mod 干扰
    using namespace gdia::loot_filter;
    auto classify = [](const std::string&) -> std::string { return "Legendary"; };
    VaultCountIndex idx;
    idx.rebuild(groupedItems, 7, false, "survivalmode", classify);
    CHECK(idx.matches(7, false, "") && idx.matches(7, false, "survivalmode") &&
          !idx.matches(7, false, "custom_mod"));
    CHECK(idx.indexedItemCount() == 2);
    gdia::ItemRecord drop = *groupedItems[0];
    const GroundItemMeta meta = buildGroundItemMeta(drop, true, false, "Legendary");
    Config cfg;
    cfg.enabled = true;
    CHECK(idx.countFor(meta, cfg) == 2);
}

int main() {
    testText();
    testQuery();
    testCurrentGameTextClasses();
    testPanelModel();
    testGroupedView();
    testComparison();
    testPinyin();
    testEquipmentPropertyFilters();
    testModeSplit();
    testLibraryNotifications();
    testLibraryCapacityLimit();
    testStatusLabels();
    testReplica();
    testSession();
    testLootFilter();
    testModNormalization();
    std::printf("core 测试：%d 通过，%d 失败\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
