// .arc 资源包 + .tex 贴图解析（移植自 iagd 的 Parser/Arc，用 C++ 重写）
// 支持多包：base resources + 资料片 gdx<数字>\resources（DLC 会覆盖基础包的同名文件）
#include "platform/arc.h"

#include <cstdio>
#include <share.h>
#include <cstring>
#include <memory>
#include <unordered_map>

#include "platform/paths.h"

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

uint32_t rd32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

std::unique_ptr<Archive> readArchive(const std::string& path, const char* resourcePrefix) {
    FILE* f = _fsopen(path.c_str(), "rb", _SH_DENYNO);   // 允许游戏同时占用
    if (!f) return {};
    uint8_t head[28];
    if (fread(head, 1, 28, f) != 28) {
        fclose(f);
        return {};
    }
    const uint32_t version = rd32(head + 4);
    const uint32_t numFiles = rd32(head + 8);
    const uint32_t recNum = rd32(head + 12);
    const uint32_t recSize = rd32(head + 16);
    const uint32_t strSize = rd32(head + 20);
    const uint32_t recOffset = rd32(head + 24);
    if (version != 3 || numFiles == 0 || numFiles > 200000 || strSize > 64u * 1024 * 1024 ||
        recNum > 4000000) {
        fclose(f);
        return {};
    }

    auto a = std::make_unique<Archive>();
    a->f = f;
    a->path = path;

    a->parts.resize(recNum);
    fseek(f, (long)recOffset, SEEK_SET);
    for (uint32_t i = 0; i < recNum; ++i) {
        uint8_t buf[12];
        if (fread(buf, 1, 12, f) != 12) return {};
        a->parts[i] = {rd32(buf), rd32(buf + 4), rd32(buf + 8)};
    }

    std::vector<uint8_t> blob(strSize);
    fseek(f, (long)(recOffset + recSize), SEEK_SET);
    if (strSize && fread(blob.data(), 1, strSize, f) != strSize) return {};
    a->names.reserve(numFiles);
    size_t off = 0;
    for (uint32_t i = 0; i < numFiles && off < blob.size(); ++i) {
        size_t end = off;
        while (end < blob.size() && blob[end] != 0) ++end;
        std::string name(resourcePrefix);
        name.append((const char*)blob.data() + off, end - off);
        a->names.push_back(std::move(name));
        off = end + 1;
    }

    a->tocs.resize(numFiles);
    fseek(f, (long)(recOffset + recSize + strSize), SEEK_SET);
    for (uint32_t i = 0; i < numFiles; ++i) {
        uint8_t buf[44];
        if (fread(buf, 1, 44, f) != 44) {
            a->tocs.resize(i);
            break;
        }
        Toc t;
        t.offset = rd32(buf + 4);
        t.lenComp = rd32(buf + 8);
        t.lenDecomp = rd32(buf + 12);
        t.numParts = rd32(buf + 28);
        t.index = rd32(buf + 32);
        a->tocs[i] = t;
    }
    for (size_t i = 0; i < a->names.size() && i < a->tocs.size(); ++i) a->byName[a->names[i]] = i;

    return a;
}

std::string stripPrefix(std::string s, const char* pfx) {
    const size_t n = strlen(pfx);
    if (s.size() > n && s.compare(0, n, pfx) == 0) s = s.substr(n);
    return s;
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

size_t entryCount() {
    size_t n = 0;
    for (const auto& a : g_archives) n += a->names.size();
    return n;
}

void close() { g_archives.clear(); }

bool openAll(const std::string& gameDir) {
    close();
    const auto loadResources = [](const std::string& dir) {
        if (auto archive = readArchive(dir + "\\resources\\Items.arc", ""))
            g_archives.push_back(std::move(archive));
        // 包内路径从 buildings/ 等目录起算，游戏里的贴图名带有 level art/ 前缀。
        if (auto archive = readArchive(dir + "\\resources\\Level Art.arc", "level art/"))
            g_archives.push_back(std::move(archive));
    };
    loadResources(gameDir);
    // 资料片目录动态扫描（gdx<数字>，按编号升序），新资料片不用改代码
    for (const auto& dir : platform::expansionDirs())
        loadResources(gameDir + "\\" + dir);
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
    if (t.lenDecomp == 0 || t.lenDecomp > limit ||
        t.index > a.parts.size() || t.numParts > a.parts.size() - t.index) return false;
    std::vector<uint8_t> raw;
    out.clear();
    out.reserve(t.lenDecomp);
    if (!t.numParts) {
        if (t.lenComp != t.lenDecomp || fseek(a.f, (long)t.offset, SEEK_SET)) return false;
        out.resize(t.lenDecomp);
        return fread(out.data(), 1, out.size(), a.f) == out.size();
    }
    for (uint32_t p = t.index; p < t.index + t.numParts; ++p) {
        const Part& part = a.parts[p];
        if (part.lenComp > limit || part.lenDecomp > limit ||
            part.lenDecomp > limit - out.size() || fseek(a.f, (long)part.offset, SEEK_SET)) return false;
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
    bool read = false;
    for (size_t i = 0; i < archive->names.size() && i < archive->tocs.size(); ++i) {
        const auto& name = archive->names[i];
        if (name.size() < 4 || lowerAll(name.substr(name.size() - 4)) != ".txt") continue;
        if (!readEntry(*archive, archive->tocs[i], bytes)) continue;
        visit(name, {reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        read = true;
    }
    return read;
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
        img.dxgiFormat = 87;   // B8G8R8A8_UNORM
        img.rowPitch = width * 4;
        const size_t need = (size_t)img.rowPitch * height;
        if (avail < need) return false;
        img.pixels.assign(pixels, pixels + need);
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
    std::string cands[12];
    int n = 0;
    cands[n++] = raw;
    cands[n++] = raw + ".tex";
    const std::string noRec = stripPrefix(raw, "records/");
    cands[n++] = noRec;
    cands[n++] = noRec + ".tex";
    const std::string noItems = stripPrefix(noRec, "items/");
    cands[n++] = noItems;
    cands[n++] = noItems + ".tex";
    cands[n++] = insertBitmaps(noItems);
    cands[n++] = insertBitmaps(noItems) + ".tex";
    cands[n++] = insertBitmaps(noRec);
    cands[n++] = insertBitmaps(noRec) + ".tex";

    for (int i = 0; i < n; ++i) {
        for (const auto& a : g_archives)
            if (a->byName.find(cands[i]) != a->byName.end()) return cands[i];
    }
    const std::string want = lowerAll(noItems + ".tex");
    for (const auto& a : g_archives)
        for (const auto& nm : a->names)
            if (lowerAll(nm) == want) return nm;
    return std::string();
}

bool loadTex(const std::string& name, TexImage& img) {
    std::vector<uint8_t> raw;
    if (!extract(name, raw)) return false;
    return decodeTex(raw, img);
}

}  // namespace arc
}  // namespace gdia
