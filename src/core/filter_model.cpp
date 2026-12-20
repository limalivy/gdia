#include "core/filter_model.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <sstream>

namespace gdia::filter {

namespace {

constexpr double kEqEpsilon = 1e-3;

double sanitizeFinite(double v, double def = 0.0) {
    return std::isfinite(v) ? v : def;
}

std::string formatNumber(double v, bool jsonMode = false) {
    if (!std::isfinite(v)) return "0";
    if (std::fabs(v) < 1e-12) return "0";
    // 仅在 64 位整数可精确表达的安全范围内以整数格式输出，避免 |v|>=2^63 时 llround UB
    if (std::fabs(v) < 9e15 && std::fabs(v - std::round(v)) < 1e-6) {
        char buf[32];
        const long long iv = static_cast<long long>(std::llround(v));
        auto res = std::to_chars(buf, buf + sizeof(buf), iv);
        if (res.ec == std::errc{}) return std::string(buf, res.ptr);
    }
    char buf[64];
    auto res = jsonMode
                   ? std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::general)
                   : std::to_chars(buf, buf + sizeof(buf), v, std::chars_format::general, 6);
    if (res.ec == std::errc{}) return std::string(buf, res.ptr);
    return "0";
}

std::string jsonEscape(std::string_view src) {
    std::string out;
    out.reserve(src.size() + 8);
    for (unsigned char c : src) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

// 轻量无异常 JSON 解析器（仅依赖标准库，用于过滤配置读写）
struct JsonVal {
    enum class Type : uint8_t { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JsonVal> arr;
    std::unordered_map<std::string, JsonVal> obj;

    const JsonVal* get(const char* key) const {
        if (type != Type::Object) return nullptr;
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }
    bool asBool(bool def = false) const { return type == Type::Bool ? b : def; }
    int asInt(int def = 0) const {
        if (type != Type::Number || !std::isfinite(num)) return def;
        const double clamped = std::clamp(std::round(num),
                                          static_cast<double>(std::numeric_limits<int>::min()),
                                          static_cast<double>(std::numeric_limits<int>::max()));
        return static_cast<int>(clamped);
    }
    uint64_t asU64(uint64_t def = 0) const {
        if (type != Type::Number || !std::isfinite(num) || num < 0.0) return def;
        if (num >= 9007199254740992.0) return def;
        return static_cast<uint64_t>(std::llround(num));
    }
    double asDouble(double def = 0.0) const {
        return (type == Type::Number && std::isfinite(num)) ? num : def;
    }
    std::string asString(const std::string& def = {}) const { return type == Type::String ? str : def; }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view s) : s_(s) {
        // 兼容记事本等编辑器带 UTF-8 BOM (EF BB BF) 保存的 JSON
        if (s_.size() >= 3 && static_cast<unsigned char>(s_[0]) == 0xEF &&
            static_cast<unsigned char>(s_[1]) == 0xBB &&
            static_cast<unsigned char>(s_[2]) == 0xBF) {
            pos_ = 3;
        }
    }

    bool parse(JsonVal& out) {
        skipWs();
        if (!parseValue(out, 0)) return false;
        skipWs();
        return pos_ == s_.size();
    }

private:
    void skipWs() {
        while (pos_ < s_.size() &&
               (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    bool consume(char c) {
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == c) {
            ++pos_;
            return true;
        }
        return false;
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parseHex4(uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(10 + c - 'a');
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(10 + c - 'A');
            else return false;
        }
        out = v;
        return true;
    }

    bool parseString(std::string& out) {
        skipWs();
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char esc = s_[pos_++];
                switch (esc) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parseHex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 2 <= s_.size() &&
                            s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!parseHex4(low)) return false;
                            if (low >= 0xDC00 && low <= 0xDFFF) {
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            }
                        }
                        appendUtf8(out, cp);
                        break;
                    }
                    default:
                        return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parseNumber(double& out) {
        skipWs();
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return false;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return false;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return false;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        double v = 0.0;
        const char* first = s_.data() + start;
        const char* last = s_.data() + pos_;
        auto res = std::from_chars(first, last, v);
        if (res.ec != std::errc{} || res.ptr != last || !std::isfinite(v)) return false;
        out = v;
        return true;
    }

    bool parseValue(JsonVal& out, int depth) {
        if (depth > 32) return false;
        skipWs();
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '"') {
            out.type = JsonVal::Type::String;
            return parseString(out.str);
        }
        if (c == '{') {
            ++pos_;
            out.type = JsonVal::Type::Object;
            skipWs();
            if (consume('}')) return true;
            while (true) {
                std::string key;
                if (!parseString(key)) return false;
                if (!consume(':')) return false;
                JsonVal val;
                if (!parseValue(val, depth + 1)) return false;
                out.obj[std::move(key)] = std::move(val);
                skipWs();
                if (consume('}')) return true;
                if (!consume(',')) return false;
            }
        }
        if (c == '[') {
            ++pos_;
            out.type = JsonVal::Type::Array;
            skipWs();
            if (consume(']')) return true;
            while (true) {
                JsonVal val;
                if (!parseValue(val, depth + 1)) return false;
                out.arr.push_back(std::move(val));
                skipWs();
                if (consume(']')) return true;
                if (!consume(',')) return false;
            }
        }
        if (s_.substr(pos_, 4) == "true") {
            pos_ += 4;
            out.type = JsonVal::Type::Bool;
            out.b = true;
            return true;
        }
        if (s_.substr(pos_, 5) == "false") {
            pos_ += 5;
            out.type = JsonVal::Type::Bool;
            out.b = false;
            return true;
        }
        if (s_.substr(pos_, 4) == "null") {
            pos_ += 4;
            out.type = JsonVal::Type::Null;
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            out.type = JsonVal::Type::Number;
            return parseNumber(out.num);
        }
        return false;
    }

    std::string_view s_;
    size_t pos_ = 0;
};

const char* opToCode(CompareOp op) {
    switch (op) {
        case CompareOp::Gt:         return "gt";
        case CompareOp::Ge:         return "ge";
        case CompareOp::Lt:         return "lt";
        case CompareOp::Le:         return "le";
        case CompareOp::Eq:         return "eq";
        case CompareOp::GtStashMax: return "gt_stash_max";
        case CompareOp::LtStashMin: return "lt_stash_min";
    }
    return "ge";
}

CompareOp opFromCode(std::string_view s) {
    if (s == "gt" || s == ">") return CompareOp::Gt;
    if (s == "ge" || s == ">=") return CompareOp::Ge;
    if (s == "lt" || s == "<") return CompareOp::Lt;
    if (s == "le" || s == "<=") return CompareOp::Le;
    if (s == "eq" || s == "=") return CompareOp::Eq;
    if (s == "gt_stash_max") return CompareOp::GtStashMax;
    if (s == "lt_stash_min") return CompareOp::LtStashMin;
    return CompareOp::Ge;
}

const char* visToCode(VisibilityAction v) {
    switch (v) {
        case VisibilityAction::Vanilla: return "vanilla";
        case VisibilityAction::Show:    return "show";
        case VisibilityAction::Hide:    return "hide";
    }
    return "vanilla";
}

VisibilityAction visFromCode(std::string_view s) {
    if (s == "show") return VisibilityAction::Show;
    if (s == "hide") return VisibilityAction::Hide;
    return VisibilityAction::Vanilla;
}

const char* beamToCode(BeamStyle b) {
    switch (b) {
        case BeamStyle::Keep:         return "keep";
        case BeamStyle::None:         return "none";
        case BeamStyle::Epic:         return "epic";
        case BeamStyle::Legendary:    return "legendary";
        case BeamStyle::DoubleRare:   return "double_rare";
        case BeamStyle::MiDoubleRare: return "mi_double_rare";
    }
    return "keep";
}

BeamStyle beamFromCode(std::string_view s) {
    if (s == "none") return BeamStyle::None;
    if (s == "epic") return BeamStyle::Epic;
    if (s == "legendary") return BeamStyle::Legendary;
    if (s == "double_rare") return BeamStyle::DoubleRare;
    if (s == "mi_double_rare") return BeamStyle::MiDoubleRare;
    return BeamStyle::Keep;
}

const char* minimapToCode(MinimapStyle m) {
    switch (m) {
        case MinimapStyle::Keep:         return "keep";
        case MinimapStyle::None:         return "none";
        case MinimapStyle::Epic:         return "epic";
        case MinimapStyle::Legendary:    return "legendary";
        case MinimapStyle::DoubleRare:   return "double_rare";
        case MinimapStyle::MiDoubleRare: return "mi_double_rare";
    }
    return "keep";
}

MinimapStyle minimapFromCode(std::string_view s) {
    if (s == "none") return MinimapStyle::None;
    if (s == "epic") return MinimapStyle::Epic;
    if (s == "legendary") return MinimapStyle::Legendary;
    if (s == "double_rare") return MinimapStyle::DoubleRare;
    if (s == "mi_double_rare") return MinimapStyle::MiDoubleRare;
    return MinimapStyle::Keep;
}

const char* soundToCode(SoundStyle s) {
    return s == SoundStyle::None ? "none" : "keep";
}

SoundStyle soundFromCode(std::string_view s) {
    return s == "none" ? SoundStyle::None : SoundStyle::Keep;
}

const char* slotToCode(AffixSlot s) {
    switch (s) {
        case AffixSlot::Any:       return "any";
        case AffixSlot::Prefix:    return "prefix";
        case AffixSlot::Suffix:    return "suffix";
        case AffixSlot::Ascendant: return "ascendant";
    }
    return "any";
}

AffixSlot slotFromCode(std::string_view s) {
    if (s == "prefix") return AffixSlot::Prefix;
    if (s == "suffix") return AffixSlot::Suffix;
    if (s == "ascendant") return AffixSlot::Ascendant;
    return AffixSlot::Any;
}

const char* condKindToCode(PrecisionCondition::Kind k) {
    switch (k) {
        case PrecisionCondition::Kind::ItemStat:  return "item_stat";
        case PrecisionCondition::Kind::Affix:     return "affix";
        case PrecisionCondition::Kind::AffixStat: return "affix_stat";
    }
    return "item_stat";
}

PrecisionCondition::Kind condKindFromCode(std::string_view s) {
    if (s == "affix") return PrecisionCondition::Kind::Affix;
    if (s == "affix_stat") return PrecisionCondition::Kind::AffixStat;
    return PrecisionCondition::Kind::ItemStat;
}

void writeActionJson(std::ostringstream& oss, const FilterAction& a) {
    oss << "{\"visibility\":\"" << visToCode(a.visibility)
        << "\",\"beam\":\"" << beamToCode(a.beam)
        << "\",\"minimap\":\"" << minimapToCode(a.minimap)
        << "\",\"sound\":\"" << soundToCode(a.sound) << "\"}";
}

FilterAction readActionJson(const JsonVal* v) {
    FilterAction a;
    if (!v || v->type != JsonVal::Type::Object) return a;
    if (auto* x = v->get("visibility")) a.visibility = visFromCode(x->asString());
    if (auto* x = v->get("beam")) a.beam = beamFromCode(x->asString());
    if (auto* x = v->get("minimap")) a.minimap = minimapFromCode(x->asString());
    if (auto* x = v->get("sound")) a.sound = soundFromCode(x->asString());
    return a;
}

void writeStringArray(std::ostringstream& oss, const std::vector<std::string>& arr) {
    oss << "[";
    for (size_t i = 0; i < arr.size(); ++i) {
        if (i) oss << ",";
        oss << "\"" << jsonEscape(arr[i]) << "\"";
    }
    oss << "]";
}

void readStringArray(const JsonVal* v, std::vector<std::string>& out, bool canonicalize = false) {
    out.clear();
    if (!v || v->type != JsonVal::Type::Array) return;
    for (const auto& item : v->arr) {
        if (item.type != JsonVal::Type::String) continue;
        std::string s = canonicalize ? canonicalPath(item.str) : item.str;
        if (!s.empty()) out.push_back(std::move(s));
    }
}

void writeConditionsJson(std::ostringstream& oss, const std::vector<PrecisionCondition>& conditions) {
    oss << ",\"conditions\":[";
    for (size_t ci = 0; ci < conditions.size(); ++ci) {
        const auto& c = conditions[ci];
        if (ci) oss << ",";
        oss << "{\"kind\":\"" << condKindToCode(c.kind) << "\""
            << ",\"statId\":\"" << jsonEscape(c.statId) << "\""
            << ",\"statLabel\":\"" << jsonEscape(c.statLabel) << "\""
            << ",\"op\":\"" << opToCode(c.op) << "\""
            << ",\"value\":" << formatNumber(c.value, true)
            << ",\"affixSlot\":\"" << slotToCode(c.affixSlot) << "\""
            << ",\"affixName\":\"" << jsonEscape(c.affixName) << "\""
            << ",\"allTiers\":" << (c.allTiers ? "true" : "false")
            << ",\"affixPaths\":";
        writeStringArray(oss, c.affixPaths);
        oss << "}";
    }
    oss << "]";
}

bool readConditionsJson(const JsonVal& rule, std::vector<PrecisionCondition>& conditions, bool affixesOnly) {
    const auto* cs = rule.get("conditions");
    if (!cs) return true;
    if (cs->type != JsonVal::Type::Array) return false;
    for (const auto& cv : cs->arr) {
        if (cv.type != JsonVal::Type::Object) return false;
        PrecisionCondition c;
        if (auto* v = cv.get("kind")) c.kind = condKindFromCode(v->asString());
        if (auto* v = cv.get("statId")) c.statId = v->asString();
        if (auto* v = cv.get("statLabel")) c.statLabel = v->asString();
        if (auto* v = cv.get("op")) c.op = opFromCode(v->asString());
        if (auto* v = cv.get("value")) c.value = v->asDouble(0.0);
        if (auto* v = cv.get("affixSlot")) c.affixSlot = slotFromCode(v->asString());
        if (auto* v = cv.get("affixFamily")) c.affixFamily = v->asString();
        if (auto* v = cv.get("affixName")) c.affixName = v->asString();
        if (auto* v = cv.get("allTiers")) c.allTiers = v->asBool(true);
        readStringArray(cv.get("affixPaths"), c.affixPaths, true);
        // 通用规则不能忽略未知条件，否则原本受限的隐藏规则可能匹配全部装备。
        if (affixesOnly && c.kind != PrecisionCondition::Kind::Affix &&
            c.kind != PrecisionCondition::Kind::AffixStat) return false;
        conditions.push_back(std::move(c));
    }
    return true;
}

void expandAffixTiers(std::vector<PrecisionCondition>& conditions, const AffixStatIndex* index) {
    for (auto& cond : conditions) {
        if (cond.kind == PrecisionCondition::Kind::Affix) {
            std::unordered_set<std::string> ap;
            if (cond.allTiers && index) {
                const std::string anchor = !cond.affixPaths.empty() ? canonicalPath(cond.affixPaths.front())
                                                                    : std::string{};
                if (const auto* siblings = index->siblingPathsByRecord(anchor, cond.affixFamily)) {
                    for (const auto& p : *siblings) ap.insert(canonicalPath(p));
                }
            }
            for (const auto& p : cond.affixPaths) {
                const auto cp = canonicalPath(p);
                if (!cp.empty()) ap.insert(cp);
            }
            cond.affixPaths.assign(ap.begin(), ap.end());
        }
    }
}

bool matchQualityMask(uint32_t mask, IItemView& item) {
    if (mask == 0) return true;
    const int eff = item.effectiveClass();
    const bool isMI = (item.baseClass() == canonical_class::kRare);
    const bool isDR = (item.prefixClass() == canonical_class::kRare &&
                       item.suffixClass() == canonical_class::kRare);
    if ((mask & QCommon) && eff == canonical_class::kCommon) return true;
    if ((mask & QMagical) && eff == canonical_class::kMagical) return true;
    if ((mask & QRareNormal) && eff == canonical_class::kRare && !isMI && !isDR) return true;
    if ((mask & QMonsterMI) && isMI) return true;
    if ((mask & QDoubleRare) && isDR) return true;
    if ((mask & QMiDoubleRare) && isMI && isDR) return true;
    if ((mask & QEpic) && eff == canonical_class::kEpic) return true;
    if ((mask & QLegendary) && eff == canonical_class::kLegendary) return true;
    return false;
}

bool matchAffixPathInSlot(AffixSlot slot, const std::vector<std::string>& targets, IItemView& item) {
    if (targets.empty()) return false;
    auto has = [&](std::string_view actual) {
        if (actual.empty()) return false;
        for (const auto& t : targets) {
            if (actual == t) return true;
        }
        return false;
    };
    switch (slot) {
        case AffixSlot::Prefix:    return has(item.prefixRecord());
        case AffixSlot::Suffix:    return has(item.suffixRecord());
        case AffixSlot::Ascendant: return has(item.ascendant1()) || has(item.ascendant2());
        case AffixSlot::Any:
            return has(item.prefixRecord()) || has(item.suffixRecord()) ||
                   has(item.ascendant1()) || has(item.ascendant2());
    }
    return false;
}

bool matchAffixStatInSlot(AffixSlot slot, std::string_view statId, IItemView& item, const AffixStatIndex* index) {
    if (!index || statId.empty()) return false;
    switch (slot) {
        case AffixSlot::Prefix:    return index->hasStat(item.prefixRecord(), statId);
        case AffixSlot::Suffix:    return index->hasStat(item.suffixRecord(), statId);
        case AffixSlot::Ascendant:
            return index->hasStat(item.ascendant1(), statId) || index->hasStat(item.ascendant2(), statId);
        case AffixSlot::Any:
            return index->hasStat(item.prefixRecord(), statId) ||
                   index->hasStat(item.suffixRecord(), statId) ||
                   index->hasStat(item.ascendant1(), statId) ||
                   index->hasStat(item.ascendant2(), statId);
    }
    return false;
}

bool evalAffixConditions(const std::vector<PrecisionCondition>& conditions, IItemView& item,
                         const AffixStatIndex* index, bool& unresolvedOut) {
    // 先按词缀路径短路，再查词缀属性索引。
    for (const auto& c : conditions) {
        if (c.kind == PrecisionCondition::Kind::Affix) {
            if (!matchAffixPathInSlot(c.affixSlot, c.affixPaths, item)) return false;
        }
    }
    for (const auto& c : conditions) {
        if (c.kind == PrecisionCondition::Kind::AffixStat) {
            if (!matchAffixStatInSlot(c.affixSlot, c.statId, item, index)) {
                const auto unknown = [&](std::string_view path) {
                    return !path.empty() && (!index || !index->affixToStats.count(std::string(path)));
                };
                const bool any = c.affixSlot == AffixSlot::Any;
                unresolvedOut = ((any || c.affixSlot == AffixSlot::Prefix) && unknown(item.prefixRecord())) ||
                                ((any || c.affixSlot == AffixSlot::Suffix) && unknown(item.suffixRecord())) ||
                                ((any || c.affixSlot == AffixSlot::Ascendant) &&
                                 (unknown(item.ascendant1()) || unknown(item.ascendant2())));
                return false;
            }
        }
    }
    return true;
}

bool evalPrecisionRule(const PrecisionRule& rule, IItemView& item, const AffixStatIndex* index,
                       bool& deferredOut, bool& unresolvedOut) {
    if (!evalAffixConditions(rule.conditions, item, index, unresolvedOut)) return false;
    for (const auto& c : rule.conditions) {
        if (c.kind == PrecisionCondition::Kind::ItemStat) {
            const StatSpec* spec = findStat(c.statId);
            if (!spec) {
                unresolvedOut = true;
                return false;
            }
            if (c.op == CompareOp::GtStashMax) {
                const StashStatBounds b = item.stashStatBounds(*spec);
                if (b.status == StashStatStatus::Pending) {
                    deferredOut = true;
                    return false;
                }
                if (b.status == StashStatStatus::Unavailable) {
                    unresolvedOut = true;
                    return false;
                }
                float actualF = 0.0f;
                if (!item.tryReadStat(*spec, actualF)) {
                    unresolvedOut = true;
                    return false;
                }
                if (b.count == 0) continue;  // 当前模式仓库确实无同底材装备：视为破纪录满足
                const double actual = static_cast<double>(actualF);
                if (!(actual > static_cast<double>(b.maxVal) + kEqEpsilon)) return false;
            } else if (c.op == CompareOp::LtStashMin) {
                const StashStatBounds b = item.stashStatBounds(*spec);
                if (b.status == StashStatStatus::Pending) {
                    deferredOut = true;
                    return false;
                }
                if (b.status == StashStatStatus::Unavailable) {
                    unresolvedOut = true;
                    return false;
                }
                if (b.count == 0) return false;  // 当前模式仓库无同底材装备：绝不视为低于最小值
                float actualF = 0.0f;
                if (!item.tryReadStat(*spec, actualF)) {
                    unresolvedOut = true;
                    return false;
                }
                const double actual = static_cast<double>(actualF);
                if (!(actual < static_cast<double>(b.minVal) - kEqEpsilon)) return false;
            } else {
                float actualF = 0.0f;
                if (!item.tryReadStat(*spec, actualF)) {
                    unresolvedOut = true;
                    return false;
                }
                const double actual = static_cast<double>(actualF);
                if (!evalCompare(actual, c.op, c.value)) return false;
            }
        }
    }
    return true;
}

bool evalGeneralRule(const GeneralRule& rule, IItemView& item, const AffixStatIndex* index, bool& unresolvedOut) {
    // 1. 装备品质（最廉价）
    if (rule.qualityMask != 0 && !matchQualityMask(rule.qualityMask, item)) return false;
    // 2. 穿戴需求等级
    if (rule.hasReqLevel && !evalCompare(static_cast<double>(item.reqLevel()), rule.reqLevelOp,
                                         static_cast<double>(rule.reqLevel))) {
        return false;
    }
    // 3. 是否飞升装备
    if (rule.ascendedMode != 0) {
        const bool asc = item.isAscended();
        if (rule.ascendedMode == 1 && !asc) return false;
        if (rule.ascendedMode == 2 && asc) return false;
    }
    // 4. 是否属于套装 / x 套装
    if (rule.setMode != 0) {
        const std::string_view setRec = item.setRecord();
        bool inSet = false;
        if (rule.setPaths.empty()) {
            inSet = !setRec.empty();
        } else if (!setRec.empty()) {
            for (const auto& sp : rule.setPaths) {
                if (setRec == sp) {
                    inSet = true;
                    break;
                }
            }
        }
        if (rule.setMode == 1 && !inSet) return false;
        if (rule.setMode == 2 && inSet) return false;
    }
    // 5. 仓库中装备数量（普通/专家模式独立统计）
    if (rule.hasStashCount && !evalCompare(static_cast<double>(item.stashCountSameBase()), rule.stashCountOp,
                                           static_cast<double>(rule.stashCount))) {
        return false;
    }
    return evalAffixConditions(rule.conditions, item, index, unresolvedOut);
}

}  // namespace

const char* compareOpSymbol(CompareOp op) {
    switch (op) {
        case CompareOp::Gt:         return ">";
        case CompareOp::Ge:         return ">=";
        case CompareOp::Lt:         return "<";
        case CompareOp::Le:         return "<=";
        case CompareOp::Eq:         return "=";
        case CompareOp::GtStashMax: return "> 仓库同装备最大值";
        case CompareOp::LtStashMin: return "< 仓库同装备最小值";
    }
    return ">=";
}

const char* compareOpName(CompareOp op) {
    switch (op) {
        case CompareOp::Gt:         return "大于 (>)";
        case CompareOp::Ge:         return "大于等于 (>=)";
        case CompareOp::Lt:         return "小于 (<)";
        case CompareOp::Le:         return "小于等于 (<=)";
        case CompareOp::Eq:         return "等于 (=)";
        case CompareOp::GtStashMax: return "大于仓库同装备同属性最大值";
        case CompareOp::LtStashMin: return "小于仓库同装备同属性最小值";
    }
    return "大于等于 (>=)";
}

bool isStashStatCompareOp(CompareOp op) {
    return op == CompareOp::GtStashMax || op == CompareOp::LtStashMin;
}

bool evalCompare(double lhs, CompareOp op, double rhs) {
    switch (op) {
        case CompareOp::Gt: return lhs > rhs + kEqEpsilon;
        case CompareOp::Ge: return lhs >= rhs - kEqEpsilon;
        case CompareOp::Lt: return lhs < rhs - kEqEpsilon;
        case CompareOp::Le: return lhs <= rhs + kEqEpsilon;
        case CompareOp::Eq: return std::fabs(lhs - rhs) <= kEqEpsilon;
        case CompareOp::GtStashMax: return lhs > rhs + kEqEpsilon;
        case CompareOp::LtStashMin: return lhs < rhs - kEqEpsilon;
    }
    return false;
}

const char* visibilityLabel(VisibilityAction v) {
    switch (v) {
        case VisibilityAction::Vanilla: return "沿用原版";
        case VisibilityAction::Show:    return "显示";
        case VisibilityAction::Hide:    return "隐藏";
    }
    return "沿用原版";
}

const char* beamStyleLabel(BeamStyle b) {
    switch (b) {
        case BeamStyle::Keep:         return "保持原版";
        case BeamStyle::None:         return "关闭光柱";
        case BeamStyle::Epic:         return "史诗(蓝)";
        case BeamStyle::Legendary:    return "传奇(紫)";
        case BeamStyle::DoubleRare:   return "双绿(绿)";
        case BeamStyle::MiDoubleRare: return "特绿双绿";
    }
    return "保持原版";
}

const char* minimapStyleLabel(MinimapStyle m) {
    switch (m) {
        case MinimapStyle::Keep:         return "保持原版";
        case MinimapStyle::None:         return "不显示";
        case MinimapStyle::Epic:         return "史诗蓝星";
        case MinimapStyle::Legendary:    return "传奇紫星";
        case MinimapStyle::DoubleRare:   return "双绿绿星";
        case MinimapStyle::MiDoubleRare: return "特绿双绿星";
    }
    return "保持原版";
}

const char* soundStyleLabel(SoundStyle s) {
    return s == SoundStyle::None ? "静音" : "保持原版";
}

const char* affixSlotLabel(AffixSlot s) {
    switch (s) {
        case AffixSlot::Any:       return "任意词缀";
        case AffixSlot::Prefix:    return "前缀";
        case AffixSlot::Suffix:    return "后缀";
        case AffixSlot::Ascendant: return "飞升词缀";
    }
    return "任意词缀";
}

const std::vector<QualityOption>& qualityOptions() {
    static const std::vector<QualityOption> opts = {
        {QCommon,       "普通 (白装)",     "白装"},
        {QMagical,      "魔法 (黄装)",     "黄装"},
        {QRareNormal,   "普通绿装 (非MI/双绿)", "普通绿"},
        {QMonsterMI,    "特绿 (MI)",       "特绿"},
        {QDoubleRare,   "双绿 (双稀有词缀)", "双绿"},
        {QMiDoubleRare, "特绿双绿",        "特绿双绿"},
        {QEpic,         "史诗 (蓝装)",     "史诗"},
        {QLegendary,    "传奇 (紫装)",     "传奇"},
    };
    return opts;
}

std::string canonicalPath(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c == '/' && !out.empty() && out.back() == '/') continue;
        out.push_back(c);
    }
    while (!out.empty() && out.front() == '/') out.erase(out.begin());
    return out;
}

const std::vector<const char*>& statCategories() {
    static const std::vector<const char*> cats = {
        "基础", "抗性", "抗性上限", "伤害", "点伤与反击", "护甲/盾牌", "技能", "种族", "转化", "宠物"
    };
    return cats;
}

const std::vector<StatSpec>& allStats() {
    static const std::vector<StatSpec> specs = []() {
        std::vector<StatSpec> v;
        v.reserve(240);
        auto add = [&](const char* id, const char* label, const char* cat,
                       StatBinding b, uint8_t p1, uint8_t p2, uint8_t p3,
                       const char* dbr, const char* alt, bool pct) {
            v.push_back(StatSpec{id, label, cat, b, p1, p2, p3, dbr, alt, pct});
        };

        // ---- 基础属性（CharAttributeType 规范编号）
        add("oa",               "攻击能力 OA",         "基础", StatBinding::Char, 21, 0, 0, "characterOffensiveAbility", nullptr, false);
        add("oa_pct",           "攻击能力 OA (%)",     "基础", StatBinding::Char, 22, 0, 0, "characterOffensiveAbilityModifier", nullptr, true);
        add("da",               "防御能力 DA",         "基础", StatBinding::Char, 23, 0, 0, "characterDefensiveAbility", nullptr, false);
        add("da_pct",           "防御能力 DA (%)",     "基础", StatBinding::Char, 24, 0, 0, "characterDefensiveAbilityModifier", nullptr, true);
        add("hp",               "生命值",              "基础", StatBinding::Char,  4, 0, 0, "characterLife", nullptr, false);
        add("hp_pct",           "生命值 (%)",          "基础", StatBinding::Char,  4, 1, 0, "characterLifeModifier", nullptr, true);
        add("energy",           "能量值",              "基础", StatBinding::Char,  5, 0, 0, "characterMana", nullptr, false);
        add("energy_pct",       "能量值 (%)",          "基础", StatBinding::Char,  5, 1, 0, "characterManaModifier", nullptr, true);
        add("atk_spd",          "攻击速度 (%)",        "基础", StatBinding::Char, 15, 1, 0, "characterAttackSpeedModifier", nullptr, true);
        add("cast_spd",         "施法速度 (%)",        "基础", StatBinding::Char, 16, 1, 0, "characterSpellCastSpeedModifier", nullptr, true);
        add("move_spd",         "移动速度 (%)",        "基础", StatBinding::Char, 14, 1, 0, "characterRunSpeedModifier", nullptr, true);
        add("tot_spd",          "总速度 (%)",          "基础", StatBinding::Char, 13, 1, 0, "characterTotalSpeedModifier", nullptr, true);
        add("physique",         "体格",                "基础", StatBinding::Char,  1, 0, 0, "characterStrength", nullptr, false);
        add("physique_pct",     "体格 (%)",            "基础", StatBinding::Char,  1, 1, 0, "characterStrengthModifier", nullptr, true);
        add("cunning",          "灵巧",                "基础", StatBinding::Char,  2, 0, 0, "characterDexterity", nullptr, false);
        add("cunning_pct",      "灵巧 (%)",            "基础", StatBinding::Char,  2, 1, 0, "characterDexterityModifier", nullptr, true);
        add("spirit",           "精神",                "基础", StatBinding::Char,  3, 0, 0, "characterIntelligence", nullptr, false);
        add("spirit_pct",       "精神 (%)",            "基础", StatBinding::Char,  3, 1, 0, "characterIntelligenceModifier", nullptr, true);
        add("life_regen",       "生命恢复",            "基础", StatBinding::Char,  6, 0, 0, "characterLifeRegen", nullptr, false);
        add("life_regen_pct",   "生命恢复 (%)",        "基础", StatBinding::Char,  6, 1, 0, "characterLifeRegenModifier", nullptr, true);
        add("energy_regen",     "能量恢复",            "基础", StatBinding::Char,  7, 0, 0, "characterManaRegen", nullptr, false);
        add("energy_regen_pct", "能量恢复 (%)",        "基础", StatBinding::Char,  7, 1, 0, "characterManaRegenModifier", nullptr, true);
        add("constitution",     "体质",                "基础", StatBinding::Char, 10, 0, 0, "characterConstitution", nullptr, false);
        add("heal_inc",         "治疗效果加成 (%)",    "基础", StatBinding::Char, 11, 1, 0, "characterHealIncreasePercent", nullptr, true);
        add("dodge",            "近战闪避 (%)",        "基础", StatBinding::Char, 27, 0, 0, "characterDodgePercent", nullptr, true);
        add("deflect",          "偏转投射物 (%)",      "基础", StatBinding::Char, 28, 0, 0, "characterDeflectProjectile", nullptr, true);
        add("energy_absorb",    "吸收法术能量 (%)",    "基础", StatBinding::Char, 26, 0, 0, "characterEnergyAbsorptionPercent", nullptr, true);
        add("exp_gain",         "经验获取 (%)",        "基础", StatBinding::Char, 55, 0, 0, "characterIncreasedExperience", nullptr, true);
        add("req_red_all",      "装备属性需求降低 (%)", "基础", StatBinding::Char, 53, 0, 0, "characterGlobalReqReduction", nullptr, true);
        add("req_red_lvl",      "装备等级需求降低",    "基础", StatBinding::Char, 54, 0, 0, "characterLevelReqReduction", nullptr, false);

        // ---- 护甲与盾牌
        add("armor",            "装备护甲值",          "护甲/盾牌", StatBinding::Combat, 3, 38, 1, "armorProtection", "defensiveBonusProtection", false);
        add("armor_pct",        "护甲加成 (%)",        "护甲/盾牌", StatBinding::Combat, 4, 40, 1, "defensiveProtectionModifier", nullptr, true);
        add("armor_absorb",     "护甲吸收 (%)",        "护甲/盾牌", StatBinding::Combat, 4, 39, 1, "defensiveAbsorptionModifier", nullptr, true);
        add("reflect_red",      "反射伤害减免 (%)",    "护甲/盾牌", StatBinding::Combat, 3, 63, 1, "defensivePercentReflectionResistance", nullptr, true);
        add("block_chance",     "盾牌格挡几率 (%)",    "护甲/盾牌", StatBinding::Shield, 0, 0, 0, "defensiveBlockChance", nullptr, true);
        add("block_dmg",        "盾牌格挡值",          "护甲/盾牌", StatBinding::Shield, 1, 0, 0, "defensiveBlock", "defensiveBlockAmount", false);
        add("block_absorb",     "盾牌格挡吸收 (%)",    "护甲/盾牌", StatBinding::Shield, 2, 0, 0, "blockAbsorption", nullptr, true);
        add("block_recovery",   "盾牌格挡恢复 (ms)",   "护甲/盾牌", StatBinding::Shield, 3, 0, 0, "blockRecoveryTime", nullptr, false);
        add("block_chance_mod", "格挡几率加成 (%)",    "护甲/盾牌", StatBinding::Combat, 3, 55, 1, "defensiveBlockModifier", nullptr, true);
        add("block_dmg_mod",    "格挡伤害加成 (%)",    "护甲/盾牌", StatBinding::Combat, 3, 56, 1, "defensiveBlockAmountModifier", nullptr, true);
        add("block_rec_red",    "格挡恢复缩短 (%)",    "护甲/盾牌", StatBinding::Char,   25, 0, 0, "characterDefensiveBlockRecoveryReduction", nullptr, true);

        // ---- 技能属性
        add("skills.all",       "+全技能等级",         "技能", StatBinding::AllSkills, 0, 0, 0, "augmentAllLevel", nullptr, false);
        add("cdr",              "技能冷却缩减 CDR (%)", "技能", StatBinding::Skill, 1, 0, 0, "skillCooldownReduction", nullptr, true);
        add("skill_energy_red", "技能能量消耗降低 (%)", "技能", StatBinding::Skill, 2, 0, 0, "skillManaCostReduction", nullptr, true);
        add("proj_spd",         "投射物速度 (%)",      "技能", StatBinding::Skill, 3, 0, 0, "skillProjectileSpeedModifier", nullptr, true);
        add("combo_cost_red",   "连击充能消耗缩减 (%)", "技能", StatBinding::Skill, 4, 0, 0, "skillComboChargeSpendReduction", nullptr, true);

        // ---- 抗性（等效抗性 domain=8，含元素抗/全抗叠加）
        add("res.phys",         "物理抗性 (%)",        "抗性", StatBinding::Combat, 8,  2, 1, "defensivePhysical", nullptr, true);
        add("res.pierce",       "穿刺抗性 (%)",        "抗性", StatBinding::Combat, 8,  4, 1, "defensivePierce", nullptr, true);
        add("res.cold",         "冰冷抗性 (%)",        "抗性", StatBinding::Combat, 8,  5, 1, "defensiveCold", nullptr, true);
        add("res.fire",         "火焰抗性 (%)",        "抗性", StatBinding::Combat, 8,  6, 1, "defensiveFire", nullptr, true);
        add("res.poison",       "毒酸抗性 (%)",        "抗性", StatBinding::Combat, 8,  7, 1, "defensivePoison", nullptr, true);
        add("res.lightning",    "闪电抗性 (%)",        "抗性", StatBinding::Combat, 8,  8, 1, "defensiveLightning", nullptr, true);
        add("res.vit",          "活力抗性 (%)",        "抗性", StatBinding::Combat, 8,  9, 1, "defensiveLife", nullptr, true);
        add("res.chaos",        "混乱抗性 (%)",        "抗性", StatBinding::Combat, 8, 10, 1, "defensiveChaos", nullptr, true);
        add("res.aether",       "虚化抗性 (%)",        "抗性", StatBinding::Combat, 8, 11, 1, "defensiveAether", nullptr, true);
        add("res.bleed",        "流血抗性 (%)",        "抗性", StatBinding::Combat, 8, 15, 1, "defensiveBleeding", nullptr, true);
        add("res.elem",         "元素抗性 (%)",        "抗性", StatBinding::Combat, 3, 58, 1, "defensiveElementalResistance", "defensiveElemental", true);
        add("res.all",          "所有抗性 (%)",        "抗性", StatBinding::Combat, 3, 60, 1, "defensiveAllResistance", nullptr, true);
        add("res.stun",         "晕眩抗性 (%)",        "抗性", StatBinding::Combat, 8, 42, 1, "defensiveStun", nullptr, true);
        add("res.slow",         "减速抗性 (%)",        "抗性", StatBinding::Combat, 8, 16, 1, "defensiveTotalSpeedResistance", nullptr, true);
        add("res.trap",         "禁锢抗性 (%)",        "抗性", StatBinding::Combat, 8, 44, 1, "defensiveTrap", nullptr, true);
        add("res.freeze",       "冰冻抗性 (%)",        "抗性", StatBinding::Combat, 8, 45, 1, "defensiveFreeze", nullptr, true);
        add("res.petrify",      "石化抗性 (%)",        "抗性", StatBinding::Combat, 8, 46, 1, "defensivePetrify", nullptr, true);
        add("res.sleep",        "睡眠抗性 (%)",        "抗性", StatBinding::Combat, 8, 43, 1, "defensiveSleep", nullptr, true);
        add("res.disrupt",      "技能打断抗性 (%)",    "抗性", StatBinding::Combat, 8, 13, 1, "defensiveDisruption", nullptr, true);
        add("res.life_leech",   "生命偷取抗性 (%)",    "抗性", StatBinding::Combat, 8, 20, 1, "defensiveSlowLifeLeach", nullptr, true);
        add("res.cc",           "全控制抗性 (%)",      "抗性", StatBinding::Combat, 8, 54, 1, "defensiveCrowdControl", nullptr, true);
        add("res_dur.poison",   "缩短中毒时长 (%)",    "抗性", StatBinding::Combat, 12,  7, 2, "defensivePoisonDuration", nullptr, true);
        add("res_dur.bleed",    "缩短流血时长 (%)",    "抗性", StatBinding::Combat, 12, 15, 2, "defensiveBleedingDuration", nullptr, true);

        // ---- 抗性上限（等效 domain=10，含全抗上限叠加）
        add("res_max.phys",      "物理抗性上限 (%)",   "抗性上限", StatBinding::Combat, 10,  2, 1, "defensivePhysicalMaxResist", nullptr, true);
        add("res_max.pierce",    "穿刺抗性上限 (%)",   "抗性上限", StatBinding::Combat, 10,  4, 1, "defensivePierceMaxResist", nullptr, true);
        add("res_max.cold",      "冰冷抗性上限 (%)",   "抗性上限", StatBinding::Combat, 10,  5, 1, "defensiveColdMaxResist", nullptr, true);
        add("res_max.fire",      "火焰抗性上限 (%)",   "抗性上限", StatBinding::Combat, 10,  6, 1, "defensiveFireMaxResist", nullptr, true);
        add("res_max.poison",    "毒酸抗性上限 (%)",   "抗性上限", StatBinding::Combat, 10,  7, 1, "defensivePoisonMaxResist", nullptr, true);
        add("res_max.lightning", "闪电抗性上限 (%)",   "抗性上限", StatBinding::Combat, 10,  8, 1, "defensiveLightningMaxResist", nullptr, true);
        add("res_max.vit",       "活力抗性上限 (%)",   "抗性上限", StatBinding::Combat, 10,  9, 1, "defensiveLifeMaxResist", nullptr, true);
        add("res_max.chaos",     "混乱抗性上限 (%)",   "抗性上限", StatBinding::Combat, 10, 10, 1, "defensiveChaosMaxResist", nullptr, true);
        add("res_max.aether",    "虚化抗性上限 (%)",   "抗性上限", StatBinding::Combat, 10, 11, 1, "defensiveAetherMaxResist", nullptr, true);
        add("res_max.bleed",     "流血抗性上限 (%)",   "抗性上限", StatBinding::Combat, 10, 15, 1, "defensiveBleedingMaxResist", nullptr, true);
        add("res_max.all",       "所有抗性上限 (%)",   "抗性上限", StatBinding::Combat,  7, 64, 1, "defensiveAllMaxResist", nullptr, true);

        // ---- 伤害加成与进攻特效（等效伤害加成 domain=9）
        add("dmg.all",           "所有伤害 (%)",       "伤害", StatBinding::Combat, 2, 60, 1, "offensiveTotalDamageModifier", nullptr, true);
        add("dmg.elem",          "元素伤害 (%)",       "伤害", StatBinding::Combat, 2, 58, 1, "offensiveElementalModifier", nullptr, true);
        add("dmg.phys",          "物理伤害 (%)",       "伤害", StatBinding::Combat, 9,  2, 1, "offensivePhysicalModifier", nullptr, true);
        add("dmg.pierce",        "穿刺伤害 (%)",       "伤害", StatBinding::Combat, 9,  4, 1, "offensivePierceModifier", nullptr, true);
        add("dmg.cold",          "冰冷伤害 (%)",       "伤害", StatBinding::Combat, 9,  5, 1, "offensiveColdModifier", nullptr, true);
        add("dmg.fire",          "火焰伤害 (%)",       "伤害", StatBinding::Combat, 9,  6, 1, "offensiveFireModifier", nullptr, true);
        add("dmg.poison",        "酸毒伤害 (%)",       "伤害", StatBinding::Combat, 9,  7, 1, "offensivePoisonModifier", nullptr, true);
        add("dmg.lightning",     "闪电伤害 (%)",       "伤害", StatBinding::Combat, 9,  8, 1, "offensiveLightningModifier", nullptr, true);
        add("dmg.vit",           "活力伤害 (%)",       "伤害", StatBinding::Combat, 9,  9, 1, "offensiveLifeModifier", nullptr, true);
        add("dmg.chaos",         "混乱伤害 (%)",       "伤害", StatBinding::Combat, 9, 10, 1, "offensiveChaosModifier", nullptr, true);
        add("dmg.aether",        "虚化伤害 (%)",       "伤害", StatBinding::Combat, 9, 11, 1, "offensiveAetherModifier", nullptr, true);
        add("dmg.trauma",        "创伤伤害 (%)",       "伤害", StatBinding::Combat, 9,  2, 2, "offensiveSlowPhysicalModifier", nullptr, true);
        add("dmg.frostburn",     "霜燃伤害 (%)",       "伤害", StatBinding::Combat, 9,  5, 2, "offensiveSlowColdModifier", nullptr, true);
        add("dmg.burn",          "燃烧伤害 (%)",       "伤害", StatBinding::Combat, 9,  6, 2, "offensiveSlowFireModifier", nullptr, true);
        add("dmg.poison_dot",    "毒素伤害 (%)",       "伤害", StatBinding::Combat, 9,  7, 2, "offensiveSlowPoisonModifier", nullptr, true);
        add("dmg.electrocute",   "触电伤害 (%)",       "伤害", StatBinding::Combat, 9,  8, 2, "offensiveSlowLightningModifier", nullptr, true);
        add("dmg.decay",         "活力衰减伤害 (%)",   "伤害", StatBinding::Combat, 9,  9, 2, "offensiveSlowLifeModifier", nullptr, true);
        add("dmg.bleed",         "流血伤害 (%)",       "伤害", StatBinding::Combat, 9, 15, 2, "offensiveSlowBleedingModifier", nullptr, true);
        add("dmg.crit",          "暴击伤害 (%)",       "伤害", StatBinding::Combat, 2, 59, 1, "offensiveCritDamageModifier", nullptr, true);
        add("dmg.lifesteal",     "攻击伤害转生命 (%)", "伤害", StatBinding::Combat, 0, 20, 1, "offensiveLifeLeechMin", nullptr, true);
        add("dmg.armor_pierce",  "护甲穿透 (%)",       "伤害", StatBinding::Combat, 0,  3, 1, "offensivePierceRatioMin", nullptr, true);
        add("dmg.target_dmg_red","降低目标伤害 (%)",   "伤害", StatBinding::Combat, 0, 28, 2, "offensiveTotalDamageReductionPercentMin", nullptr, true);
        add("dmg.rr_pct",        "百分比降低目标抗性", "伤害", StatBinding::Combat, 0, 32, 2, "offensiveTotalResistanceReductionPercentMin", nullptr, true);
        add("dmg.rr_flat",       "固定降低目标抗性",   "伤害", StatBinding::Combat, 0, 33, 2, "offensiveTotalResistanceReductionAbsoluteMin", nullptr, false);
        add("dmg.da_shred",      "降低目标防御能力",   "伤害", StatBinding::Combat, 0, 23, 2, "offensiveSlowDefensiveAbilityMin", nullptr, false);
        add("dmg.oa_shred",      "降低目标攻击能力",   "伤害", StatBinding::Combat, 0, 22, 2, "offensiveSlowOffensiveAbilityMin", nullptr, false);

        // ---- 点伤与反击
        add("flat_dmg.phys",     "物理点伤 (最小)",    "点伤与反击", StatBinding::Combat, 0,  2, 1, "offensivePhysicalMin", "offensiveBasePhysicalMin", false);
        add("flat_dmg.pierce",   "穿刺点伤 (最小)",    "点伤与反击", StatBinding::Combat, 0,  4, 1, "offensivePierceMin", "offensiveBasePierceMin", false);
        add("flat_dmg.cold",     "冰冷点伤 (最小)",    "点伤与反击", StatBinding::Combat, 0,  5, 1, "offensiveColdMin", "offensiveBaseColdMin", false);
        add("flat_dmg.fire",     "火焰点伤 (最小)",    "点伤与反击", StatBinding::Combat, 0,  6, 1, "offensiveFireMin", "offensiveBaseFireMin", false);
        add("flat_dmg.poison",   "酸性点伤 (最小)",    "点伤与反击", StatBinding::Combat, 0,  7, 1, "offensivePoisonMin", "offensiveBasePoisonMin", false);
        add("flat_dmg.lightning","闪电点伤 (最小)",    "点伤与反击", StatBinding::Combat, 0,  8, 1, "offensiveLightningMin", "offensiveBaseLightningMin", false);
        add("flat_dmg.vit",      "活力点伤 (最小)",    "点伤与反击", StatBinding::Combat, 0,  9, 1, "offensiveLifeMin", "offensiveBaseLifeMin", false);
        add("flat_dmg.chaos",    "混乱点伤 (最小)",    "点伤与反击", StatBinding::Combat, 0, 10, 1, "offensiveChaosMin", "offensiveBaseChaosMin", false);
        add("flat_dmg.aether",   "虚化点伤 (最小)",    "点伤与反击", StatBinding::Combat, 0, 11, 1, "offensiveAetherMin", "offensiveBaseAetherMin", false);
        add("flat_dmg.elem",     "元素点伤 (最小)",    "点伤与反击", StatBinding::Combat, 0, 58, 1, "offensiveElementalMin", nullptr, false);
        add("dmg.retal_all",     "全反击伤害加成 (%)", "点伤与反击", StatBinding::Combat, 6, 60, 1, "retaliationTotalDamageModifier", nullptr, true);
        add("retal.phys",        "物理反击 (最小)",    "点伤与反击", StatBinding::Combat, 5,  2, 1, "retaliationPhysicalMin", nullptr, false);
        add("retal.pierce",      "穿刺反击 (最小)",    "点伤与反击", StatBinding::Combat, 5,  4, 1, "retaliationPierceMin", nullptr, false);
        add("retal.cold",        "冰冷反击 (最小)",    "点伤与反击", StatBinding::Combat, 5,  5, 1, "retaliationColdMin", nullptr, false);
        add("retal.fire",        "火焰反击 (最小)",    "点伤与反击", StatBinding::Combat, 5,  6, 1, "retaliationFireMin", nullptr, false);
        add("retal.poison",      "酸毒反击 (最小)",    "点伤与反击", StatBinding::Combat, 5,  7, 1, "retaliationPoisonMin", nullptr, false);
        add("retal.lightning",   "闪电反击 (最小)",    "点伤与反击", StatBinding::Combat, 5,  8, 1, "retaliationLightningMin", nullptr, false);
        add("retal.vit",         "活力反击 (最小)",    "点伤与反击", StatBinding::Combat, 5,  9, 1, "retaliationLifeMin", nullptr, false);
        add("retal.chaos",       "混乱反击 (最小)",    "点伤与反击", StatBinding::Combat, 5, 10, 1, "retaliationChaosMin", nullptr, false);
        add("retal.aether",      "虚化反击 (最小)",    "点伤与反击", StatBinding::Combat, 5, 11, 1, "retaliationAetherMin", nullptr, false);

        // ---- 种族歧视伤害
        add("racial_dmg.any",       "对任意种族伤害加成 (%)", "种族", StatBinding::RacialDmg,  0, 0, 0, "racialBonusPercentDamage", nullptr, true);
        add("racial_dmg.undead",    "对亡灵伤害加成 (%)",     "种族", StatBinding::RacialDmg,  1, 0, 0, nullptr, nullptr, true);
        add("racial_dmg.beastkin",  "对兽人伤害加成 (%)",     "种族", StatBinding::RacialDmg,  2, 0, 0, nullptr, nullptr, true);
        add("racial_dmg.aetherial", "对虚灵伤害加成 (%)",     "种族", StatBinding::RacialDmg,  3, 0, 0, nullptr, nullptr, true);
        add("racial_dmg.chthonic",  "对冥煞伤害加成 (%)",     "种族", StatBinding::RacialDmg,  4, 0, 0, nullptr, nullptr, true);
        add("racial_dmg.eldritch",  "对邪术生物伤害加成 (%)", "种族", StatBinding::RacialDmg,  7, 0, 0, nullptr, nullptr, true);
        add("racial_dmg.insectoid", "对昆虫族伤害加成 (%)",   "种族", StatBinding::RacialDmg,  8, 0, 0, nullptr, nullptr, true);
        add("racial_dmg.human",     "对人类伤害加成 (%)",     "种族", StatBinding::RacialDmg,  9, 0, 0, nullptr, nullptr, true);
        add("racial_dmg.beast",     "对野兽伤害加成 (%)",     "种族", StatBinding::RacialDmg, 12, 0, 0, nullptr, nullptr, true);

        // ---- 常用伤害转化
        struct ConvEntry { const char* id; const char* label; uint8_t from; uint8_t to; };
        constexpr ConvEntry kConvs[] = {
            {"conv.phys_to_fire",      "物理转火焰 (%)", 2, 6},
            {"conv.phys_to_cold",      "物理转冰冷 (%)", 2, 5},
            {"conv.phys_to_lightning", "物理转闪电 (%)", 2, 8},
            {"conv.phys_to_elem",      "物理转元素 (%)", 2, 58},
            {"conv.phys_to_poison",    "物理转毒酸 (%)", 2, 7},
            {"conv.phys_to_vit",       "物理转活力 (%)", 2, 9},
            {"conv.phys_to_chaos",     "物理转混乱 (%)", 2, 10},
            {"conv.phys_to_aether",    "物理转虚化 (%)", 2, 11},
            {"conv.phys_to_pierce",    "物理转穿刺 (%)", 2, 4},
            {"conv.elem_to_phys",      "元素转物理 (%)", 58, 2},
            {"conv.elem_to_fire",      "元素转火焰 (%)", 58, 6},
            {"conv.elem_to_cold",      "元素转冰冷 (%)", 58, 5},
            {"conv.elem_to_lightning", "元素转闪电 (%)", 58, 8},
            {"conv.elem_to_poison",    "元素转毒酸 (%)", 58, 7},
            {"conv.elem_to_vit",       "元素转活力 (%)", 58, 9},
            {"conv.elem_to_chaos",     "元素转混乱 (%)", 58, 10},
            {"conv.elem_to_aether",    "元素转虚化 (%)", 58, 11},
            {"conv.fire_to_cold",      "火焰转冰冷 (%)", 6, 5},
            {"conv.fire_to_lightning", "火焰转闪电 (%)", 6, 8},
            {"conv.fire_to_phys",      "火焰转物理 (%)", 6, 2},
            {"conv.fire_to_vit",       "火焰转活力 (%)", 6, 9},
            {"conv.fire_to_chaos",     "火焰转混乱 (%)", 6, 10},
            {"conv.fire_to_aether",    "火焰转虚化 (%)", 6, 11},
            {"conv.cold_to_fire",      "冰冷转火焰 (%)", 5, 6},
            {"conv.cold_to_lightning", "冰冷转闪电 (%)", 5, 8},
            {"conv.cold_to_vit",       "冰冷转活力 (%)", 5, 9},
            {"conv.cold_to_aether",    "冰冷转虚化 (%)", 5, 11},
            {"conv.lightning_to_fire", "闪电转火焰 (%)", 8, 6},
            {"conv.lightning_to_cold", "闪电转冰冷 (%)", 8, 5},
            {"conv.lightning_to_vit",  "闪电转活力 (%)", 8, 9},
            {"conv.lightning_to_aether","闪电转虚化 (%)", 8, 11},
            {"conv.vit_to_fire",       "活力转火焰 (%)", 9, 6},
            {"conv.vit_to_cold",       "活力转冰冷 (%)", 9, 5},
            {"conv.vit_to_chaos",      "活力转混乱 (%)", 9, 10},
            {"conv.vit_to_aether",     "活力转虚化 (%)", 9, 11},
            {"conv.aether_to_fire",    "虚化转火焰 (%)", 11, 6},
            {"conv.aether_to_cold",    "虚化转冰冷 (%)", 11, 5},
            {"conv.aether_to_lightning","虚化转闪电 (%)", 11, 8},
            {"conv.aether_to_chaos",   "虚化转混乱 (%)", 11, 10},
            {"conv.chaos_to_fire",     "混乱转火焰 (%)", 10, 6},
            {"conv.chaos_to_vit",      "混乱转活力 (%)", 10, 9},
            {"conv.chaos_to_aether",   "混乱转虚化 (%)", 10, 11},
            {"conv.pierce_to_cold",    "穿刺转冰冷 (%)", 4, 5},
            {"conv.pierce_to_fire",    "穿刺转火焰 (%)", 4, 6},
            {"conv.pierce_to_poison",  "穿刺转毒酸 (%)", 4, 7},
            {"conv.pierce_to_vit",     "穿刺转活力 (%)", 4, 9},
            {"conv.pierce_to_chaos",   "穿刺转混乱 (%)", 4, 10},
        };
        for (const auto& c : kConvs) {
            add(c.id, c.label, "转化", StatBinding::Conversion, 0, c.from, c.to, nullptr, nullptr, true);
        }

        // ---- 宠物常用属性（绑定图鉴展开后的 petBonusName.* 字段，使过滤器的「本装备常见」与词缀属性索引均能识别宠物属性）
        add("pet.dmg_all",      "宠物所有伤害 (%)",  "宠物", StatBinding::PetCombat, 2, 60, 1, "petBonusName.offensiveTotalDamageModifier", nullptr, true);
        add("pet.crit",         "宠物暴击伤害 (%)",  "宠物", StatBinding::PetCombat, 2, 59, 1, "petBonusName.offensiveCritDamageModifier", nullptr, true);
        add("pet.oa",           "宠物攻击能力 OA",   "宠物", StatBinding::PetChar,  21,  0, 0, "petBonusName.characterOffensiveAbility", nullptr, false);
        add("pet.da",           "宠物防御能力 DA",   "宠物", StatBinding::PetChar,  23,  0, 0, "petBonusName.characterDefensiveAbility", nullptr, false);
        add("pet.hp_pct",       "宠物生命值 (%)",    "宠物", StatBinding::PetChar,   4,  1, 0, "petBonusName.characterLifeModifier", nullptr, true);
        add("pet.atk_spd",      "宠物攻击速度 (%)",  "宠物", StatBinding::PetChar,  15,  1, 0, "petBonusName.characterAttackSpeedModifier", nullptr, true);
        add("pet.tot_spd",      "宠物总速度 (%)",    "宠物", StatBinding::PetChar,  13,  1, 0, "petBonusName.characterTotalSpeedModifier", nullptr, true);
        add("pet.res.elem",     "宠物元素抗性 (%)",  "宠物", StatBinding::PetCombat, 8, 58, 1, "petBonusName.defensiveElementalResistance", "petBonusName.defensiveElemental", true);
        add("pet.res.poison",   "宠物毒酸抗性 (%)",  "宠物", StatBinding::PetCombat, 8,  7, 1, "petBonusName.defensivePoison", nullptr, true);
        add("pet.res.vit",      "宠物活力抗性 (%)",  "宠物", StatBinding::PetCombat, 8,  9, 1, "petBonusName.defensiveLife", nullptr, true);
        add("pet.res.chaos",    "宠物混乱抗性 (%)",  "宠物", StatBinding::PetCombat, 8, 10, 1, "petBonusName.defensiveChaos", nullptr, true);
        add("pet.res.aether",   "宠物虚化抗性 (%)",  "宠物", StatBinding::PetCombat, 8, 11, 1, "petBonusName.defensiveAether", nullptr, true);
        add("pet.res.bleed",    "宠物流血抗性 (%)",  "宠物", StatBinding::PetCombat, 8, 15, 1, "petBonusName.defensiveBleeding", nullptr, true);

        return v;
    }();
    return specs;
}

const StatSpec* findStat(std::string_view id) {
    static const std::unordered_map<std::string_view, const StatSpec*> map = []() {
        std::unordered_map<std::string_view, const StatSpec*> m;
        for (const auto& s : allStats()) m[s.id] = &s;
        return m;
    }();
    auto it = map.find(id);
    return it == map.end() ? nullptr : it->second;
}

bool statSupportsAffixIndex(const StatSpec& spec) {
    return (spec.dbrKey && spec.dbrKey[0]) || (spec.altDbrKey && spec.altDbrKey[0]);
}

std::vector<const StatSpec*> findStatsByDbrKey(std::string_view dbrKey) {
    static const std::unordered_map<std::string_view, std::vector<const StatSpec*>> map = []() {
        std::unordered_map<std::string_view, std::vector<const StatSpec*>> m;
        auto pushUnique = [&](std::string_view key, const StatSpec* s) {
            if (!s) return;
            auto& vec = m[key];
            if (std::find(vec.begin(), vec.end(), s) == vec.end()) vec.push_back(s);
        };
        for (const auto& s : allStats()) {
            if (s.dbrKey && s.dbrKey[0]) pushUnique(s.dbrKey, &s);
            if (s.altDbrKey && s.altDbrKey[0]) pushUnique(s.altDbrKey, &s);
        }
        // 防具基础护甲字段 defensiveProtection 同样对应 armor；饰品/词缀附加物理点伤同样对应 flat_dmg.phys
        pushUnique("defensiveProtection", findStat("armor"));
        pushUnique("offensiveBonusPhysicalMin", findStat("flat_dmg.phys"));
        // 复合抗性与复合伤害展开到对应单属性，与运行时 DefenseEffective / OffenseModEffective 口径一致
        const char* kElemRes[] = {"res.fire", "res.cold", "res.lightning"};
        for (const char* id : kElemRes) {
            const StatSpec* sp = findStat(id);
            pushUnique("defensiveElementalResistance", sp);
            pushUnique("defensiveElemental", sp);
        }
        const char* kAllRes[] = {
            "res.phys", "res.pierce", "res.fire", "res.cold", "res.lightning",
            "res.poison", "res.vit", "res.bleed", "res.aether", "res.chaos",
            "res.elem",
        };
        for (const char* id : kAllRes) pushUnique("defensiveAllResistance", findStat(id));
        const char* kAllMaxRes[] = {
            "res_max.phys", "res_max.pierce", "res_max.fire", "res_max.cold",
            "res_max.lightning", "res_max.poison", "res_max.vit", "res_max.bleed",
            "res_max.aether", "res_max.chaos",
        };
        for (const char* id : kAllMaxRes) pushUnique("defensiveAllMaxResist", findStat(id));
        const char* kElemDmg[] = {"dmg.fire", "dmg.cold", "dmg.lightning"};
        for (const char* id : kElemDmg) pushUnique("offensiveElementalModifier", findStat(id));
        const char* kAllDmg[] = {
            "dmg.phys", "dmg.pierce", "dmg.cold", "dmg.fire", "dmg.poison",
            "dmg.lightning", "dmg.vit", "dmg.chaos", "dmg.aether", "dmg.elem",
            "dmg.trauma", "dmg.frostburn", "dmg.burn", "dmg.poison_dot",
            "dmg.electrocute", "dmg.decay", "dmg.bleed",
        };
        for (const char* id : kAllDmg) pushUnique("offensiveTotalDamageModifier", findStat(id));
        const char* kPetAllRes[] = {
            "pet.res.elem", "pet.res.poison", "pet.res.vit", "pet.res.chaos", "pet.res.aether", "pet.res.bleed",
        };
        for (const char* id : kPetAllRes) pushUnique("petBonusName.defensiveAllResistance", findStat(id));
        return m;
    }();
    // 兼容 ARZ 多值数组属性在图鉴中生成的 key[1]/key[2] 后缀
    std::string_view key = dbrKey;
    if (!key.empty() && key.back() == ']') {
        const size_t lb = key.rfind('[');
        if (lb != std::string_view::npos && lb > 0) {
            bool allDigits = (lb + 1 < key.size() - 1);
            for (size_t i = lb + 1; i + 1 < key.size(); ++i) {
                if (!std::isdigit(static_cast<unsigned char>(key[i]))) {
                    allDigits = false;
                    break;
                }
            }
            if (allDigits) key = key.substr(0, lb);
        }
    }
    auto it = map.find(key);
    return it == map.end() ? std::vector<const StatSpec*>{} : it->second;
}

FilterProfile* FilterConfig::activeProfile() {
    for (auto& p : profiles) {
        if (p.id == activeProfileId) return &p;
    }
    return profiles.empty() ? nullptr : &profiles.front();
}

const FilterProfile* FilterConfig::activeProfile() const {
    for (const auto& p : profiles) {
        if (p.id == activeProfileId) return &p;
    }
    return profiles.empty() ? nullptr : &profiles.front();
}

void FilterConfig::ensureValid() {
    if (profiles.empty()) {
        FilterProfile def;
        def.id = "default";
        def.name = "默认方案";
        def.fallback = VisibilityAction::Vanilla;
        profiles.push_back(std::move(def));
    }
    bool found = false;
    uint64_t maxId = 0;
    std::unordered_set<std::string> seenProfileIds;
    std::unordered_set<uint64_t> seenRuleIds;
    size_t profSeq = 1;
    for (auto& p : profiles) {
        if (p.id.empty() || seenProfileIds.count(p.id)) {
            std::string cand;
            do {
                cand = "profile_" + std::to_string(profSeq++);
            } while (seenProfileIds.count(cand));
            p.id = std::move(cand);
        }
        seenProfileIds.insert(p.id);
        if (p.name.empty()) p.name = "未命名方案";
        if (p.id == activeProfileId) found = true;
        for (auto& r : p.precisionRules) {
            if (r.id == 0 || seenRuleIds.count(r.id)) r.id = ++maxId;
            if (r.id > maxId) maxId = r.id;
            seenRuleIds.insert(r.id);
            for (auto& c : r.conditions) {
                c.value = sanitizeFinite(c.value, 0.0);
            }
        }
        for (auto& r : p.generalRules) {
            if (r.id == 0 || seenRuleIds.count(r.id)) r.id = ++maxId;
            if (r.id > maxId) maxId = r.id;
            seenRuleIds.insert(r.id);
        }
    }
    if (!found) activeProfileId = profiles.front().id;
    if (nextRuleId <= maxId) nextRuleId = maxId + 1;
}

bool AffixStatIndex::hasStat(std::string_view affixPath, std::string_view statId) const {
    if (affixPath.empty() || statId.empty()) return false;
    auto it = affixToStats.find(std::string(affixPath));
    if (it == affixToStats.end()) return false;
    return it->second.find(std::string(statId)) != it->second.end();
}

const std::vector<std::string>* AffixStatIndex::siblingPathsByRecord(std::string_view canonicalRecord,
                                                                     std::string_view legacyFamily) const {
    if (!canonicalRecord.empty()) {
        auto pit = pathToFamily.find(std::string(canonicalRecord));
        if (pit != pathToFamily.end()) {
            auto fit = familyToPaths.find(pit->second);
            if (fit != familyToPaths.end()) return &fit->second;
        }
    }
    if (!legacyFamily.empty()) {
        auto fit = familyToPaths.find(std::string(legacyFamily));
        if (fit != familyToPaths.end()) return &fit->second;
    }
    return nullptr;
}

CompiledProfile compileActiveProfile(const FilterConfig& config, const AffixStatIndex* index) {
    CompiledProfile out;
    out.enabled = config.enabled;
    const FilterProfile* prof = config.activeProfile();
    if (!prof) return out;
    out.fallback = prof->fallback;

    // 保留启用的精准规则，并规范化路径与展开 allTiers（严格以纯英文 DBR 路径反查同族档位，跨语言/汉化包零失效）
    out.precisionStorage.reserve(prof->precisionRules.size());
    for (const auto& src : prof->precisionRules) {
        if (!src.enabled) continue;
        PrecisionRule r = src;
        r.primaryBaseRecord = canonicalPath(r.primaryBaseRecord);
        std::unordered_set<std::string> targets;
        if (r.allTiers && index) {
            const std::string anchor = !r.primaryBaseRecord.empty()
                                           ? r.primaryBaseRecord
                                           : (!r.targetBaseRecords.empty() ? canonicalPath(r.targetBaseRecords.front())
                                                                           : std::string{});
            if (const auto* siblings = index->siblingPathsByRecord(anchor, r.baseFamily)) {
                for (const auto& p : *siblings) targets.insert(canonicalPath(p));
            }
        }
        for (const auto& p : r.targetBaseRecords) {
            const auto cp = canonicalPath(p);
            if (!cp.empty()) targets.insert(cp);
        }
        if (targets.empty() && !r.primaryBaseRecord.empty()) targets.insert(r.primaryBaseRecord);
        r.targetBaseRecords.assign(targets.begin(), targets.end());
        if (r.targetBaseRecords.empty()) continue;

        expandAffixTiers(r.conditions, index);
        out.precisionStorage.push_back(std::move(r));
    }

    // 建立 baseRecord -> 规则指针列表（严格保持用户在 precisionRules 中调整后的手动顺序）
    for (const auto& r : out.precisionStorage) {
        for (const auto& base : r.targetBaseRecords) {
            out.byBaseRecord[base].push_back(&r);
            for (const auto& c : r.conditions) {
                if (c.kind == PrecisionCondition::Kind::ItemStat && isStashStatCompareOp(c.op)) {
                    if (const StatSpec* sp = findStat(c.statId)) {
                        auto& specs = out.stashBoundSpecsByBase[base];
                        if (std::find(specs.begin(), specs.end(), sp) == specs.end()) {
                            specs.push_back(sp);
                        }
                    }
                }
            }
        }
    }

    // 保留启用的通用规则（严格保持用户手动顺序）
    out.generalStorage.reserve(prof->generalRules.size());
    for (const auto& src : prof->generalRules) {
        if (!src.enabled) continue;
        GeneralRule r = src;
        for (auto& sp : r.setPaths) sp = canonicalPath(sp);
        expandAffixTiers(r.conditions, index);
        out.generalStorage.push_back(std::move(r));
    }
    return out;
}

FilterDecision evaluate(const CompiledProfile& profile, IItemView& item, const AffixStatIndex* index) {
    FilterDecision dec;
    dec.action.visibility = profile.fallback;
    if (!profile.enabled) {
        dec.action.visibility = VisibilityAction::Vanilla;
        return dec;
    }

    // 1. 精准规则优先：按规范化底材 DBR O(1) 定位，按用户手动顺序逐条匹配，首条命中即停
    const std::string_view base = item.baseRecord();
    if (!base.empty()) {
        auto it = profile.byBaseRecord.find(std::string(base));
        if (it != profile.byBaseRecord.end()) {
            for (const PrecisionRule* rule : it->second) {
                bool deferred = false;
                bool unresolved = false;
                if (evalPrecisionRule(*rule, item, index, deferred, unresolved)) {
                    if ((dec.deferred || dec.unresolved) && rule->action.visibility == VisibilityAction::Hide) {
                        dec.action.visibility = VisibilityAction::Vanilla;
                        return dec;
                    }
                    dec.matched = true;
                    dec.fromPrecision = true;
                    dec.matchedRuleId = rule->id;
                    dec.action = rule->action;
                    return dec;
                }
                if (deferred) dec.deferred = true;
                if (unresolved) dec.unresolved = true;
            }
        }
    }

    // 2. 通用规则次之：按用户手动顺序逐条匹配，首条命中即停；
    // 更高优先级规则尚未裁决时，不允许后续规则或兜底动作误隐藏装备。
    for (const auto& rule : profile.generalStorage) {
        bool unresolved = false;
        if (evalGeneralRule(rule, item, index, unresolved)) {
            if ((dec.deferred || dec.unresolved) && rule.action.visibility == VisibilityAction::Hide) {
                dec.action.visibility = VisibilityAction::Vanilla;
                return dec;
            }
            dec.matched = true;
            dec.fromPrecision = false;
            dec.matchedRuleId = rule.id;
            dec.action = rule.action;
            return dec;
        }
        if (unresolved) dec.unresolved = true;
    }

    // 3. 全部未命中：走全局兜底选项（未决/不可读保护）
    if ((dec.deferred || dec.unresolved) && dec.action.visibility == VisibilityAction::Hide) {
        dec.action.visibility = VisibilityAction::Vanilla;
    }
    return dec;
}

std::string summarizeAction(const FilterAction& action) {
    if (action.visibility == VisibilityAction::Hide) return "隐藏";
    std::string out = visibilityLabel(action.visibility);
    if (action.beam != BeamStyle::Keep) {
        out += " · 光柱:";
        out += beamStyleLabel(action.beam);
    }
    if (action.minimap != MinimapStyle::Keep) {
        out += " · 地图:";
        out += minimapStyleLabel(action.minimap);
    }
    if (action.sound == SoundStyle::None) {
        out += " · 静音";
    }
    return out;
}

std::string summarizeGeneralRule(const GeneralRule& rule) {
    std::vector<std::string> parts;
    if (rule.qualityMask != 0) {
        std::string qs;
        for (const auto& opt : qualityOptions()) {
            if (rule.qualityMask & opt.bit) {
                if (!qs.empty()) qs += "/";
                qs += opt.shortLabel;
            }
        }
        parts.push_back("品质=" + qs);
    }
    if (rule.hasReqLevel) {
        parts.push_back(std::string("需求等级") + compareOpSymbol(rule.reqLevelOp) + std::to_string(rule.reqLevel));
    }
    if (rule.hasStashCount) {
        parts.push_back(std::string("仓库数") + compareOpSymbol(rule.stashCountOp) + std::to_string(rule.stashCount));
    }
    if (rule.ascendedMode == 1) parts.push_back("飞升装备");
    else if (rule.ascendedMode == 2) parts.push_back("非飞升装备");
    if (rule.setMode != 0) {
        std::string s = (rule.setMode == 1) ? "属于" : "不属于";
        if (rule.setPaths.empty()) {
            s += "任意套装";
        } else if (!rule.setNames.empty()) {
            s += rule.setNames.front();
            if (rule.setPaths.size() > 1) s += " 等" + std::to_string(rule.setPaths.size()) + "套";
        } else {
            s += std::to_string(rule.setPaths.size()) + "个指定套装";
        }
        parts.push_back(std::move(s));
    }
    for (const auto& c : rule.conditions) parts.push_back(summarizePrecisionCondition(c));

    std::string cond;
    if (parts.empty()) {
        cond = "全部装备";
    } else {
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i) cond += " 且 ";
            cond += parts[i];
        }
    }
    return cond + " → " + summarizeAction(rule.action);
}

std::string summarizePrecisionCondition(const PrecisionCondition& cond) {
    if (cond.kind == PrecisionCondition::Kind::ItemStat) {
        const StatSpec* s = findStat(cond.statId);
        const std::string label = s ? s->label : (cond.statLabel.empty() ? cond.statId : cond.statLabel);
        if (isStashStatCompareOp(cond.op)) {
            return label + " " + compareOpSymbol(cond.op);
        }
        return label + " " + compareOpSymbol(cond.op) + " " + formatNumber(cond.value);
    }
    if (cond.kind == PrecisionCondition::Kind::Affix) {
        std::string name = !cond.affixName.empty() ? cond.affixName :
                           (!cond.affixPaths.empty() ? cond.affixPaths.front() : "未选词缀");
        std::string tier = cond.allTiers ? "" : ("(" + std::to_string(cond.affixPaths.size()) + "档)");
        return std::string(affixSlotLabel(cond.affixSlot)) + "=" + name + tier;
    }
    const StatSpec* s = findStat(cond.statId);
    const std::string label = s ? s->label : (cond.statLabel.empty() ? cond.statId : cond.statLabel);
    return std::string(affixSlotLabel(cond.affixSlot)) + "含[" + label + "]";
}

std::string summarizePrecisionRule(const PrecisionRule& rule) {
    std::string cond;
    if (rule.conditions.empty()) {
        cond = "任意掉落";
    } else {
        for (size_t i = 0; i < rule.conditions.size(); ++i) {
            if (i) cond += " 且 ";
            cond += summarizePrecisionCondition(rule.conditions[i]);
        }
    }
    return cond + " → " + summarizeAction(rule.action);
}

std::string serializeConfigJson(const FilterConfig& config) {
    std::ostringstream oss;
    oss << "{\n"
        << "  \"schemaVersion\": 1,\n"
        << "  \"enabled\": " << (config.enabled ? "true" : "false") << ",\n"
        << "  \"activeProfileId\": \"" << jsonEscape(config.activeProfileId) << "\",\n"
        << "  \"nextRuleId\": " << config.nextRuleId << ",\n"
        << "  \"profiles\": [\n";
    for (size_t pi = 0; pi < config.profiles.size(); ++pi) {
        const auto& p = config.profiles[pi];
        oss << "    {\n"
            << "      \"id\": \"" << jsonEscape(p.id) << "\",\n"
            << "      \"name\": \"" << jsonEscape(p.name) << "\",\n"
            << "      \"fallback\": \"" << visToCode(p.fallback) << "\",\n"
            << "      \"precisionRules\": [\n";
        for (size_t ri = 0; ri < p.precisionRules.size(); ++ri) {
            const auto& r = p.precisionRules[ri];
            oss << "        {\"id\":" << r.id
                << ",\"name\":\"" << jsonEscape(r.name) << "\""
                << ",\"enabled\":" << (r.enabled ? "true" : "false")
                << ",\"baseName\":\"" << jsonEscape(r.baseName) << "\""
                << ",\"primaryBaseRecord\":\"" << jsonEscape(canonicalPath(r.primaryBaseRecord)) << "\""
                << ",\"allTiers\":" << (r.allTiers ? "true" : "false")
                << ",\"targetBaseRecords\":";
            writeStringArray(oss, r.targetBaseRecords);
            writeConditionsJson(oss, r.conditions);
            oss << ",\"action\":";
            writeActionJson(oss, r.action);
            oss << "}" << (ri + 1 < p.precisionRules.size() ? "," : "") << "\n";
        }
        oss << "      ],\n"
            << "      \"generalRules\": [\n";
        for (size_t ri = 0; ri < p.generalRules.size(); ++ri) {
            const auto& r = p.generalRules[ri];
            oss << "        {\"id\":" << r.id
                << ",\"name\":\"" << jsonEscape(r.name) << "\""
                << ",\"enabled\":" << (r.enabled ? "true" : "false")
                << ",\"qualityMask\":" << r.qualityMask
                << ",\"hasReqLevel\":" << (r.hasReqLevel ? "true" : "false")
                << ",\"reqLevelOp\":\"" << opToCode(r.reqLevelOp) << "\""
                << ",\"reqLevel\":" << r.reqLevel
                << ",\"hasStashCount\":" << (r.hasStashCount ? "true" : "false")
                << ",\"stashCountOp\":\"" << opToCode(r.stashCountOp) << "\""
                << ",\"stashCount\":" << r.stashCount
                << ",\"ascendedMode\":" << r.ascendedMode
                << ",\"setMode\":" << r.setMode
                << ",\"setPaths\":";
            writeStringArray(oss, r.setPaths);
            oss << ",\"setNames\":";
            writeStringArray(oss, r.setNames);
            if (!r.conditions.empty()) writeConditionsJson(oss, r.conditions);
            oss << ",\"action\":";
            writeActionJson(oss, r.action);
            oss << "}" << (ri + 1 < p.generalRules.size() ? "," : "") << "\n";
        }
        oss << "      ]\n"
            << "    }" << (pi + 1 < config.profiles.size() ? "," : "") << "\n";
    }
    oss << "  ]\n}\n";
    return oss.str();
}

bool parseConfigJson(std::string_view json, FilterConfig& outConfig, bool* unsupportedVersion) {
    if (unsupportedVersion) *unsupportedVersion = false;
    JsonVal root;
    JsonParser parser(json);
    if (!parser.parse(root) || root.type != JsonVal::Type::Object) return false;
    if (const auto* ver = root.get("schemaVersion");
        ver && (ver->type != JsonVal::Type::Number || ver->num != 1)) {
        if (unsupportedVersion) *unsupportedVersion = true;
        return false;
    }
    const auto arrayOrMissing = [](const JsonVal& obj, const char* key) {
        const auto* value = obj.get(key);
        return !value || value->type == JsonVal::Type::Array;
    };
    if (!arrayOrMissing(root, "profiles")) return false;

    FilterConfig cfg;
    if (auto* v = root.get("enabled")) cfg.enabled = v->asBool(false);
    if (auto* v = root.get("activeProfileId")) cfg.activeProfileId = v->asString();
    if (auto* v = root.get("nextRuleId")) cfg.nextRuleId = v->asU64(1);

    if (auto* profs = root.get("profiles"); profs && profs->type == JsonVal::Type::Array) {
        for (const auto& pv : profs->arr) {
            if (pv.type != JsonVal::Type::Object || !arrayOrMissing(pv, "precisionRules") ||
                !arrayOrMissing(pv, "generalRules")) return false;
            FilterProfile p;
            if (auto* v = pv.get("id")) p.id = v->asString();
            if (auto* v = pv.get("name")) p.name = v->asString();
            if (auto* v = pv.get("fallback")) p.fallback = visFromCode(v->asString());

            if (auto* prs = pv.get("precisionRules"); prs && prs->type == JsonVal::Type::Array) {
                for (const auto& rv : prs->arr) {
                    if (rv.type != JsonVal::Type::Object || !arrayOrMissing(rv, "targetBaseRecords")) return false;
                    PrecisionRule r;
                    if (auto* v = rv.get("id")) r.id = v->asU64(0);
                    if (auto* v = rv.get("name")) r.name = v->asString();
                    if (auto* v = rv.get("enabled")) r.enabled = v->asBool(true);
                    if (auto* v = rv.get("baseFamily")) r.baseFamily = v->asString();
                    if (auto* v = rv.get("baseName")) r.baseName = v->asString();
                    if (auto* v = rv.get("primaryBaseRecord")) r.primaryBaseRecord = canonicalPath(v->asString());
                    if (auto* v = rv.get("allTiers")) r.allTiers = v->asBool(false);
                    readStringArray(rv.get("targetBaseRecords"), r.targetBaseRecords, true);
                    if (!readConditionsJson(rv, r.conditions, false)) return false;
                    r.action = readActionJson(rv.get("action"));
                    p.precisionRules.push_back(std::move(r));
                }
            }

            if (auto* grs = pv.get("generalRules"); grs && grs->type == JsonVal::Type::Array) {
                for (const auto& rv : grs->arr) {
                    if (rv.type != JsonVal::Type::Object) return false;
                    GeneralRule r;
                    if (auto* v = rv.get("id")) r.id = v->asU64(0);
                    if (auto* v = rv.get("name")) r.name = v->asString();
                    if (auto* v = rv.get("enabled")) r.enabled = v->asBool(true);
                    if (auto* v = rv.get("qualityMask")) r.qualityMask = static_cast<uint32_t>(v->asU64(0));
                    if (auto* v = rv.get("hasReqLevel")) r.hasReqLevel = v->asBool(false);
                    if (auto* v = rv.get("reqLevelOp")) r.reqLevelOp = opFromCode(v->asString());
                    if (auto* v = rv.get("reqLevel")) r.reqLevel = v->asInt(1);
                    if (auto* v = rv.get("hasStashCount")) r.hasStashCount = v->asBool(false);
                    if (auto* v = rv.get("stashCountOp")) r.stashCountOp = opFromCode(v->asString());
                    if (auto* v = rv.get("stashCount")) r.stashCount = v->asInt(1);
                    if (auto* v = rv.get("ascendedMode")) r.ascendedMode = v->asInt(0);
                    if (auto* v = rv.get("setMode")) r.setMode = v->asInt(0);
                    readStringArray(rv.get("setPaths"), r.setPaths, true);
                    readStringArray(rv.get("setNames"), r.setNames, false);
                    if (!readConditionsJson(rv, r.conditions, true)) return false;
                    r.action = readActionJson(rv.get("action"));
                    p.generalRules.push_back(std::move(r));
                }
            }
            cfg.profiles.push_back(std::move(p));
        }
    }

    cfg.ensureValid();
    outConfig = std::move(cfg);
    return true;
}

}  // namespace gdia::filter
