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

namespace {

const TextLine* findNameLine(const ItemRecord& r) {
    for (const auto& l : r.lines)
        if (isNameClass(l.cls) && !l.text.empty()) return &l;
    return nullptr;
}

char lowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

// Grim Dawn 1.3.1.2 x64，Engine.dll 的 GraphicsFont2::ProcessCharacter。
// A–Z 和 a–z 使用同一张表。值为负表示此码只被消耗，不改变颜色。
constexpr Color kInlineColors[] = {
    {0.500f, 1.000f, 0.831f},  // A
    {0.224f, 0.667f, 0.808f},  // B
    {0.000f, 1.000f, 1.000f},  // C
    {0.100f, 0.100f, 0.100f},  // D
    {0.592f, 0.506f, 0.373f},  // E
    {1.000f, 0.411f, 0.705f},  // F
    {0.063f, 0.918f, 0.365f},  // G
    {0.830f, 0.800f, 0.675f},  // H
    {0.650f, 0.220f, 1.000f},  // I
    {-1, 0, 0},               // J
    {0.941f, 0.901f, 0.549f},  // K
    {0.570f, 0.797f, 0.000f},  // L
    {0.500f, 0.000f, 0.000f},  // M
    {-1, 0, 0},               // N
    {0.950f, 0.640f, 0.300f},  // O
    {0.738f, 0.579f, 0.776f},  // P
    {0.761f, 0.690f, 0.777f},  // Q
    {1.000f, 0.258f, 0.000f},  // R
    {0.600f, 0.600f, 0.600f},  // S
    {0.000f, 1.000f, 0.820f},  // T
    {-1, 0, 0},               // U
    {-1, 0, 0},               // V
    {1.000f, 1.000f, 1.000f},  // W
    {0.216f, 0.369f, 0.161f},  // X
    {1.000f, 0.871f, 0.271f},  // Y
    {0.400f, 0.600f, 1.000f},  // Z
};

}  // namespace

std::string displayName(const ItemRecord& r) {
    if (const auto* line = findNameLine(r)) return line->text;
    return r.name.empty() ? composeName(r) : r.name;
}

uint32_t rarityOf(const ItemRecord& r) {
    if (const auto* line = findNameLine(r)) return line->cls;
    return 3;
}

GameTextSpan GameText::next() {
    while (!remaining_.empty()) {
        const size_t marker = remaining_.find_first_of("^&{}\r\n");
        if (marker != 0) {
            const auto visible = remaining_.substr(0, marker);
            remaining_.remove_prefix(visible.size());
            return {visible, color_};
        }
        const char ch = remaining_[0];
        const char code = remaining_.size() > 1 ? remaining_[1] : '\0';
        const char lower = lowerAscii(code);
        if (remaining_.size() >= 4 && ch == '{' && code == '^' &&
            lowerAscii(remaining_[2]) == 'n' && remaining_[3] == '}') {
            remaining_.remove_prefix(4);
            return {"\n", color_};
        }
        if (ch == '{' || ch == '}') {
            remaining_.remove_prefix(1);
            continue;
        }
        if (ch == '\n' || ch == '\r') {
            remaining_.remove_prefix(ch == '\r' && code == '\n' ? 2 : 1);
            return {"\n", color_};
        }
        if ((ch == '&' && code == '&') || (ch == '^' && code == '^')) {
            const auto literal = remaining_.substr(0, 1);
            remaining_.remove_prefix(2);
            return {literal, color_};
        }
        if (ch == '&') {
            if (lower == 'b' || lower == 'i' || lower == 's') {
                remaining_.remove_prefix(2);
                continue;
            }
            const auto literal = remaining_.substr(0, 1);
            remaining_.remove_prefix(1);
            return {literal, color_};
        }
        if (code == '-') {
            color_ = nullptr;
        } else if (lower >= 'a' && lower <= 'z' && kInlineColors[lower - 'a'].r >= 0.0f) {
            color_ = &kInlineColors[lower - 'a'];
        }
        size_t consumed = remaining_.size() > 1 ? 2 : 1;
        // 只完整消费未知控制码对应的一个 UTF-8 字符。
        while (consumed < remaining_.size() && (static_cast<unsigned char>(remaining_[consumed]) & 0xc0) == 0x80)
            ++consumed;
        remaining_.remove_prefix(consumed);
    }
    return {{}, nullptr};
}

std::string stripColorCodes(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    GameText gameText(s);
    while (const auto span = gameText.next()) {
        out.append(span.text);
    }
    // 去掉首尾空白
    size_t b = out.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    size_t e = out.find_last_not_of(" \t\r\n");
    return out.substr(b, e - b + 1);
}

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
