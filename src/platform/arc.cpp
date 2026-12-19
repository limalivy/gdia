// .arc 资源包 + .tex 贴图解析（移植自 iagd 的 Parser/Arc，用 C++ 重写）
// 支持多包：base resources + 资料片 gdx<数字>\resources（DLC 会覆盖基础包的同名文件）
#include "platform/arc.h"

#include <algorithm>
#include <cstdio>
#include <share.h>
#include <cstring>
#include <memory>
#include <unordered_map>

#include "platform/paths.h"
#include "platform/win_utf8.h"

namespace gdia {
namespace arc {

namespace {

struct Part {
    uint32_t offset = 0;
    uint32_t lenComp = 0;
    uint32_t lenDecomp = 0;
};

struct Toc {
    uint32_t offset = 0;
    uint32_t lenComp = 0;
    uint32_t lenDecomp = 0;
    uint32_t numParts = 0;
    uint32_t index = 0;
};

struct Archive {
    FILE* f = nullptr;
    std::string path;
    std::vector<Part> parts;
    std::vector<std::string> names;
    std::vector<Toc> tocs;
    std::unordered_map<std::string, size_t> byName;
    ~Archive() {
        if (f) fclose(f);
    }
};

std::vector<std::unique_ptr<Archive>> g_archives;
std::string g_activeMod;

uint32_t rd32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

bool seekAbs(FILE* f, uint64_t off) {
    if (!f || off > static_cast<uint64_t>(INT64_MAX)) return false;
    return _fseeki64(f, static_cast<int64_t>(off), SEEK_SET) == 0;
}

std::unique_ptr<Archive> readArchive(const std::string& path, const char* resourcePrefix) {
    const std::wstring wpath = platform::pathToWide(path);
    FILE* f = wpath.empty() ? nullptr : _wfsopen(wpath.c_str(), L"rb", _SH_DENYNO);   // 允许游戏同时占用
    if (!f) return {};
    uint8_t head[28];
    if (fread(head, 1, 28, f) != 28) {
        fclose(f);
        return {};
    }
    if (memcmp(head, "ARC\0", 4) != 0) {
        fclose(f);
        return {};
    }
    const uint32_t version = rd32(head + 4);
    const uint32_t numFiles = rd32(head + 8);
    const uint32_t recNum = rd32(head + 12);
    const uint32_t recSize = rd32(head + 16);
    const uint32_t strSize = rd32(head + 20);
    const uint32_t recOffset = rd32(head + 24);
    if (version != 3 || numFiles > 200000 || strSize > 64u * 1024 * 1024 ||
        recNum > 4000000) {
        fclose(f);
        return {};
    }

    auto a = std::make_unique<Archive>();
    a->f = f;
    a->path = path;
    if (numFiles == 0) return a;

    a->parts.resize(recNum);
    if (!seekAbs(f, recOffset)) return {};
    for (uint32_t i = 0; i < recNum; ++i) {
        uint8_t buf[12];
        if (fread(buf, 1, 12, f) != 12) return {};
        a->parts[i] = {rd32(buf), rd32(buf + 4), rd32(buf + 8)};
    }

    std::vector<uint8_t> blob(strSize);
    const uint64_t strOff = static_cast<uint64_t>(recOffset) + recSize;
    if (!seekAbs(f, strOff)) return {};
    if (strSize && fread(blob.data(), 1, strSize, f) != strSize) return {};

    a->tocs.resize(numFiles);
    a->names.resize(numFiles);
    const uint64_t tocOff = strOff + strSize;
    if (!seekAbs(f, tocOff)) return {};
    size_t seqOff = 0;
    for (uint32_t i = 0; i < numFiles; ++i) {
        uint8_t buf[44];
        if (fread(buf, 1, 44, f) != 44) return {};
        Toc t;
        t.offset = rd32(buf + 4);
        t.lenComp = rd32(buf + 8);
        t.lenDecomp = rd32(buf + 12);
        t.numParts = rd32(buf + 28);
        t.index = rd32(buf + 32);
        const uint32_t nameLen = rd32(buf + 36);
        const uint32_t nameOff = rd32(buf + 40);
        a->tocs[i] = t;

        std::string name(resourcePrefix);
        if (nameLen > 0 && static_cast<uint64_t>(nameOff) + nameLen <= blob.size()) {
            name.append(reinterpret_cast<const char*>(blob.data() + nameOff), nameLen);
            while (!name.empty() && name.back() == '\0') name.pop_back();
        } else if (seqOff < blob.size()) {
            size_t end = seqOff;
            while (end < blob.size() && blob[end] != 0) ++end;
            name.append(reinterpret_cast<const char*>(blob.data() + seqOff), end - seqOff);
            seqOff = end + 1;
        }
        a->names[i] = std::move(name);
    }
    for (size_t i = 0; i < a->names.size(); ++i) a->byName[a->names[i]] = i;

    return a;
}

std::string lowerAll(const std::string& s) {
    std::string o = s;
    for (auto& c : o)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return o;
}

std::string insertBitmaps(const std::string& s) {
    size_t slash = s.find_last_of('/');
    if (slash == std::string::npos) return s;
    return s.substr(0, slash) + "/bitmaps" + s.substr(slash);
}

}  // namespace

bool isOpen() { return !g_archives.empty(); }
const std::string& activeMod() { return g_activeMod; }

size_t entryCount() {
    size_t n = 0;
    for (const auto& a : g_archives) n += a->names.size();
    return n;
}

void close() {
    g_archives.clear();
    g_activeMod.clear();
}

bool openAll(const std::string& gameDir, const std::string& modName) {
    close();
    const auto loadResources = [](const std::string& dir) {
        if (auto archive = readArchive(dir + "\\resources\\Items.arc", ""))
            g_archives.push_back(std::move(archive));
        // 包内路径从 buildings/ 等目录起算，游戏里的贴图名带有 level art/ 前缀。
        if (auto archive = readArchive(dir + "\\resources\\Level Art.arc", "level art/"))
            g_archives.push_back(std::move(archive));
    };
    // 试炼场垫底，本体 -> gdx<数字> -> 活跃 Mod 依次覆盖，保证优先级与游戏一致
    for (const auto& dir : platform::survivalDirs(gameDir))
        loadResources(gameDir + "\\" + dir);
    loadResources(gameDir);
    for (const auto& dir : platform::expansionDirs(gameDir))
        loadResources(gameDir + "\\" + dir);
    if (platform::win_utf8::isSafePathSegment(modName)) {
        const std::string modResDir = gameDir + "\\mods\\" + modName + "\\resources";
        loadResources(gameDir + "\\mods\\" + modName);
        // 兼容第三方 Mod 把自定义装备图标放在除 Items.arc / Level Art.arc 外的其他资源包
        const std::wstring wpat = platform::win_utf8::toWide(modResDir + "\\*.arc");
        if (!wpat.empty()) {
            std::vector<std::string> extras;
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    const std::string nm = platform::win_utf8::toUtf8(fd.cFileName);
                    const std::string low = lowerAll(nm);
                    if (low == "items.arc" || low == "level art.arc") continue;
                    if (low.compare(0, 5, "text_") == 0 || low.compare(0, 5, "sound") == 0 ||
                        low.compare(0, 5, "music") == 0 || low.compare(0, 5, "audio") == 0) {
                        continue;
                    }
                    extras.push_back(nm);
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            std::sort(extras.begin(), extras.end());
            for (const auto& nm : extras) {
                if (auto archive = readArchive(modResDir + "\\" + nm, ""))
                    g_archives.push_back(std::move(archive));
            }
        }
        g_activeMod = modName;
    }
    return !g_archives.empty();
}

bool lz4Decompress(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, size_t outLen) {
    out.assign(outLen, 0);
    size_t oi = 0, si = 0;
    while (si < srcLen) {
        const uint8_t token = src[si++];
        size_t lit = token >> 4;
        if (lit == 15) {
            uint8_t b;
            do {
                if (si >= srcLen) return false;
                b = src[si++];
                lit += b;
            } while (b == 255);
        }
        if (si + lit > srcLen || oi + lit > outLen) return false;
        memcpy(out.data() + oi, src + si, lit);
        oi += lit;
        si += lit;
        if (si >= srcLen) break;

        if (si + 2 > srcLen) return false;
        const size_t offset = (size_t)src[si] | ((size_t)src[si + 1] << 8);
        si += 2;
        if (offset == 0 || offset > oi) return false;

        size_t match = token & 0x0F;
        if (match == 15) {
            uint8_t b;
            do {
                if (si >= srcLen) return false;
                b = src[si++];
                match += b;
            } while (b == 255);
        }
        match += 4;
        if (oi + match > outLen) return false;
        const size_t from = oi - offset;
        for (size_t i = 0; i < match; ++i) out[oi + i] = out[from + i];
        oi += match;
    }
    return oi == outLen;
}

static bool readEntry(Archive& a, const Toc& t, std::vector<uint8_t>& out) {
    constexpr uint32_t limit = 256u * 1024 * 1024;
    if (t.lenDecomp == 0) {
        out.clear();
        return true;
    }
    if (t.lenDecomp > limit ||
        t.index > a.parts.size() || t.numParts > a.parts.size() - t.index) return false;
    std::vector<uint8_t> raw;
    out.clear();
    out.reserve(t.lenDecomp);
    if (!t.numParts) {
        if (t.lenComp != t.lenDecomp || !seekAbs(a.f, t.offset)) return false;
        out.resize(t.lenDecomp);
        return fread(out.data(), 1, out.size(), a.f) == out.size();
    }
    for (uint32_t p = t.index; p < t.index + t.numParts; ++p) {
        const Part& part = a.parts[p];
        if (part.lenComp > limit || part.lenDecomp > limit ||
            part.lenDecomp > limit - out.size() || !seekAbs(a.f, part.offset)) return false;
        if (part.lenDecomp == 0) {
            if (part.lenComp != 0) return false;
            continue;
        }
        raw.resize(part.lenComp);
        if (part.lenComp && fread(raw.data(), 1, part.lenComp, a.f) != part.lenComp) return false;
        if (part.lenComp == part.lenDecomp) {
            out.insert(out.end(), raw.begin(), raw.end());
        } else {
            std::vector<uint8_t> dec;
            if (!lz4Decompress(raw.data(), raw.size(), dec, part.lenDecomp)) return false;
            out.insert(out.end(), dec.begin(), dec.end());
        }
    }
    if (out.size() > t.lenDecomp) out.resize(t.lenDecomp);
    return out.size() == t.lenDecomp;
}

bool extract(const std::string& name, std::vector<uint8_t>& out) {
    for (auto it = g_archives.rbegin(); it != g_archives.rend(); ++it) {
        Archive& a = **it;
        const auto found = a.byName.find(name);
        if (found != a.byName.end()) return readEntry(a, a.tocs[found->second], out);
    }
    return false;
}

bool scanText(const std::string& path,
              const std::function<void(std::string_view, std::string_view)>& visit) {
    auto archive = readArchive(path, "");
    if (!archive) return false;
    std::vector<uint8_t> bytes;
    for (size_t i = 0; i < archive->names.size() && i < archive->tocs.size(); ++i) {
        const auto& name = archive->names[i];
        if (name.size() < 4 || lowerAll(name.substr(name.size() - 4)) != ".txt") continue;
        if (archive->tocs[i].lenDecomp == 0) continue;
        if (!readEntry(*archive, archive->tocs[i], bytes)) return false;
        visit(name, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
    }
    return true;
}

namespace {

uint16_t rd16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

// 轻量 RFC 1951 Inflate 解压器（无第三方依赖，用于读取社区汉化 localization/*.zip）
struct BitReader {
    const uint8_t* data;
    size_t size;
    size_t pos = 0;
    uint64_t buf = 0;
    int bits = 0;

    bool ensure(int n) {
        while (bits < n) {
            if (pos >= size) return false;
            buf |= static_cast<uint64_t>(data[pos++]) << bits;
            bits += 8;
        }
        return true;
    }
    bool readBits(int n, uint32_t& out) {
        if (n == 0) { out = 0; return true; }
        if (!ensure(n)) return false;
        out = static_cast<uint32_t>(buf & ((1ULL << n) - 1));
        buf >>= n;
        bits -= n;
        return true;
    }
    void alignByte() {
        const int drop = bits & 7;
        buf >>= drop;
        bits -= drop;
    }
};

struct HuffTable {
    static constexpr int kMaxBits = 15;
    int count[kMaxBits + 1]{};
    std::vector<int> symbols;

    bool build(const uint8_t* lengths, int numSyms) {
        std::memset(count, 0, sizeof(count));
        for (int i = 0; i < numSyms; ++i) {
            if (lengths[i] > kMaxBits) return false;
            ++count[lengths[i]];
        }
        if (count[0] == numSyms) {
            symbols.clear();
            return true;
        }
        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= count[len];
            if (left < 0) return false;
        }
        int offs[kMaxBits + 1]{};
        for (int len = 1; len < kMaxBits; ++len) offs[len + 1] = offs[len] + count[len];
        symbols.assign(static_cast<size_t>(numSyms), 0);
        for (int sym = 0; sym < numSyms; ++sym) {
            if (lengths[sym] != 0) symbols[static_cast<size_t>(offs[lengths[sym]]++)] = sym;
        }
        return true;
    }

    bool decode(BitReader& br, int& symOut) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            uint32_t bit = 0;
            if (!br.readBits(1, bit)) return false;
            code |= static_cast<int>(bit);
            const int cnt = count[len];
            if (code - cnt < first) {
                symOut = symbols[static_cast<size_t>(index + (code - first))];
                return true;
            }
            index += cnt;
            first = (first + cnt) << 1;
            code <<= 1;
        }
        return false;
    }
};

bool inflateRaw(const uint8_t* src, size_t srcLen, std::vector<uint8_t>& out, size_t maxOut) {
    BitReader br{src, srcLen};
    out.clear();
    out.reserve(std::min<size_t>(maxOut, 65536));
    static constexpr uint16_t kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr uint8_t kLenExt[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr uint16_t kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static constexpr uint8_t kDistExt[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static constexpr uint8_t kClOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!br.readBits(1, bfinal) || !br.readBits(2, btype)) return false;
        if (btype == 0) {
            br.alignByte();
            uint32_t len = 0, nlen = 0;
            if (!br.readBits(16, len) || !br.readBits(16, nlen)) return false;
            if ((len ^ 0xFFFFu) != nlen || out.size() + len > maxOut) return false;
            for (uint32_t i = 0; i < len; ++i) {
                uint32_t b = 0;
                if (!br.readBits(8, b)) return false;
                out.push_back(static_cast<uint8_t>(b));
            }
        } else if (btype == 1 || btype == 2) {
            HuffTable litLen, distTbl;
            if (btype == 1) {
                uint8_t ll[288], dl[32];
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                std::memset(dl, 5, sizeof(dl));
                if (!litLen.build(ll, 288) || !distTbl.build(dl, 32)) return false;
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br.readBits(5, hlit) || !br.readBits(5, hdist) || !br.readBits(4, hclen)) return false;
                const int nLit = static_cast<int>(hlit) + 257;
                const int nDist = static_cast<int>(hdist) + 1;
                const int nCl = static_cast<int>(hclen) + 4;
                if (nLit > 286 || nDist > 32) return false;
                uint8_t clLens[19]{};
                for (int i = 0; i < nCl; ++i) {
                    uint32_t v = 0;
                    if (!br.readBits(3, v)) return false;
                    clLens[kClOrder[i]] = static_cast<uint8_t>(v);
                }
                HuffTable clTbl;
                if (!clTbl.build(clLens, 19)) return false;
                uint8_t lens[286 + 32]{};
                int idx = 0;
                while (idx < nLit + nDist) {
                    int sym = 0;
                    if (!clTbl.decode(br, sym)) return false;
                    if (sym < 16) {
                        lens[idx++] = static_cast<uint8_t>(sym);
                    } else {
                        uint8_t val = 0;
                        uint32_t rep = 0;
                        if (sym == 16) {
                            if (idx == 0 || !br.readBits(2, rep)) return false;
                            val = lens[idx - 1];
                            rep += 3;
                        } else if (sym == 17) {
                            if (!br.readBits(3, rep)) return false;
                            rep += 3;
                        } else if (sym == 18) {
                            if (!br.readBits(7, rep)) return false;
                            rep += 11;
                        } else {
                            return false;
                        }
                        if (idx + static_cast<int>(rep) > nLit + nDist) return false;
                        while (rep--) lens[idx++] = val;
                    }
                }
                if (!litLen.build(lens, nLit) || !distTbl.build(lens + nLit, nDist)) return false;
            }
            while (true) {
                int sym = 0;
                if (!litLen.decode(br, sym)) return false;
                if (sym < 256) {
                    if (out.size() >= maxOut) return false;
                    out.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    const int lc = sym - 257;
                    if (lc < 0 || lc >= 29) return false;
                    uint32_t extra = 0;
                    if (!br.readBits(kLenExt[lc], extra)) return false;
                    const size_t length = kLenBase[lc] + extra;
                    int dsym = 0;
                    if (!distTbl.decode(br, dsym) || dsym < 0 || dsym >= 30) return false;
                    uint32_t dextra = 0;
                    if (!br.readBits(kDistExt[dsym], dextra)) return false;
                    const size_t dist = kDistBase[dsym] + dextra;
                    if (dist == 0 || dist > out.size() || out.size() + length > maxOut) return false;
                    for (size_t i = 0; i < length; ++i) out.push_back(out[out.size() - dist]);
                }
            }
        } else {
            return false;
        }
    } while (!bfinal);
    return true;
}

}  // namespace

bool scanZipText(const std::string& zipPath,
                 const std::function<void(std::string_view, std::string_view)>& visit) {
    const std::wstring wpath = platform::pathToWide(zipPath);
    FILE* f = wpath.empty() ? nullptr : _wfsopen(wpath.c_str(), L"rb", _SH_DENYNO);
    if (!f) return false;
    struct Closer { FILE* p; ~Closer() { if (p) fclose(p); } } closer{f};

    if (_fseeki64(f, 0, SEEK_END) != 0) return false;
    const int64_t fileSize = _ftelli64(f);
    if (fileSize < 22 || fileSize > 256LL * 1024 * 1024) return false;

    const size_t tailLen = static_cast<size_t>(std::min<int64_t>(fileSize, 65557));
    std::vector<uint8_t> tail(tailLen);
    if (!seekAbs(f, static_cast<uint64_t>(fileSize - tailLen)) ||
        fread(tail.data(), 1, tailLen, f) != tailLen) return false;

    size_t eocd = tailLen;
    for (size_t i = tailLen - 22 + 1; i-- > 0;) {
        if (rd32(tail.data() + i) == 0x06054b50u &&
            i + 22 + rd16(tail.data() + i + 20) == tailLen) {
            eocd = i;
            break;
        }
    }
    if (eocd == tailLen) return false;
    const uint16_t numEntries = rd16(tail.data() + eocd + 10);
    const uint32_t cdSize = rd32(tail.data() + eocd + 12);
    const uint32_t cdOff = rd32(tail.data() + eocd + 16);
    if (static_cast<uint64_t>(cdOff) + cdSize > static_cast<uint64_t>(fileSize)) return false;

    std::vector<uint8_t> cd(cdSize);
    if (!seekAbs(f, cdOff) || (cdSize && fread(cd.data(), 1, cdSize, f) != cdSize)) return false;

    std::vector<uint8_t> compBuf, rawBuf;
    size_t pos = 0;
    bool any = false;
    for (uint16_t i = 0; i < numEntries && pos + 46 <= cd.size(); ++i) {
        if (rd32(cd.data() + pos) != 0x02014b50u) return false;
        const uint16_t method = rd16(cd.data() + pos + 10);
        const uint32_t compSize = rd32(cd.data() + pos + 20);
        const uint32_t uncompSize = rd32(cd.data() + pos + 24);
        const uint16_t nameLen = rd16(cd.data() + pos + 28);
        const uint16_t extraLen = rd16(cd.data() + pos + 30);
        const uint16_t commentLen = rd16(cd.data() + pos + 32);
        const uint32_t localOff = rd32(cd.data() + pos + 42);
        if (pos + 46 + nameLen + extraLen + commentLen > cd.size()) return false;
        std::string name(reinterpret_cast<const char*>(cd.data() + pos + 46), nameLen);
        pos += 46 + nameLen + extraLen + commentLen;

        const std::string low = lowerAll(name);
        const bool isText = (low.size() >= 4 && (low.substr(low.size() - 4) == ".txt" ||
                                                 low.substr(low.size() - 4) == ".def"));
        if (!isText || uncompSize > 32u * 1024 * 1024) continue;

        uint8_t lh[30];
        if (!seekAbs(f, localOff) || fread(lh, 1, 30, f) != 30 || rd32(lh) != 0x04034b50u) continue;
        const uint64_t dataOff = static_cast<uint64_t>(localOff) + 30 + rd16(lh + 26) + rd16(lh + 28);
        if (dataOff + compSize > static_cast<uint64_t>(fileSize)) continue;
        compBuf.resize(compSize);
        if (!seekAbs(f, dataOff) || (compSize && fread(compBuf.data(), 1, compSize, f) != compSize)) continue;

        if (method == 0) {
            if (compSize != uncompSize) continue;
            visit(name, {reinterpret_cast<const char*>(compBuf.data()), compBuf.size()});
            any = true;
        } else if (method == 8) {
            if (!inflateRaw(compBuf.data(), compBuf.size(), rawBuf, uncompSize) || rawBuf.size() != uncompSize) continue;
            visit(name, {reinterpret_cast<const char*>(rawBuf.data()), rawBuf.size()});
            any = true;
        }
    }
    return any;
}

bool decodeTex(const std::vector<uint8_t>& tex, TexImage& img) {
    if (tex.size() < 12 + 128) return false;
    const uint8_t* dds = tex.data() + 12;
    if (memcmp(dds, "DDSR", 4) != 0 && memcmp(dds, "DDS ", 4) != 0) return false;

    const uint32_t height = rd32(dds + 4 + 8);
    const uint32_t width = rd32(dds + 4 + 12);
    if (!width || !height || width > 4096 || height > 4096) return false;

    const uint8_t* pf = dds + 4 + 72;
    const uint32_t pfFlags = rd32(pf + 4);
    const uint32_t fourCC = rd32(pf + 8);
    const uint32_t bits = rd32(pf + 12);

    const uint8_t* pixels = dds + 4 + 124;
    const size_t avail = tex.size() - (size_t)(pixels - tex.data());

    img.width = width;
    img.height = height;
    img.pixels.clear();
    auto isFourCC = [&](const char* cc) { return memcmp(&fourCC, cc, 4) == 0; };

    if (fourCC == 0 && bits == 32 && (pfFlags & 0x40)) {
        const uint32_t rMask = rd32(pf + 16);
        const uint32_t gMask = rd32(pf + 20);
        const uint32_t bMask = rd32(pf + 24);
        const uint32_t aMask = rd32(pf + 28);
        const bool isRgba = (rMask == 0x000000FFu && gMask == 0x0000FF00u && bMask == 0x00FF0000u);
        img.dxgiFormat = isRgba ? 28u : 87u;   // R8G8B8A8_UNORM or B8G8R8A8_UNORM
        img.rowPitch = width * 4;
        const size_t need = (size_t)img.rowPitch * height;
        if (avail < need) return false;
        img.pixels.assign(pixels, pixels + need);
        if (aMask == 0) {
            for (size_t i = 3; i < img.pixels.size(); i += 4) img.pixels[i] = 0xFF;
        }
        return true;
    }
    if (isFourCC("DXT1")) {
        img.dxgiFormat = 71;   // BC1
        img.rowPitch = ((width + 3) / 4) * 8;
        const size_t need = (size_t)img.rowPitch * ((height + 3) / 4);
        if (avail < need) return false;
        img.pixels.assign(pixels, pixels + need);
        return true;
    }
    if (isFourCC("DXT3")) {
        img.dxgiFormat = 74;   // BC2
        img.rowPitch = ((width + 3) / 4) * 16;
        const size_t need = (size_t)img.rowPitch * ((height + 3) / 4);
        if (avail < need) return false;
        img.pixels.assign(pixels, pixels + need);
        return true;
    }
    if (isFourCC("DXT5")) {
        img.dxgiFormat = 77;   // BC3
        img.rowPitch = ((width + 3) / 4) * 16;
        const size_t need = (size_t)img.rowPitch * ((height + 3) / 4);
        if (avail < need) return false;
        img.pixels.assign(pixels, pixels + need);
        return true;
    }
    return false;
}

std::string resolve(const std::string& raw) {
    if (raw.empty()) return std::string();
    std::string norm = raw;
    for (auto& c : norm) if (c == '\\') c = '/';
    const auto withTex = [](const std::string& s) {
        if (s.size() >= 4 && lowerAll(s.substr(s.size() - 4)) == ".tex") return s;
        return s + ".tex";
    };
    const auto stripPrefixCI = [](const std::string& s, const char* pfx) {
        const size_t n = strlen(pfx);
        if (s.size() > n && lowerAll(s.substr(0, n)) == pfx) return s.substr(n);
        return s;
    };

    std::string cands[12];
    int n = 0;
    auto pushCand = [&](std::string c) {
        if (n < 12) cands[n++] = std::move(c);
    };
    pushCand(norm);
    pushCand(withTex(norm));
    const std::string noRec = stripPrefixCI(norm, "records/");
    pushCand(noRec);
    pushCand(withTex(noRec));
    const std::string noItems = stripPrefixCI(noRec, "items/");
    pushCand(noItems);
    pushCand(withTex(noItems));
    pushCand(insertBitmaps(noItems));
    pushCand(withTex(insertBitmaps(noItems)));
    pushCand(insertBitmaps(noRec));
    pushCand(withTex(insertBitmaps(noRec)));

    // 逆序检索（DLC 优先），与 extract() 的覆盖优先级一致
    for (int i = 0; i < n; ++i) {
        for (auto it = g_archives.rbegin(); it != g_archives.rend(); ++it) {
            if ((*it)->byName.find(cands[i]) != (*it)->byName.end()) return cands[i];
        }
    }
    const std::string want = lowerAll(withTex(noItems));
    for (auto it = g_archives.rbegin(); it != g_archives.rend(); ++it) {
        for (const auto& nm : (*it)->names) {
            if (lowerAll(nm) == want) return nm;
        }
    }
    return std::string();
}

bool loadTex(const std::string& name, TexImage& img) {
    std::vector<uint8_t> raw;
    if (!extract(name, raw)) return false;
    return decodeTex(raw, img);
}

}  // namespace arc
}  // namespace gdia
