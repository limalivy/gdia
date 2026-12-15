#include "core/pinyin.h"

#include <algorithm>
#include <array>
#include <cstring>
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

// 单个码点 → 主音节（无拼音返回空）
const char* syllableOf(unsigned cp) {
    if (cp < (unsigned)kCharFirst || cp >= (unsigned)kCharFirst + kCharCount) return "";
    const unsigned short id = table().index[cp - kCharFirst];
    if (id == kNoSyllable || id >= table().at.size()) return "";
    return table().at[id];
}

// 高频中文与游戏装备常用多音字补充读音表（按码点升序，二分查找 O(log N)）
struct PolyEntry {
    uint32_t cp;
    const char* alt1;
    const char* alt2;
};

constexpr PolyEntry kPolyphonic[] = {
    {0x4E01, "zheng", nullptr},  // 丁
    {0x4E07, "mo", nullptr},     // 万
    {0x4E0A, "shang", nullptr},  // 上
    {0x4E14, "ju", nullptr},     // 且
    {0x4E3A, "wei", nullptr},    // 为
    {0x4E50, "yue", "le"},       // 乐
    {0x4E58, "sheng", "cheng"},  // 乘
    {0x4E7E, "qian", "gan"},     // 乾
    {0x4EC0, "shi", "shen"},     // 什
    {0x4EC7, "qiu", "chou"},     // 仇
    {0x4F20, "zhuan", "chuan"},  // 传
    {0x4F3C, "shi", "si"},       // 似
    {0x4F43, "tian", nullptr},   // 佃
    {0x4F5B, "fu", "fo"},        // 佛
    {0x4FBF, "pian", "bian"},    // 便
    {0x5012, "dao", nullptr},    // 倒
    {0x5047, "jia", nullptr},    // 假
    {0x5174, "xing", nullptr},   // 兴
    {0x51A0, "guan", nullptr},   // 冠
    {0x5207, "qie", nullptr},    // 切
    {0x521B, "chuang", nullptr}, // 创
    {0x5239, "sha", "cha"},      // 刹
    {0x524A, "xiao", "xue"},     // 削
    {0x5265, "bao", "bo"},       // 剥
    {0x52B2, "jing", "jin"},     // 劲
    {0x533A, "ou", "qu"},        // 区
    {0x5355, "shan", "chan"},    // 单
    {0x5361, "qia", "ka"},       // 卡
    {0x5377, "juan", nullptr},   // 卷
    {0x53C2, "shen", "cen"},     // 参
    {0x53E5, "gou", "ju"},       // 句
    {0x53EC, "shao", "zhao"},    // 召
    {0x53F6, "xie", "ye"},       // 叶
    {0x5413, "he", "xia"},       // 吓
    {0x5426, "pi", "fou"},       // 否
    {0x548C, "huo", "he"},       // 和
    {0x54BD, "ye", "yan"},       // 咽
    {0x5589, "hou", nullptr},    // 喉
    {0x560E, "ga", nullptr},     // 嘎
    {0x5708, "juan", "quan"},    // 圈
    {0x5730, "de", "di"},        // 地
    {0x57CB, "man", "mai"},      // 埋
    {0x585E, "se", "sai"},       // 塞
    {0x5927, "dai", "da"},       // 大
    {0x5947, "ji", "qi"},        // 奇
    {0x5951, "qie", "qi"},       // 契
    {0x59BB, "qi", nullptr},     // 妻
    {0x5BBD, "kuan", nullptr},   // 宽
    {0x5BBF, "xiu", "su"},       // 宿
    {0x5C06, "qiang", "jiang"},  // 将
    {0x5C3E, "yi", "wei"},       // 尾
    {0x5C4F, "bing", "ping"},    // 屏
    {0x5C5E, "zhu", "shu"},      // 属
    {0x5C6F, "zhun", "tun"},     // 屯
    {0x5DEE, "chai", "ci"},      // 差
    {0x5DF7, "hang", "xiang"},   // 巷
    {0x5EA6, "duo", "du"},       // 度
    {0x5F39, "tan", "dan"},      // 弹
    {0x5F3A, "jiang", "qiang"},  // 强
    {0x5F97, "dei", "de"},       // 得
    {0x6076, "wu", "e"},         // 恶
    {0x624E, "za", "zha"},       // 扎
    {0x625B, "gang", "kang"},    // 扛
    {0x6298, "she", "zhe"},      // 折
    {0x62B9, "ma", "mo"},        // 抹
    {0x62D3, "ta", "tuo"},       // 拓
    {0x62EC, "gua", "kuo"},      // 括
    {0x6324, "ji", nullptr},     // 挤
    {0x63D0, "di", "ti"},        // 提
    {0x64A4, "che", nullptr},    // 撤
    {0x6570, "shuo", "shu"},     // 数
    {0x66B4, "pu", "bao"},       // 暴
    {0x66FE, "zeng", "ceng"},    // 曾
    {0x671D, "zhao", "chao"},    // 朝
    {0x672F, "zhu", "shu"},      // 术
    {0x6749, "sha", "shan"},     // 杉
    {0x677E, "song", nullptr},   // 松
    {0x67CF, "bo", "bai"},       // 柏
    {0x67E5, "zha", "cha"},      // 查
    {0x6816, "xi", "qi"},        // 栖
    {0x6821, "jiao", "xiao"},    // 校
    {0x6838, "hu", "he"},        // 核
    {0x6A21, "mu", "mo"},        // 模
    {0x6B89, "xun", nullptr},    // 殉
    {0x6BBA, "sha", nullptr},    // 殺
    {0x6C89, "chen", nullptr},   // 沉
    {0x6CA1, "mo", "mei"},       // 没
    {0x6CCA, "po", "bo"},        // 泊
    {0x6CC4, "yi", "xie"},       // 泄
    {0x6D45, "jian", "qian"},    // 浅
    {0x6D6E, "fu", nullptr},     // 浮
    {0x70AE, "pao", "bao"},      // 炮
    {0x70D9, "luo", nullptr},    // 烙
    {0x719F, "shou", "shu"},     // 熟
    {0x722A, "zhua", "zhao"},    // 爪
    {0x7387, "shuai", "lv"},     // 率
    {0x755C, "xu", "chu"},       // 畜
    {0x76D6, "ge", "gai"},       // 盖
    {0x76DB, "cheng", "sheng"},  // 盛
    {0x7701, "xing", "sheng"},   // 省
    {0x7740, "zhao", "zhuo"},    // 着
    {0x77F3, "dan", "shi"},      // 石
    {0x79D8, "bi", "mi"},        // 秘
    {0x79F0, "chen", "cheng"},   // 称
    {0x7CFB, "ji", "xi"},        // 系
    {0x7ED9, "ji", "gei"},       // 给
    {0x7EFF, "lu", "lv"},        // 绿
    {0x7F2B, "miao", nullptr},   // 缪
    {0x8109, "mo", "mai"},       // 脉
    {0x81C2, "bei", "bi"},       // 臂
    {0x8272, "shai", "se"},      // 色
    {0x843D, "la", "luo"},       // 落
    {0x85CF, "zang", "cang"},    // 藏
    {0x8840, "xie", "xue"},      // 血
    {0x884C, "hang", "xing"},    // 行
    {0x89C1, "xian", "jian"},    // 见
    {0x89C9, "jiao", "jue"},     // 觉
    {0x89D2, "jue", "jiao"},     // 角
    {0x8BC6, "zhi", "shi"},      // 识
    {0x8BF4, "shui", "shuo"},    // 说
    {0x8C03, "tiao", "diao"},    // 调
    {0x8D3E, "gu", "jia"},       // 贾
    {0x8F66, "ju", "che"},       // 车
    {0x8FD8, "huan", "hai"},     // 还
    {0x91CD, "chong", "zhong"},  // 重
    {0x957F, "chang", "zhang"},  // 长
    {0x964D, "xiang", "jiang"},  // 降
    {0x966A, "pei", nullptr},    // 陪
    {0x9732, "lou", "lu"},       // 露
    {0x9888, "geng", "jing"},    // 颈
    {0x988F, "e", nullptr},      // 颌
    {0x9AA8, "gu", nullptr},     // 骨
    {0x9F9F, "jun", "gui"},      // 龟
};

struct Readings {
    std::array<std::string_view, 5> items{};
    size_t count = 0;

    void add(std::string_view sv) {
        if (sv.empty() || count >= items.size()) return;
        for (size_t i = 0; i < count; ++i) {
            if (items[i] == sv) return;
        }
        items[count++] = sv;
    }
};

Readings readingsOf(unsigned cp) {
    Readings r;
    const char* base = syllableOf(cp);
    if (*base) r.add(base);
    auto it = std::lower_bound(std::begin(kPolyphonic), std::end(kPolyphonic), cp,
                               [](const PolyEntry& e, unsigned key) { return e.cp < key; });
    if (it != std::end(kPolyphonic) && it->cp == cp) {
        if (it->alt1) r.add(it->alt1);
        if (it->alt2) r.add(it->alt2);
    }
    // 兼容输入习惯：lv/nv/lve/nve 自动接受 lu/nu/lue/nue（如绿=lv/lu、率=lv/lu/shuai、女=nv/nu）
    const size_t n = r.count;
    for (size_t i = 0; i < n; ++i) {
        const auto s = r.items[i];
        if (s == "lv") r.add("lu");
        else if (s == "nv") r.add("nu");
        else if (s == "lve") r.add("lue");
        else if (s == "nve") r.add("nue");
    }
    return r;
}

// UTF-8 解码：返回码点，非法字节返回 0xFFFD 并丢弃（advance 至少 1）
unsigned decode(std::string_view s, size_t& i) {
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

struct CharUnit {
    bool isAscii = false;
    char ascii = 0;
    Readings readings;
};

// 零堆分配提取音节单元（栈上固定容量 96 字足够覆盖所有装备名称，超长时按 96 截断）
size_t extractUnits(std::string_view displayName, CharUnit* out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i < displayName.size() && n < cap;) {
        const char ch = displayName[i];
        // 原地跳过 Grim Dawn 颜色码 ^X 与 {^X}
        if (ch == '^' && i + 1 < displayName.size()) {
            i += 2;
            continue;
        }
        if (ch == '{' && i + 3 < displayName.size() && displayName[i + 1] == '^' && displayName[i + 3] == '}') {
            i += 4;
            continue;
        }
        const unsigned cp = decode(displayName, i);
        if (cp < 0x80) {
            if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z')) {
                out[n].isAscii = true;
                out[n].ascii = static_cast<char>(cp | 0x20);
                ++n;
            }
            continue;
        }
        const Readings rd = readingsOf(cp);
        if (rd.count > 0) {
            out[n].isAscii = false;
            out[n].readings = rd;
            ++n;
        }
    }
    return n;
}

// 从第 uIdx 个字开始按音节边界匹配 token[tPos..]：支持全拼、首字母、简全混拼及末尾音节前缀
bool matchAt(const CharUnit* units, size_t uCount, size_t uIdx,
             const char* tok, size_t tLen, size_t tPos, uint8_t* memo, size_t stride) {
    if (tPos == tLen) return true;
    if (uIdx >= uCount) return false;
    uint8_t& cell = memo[uIdx * stride + tPos];
    if (cell != 0) return cell == 2;

    bool ok = false;
    const auto& u = units[uIdx];
    if (u.isAscii) {
        if (u.ascii == tok[tPos]) {
            ok = matchAt(units, uCount, uIdx + 1, tok, tLen, tPos + 1, memo, stride);
        }
    } else {
        const size_t rem = tLen - tPos;
        for (size_t ri = 0; ri < u.readings.count && !ok; ++ri) {
            const std::string_view syl = u.readings.items[ri];
            if (syl.empty() || syl[0] != tok[tPos]) continue;
            // 1) 首字母匹配（允许简拼与简全混拼）
            if (matchAt(units, uCount, uIdx + 1, tok, tLen, tPos + 1, memo, stride)) {
                ok = true;
                break;
            }
            // 2) 完整音节匹配
            if (syl.size() <= rem && std::memcmp(syl.data(), tok + tPos, syl.size()) == 0) {
                if (matchAt(units, uCount, uIdx + 1, tok, tLen, tPos + syl.size(), memo, stride)) {
                    ok = true;
                    break;
                }
            }
            // 3) 若 token 剩余部分本身就是该音节的前缀，允许作为末尾音节前缀命中（如 "changji" -> "长剑"）
            if (rem < syl.size() && std::memcmp(syl.data(), tok + tPos, rem) == 0) {
                ok = true;
                break;
            }
        }
    }
    cell = ok ? 2 : 1;
    return ok;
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

bool matches(std::string_view displayName, std::string_view token) {
    if (!canMatch(token)) return false;
    // 快速短路：纯 ASCII 名称（如英文装备）不含汉字，直接交由上层 instr() 处理，零开销
    bool hasNonAscii = false;
    for (unsigned char c : displayName) {
        if (c >= 0x80) { hasNonAscii = true; break; }
    }
    if (!hasNonAscii) return false;

    constexpr size_t kMaxTok = 64;
    if (token.size() > kMaxTok) return false;
    char lowTok[kMaxTok];
    for (size_t i = 0; i < token.size(); ++i) lowTok[i] = static_cast<char>(token[i] | 0x20);

    constexpr size_t kMaxUnits = 96;
    CharUnit units[kMaxUnits];
    const size_t uCount = extractUnits(displayName, units, kMaxUnits);
    if (uCount == 0) return false;

    const size_t stride = token.size() + 1;
    uint8_t memo[kMaxUnits * (kMaxTok + 1)];
    std::memset(memo, 0, uCount * stride);

    // 仅从汉字/字母边界起配（杜绝跨音节任意子串如 "oyan" 误命中 "huoyan"）
    for (size_t start = 0; start < uCount; ++start) {
        if (matchAt(units, uCount, start, lowTok, token.size(), 0, memo, stride)) return true;
    }
    return false;
}

}  // namespace py
}  // namespace gdia
