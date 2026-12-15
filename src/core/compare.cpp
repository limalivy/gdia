#include "core/compare.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <string_view>

#include "core/text.h"

namespace gdia {
namespace compare {
namespace {

// ---------------------------------------------------------------- 文本清洗
// 与卡片显示一致：剥颜色码 → 压掉连续空白 → 去掉首尾空白
std::string cleanStat(const std::string& raw) {
    std::string s = text::stripColorCodes(raw);
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
            continue;
        }
        out.push_back(c);
    }
    const size_t e = out.find_last_not_of(' ');
    if (e == std::string::npos) return std::string();
    out.resize(e + 1);
    return out;
}

bool isDigit(char c) { return c >= '0' && c <= '9'; }

// 从 pos 起读一个数字（含千分位逗号与小数），返回字符数；读不到返回 0
size_t readNumber(const std::string& s, size_t pos) {
    size_t i = pos;
    if (i < s.size() && (s[i] == '-' || s[i] == '+')) ++i;
    size_t digits = 0;
    while (i < s.size() && isDigit(s[i])) { ++i; ++digits; }
    // 支持千分位逗号（如 1,050 / 12,345.5），要求逗号后紧跟 3 位数字且不再连着第 4 位数字
    while (digits > 0 && i + 3 < s.size() && s[i] == ',' &&
           isDigit(s[i + 1]) && isDigit(s[i + 2]) && isDigit(s[i + 3]) &&
           (i + 4 >= s.size() || !isDigit(s[i + 4]))) {
        i += 4;
        digits += 3;
    }
    if (i < s.size() && s[i] == '.') {
        ++i;
        while (i < s.size() && isDigit(s[i])) { ++i; ++digits; }
    }
    return digits ? (i - pos) : 0;
}

size_t skipSpaces(const std::string& s, size_t pos) {
    while (pos < s.size() && s[pos] == ' ') ++pos;
    return pos;
}

size_t skipPercent(const std::string& s, size_t pos) {
    pos = skipSpaces(s, pos);
    return pos < s.size() && s[pos] == '%' ? skipSpaces(s, pos + 1) : pos;
}

size_t rangeSecondStart(const std::string& s, size_t firstEnd) {
    const size_t sep = skipPercent(s, firstEnd);
    if (sep == s.size() || (s[sep] != '-' && s[sep] != '~')) return std::string::npos;
    const size_t second = skipSpaces(s, sep + 1);
    return readNumber(s, second) ? second : std::string::npos;
}

// 剥离行内任意位置的浮动区间提示 [lo-hi] / [lo~hi]，保留非数值技能括号（如 [冰弹]）
void removeRollHint(std::string& s) {
    size_t pos = 0;
    while (pos < s.size()) {
        const size_t open = s.find('[', pos);
        if (open == std::string::npos) break;
        const size_t close = s.find(']', open + 1);
        if (close == std::string::npos) break;
        const size_t first = skipSpaces(s, open + 1);
        const size_t length = readNumber(s, first);
        if (length) {
            const size_t second = rangeSecondStart(s, first + length);
            if (second != std::string::npos &&
                skipPercent(s, second + readNumber(s, second)) == close) {
                size_t eraseFrom = open;
                while (eraseFrom > 0 && s[eraseFrom - 1] == ' ') --eraseFrom;
                s.erase(eraseFrom, close - eraseFrom + 1);
                pos = eraseFrom;
                continue;
            }
        }
        pos = close + 1;
    }
}

bool readValue(const std::string& s, size_t pos, size_t length, double& value) {
    char buf[64];
    size_t outLen = 0;
    for (size_t i = 0; i < length; ++i) {
        const char c = s[pos + i];
        if (c == ',' || c == '+') continue;
        if (outLen + 1 >= sizeof(buf)) return false;
        buf[outLen++] = c;
    }
    if (outLen == 0) return false;
    buf[outLen] = '\0';
    auto res = std::from_chars(buf, buf + outLen, value);
    return res.ec == std::errc{} && res.ptr == buf + outLen && std::isfinite(value);
}

bool isDurationTail(const std::string& t, size_t from) {
    const std::string_view tail(t.data() + from, t.size() - from);
    return text::containsCI(tail, "持续") || text::containsCI(tail, "秒") ||
           text::containsCI(tail, "over ") || text::containsCI(tail, "second");
}

// 显式语义方向表：判定“数值更小/更负代表更优”的属性（严格单调，不随样本正负个数反转）
bool preferLowerDirection(std::string_view line) {
    constexpr std::string_view kLowerBetter[] = {
        "冷却", "恢复时间", "shield recovery", "recovery time", "cooldown", "recharge",
        "需求降低", "要求降低", "requirement reduction", "less ",
    };
    for (const auto kw : kLowerBetter) {
        if (text::containsCI(line, kw)) return true;
    }
    // 明确标注“降低目标/敌人抗性或伤害”且为负值表达（如 "-12% 目标元素抗性"）时，越负越强
    if (!line.empty() && line.front() == '-') {
        if (text::containsCI(line, "目标") || text::containsCI(line, "敌人") ||
            text::containsCI(line, "target") || text::containsCI(line, "enemy") ||
            text::containsCI(line, "reduced")) {
            return true;
        }
    }
    return false;
}

bool isSectionHeaderClass(uint32_t cls) {
    // 对应 gameengine.dbr 的分段标题样式：套装/镶嵌物/附魔/技能/宠物/效果标题
    switch (cls) {
        case 21:  // ItemSetName
        case 25:  // ItemSetComponentTitle
        case 26:  // ItemSetBonuses
        case 29:  // ItemRelicName
        case 34:  // ItemRelicCompleteTitle
        case 36:  // ItemSkillHeading
        case 37:  // ItemSkillName
        case 38:  // ItemSkillNameSet
        case 43:  // ItemEnchantmentName
        case 67:  // ArtifactBonusTitle
        case 70:  // PetBonusTitle
        case 72:  // PetBonusNextTitle
        case 74:  // EffectHeading
        case 75:  // EffectName
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------- 行序列对齐
// 打分（照 IAGrim）：同 key 配对 +2（文字全等再 +1）；错配 −1.6（比两侧各留空槽 2×0.6 更亏）；
// 空槽 −0.6。错配"更亏"是关键：否则 DP 宁可把两条不同属性硬凑成一行。
constexpr double kGap = 0.6;
constexpr double kMismatch = 1.6;
constexpr double kEps = 1e-9;

struct Line {
    std::string text;
    std::string key;
    bool isHeader = false;
};

struct Op {
    enum Type { Pair, RefOnly, OtherOnly } t;
    int ri = -1;
    int oi = -1;
};

double pairScore(const Line& a, const Line& b) {
    if (a.key != b.key) return -kMismatch;
    return a.text == b.text ? 3.0 : 2.0;
}

// 把 other 单调对齐到 ref，返回按 ref 顺序排列的操作序列
std::vector<Op> alignPair(const std::vector<Line>& ref, const std::vector<Line>& other) {
    const int n = (int)ref.size(), m = (int)other.size();
    std::vector<std::vector<double>> dp(n + 1, std::vector<double>(m + 1, 0.0));
    for (int i = 1; i <= n; ++i) dp[i][0] = dp[i - 1][0] - kGap;
    for (int k = 1; k <= m; ++k) dp[0][k] = dp[0][k - 1] - kGap;
    for (int i = 1; i <= n; ++i) {
        for (int k = 1; k <= m; ++k) {
            const double pair = dp[i - 1][k - 1] + pairScore(ref[i - 1], other[k - 1]);
            const double up = dp[i - 1][k] - kGap;
            const double left = dp[i][k - 1] - kGap;
            dp[i][k] = std::max(pair, std::max(up, left));
        }
    }

    std::vector<Op> ops;
    int i = n, k = m;
    while (i > 0 || k > 0) {
        if (i > 0 && k > 0 &&
            std::fabs(dp[i][k] - (dp[i - 1][k - 1] + pairScore(ref[i - 1], other[k - 1]))) < kEps) {
            ops.push_back({Op::Pair, i - 1, k - 1});
            --i;
            --k;
        } else if (k > 0 && (i == 0 || std::fabs(dp[i][k] - (dp[i][k - 1] - kGap)) < kEps)) {
            ops.push_back({Op::OtherOnly, -1, k - 1});
            --k;
        } else {
            ops.push_back({Op::RefOnly, i - 1, -1});
            --i;
        }
    }
    std::reverse(ops.begin(), ops.end());
    return ops;
}

// 把 N 件的行序列对齐成槽位表。参考件 = 行数最多者（并列取 key 序列字典序最小），
// 刻意与列顺序无关 —— 否则列一重排整张表的行都会换一套。
std::vector<std::vector<const Line*>> alignLines(const std::vector<std::vector<Line>>& perItem) {
    const int count = (int)perItem.size();
    if (count == 0) return {};

    int ref = 0;
    for (int i = 1; i < count; ++i) {
        const auto& a = perItem[i];
        const auto& b = perItem[ref];
        if (a.size() > b.size()) { ref = i; continue; }
        if (a.size() == b.size()) {
            std::string ka, kb;
            for (const auto& l : a) { ka += l.key; ka += '\x01'; }
            for (const auto& l : b) { kb += l.key; kb += '\x01'; }
            if (ka < kb) ref = i;
        }
    }

    const auto& refLines = perItem[ref];
    std::vector<std::vector<const Line*>> base(refLines.size(),
                                              std::vector<const Line*>(count, nullptr));
    for (size_t i = 0; i < refLines.size(); ++i) base[i][ref] = &refLines[i];

    struct Extra {
        int refIdx = -1;
        std::string key;
        std::vector<const Line*> col;
    };
    std::vector<Extra> extras;

    for (int j = 0; j < count; ++j) {
        if (j == ref) continue;
        int refIdx = -1;
        for (const Op& op : alignPair(refLines, perItem[j])) {
            if (op.t == Op::Pair) {
                base[(size_t)op.ri][j] = &perItem[j][(size_t)op.oi];
                refIdx = op.ri;
            } else if (op.t == Op::RefOnly) {
                refIdx = op.ri;
            } else {
                const Line& line = perItem[j][(size_t)op.oi];
                auto g = std::find_if(extras.begin(), extras.end(), [&](const Extra& e) {
                    return e.refIdx == refIdx && e.key == line.key && !e.col[j];
                });
                if (g == extras.end()) {
                    Extra e;
                    e.refIdx = refIdx;
                    e.key = line.key;
                    e.col.assign((size_t)count, nullptr);
                    extras.push_back(std::move(e));
                    g = extras.end() - 1;
                }
                g->col[(size_t)j] = &line;
            }
        }
    }

    std::vector<std::vector<const Line*>> out;
    auto pushExtras = [&](int at) {
        for (const auto& e : extras)
            if (e.refIdx == at) out.push_back(e.col);
    };
    pushExtras(-1);
    for (size_t i = 0; i < base.size(); ++i) {
        out.push_back(base[i]);
        pushExtras((int)i);
    }
    return out;
}

std::vector<Line> visibleLines(const ItemRecord& it) {
    std::vector<Line> lines;
    constexpr size_t kMaxComparedLines = 256;  // 序列对齐的时间和空间随行数平方增长。
    lines.reserve(std::min(it.lines.size(), kMaxComparedLines));
    for (const auto& l : it.lines) {
        if (lines.size() == kMaxComparedLines) break;
        if (text::isNameClass(l.cls)) continue;   // 装备名称显示在列头
        const std::string t = cleanStat(l.text);
        if (t.empty()) continue;
        // ⚠️ 必须先算 key 再移动 t：`{std::move(t), alignKey(t)}` 会先构造 text 成员
        // （把 t 移走），后求值的 alignKey(t) 拿到空串 → 所有行 key 都是 ""，
        // 对齐退化成"任意两行都能配"，把不同属性硬凑成一行。
        const std::string key = alignKey(t);
        lines.push_back({t, key, isSectionHeaderClass(l.cls)});
    }
    return lines;
}

// 左侧属性名：首个非空格文本剥数字与标点（保留 % 区分点伤与百分比，仅美观；对齐已按 key 完成）
std::string labelOf(const std::string& first) {
    std::string clean = first;
    removeRollHint(clean);
    const bool hasPercent = clean.find('%') != std::string::npos;
    std::string out;
    out.reserve(clean.size() + 4);
    bool lastSpace = true;
    for (size_t i = 0; i < clean.size(); ++i) {
        const char c = clean[i];
        if (isDigit(c) || c == '.' || c == ',' || c == '-') {
            if (!out.empty() && !lastSpace) { out.push_back(' '); lastSpace = true; }
            continue;
        }
        if (c == ' ' || c == '+' || c == '%' || c == '~' || c == '(' || c == ')' ||
            c == '[' || c == ']' || c == ':' || c == ';') {
            if (!out.empty() && !lastSpace) { out.push_back(' '); lastSpace = true; }
            continue;
        }
        out.push_back(c);
        lastSpace = (c == ' ');
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out.empty()) return first;
    if (hasPercent) out += " (%)";
    return out;
}

}  // namespace

std::string alignKey(const std::string& textIn) {
    std::string text = cleanStat(textIn);
    removeRollHint(text);
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const size_t length = readNumber(text, i);
        if (length) {
            size_t end = i + length;
            const size_t second = rangeSecondStart(text, end);
            out += '#';
            if (second != std::string::npos) {
                const size_t secondEnd = second + readNumber(text, second);
                if (skipPercent(text, end) != skipSpaces(text, end) &&
                    skipPercent(text, secondEnd) == skipSpaces(text, secondEnd)) out += '@';
                end = secondEnd;
            }
            i = end - 1;
            continue;
        }
        if (c == '%') {
            out.push_back('@');
            continue;
        }
        // 标点与空白一律清掉（同 IAGrim）。⚠️ 只清 ASCII：中文全角标点是多字节，
        // 按 char 比较会把 UTF-8 的字节误当标点吃进中间，破坏文本。
        if (c == ' ' || c == '\t' || c == '+' || c == '-' || c == '~' || c == ',' ||
            c == '.' || c == ':' || c == ';' || c == '(' || c == ')' || c == '[' || c == ']' || c == '{' ||
            c == '}' || c == '<' || c == '>' || c == '\'' || c == '"' || c == '/' ||
            c == '\\' || c == '|' || c == '!' || c == '?' || c == '*' || c == '#')
            continue;
        out.push_back(c);
    }
    return out;
}

bool rankValue(const std::string& raw, double& out) {
    std::string t = cleanStat(raw);
    if (t.empty()) return false;
    // 需求、要求、能量消耗、保留能量与技能固定冷却时间可以查看，但不计入最优。
    constexpr std::string_view excludedContains[] = {
        "需求", "要求", "需要", "能量消耗", "能量保留", "保留能量", "秒技能冷却",
        "requires ", "required ", "requirement", "energy cost", "mana cost",
        "energy reserved", "active energy cost", "seconds skill recharge",
    };
    const bool isReductionLine = (!t.empty() && t.front() == '-') ||
                                 text::containsCI(t, "降低") || text::containsCI(t, "减少") ||
                                 text::containsCI(t, "reduction");
    if (!isReductionLine) {
        for (const auto kw : excludedContains) {
            if (text::containsCI(t, kw)) return false;
        }
        if (text::containsCI(t.substr(0, std::min<size_t>(t.size(), 6)), "消耗")) return false;
        if (text::containsCI(t, "保留") && text::containsCI(t, "能量")) return false;
    }

    // 先去掉浮动提示，再解析实际单值或区间（范围取均值，单值取本身）。
    removeRollHint(t);
    size_t first = 0;
    while (first < t.size() && !readNumber(t, first)) ++first;
    const size_t length = readNumber(t, first);
    if (!length) return false;
    const size_t second = rangeSecondStart(t, first + length);
    if (second != std::string::npos) {
        double lo = 0.0, hi = 0.0;
        if (!readValue(t, first, length, lo) || !readValue(t, second, readNumber(t, second), hi)) return false;
        out = (lo + hi) * 0.5;
        return true;
    }
    // 检查后续是否还出现额外数字：
    // 若首数字位于行首且后续仅是 DoT 持续时间（如 "180 燃烧伤害，持续 3 秒"），仍按首数值比较；
    // 其余多数值行（如 "每 2 秒造成 4 点伤害"）退出排序。
    size_t extraCount = 0;
    size_t extraPos = std::string::npos;
    for (size_t i = first + length; i < t.size();) {
        const size_t nlen = readNumber(t, i);
        if (nlen) {
            ++extraCount;
            if (extraPos == std::string::npos) extraPos = i;
            i += nlen;
        } else {
            ++i;
        }
    }
    if (extraCount > 0) {
        if (!(first == 0 && extraCount == 1 && isDurationTail(t, first + length))) return false;
    }
    return readValue(t, first, length, out);
}

std::vector<Row> buildRows(const std::vector<const ItemRecord*>& items) {
    std::vector<Row> rows;
    const int total = (int)items.size();
    if (total < 2) return rows;

    // 对齐在"规范化顺序"（按 id 升序）下算，最后把列映射回调用方顺序，
    // 保证列顺序不影响槽位集合。
    std::vector<int> canon((size_t)total);
    for (int i = 0; i < total; ++i) canon[(size_t)i] = i;
    std::sort(canon.begin(), canon.end(), [&](int a, int b) {
        const uint32_t ia = items[(size_t)a]->id, ib = items[(size_t)b]->id;
        if (ia != ib) return ia < ib;
        return items[(size_t)a]->cloudId < items[(size_t)b]->cloudId;
    });

    std::vector<std::vector<Line>> perItem;
    perItem.reserve((size_t)total);
    for (int idx : canon) perItem.push_back(visibleLines(*items[(size_t)idx]));

    const auto slots = alignLines(perItem);

    for (const auto& slot : slots) {
        Row row;
        row.cells.assign((size_t)total, std::string());
        for (int c = 0; c < total; ++c) {
            if (slot[(size_t)c]) {
                row.cells[(size_t)canon[(size_t)c]] = slot[(size_t)c]->text;
                if (slot[(size_t)c]->isHeader) row.isHeader = true;
            }
        }

        int present = 0;
        std::string first;
        for (const auto& cell : row.cells) {
            if (cell.empty()) continue;
            ++present;
            if (first.empty()) first = cell;
        }
        if (present == 0) continue;
        row.label = labelOf(first);
        // 每件都有且全同 → 隐藏
        row.consistent = (present == total);
        if (row.consistent)
            for (const auto& cell : row.cells)
                if (cell != row.cells[0]) { row.consistent = false; break; }
        row.onlyIdx = (present == 1) ? (int)(std::find_if(row.cells.begin(), row.cells.end(),
                                                         [](const std::string& s) { return !s.empty(); }) -
                                            row.cells.begin())
                                     : -1;

        row.best.assign((size_t)total, 0);
        if (!row.consistent && present >= 2) {
            double lo = 0.0, hi = 0.0;
            bool allRanked = true;
            std::vector<double> vals((size_t)total, 0.0);
            int ranked = 0;
            for (int i = 0; i < total; ++i) {
                if (row.cells[(size_t)i].empty()) continue;   // 缺该属性不参与
                if (!rankValue(row.cells[(size_t)i], vals[(size_t)i])) {
                    allRanked = false;
                    break;
                }
                ++ranked;
                if (ranked == 1) {
                    lo = hi = vals[(size_t)i];
                } else {
                    lo = std::min(lo, vals[(size_t)i]);
                    hi = std::max(hi, vals[(size_t)i]);
                }
            }
            if (allRanked && ranked >= 2 && hi - lo >= kEps) {
                const bool preferMin = preferLowerDirection(first);
                const double target = preferMin ? lo : hi;
                for (int i = 0; i < total; ++i)
                    if (!row.cells[(size_t)i].empty() && std::fabs(vals[(size_t)i] - target) < 1e-9)
                        row.best[(size_t)i] = 1;
            }
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

Summary summarize(const std::vector<Row>& rows) {
    Summary summary;
    std::vector<size_t> wins;
    for (const auto& row : rows) {
        if (row.consistent) continue;
        ++summary.differences;
        if (row.onlyIdx >= 0) {
            ++summary.exclusive;
            continue;
        }
        if (std::none_of(row.best.begin(), row.best.end(), [](uint8_t best) { return best != 0; })) continue;
        ++summary.ranked;
        if (wins.size() < row.best.size()) wins.resize(row.best.size());
        for (size_t i = 0; i < row.best.size(); ++i)
            if (row.best[i]) ++wins[i];
    }
    size_t highest = 0;
    for (size_t i = 0; i < wins.size(); ++i) {
        if (wins[i] > highest) {
            highest = wins[i];
            summary.candidate = static_cast<int>(i);
        } else if (wins[i] == highest) {
            summary.candidate = -1;
        }
    }
    return summary;
}

std::vector<int> sortColumns(const std::vector<Row>& rows, size_t rowIndex, bool desc) {
    size_t total = 0;
    for (const auto& r : rows)
        if (r.cells.size() > total) total = r.cells.size();
    std::vector<int> order(total);
    for (size_t i = 0; i < total; ++i) order[i] = (int)i;
    if (rowIndex >= rows.size() || rows[rowIndex].cells.size() != total) return order;
    const Row& row = rows[rowIndex];

    // 取不到数值的（纯文字行 / 缺该属性）沉底；同分保持原顺序（stable_sort）
    struct Key {
        int base;
        bool has;
        double v;
    };
    std::vector<Key> keys;
    keys.reserve(total);
    for (size_t i = 0; i < total; ++i) {
        double v = 0.0;
        const bool has = rankValue(row.cells[i], v);
        keys.push_back({(int)i, has, v});
    }
    std::stable_sort(keys.begin(), keys.end(), [desc](const Key& a, const Key& b) {
        if (a.has != b.has) return a.has;
        if (!a.has) return false;
        return desc ? a.v > b.v : a.v < b.v;
    });
    for (size_t i = 0; i < total; ++i) order[i] = keys[i].base;
    return order;
}

}  // namespace compare
}  // namespace gdia
