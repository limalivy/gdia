#include "core/text.h"

#include <cstring>

namespace gdia {
namespace text {

std::string baseName(const std::string& record) {
    if (record.empty()) return std::string("(空)");
    size_t slash = record.find_last_of("/\\");
    std::string base = slash == std::string::npos ? record : record.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && dot > 0) base = base.substr(0, dot);
    return base;
}

std::string composeName(const ItemRecord& r) {
    std::string n = baseName(r.baseRecord);
    if (!r.prefixRecord.empty()) n += " +" + baseName(r.prefixRecord);
    if (!r.suffixRecord.empty()) n += " +" + baseName(r.suffixRecord);
    return n;
}

bool isNameClass(uint32_t cls) {
    // GD 1.3.1.2：普通到传奇为 3..7，圣物为 10，神器为 14。
    return (cls >= 3 && cls <= 7) || cls == 10 || cls == 14;
}

std::string displayName(const ItemRecord& r) {
    for (const auto& l : r.lines) {
        if (isNameClass(l.cls) && !l.text.empty()) return l.text;
    }
    return r.name.empty() ? composeName(r) : r.name;
}

uint32_t rarityOf(const ItemRecord& r) {
    for (const auto& l : r.lines) {
        if (isNameClass(l.cls)) return l.cls;
    }
    return 3;
}

std::string stripColorCodes(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '^' && i + 1 < s.size()) {
            ++i;
            continue;
        }
        out.push_back(s[i]);
    }
    // 去掉首尾空白
    size_t b = out.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    size_t e = out.find_last_not_of(" \t\r\n");
    return out.substr(b, e - b + 1);
}

namespace {

char lowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

}  // namespace

bool containsCI(const std::string& hay, std::string_view needle) {
    const size_t n = needle.size();
    if (n == 0) return true;
    if (hay.size() < n) return false;
    for (size_t i = 0; i + n <= hay.size(); ++i) {
        size_t k = 0;
        while (k < n && lowerAscii(hay[i + k]) == lowerAscii(needle[k])) ++k;
        if (k == n) return true;
    }
    return false;
}

}  // namespace text
}  // namespace gdia
