#include "platform/codex_store.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <unordered_map>

#include "sqlite3.h"

#include "core/query.h"
#include "core/text.h"

namespace gdia::codex {
namespace {

constexpr int kSchema = 7;

bool run(sqlite3* db, const char* sql) {
    return db && sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

class Statement {
public:
    Statement(sqlite3* db, const std::string& sql) {
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt_, nullptr) != SQLITE_OK) {
            sqlite3_finalize(stmt_);
            stmt_ = nullptr;
        }
    }
    ~Statement() { sqlite3_finalize(stmt_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    explicit operator bool() const { return stmt_ != nullptr; }
    void add(const std::string& s) { sqlite3_bind_text(stmt_, bind_++, s.c_str(), -1, SQLITE_TRANSIENT); }
    void add(int n) { sqlite3_bind_int(stmt_, bind_++, n); }
    void add(double n) { sqlite3_bind_double(stmt_, bind_++, n); }
    template <typename ...Values>
    bool insert(const Values&... values) {
        if (!stmt_) return false;
        (add(values), ...);
        const bool ok = sqlite3_step(stmt_) == SQLITE_DONE;
        sqlite3_reset(stmt_);
        sqlite3_clear_bindings(stmt_);
        bind_ = 1;
        return ok;
    }
    bool next() { return (step_ = sqlite3_step(stmt_)) == SQLITE_ROW; }
    bool done() const { return step_ == SQLITE_DONE; }
    int integer(int col) const { return sqlite3_column_int(stmt_, col); }
    double real(int col) const { return sqlite3_column_double(stmt_, col); }
    std::string str(int col) const {
        const auto* value = sqlite3_column_text(stmt_, col);
        return value ? reinterpret_cast<const char*>(value) : "";
    }

private:
    sqlite3_stmt* stmt_ = nullptr;
    int bind_ = 1, step_ = SQLITE_OK;
};

class Transaction {
public:
    explicit Transaction(sqlite3* db, bool writing = true)
        : db_(db), active_(run(db, writing ? "BEGIN IMMEDIATE" : "BEGIN")) {}
    ~Transaction() { if (active_) run(db_, "ROLLBACK"); }
    explicit operator bool() const { return active_; }
    bool commit() {
        if (!active_ || !run(db_, "COMMIT")) return false;
        active_ = false;
        return true;
    }

private:
    sqlite3* db_;
    bool active_;
};

class QueryProgress {
public:
    QueryProgress(sqlite3* db, const std::function<bool()>& cancel) : db_(db) {
        if (cancel)
            sqlite3_progress_handler(db_, 512, [](void* context) {
                return (*static_cast<const std::function<bool()>*>(context))() ? 1 : 0;
            }, const_cast<std::function<bool()>*>(&cancel));
    }
    ~QueryProgress() { sqlite3_progress_handler(db_, 0, nullptr, nullptr); }

private:
    sqlite3* db_;
};

constexpr auto schema = R"SQL(
    DROP TABLE IF EXISTS meta;
    DROP TABLE IF EXISTS entry;
    DROP TABLE IF EXISTS prop;
    DROP TABLE IF EXISTS native;
    DROP TABLE IF EXISTS rendered;
    DROP TABLE IF EXISTS pool;
    DROP TABLE IF EXISTS member;
    DROP TABLE IF EXISTS source;
    DROP TABLE IF EXISTS source_name;
    DROP TABLE IF EXISTS scope;
    DROP TABLE IF EXISTS applicable;
    DROP TABLE IF EXISTS carrier;
    CREATE TABLE meta (version INTEGER NOT NULL, stamp TEXT NOT NULL);
    CREATE TABLE entry (
        path TEXT PRIMARY KEY, kind INTEGER NOT NULL, family TEXT NOT NULL, name TEXT NOT NULL,
        slot TEXT NOT NULL, icon TEXT NOT NULL, style TEXT NOT NULL, grade INTEGER NOT NULL,
        lv INTEGER NOT NULL, itemLv INTEGER NOT NULL, flags INTEGER NOT NULL,
        description TEXT NOT NULL, setPath TEXT NOT NULL, dropInfo TEXT NOT NULL, jitter REAL NOT NULL,
        scale REAL NOT NULL, search TEXT NOT NULL
    ) WITHOUT ROWID;
    CREATE INDEX entry_family ON entry(family,lv);
    CREATE INDEX entry_kind ON entry(kind,lv);
    CREATE INDEX entry_set ON entry(setPath) WHERE setPath<>'';
    CREATE TABLE prop (
        path TEXT NOT NULL, pos INTEGER NOT NULL, key TEXT NOT NULL, label TEXT NOT NULL,
        value TEXT NOT NULL, search TEXT NOT NULL, numeric INTEGER NOT NULL, lo REAL, hi REAL,
        PRIMARY KEY(path,pos)
    ) WITHOUT ROWID;
    CREATE TABLE native (
        path TEXT NOT NULL, pos INTEGER NOT NULL, cls INTEGER NOT NULL, line TEXT NOT NULL,
        search TEXT NOT NULL, numeric INTEGER NOT NULL, lo REAL, hi REAL, PRIMARY KEY(path,pos)
    ) WITHOUT ROWID;
    CREATE TABLE rendered (path TEXT PRIMARY KEY, hasLines INTEGER NOT NULL) WITHOUT ROWID;
    CREATE TABLE pool (
        base TEXT NOT NULL, tbl TEXT NOT NULL, source TEXT NOT NULL, slot INTEGER NOT NULL,
        lo INTEGER NOT NULL, hi INTEGER NOT NULL, weight REAL NOT NULL
    );
    CREATE INDEX pool_base ON pool(base);
    CREATE INDEX pool_table ON pool(tbl);
    CREATE TABLE member (
        tbl TEXT NOT NULL, affix TEXT NOT NULL, lo INTEGER NOT NULL, hi INTEGER NOT NULL, weight REAL NOT NULL
    );
    CREATE INDEX member_table ON member(tbl);
    CREATE INDEX member_affix ON member(affix);
    CREATE TABLE source (path TEXT NOT NULL, record TEXT NOT NULL, label TEXT NOT NULL, monster INTEGER NOT NULL);
    CREATE INDEX source_path ON source(path);
    CREATE TABLE source_name (record TEXT PRIMARY KEY, name TEXT NOT NULL) WITHOUT ROWID;
    CREATE TABLE scope (tbl TEXT NOT NULL, source TEXT NOT NULL, slot TEXT NOT NULL, label TEXT NOT NULL);
    CREATE INDEX scope_table ON scope(tbl,slot);
    CREATE TABLE applicable (
        affix TEXT NOT NULL, slot TEXT NOT NULL, PRIMARY KEY(affix,slot)
    ) WITHOUT ROWID;
    CREATE TABLE carrier (type INTEGER PRIMARY KEY, path TEXT NOT NULL);
)SQL";

constexpr auto rowColumns =
    "e.path,e.kind,e.family,e.name,e.slot,e.icon,e.style,e.grade,e.lv,e.flags,coalesce(o.qty,0)";
constexpr auto ownedJoin = " LEFT JOIN owned o ON o.path=e.path ";

Row readRow(const Statement& st) {
    Row row;
    row.path = st.str(0);
    row.kind = static_cast<Kind>(st.integer(1));
    row.family = st.str(2);
    row.name = st.str(3);
    row.slot = st.str(4);
    row.icon = st.str(5);
    row.style = st.str(6);
    row.grade = st.integer(7);
    row.level = row.lowest = row.highest = st.integer(8);
    row.flags = st.integer(9);
    row.owned = st.integer(10);
    return row;
}

bool readProps(sqlite3* db, const std::string& path, std::vector<Property>& props) {
    Statement st(db, "SELECT key,label,value,numeric,lo,hi FROM prop WHERE path=? ORDER BY pos");
    if (!st) return false;
    st.add(path);
    while (st.next())
        props.push_back({st.str(0), st.str(1), st.str(2), {st.real(4), st.real(5)}, st.integer(3) != 0});
    return st.done();
}

constexpr auto joinedPool =
    "pool p JOIN member m ON m.tbl=p.tbl AND (p.hi=0 OR m.lo<=p.hi) AND (m.hi=0 OR p.lo<=m.hi) ";

constexpr auto indexApplicable = R"SQL(
    WITH bands AS (
        SELECT p.tbl,e.slot,p.lo,p.hi FROM pool p JOIN entry e ON e.path=p.base
        WHERE e.slot<>'' GROUP BY p.tbl,e.slot,p.lo,p.hi
    )
    INSERT INTO applicable
    SELECT m.affix,b.slot FROM bands b JOIN member m ON m.tbl=b.tbl
        AND (b.hi=0 OR m.lo<=b.hi) AND (m.hi=0 OR b.lo<=m.hi)
    UNION
    SELECT m.affix,s.slot FROM scope s JOIN member m ON m.tbl=s.tbl WHERE s.slot<>''
)SQL";

const char* kindClause(int tab) {
    switch (tab) {
    case 0: return "e.kind=0";
    case 1: return "e.kind IN(1,3)";
    case 2: return "e.kind IN(2,4)";
    default: return "e.kind>=5";
    }
}

bool readRows(sqlite3* db, const Filters& f, Page& page) {
    std::string where = std::string(" FROM entry e") + ownedJoin + " WHERE " + kindClause(f.pageKind) +
                        " AND e.lv BETWEEN ? AND ?";
    if (f.grade >= 0) where += " AND e.grade=?";
    if (f.kind >= 0) where += " AND e.kind=?";
    if (f.flags) where += " AND (e.flags & ?)=?";
    if (!f.showHidden && f.pageKind == 0) where += " AND (e.flags & 4)=0";
    if (f.unowned && f.pageKind == 0) where += " AND o.qty IS NULL";
    if (!f.slot.empty()) {
        if (f.pageKind == 0) where += " AND e.slot=?";
        else where += " AND EXISTS(SELECT 1 FROM applicable a WHERE a.affix=e.path AND a.slot=?)";
    }
    std::vector<std::string> tokens;
    std::istringstream words(canonical(f.name));
    for (std::string token; words >> token;) {
        tokens.push_back(std::move(token));
        where += " AND instr(e.search,?)>0";
    }
    const auto stat = canonical(f.stat);
    if (!stat.empty() || f.withRange) {
        const auto clause = [&](const char* table) {
            std::string sql = std::string("EXISTS(SELECT 1 FROM ") + table +
                              " s WHERE s.path=e.path AND instr(s.search,?)>0";
            if (f.withRange) sql += " AND s.numeric=1 AND s.lo<=? AND s.hi>=?";
            return sql + ")";
        };
        where += " AND (" + clause("native") +
                 " OR (NOT EXISTS(SELECT 1 FROM rendered v WHERE v.path=e.path AND v.hasLines=1) AND " +
                 clause("prop") + "))";
    }
    if (!f.feature.empty())
        where += " AND EXISTS(SELECT 1 FROM prop p WHERE p.path=e.path AND substr(p.key,1,length(?))=?)";

    const auto bind = [&](Statement& st) {
        st.add(f.minLevel);
        st.add(f.maxLevel);
        if (f.grade >= 0) st.add(f.grade);
        if (f.kind >= 0) st.add(f.kind);
        if (f.flags) { st.add(f.flags); st.add(f.flags); }
        if (!f.slot.empty()) st.add(f.slot);
        for (const auto& token : tokens) st.add(token);
        if (!stat.empty() || f.withRange) {
            for (int pass = 0; pass < 2; ++pass) {
                st.add(stat);
                if (f.withRange) { st.add(f.high); st.add(f.low); }
            }
        }
        if (!f.feature.empty()) { st.add(f.feature); st.add(f.feature); }
    };
    if (f.withRange && f.low > f.high) return true;
    Statement count(db, std::string(f.grouped ? "SELECT count(DISTINCT e.family)" : "SELECT count(*)") + where);
    if (!count) return false;
    bind(count);
    if (!count.next()) return false;
    page.total = count.integer(0);
    if (!page.total) return true;

    const char* order = f.sort == 1 ? "9 ASC,4,1" : f.sort == 2 ? "4,9 DESC,1" : "9 DESC,4,1";
    const std::string select = std::string("SELECT ") + rowColumns;
    std::string sql = select + ",1,e.lv,e.lv" + where;
    if (f.grouped) {
        sql = select + ",e.tiers,e.lowest,e.highest FROM (SELECT entry_filtered.*, "
              "count(*) OVER(PARTITION BY family) tiers,min(lv) OVER(PARTITION BY family) lowest,"
              "max(lv) OVER(PARTITION BY family) highest,"
              "row_number() OVER(PARTITION BY family ORDER BY lv DESC,itemLv DESC,path) rank "
              "FROM (SELECT e.*" + where + ") entry_filtered) e" + ownedJoin + "WHERE e.rank=1";
    }
    Statement rows(db, sql + " ORDER BY " + order + " LIMIT ? OFFSET ?");
    if (!rows) return false;
    bind(rows);
    rows.add(kPageSize);
    rows.add(std::max(0, std::min(f.page, (page.total - 1) / kPageSize)) * kPageSize);
    while (rows.next()) {
        Row row = readRow(rows);
        row.tiers = rows.integer(11);
        row.lowest = rows.integer(12);
        row.highest = rows.integer(13);
        page.rows.push_back(std::move(row));
    }
    return rows.done();
}

bool readLinks(sqlite3* db, const Query& q, Page& page) {
    const bool base = page.selected.kind == Kind::Base;
    // 同一底材在多张等级档掉落表（如 _01/_02/_03）引用完全相同的词缀池与权重时合并去重。
    const std::string table = std::string("WITH related AS(SELECT ") + (base ? "m.affix" : "p.base") +
        " path,min(p.source) source,p.tbl,p.slot,max(p.lo,m.lo) lo,CASE WHEN p.hi=0 THEN m.hi WHEN m.hi=0 THEN p.hi "
        "ELSE min(p.hi,m.hi) END hi,p.weight,m.weight memberWeight FROM " + joinedPool +
        (base ? " WHERE p.base=?" : " WHERE m.affix=?") + (q.relationSlot >= 0 ? " AND p.slot=? " : " ") +
        "GROUP BY 1,p.tbl,p.slot,5,6,p.weight,m.weight) ";
    Statement count(db, table + "SELECT count(*) FROM related");
    if (!count) return false;
    count.add(page.selected.path);
    if (q.relationSlot >= 0) count.add(q.relationSlot);
    if (!count.next()) return false;
    page.relationTotal = count.integer(0);
    if (!base) {
        Statement slots(db, "SELECT slot FROM applicable WHERE affix=? ORDER BY slot");
        if (!slots) return false;
        slots.add(page.selected.path);
        while (slots.next()) page.applicable.push_back(slots.str(0));
        if (!slots.done()) return false;
    }
    if (!page.relationTotal) return true;
    Statement rows(db, table + "SELECT " + rowColumns +
                   ",r.slot,r.lo,r.hi,r.weight,r.memberWeight,"
                   "coalesce(origin.name,'装备掉落表'),coalesce(poolName.name,'词缀随机表') " +
                   "FROM related r JOIN entry e ON e.path=r.path" + ownedJoin +
                   "LEFT JOIN source_name origin ON origin.record=r.source "
                   "LEFT JOIN source_name poolName ON poolName.record=r.tbl "
                   "ORDER BY r.slot,e.name,e.lv,e.path,r.source,r.tbl,r.lo,r.hi,r.weight,r.memberWeight LIMIT ? OFFSET ?");
    if (!rows) return false;
    rows.add(page.selected.path);
    if (q.relationSlot >= 0) rows.add(q.relationSlot);
    rows.add(kPageSize);
    rows.add(std::max(0, std::min(q.relationPage, (page.relationTotal - 1) / kPageSize)) * kPageSize);
    while (rows.next()) {
        page.links.push_back({readRow(rows), static_cast<Slot>(rows.integer(11)),
                              {rows.integer(12), rows.integer(13), rows.real(14)}, rows.real(15), rows.str(16), rows.str(17)});
    }
    return rows.done();
}

bool pairedRange(std::string text, double& low, double& high) {
    for (const auto& [from, to] : {std::pair{"–", "~"}, {"—", "~"}, {"−", "-"}, {"～", "~"}}) {
        for (size_t at = 0; (at = text.find(from, at)) != text.npos; ++at)
            text.replace(at, std::strlen(from), to);
    }
    const auto index = text.find_first_of("0123456789");
    if (index == text.npos) return false;
    auto start = text.c_str() + index;
    if (index && (start[-1] == '-' || start[-1] == '+')) --start;
    char* end = nullptr;
    const double first = std::strtod(start, &end);
    while (*end == '%' || *end == ' ' || *end == '\t') ++end;
    if (*end != '-' && *end != '~') return false;
    const char* second = end + 1;
    while (*second == ' ' || *second == '\t') ++second;
    const double value = std::strtod(second, &end);
    if (end == second) return false;
    low = std::min(first, value);
    high = std::max(first, value);
    return true;
}

bool previewRange(const std::string& line, double& low, double& high) {
    const auto bracket = line.find_last_of('[');
    const auto close = line.find_last_of(']');
    if (bracket != line.npos && close != line.npos && close > bracket &&
        pairedRange(line.substr(bracket + 1, close - bracket - 1), low, high)) return true;
    const auto nominal = line.substr(0, bracket);
    return pairedRange(nominal, low, high) || query::parseLineValue(nominal, low, high);
}

}  // namespace

Database::~Database() { sqlite3_close(db_); }

bool Database::open(const std::string& path) {
    if (db_) return false;
    if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX,
                        nullptr) != SQLITE_OK) return false;
    sqlite3_busy_timeout(db_, 1500);
    return run(db_, "PRAGMA cache_size=-800; CREATE TEMP TABLE owned(path TEXT PRIMARY KEY, qty INTEGER) WITHOUT ROWID;");
}

bool Database::matches(const std::string& stamp) const {
    if (!db_) return false;
    Statement st(db_, "SELECT 1 FROM meta WHERE version=? AND stamp=? LIMIT 1");
    if (!st) return false;
    st.add(kSchema);
    st.add(stamp);
    return st.next();
}

bool Database::replace(const Catalog& catalog, const std::string& stamp) {
    Transaction tx(db_);
    if (!tx || !run(db_, schema)) return false;
    Statement entry(db_, "INSERT INTO entry VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)");
    Statement prop(db_, "INSERT INTO prop VALUES(?,?,?,?,?,?,?,?,?)");
    Statement pool(db_, "INSERT INTO pool VALUES(?,?,?,?,?,?,?)");
    Statement member(db_, "INSERT INTO member VALUES(?,?,?,?,?)");
    Statement source(db_, "INSERT INTO source VALUES(?,?,?,?)");
    Statement sourceName(db_, "INSERT INTO source_name VALUES(?,?)");
    Statement scope(db_, "INSERT INTO scope VALUES(?,?,?,?)");
    Statement carrier(db_, "INSERT INTO carrier VALUES(?,?)");
    Statement meta(db_, "INSERT INTO meta VALUES(?,?)");
    const auto addProps = [&](const std::string& path, const std::vector<Property>& properties) {
        int pos = 0;
        for (const auto& p : properties)
            if (!prop.insert(path, pos++, p.key, p.label, p.value,
                             searchText(p.label) + "\n" + canonical(p.key) + "\n" + canonical(p.value),
                             p.numeric ? 1 : 0, p.range.low, p.range.high)) return false;
        return true;
    };
    for (const auto& e : catalog.entries) {
        if (!entry.insert(e.path, static_cast<int>(e.kind), e.family, e.name, e.slot, e.icon, e.style,
                          e.grade, e.level, e.itemLevel, e.flags, e.description, e.set, e.dropInfo, e.jitter, e.scale,
                          searchText(e.name) + "\n" + canonical(e.style) + "\n" + e.path)) return false;
        if (!addProps(e.path, e.properties)) return false;
    }
    for (const auto& [path, properties] : catalog.sets) if (!addProps(path, properties)) return false;
    for (const auto& p : catalog.pools)
        if (!pool.insert(p.base, p.table, p.source, static_cast<int>(p.slot),
                         p.band.low, p.band.high, p.band.weight)) return false;
    for (const auto& m : catalog.members)
        if (!member.insert(m.table, m.affix, m.band.low, m.band.high, m.band.weight)) return false;
    for (const auto& s : catalog.sources)
        if (!source.insert(s.target, s.record, s.label, s.monster ? 1 : 0)) return false;
    for (const auto& [record, name] : catalog.sourceNames)
        if (!sourceName.insert(record, name)) return false;
    for (const auto& s : catalog.scopes)
        if (!scope.insert(s.table, s.source, s.slot, s.label)) return false;
    for (size_t i = 0; i < catalog.carriers.size(); ++i)
        if (!carrier.insert(static_cast<int>(i), catalog.carriers[i])) return false;
    return run(db_, indexApplicable) && meta.insert(kSchema, stamp) && tx.commit();
}

bool Database::setOwnership(const ItemList& items, bool hardcore) {
    std::unordered_map<std::string, int> counts;
    for (const auto& item : items)
        if (item && item->hardcore == hardcore && item->returnState == ReturnState::Available)
            ++counts[canonical(item->baseRecord)];
    Transaction tx(db_, false);
    if (!tx || !run(db_, "DELETE FROM owned")) return false;
    Statement st(db_, "INSERT INTO owned VALUES(?,?)");
    for (const auto& [path, count] : counts)
        if (!st.insert(path, count)) return false;
    return tx.commit();
}

bool Database::read(const Query& q, Page& page, const std::string* stamp,
                    const std::function<bool()>& cancelled) const {
    if (!db_ || (cancelled && cancelled())) return false;
    Transaction tx(db_, false);
    if (!tx) return false;
    QueryProgress progress(db_, cancelled);
    return (!stamp || matches(*stamp)) && readPage(q, page) && tx.commit();
}

bool Database::readPage(const Query& q, Page& page) const {
    page = {};
    if (!db_ || !readRows(db_, q.filter, page)) return false;
    Statement types(db_, "SELECT DISTINCT slot FROM entry WHERE kind=0 AND slot<>'' ORDER BY slot");
    if (!types) return false;
    while (types.next()) page.types.push_back(types.str(0));
    if (!types.done()) return false;
    Statement progress(db_, "SELECT (SELECT count(*) FROM rendered), (SELECT count(*) FROM entry)");
    if (!progress || !progress.next()) return false;
    page.previewed = progress.integer(0);
    page.previewTotal = progress.integer(1);
    const auto selection = q.selection.empty() && !page.rows.empty() ? page.rows.front().path : q.selection;
    if (selection.empty()) return true;

    const auto select = std::string("SELECT ") + rowColumns;
    Statement details(db_, select + ",e.itemLv,e.description,e.setPath,e.dropInfo,e.jitter,e.scale "
                      "FROM entry e" + ownedJoin + "WHERE e.path=? AND " + kindClause(q.filter.pageKind));
    if (!details) return false;
    details.add(selection);
    if (!details.next()) return details.done();
    page.selected = readRow(details);
    auto& e = page.detail;
    const auto& row = page.selected;
    e.path = row.path; e.kind = row.kind; e.family = row.family; e.name = row.name; e.slot = row.slot;
    e.icon = row.icon; e.style = row.style; e.level = row.level; e.grade = row.grade; e.flags = row.flags;
    e.itemLevel = details.integer(11); e.description = details.str(12); e.set = details.str(13);
    e.dropInfo = details.str(14); e.jitter = details.real(15); e.scale = details.real(16);
    if (!readProps(db_, selection, e.properties)) return false;

    Statement preview(db_, "SELECT cls,line FROM native WHERE path=? ORDER BY pos");
    if (!preview) return false;
    preview.add(selection);
    while (preview.next()) page.preview.push_back({static_cast<uint32_t>(preview.integer(0)), preview.str(1)});
    if (!preview.done()) return false;
    Statement tiers(db_, select + " FROM entry e" + ownedJoin + "WHERE e.family=? ORDER BY e.lv,e.itemLv,e.path");
    if (!tiers) return false;
    tiers.add(e.family);
    while (tiers.next()) page.tiers.push_back(readRow(tiers));
    if (!tiers.done()) return false;
    if (q.tierCompare > 0) {
        const auto start = std::min(static_cast<size_t>(q.tierCompare - 1), page.tiers.size());
        for (size_t i = start; i < page.tiers.size() && i < start + 12; ++i) {
            const auto& tier = page.tiers[i];
            std::vector<Property> props;
            if (!readProps(db_, tier.path, props)) return false;
            page.tierProperties.emplace_back(tier, std::move(props));
        }
    }
    if (!e.set.empty()) {
        if (!readProps(db_, e.set, page.setProperties)) return false;
        Statement set(db_, select + " FROM entry e" + ownedJoin +
                      "WHERE e.setPath=? AND e.path<>? ORDER BY e.name,e.lv LIMIT 100");
        if (!set) return false;
        set.add(e.set); set.add(e.path);
        while (set.next()) page.setPieces.push_back(readRow(set));
        if (!set.done()) return false;
    }
    Statement sources(db_, "WITH origins AS (SELECT record,label,monster FROM source WHERE path=? "
                           "UNION SELECT s.source,s.label,0 FROM member m JOIN scope s ON s.tbl=m.tbl WHERE m.affix=?) "
                           "SELECT o.record,o.label,coalesce(n.name,o.label) FROM origins o "
                           "LEFT JOIN source_name n ON n.record=o.record "
                           "ORDER BY o.monster DESC,o.label,3,o.record LIMIT 100");
    if (!sources) return false;
    sources.add(e.path);
    sources.add(e.path);
    while (sources.next()) page.sources.push_back({sources.str(0), sources.str(1), sources.str(2)});
    return sources.done() && readLinks(db_, q, page);
}

bool Database::pending(const std::string& path, size_t limit, std::vector<PreviewTask>& tasks) const {
    const std::string select = "SELECT e.path,e.kind,coalesce(c.path,'') FROM entry e "
        "LEFT JOIN carrier c ON c.type=CASE WHEN e.kind=7 THEN 2 WHEN (e.flags & 8)<>0 THEN 1 ELSE 0 END "
        "WHERE NOT EXISTS(SELECT 1 FROM rendered r WHERE r.path=e.path)";
    Statement st(db_, select + (path.empty() ? " ORDER BY e.kind,e.path LIMIT ?" : " AND e.path=? LIMIT ?"));
    if (!st) return false;
    if (!path.empty()) st.add(path);
    st.add(static_cast<int>(limit));
    while (st.next()) tasks.push_back({0, st.str(0), st.str(2), static_cast<Kind>(st.integer(1))});
    return st.done();
}

bool Database::writePreviews(const std::string& stamp,
                             const std::vector<std::pair<std::string, std::vector<TextLine>>>& entries) {
    Transaction tx(db_);
    if (!tx || !matches(stamp)) return false;
    Statement clear(db_, "DELETE FROM native WHERE path=?");
    Statement mark(db_, "INSERT OR REPLACE INTO rendered VALUES(?,?)");
    Statement line(db_, "INSERT INTO native VALUES(?,?,?,?,?,?,?,?)");
    for (const auto& [path, lines] : entries) {
        if (!clear.insert(path)) return false;
        int pos = 0;
        for (const auto& textLine : lines) {
            if (!isPreviewProperty(textLine)) continue;
            const auto clean = text::stripColorCodes(textLine.text);
            double low = 0, high = 0;
            const bool numeric = previewRange(clean, low, high);
            if (!line.insert(path, pos++, static_cast<int>(textLine.cls), textLine.text, searchText(clean),
                             numeric ? 1 : 0, low, high)) return false;
        }
        if (!mark.insert(path, pos > 0 ? 1 : 0)) return false;
    }
    return tx.commit();
}

}  // namespace gdia::codex
