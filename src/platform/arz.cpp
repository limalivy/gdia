// database.arz 解析：ARZ v3 头(24B) + 记录表 + 字符串表，每条记录体是 LZ4 压缩的
// 「字段组」流：{short type, short numEntries, u32 字段名在字符串表的索引, values[numEntries]}
// type 1 = float，type 2 = 字符串索引，其它 = int。物品贴图名就是 type 2 的 bitmap 字段。
#include "platform/arz.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include "platform/arc.h"
#include "platform/paths.h"

namespace gdia {
namespace arz {

namespace {

struct Rec {
    uint32_t offset = 0;
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
};

struct Db {
    HANDLE f = INVALID_HANDLE_VALUE;
    std::vector<std::string> strings;
    ~Db() {
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    }
};

struct Loc {
    int db = -1;
    Rec rec;
};

std::vector<std::unique_ptr<Db>> g_dbs;
std::unordered_map<std::string, Loc> g_records;
std::unordered_map<std::string, std::string> g_itemClasses;

uint32_t rd32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

bool readAt(HANDLE f, uint64_t off, void* dst, size_t n) {
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)off;
    if (!SetFilePointerEx(f, li, nullptr, FILE_BEGIN)) return false;
    DWORD got = 0;
    return ReadFile(f, dst, (DWORD)n, &got, nullptr) && got == n;
}

bool loadDb(const std::string& path) {
    HANDLE f = CreateFileA(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;

    uint8_t head[24];
    if (!readAt(f, 0, head, sizeof(head))) {
        CloseHandle(f);
        return false;
    }
    const uint32_t recStart = rd32(head + 4);
    const uint32_t recSize = rd32(head + 8);
    const uint32_t recCount = rd32(head + 12);
    const uint32_t strStart = rd32(head + 16);
    const uint32_t strSize = rd32(head + 20);
    (void)recSize;
    if (recCount == 0 || recCount > 2000000 || strSize == 0 || strSize > 256u * 1024 * 1024) {
        CloseHandle(f);
        return false;
    }

    auto db = std::make_unique<Db>();
    db->f = f;

    std::vector<uint8_t> blob(strSize);
    if (!readAt(f, strStart, blob.data(), blob.size())) return false;
    db->strings.reserve(200000);
    size_t off = 0;
    while (off + 4 <= blob.size()) {
        uint32_t count;
        memcpy(&count, blob.data() + off, 4);
        off += 4;
        if (count > 1000000) break;
        for (uint32_t i = 0; i < count && off + 4 <= blob.size(); ++i) {
            uint32_t len;
            memcpy(&len, blob.data() + off, 4);
            off += 4;
            if (off + len > blob.size() || len > 4096) {
                off = blob.size();
                break;
            }
            db->strings.emplace_back((const char*)blob.data() + off, len);
            off += len;
        }
    }

    // 记录表：串行读，游标按「u32 名字索引 + 变长类型串 + u32 offset/size + u32 unsize + 8 字节保留」
    std::vector<uint8_t> table;
    const size_t tableBytes = (size_t)strStart - recStart;
    if (tableBytes == 0 || tableBytes > 512u * 1024 * 1024) return false;
    table.resize(tableBytes);
    if (!readAt(f, recStart, table.data(), table.size())) return false;

    const int dbIndex = (int)g_dbs.size();
    g_dbs.push_back(std::move(db));

    size_t p = 0;
    for (uint32_t i = 0; i < recCount; ++i) {
        if (p + 8 > table.size()) break;
        const uint32_t strIdx = rd32(&table[p]);
        p += 4;
        const uint32_t typeLen = rd32(&table[p]);
        p += 4;
        if (typeLen > 4096 || p + typeLen + 20 > table.size()) break;
        p += typeLen;
        Rec r;
        r.offset = rd32(&table[p]);
        r.compSize = rd32(&table[p + 4]);
        r.uncompSize = rd32(&table[p + 8]);
        p += 20;
        const Db& d = *g_dbs[dbIndex];
        if (strIdx < d.strings.size()) {
            Loc loc;
            loc.db = dbIndex;
            loc.rec = r;
            g_records[d.strings[strIdx]] = loc;   // 后打开的（DLC）覆盖
        }
    }
    return true;
}

}  // namespace

bool isOpen() { return !g_dbs.empty(); }
size_t recordCount() { return g_records.size(); }

void close() {
    g_itemClasses.clear();
    g_dbs.clear();
    g_records.clear();
}

bool openAll(const std::string& gameDir) {
    close();
    loadDb(gameDir + "\\database\\database.arz");
    // 资料片目录动态扫描（gdx<数字>，按编号升序）；每目录的 *.arz 都加载，文件名不写死
    for (const auto& dir : platform::expansionDirs()) {
        const std::string dbDir = gameDir + "\\" + dir + "\\database";
        std::vector<std::string> files;
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((dbDir + "\\*.arz").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            files.push_back(fd.cFileName);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
        // FindFirstFile 顺序不保证，排序让覆盖顺序稳定
        std::sort(files.begin(), files.end());
        for (const auto& name : files) loadDb(dbDir + "\\" + name);
    }
    return !g_dbs.empty();
}

namespace {

// 读一条记录，返回指定字段的第一个字符串值（type 2）
std::string stringFieldOf(const std::string& recordPath, const char* field) {
    auto it = g_records.find(recordPath);
    if (it == g_records.end()) return std::string();
    const Db& db = *g_dbs[it->second.db];
    const Rec& r = it->second.rec;
    if (r.compSize == 0 || r.compSize > 4u * 1024 * 1024 || r.uncompSize == 0 ||
        r.uncompSize > 4u * 1024 * 1024)
        return std::string();

    std::vector<uint8_t> comp(r.compSize);
    if (!readAt(db.f, (uint64_t)r.offset + 24, comp.data(), comp.size())) return std::string();
    std::vector<uint8_t> data;
    if (!arc::lz4Decompress(comp.data(), comp.size(), data, r.uncompSize)) return std::string();

    size_t off = 0;
    while (off + 8 <= data.size()) {
        const uint16_t type = *(uint16_t*)(data.data() + off);
        const uint16_t numEntries = *(uint16_t*)(data.data() + off + 2);
        const uint32_t nameIdx = rd32(data.data() + off + 4);
        const size_t vals = off + 8;
        if (vals + (size_t)numEntries * 4 > data.size()) break;
        if (nameIdx < db.strings.size() && db.strings[nameIdx] == field && type == 2 &&
            numEntries > 0) {
            const uint32_t strIdx = rd32(data.data() + vals);
            if (strIdx < db.strings.size()) return db.strings[strIdx];
        }
        off = vals + (size_t)numEntries * 4;
    }
    return std::string();
}

}  // namespace

std::string_view classOf(const std::string& recordPath) {
    if (!isOpen()) return {};
    const auto cached = g_itemClasses.find(recordPath);
    if (cached != g_itemClasses.end()) return cached->second;
    return g_itemClasses.emplace(recordPath, stringFieldOf(recordPath, "Class")).first->second;
}

std::string bitmapOf(const std::string& recordPath) { return stringFieldOf(recordPath, "bitmap"); }

std::string relicBitmapOf(const std::string& recordPath) {
    std::string s = stringFieldOf(recordPath, "relicBitmap");
    if (!s.empty()) return s;
    return stringFieldOf(recordPath, "shardBitmap");
}

}  // namespace arz
}  // namespace gdia
