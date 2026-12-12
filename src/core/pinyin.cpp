#include "core/pinyin.h"

#include <vector>

#include "core/pinyin_data.h"
#include "core/text.h"

namespace gdia {
namespace py {
namespace {

// 音节表解析一次：'\0' 分隔 → 下标 → 起始指针
struct Syllables {
    std::vector<const char*> at;   // 下标 → 音节串（无拼音的下标不会被指向）
    const unsigned short* index;   // 每字一个音节下标
};

const Syllables& table() {
    static const Syllables t = [] {
        Syllables result;
        unsigned len = 0;
        const char* pool = syllablePool(&len);
        const char* p = pool;
        const char* end = pool + len;
        while (p < end && *p) {
            result.at.push_back(p);
            while (p < end && *p) ++p;
            ++p;   // 跳过 '\0'
        }
        result.index = charTable();
        return result;
    }();
    return t;
}

// 单个码点 → 音节（无拼音返回空）
const char* syllableOf(unsigned cp) {
    if (cp < (unsigned)kCharFirst || cp >= (unsigned)kCharFirst + kCharCount) return "";
    const unsigned short id = table().index[cp - kCharFirst];
    if (id == kNoSyllable || id >= table().at.size()) return "";
    return table().at[id];
}

// UTF-8 解码：返回码点，非法字节返回 0xFFFD 并丢弃（advance 至少 1）
unsigned decode(const std::string& s, size_t& i) {
    const unsigned char c = (unsigned char)s[i];
    size_t n = 1;
    unsigned cp = 0xFFFD;
    if (c < 0x80) {
        cp = c;
    } else if ((c & 0xE0) == 0xC0) {
        n = 2;
        cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        n = 3;
        cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        n = 4;
        cp = c & 0x07;
    } else {
        ++i;
        return 0xFFFD;
    }
    if (i + n > s.size()) {
        i = s.size();
        return 0xFFFD;
    }
    for (size_t k = 1; k < n; ++k) {
        const unsigned char cc = (unsigned char)s[i + k];
        if ((cc & 0xC0) != 0x80) {
            ++i;
            return 0xFFFD;
        }
        cp = (cp << 6) | (cc & 0x3F);
    }
    i += n;
    return cp;
}

}  // namespace

std::string full(const std::string& utf8) {
    std::string out;
    out.reserve(utf8.size() * 2);
    for (size_t i = 0; i < utf8.size();) {
        const unsigned cp = decode(utf8, i);
        if (cp < 0x80) {
            if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z'))
                out.push_back((char)(cp | 0x20));
            continue;
        }
        out += syllableOf(cp);
    }
    return out;
}

std::string initials(const std::string& utf8) {
    std::string out;
    out.reserve(utf8.size());
    for (size_t i = 0; i < utf8.size();) {
        const unsigned cp = decode(utf8, i);
        if (cp < 0x80) {
            if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z'))
                out.push_back((char)(cp | 0x20));
            continue;
        }
        const char* syl = syllableOf(cp);
        if (*syl) out.push_back(*syl);
    }
    return out;
}

bool canMatch(std::string_view token) {
    if (token.size() < 2) return false;
    for (const char c : token)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return false;
    return true;
}

bool matches(const std::string& displayName, std::string_view token) {
    if (!canMatch(token)) return false;
    const std::string name = text::stripColorCodes(displayName);
    return text::containsCI(full(name), token) || text::containsCI(initials(name), token);
}

}  // namespace py
}  // namespace gdia
