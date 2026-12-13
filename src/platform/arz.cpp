// database.arz 解析：ARZ v3 头(24B) + 记录表 + 字符串表，每条记录体是 LZ4 压缩的
// 「字段组」流：{short type, short numEntries, u32 字段名在字符串表的索引, values[numEntries]}
// type 1 = float，type 2 = 字符串索引，其它 = int。物品贴图名就是 type 2 的 bitmap 字段。
#include "platform/arz.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "core/text.h"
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
    const uint8_t* view = nullptr;
    uint64_t viewSize = 0;
    ~Db() {
        if (view) UnmapViewOfFile(view);
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    }
};

struct Loc {
    int db = -1;
    Rec rec;
};

struct TypedLoc : Loc {
    std::string type;
};

std::vector<std::unique_ptr<Db>> g_dbs;
std::unordered_map<std::string, Loc> g_records;
std::unordered_map<std::string, std::string> g_itemClasses;

// 1.3.1.2 的 GameEngine::GetGameTextStyleName 所用的 gameengine.dbr 字段顺序。
constexpr std::string_view kTextStyleFields[] = {
    "Default", "DefaultShort", "ItemBanner", "ItemNameCommon", "ItemNameMagical",   // 0–4
    "ItemNameRare", "ItemNameEpic", "ItemNameLegendary", "ItemNameBroken", "ItemNamePotion",
    "ItemNameRelic", "ItemNameEnchantment", "ItemNameQuest", "ItemNameArtifactFormula", "ItemNameArtifact",
    "ItemNameScroll", "ItemNameLore", "ItemDescription", "ItemBaseStats", "ItemBonuses",
    "ItemRequirements", "ItemSetName", "ItemSetDescription", "ItemSetComponentNotAvailable", "ItemSetComponentAvailable",
    "ItemSetComponentTitle", "ItemSetBonuses", "ItemSetBonusesSkill", "ItemSetBonusesNotAvailable", "ItemRelicName",
    "ItemRelicNameDisabled", "ItemRelicNumber", "ItemRelicDescription", "ItemRelicBonus", "ItemRelicCompleteTitle",
    "ItemDirections", "ItemSkillHeading", "ItemSkillName", "ItemSkillNameSet", "ItemSkillDescription",
    "ItemSkillDescriptionSet", "ItemSkillStats", "ItemPetSkillStats", "ItemEnchantmentName", "ItemEnchantmentStats",
    "ItemEnchantmentStatsNotAvailable", "SkillName", "SkillDescription", "SkillLevelTitles", "SkillStatsCurrent",
    "SkillStatsNext", "SkillRequirements", "SkillRequirementsNotMet", "PetSkillNameCurrent", "PetSkillNameNext",
    "PetSkillStatsCurrent", "PetSkillStatsNext", "ArtifactFormulaTitle", "ArtifactFormulaDescription", "ArtifactFormulaReagents",
    "ArtifactFormulaReagentAvailable", "ArtifactFormulaReagentNotAvailable", "ArtifactFormulaCostAvailable", "ArtifactFormulaCostNotAvailable", "ArtifactTitle",
    "ArtifactDescription", "ArtifactClass", "ArtifactBonusTitle", "ArtifactBonus", "ArtifactCraft",
    "PetBonusTitle", "PetBonus", "PetBonusNextTitle", "PetBonusNext", "EffectHeading",
    "EffectName", "EffectDescription", "EffectStatsCurrent", "EffectStatsNext", "Debug",
    "GrayStats1", "GrayStats2", "GrayStats3", "GrayStats4", "ItemUpgrade",   // 80–84
};

std::array<std::optional<text::Color>, std::size(kTextStyleFields)> g_textStyles;
bool g_textStylesLoaded = false;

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

void mapRecordData(Db& db) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(db.f, &size) || size.QuadPart <= 0) return;
    HANDLE map = CreateFileMappingW(db.f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!map) return;
    db.view = static_cast<const uint8_t*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0));
    CloseHandle(map);
    if (db.view) db.viewSize = static_cast<uint64_t>(size.QuadPart);
}

template <typename Location>
bool loadDb(const std::string& path, std::vector<std::unique_ptr<Db>>& dbs,
            std::unordered_map<std::string, Location>& records) {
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

    const int dbIndex = (int)dbs.size();
    dbs.push_back(std::move(db));

    size_t p = 0;
    for (uint32_t i = 0; i < recCount; ++i) {
        if (p + 8 > table.size()) break;
        const uint32_t strIdx = rd32(&table[p]);
        p += 4;
        const uint32_t typeLen = rd32(&table[p]);
        p += 4;
        if (typeLen > 4096 || p + typeLen + 20 > table.size()) break;
        Location loc;
        if constexpr (std::is_same_v<Location, TypedLoc>) {
            loc.type.assign(reinterpret_cast<const char*>(&table[p]), typeLen);
            while (!loc.type.empty() && !loc.type.back()) loc.type.pop_back();
        }
        p += typeLen;
        Rec& r = loc.rec;
        r.offset = rd32(&table[p]);
        r.compSize = rd32(&table[p + 4]);
        r.uncompSize = rd32(&table[p + 8]);
        p += 20;
        const Db& d = *dbs[dbIndex];
        if (strIdx < d.strings.size()) {
            loc.db = dbIndex;
            records[d.strings[strIdx]] = std::move(loc);   // 后打开的（DLC）覆盖
        }
    }
    return true;
}

template <typename Load>
void loadDirectory(const std::string& dir, Load load) {
    std::vector<std::string> files;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((dir + "\\*.arz").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) files.push_back(fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    std::sort(files.begin(), files.end());
    for (const auto& name : files) load(dir + "\\" + name);
}

}  // namespace

bool isOpen() { return !g_dbs.empty(); }
size_t recordCount() { return g_records.size(); }

void close() {
    g_textStyles = {};
    g_textStylesLoaded = false;
    g_itemClasses.clear();
    g_dbs.clear();
    g_records.clear();
}

bool openAll(const std::string& gameDir) {
    close();
    loadDb(gameDir + "\\database\\database.arz", g_dbs, g_records);
    for (const auto& dir : platform::expansionDirs(gameDir))
        loadDirectory(gameDir + "\\" + dir + "\\database",
                      [](const auto& path) { loadDb(path, g_dbs, g_records); });
    return !g_dbs.empty();
}

namespace {

template <typename Visit>
void visitFields(const Db& db, const Rec& r, std::vector<uint8_t>& data, Visit visit) {
    if (r.compSize == 0 || r.compSize > 4u * 1024 * 1024 || r.uncompSize == 0 ||
        r.uncompSize > 4u * 1024 * 1024)
        return;

    const auto offset = static_cast<uint64_t>(r.offset) + 24;
    std::vector<uint8_t> copy;
    const uint8_t* packed;
    if (db.view) {
        if (offset + r.compSize > db.viewSize) return;
        packed = db.view + offset;
    } else {
        copy.resize(r.compSize);
        if (!readAt(db.f, offset, copy.data(), copy.size())) return;
        packed = copy.data();
    }
    if (!arc::lz4Decompress(packed, r.compSize, data, r.uncompSize)) return;

    size_t off = 0;
    while (off + 8 <= data.size()) {
        const uint32_t header = rd32(data.data() + off);
        const uint16_t type = static_cast<uint16_t>(header);
        const uint16_t numEntries = static_cast<uint16_t>(header >> 16);
        const uint32_t nameIdx = rd32(data.data() + off + 4);
        const size_t vals = off + 8;
        if (vals + (size_t)numEntries * 4 > data.size()) break;
        if (numEntries > 0 && nameIdx < db.strings.size() &&
            visit(db, db.strings[nameIdx], type, data.data() + vals, numEntries)) return;
        off = vals + (size_t)numEntries * 4;
    }
}

template <typename Visit>
void visitRecordFields(const std::string& path, Visit visit) {
    const auto it = g_records.find(path);
    if (it == g_records.end()) return;
    std::vector<uint8_t> data;
    visitFields(*g_dbs[it->second.db], it->second.rec, data,
                [&](const Db& db, auto name, auto type, auto* values, unsigned) {
                    return visit(db, name, type, values);
                });
}

std::string stringFieldOf(const std::string& recordPath, const char* field) {
    std::string result;
    visitRecordFields(recordPath, [&](const Db& db, std::string_view name, uint16_t type, const uint8_t* value) {
        if (type != 2 || name != field) return false;
        const uint32_t index = rd32(value);
        if (index >= db.strings.size()) return false;
        result = db.strings[index];
        return true;
    });
    return result;
}

std::optional<text::Color> fontColorOf(const std::string& recordPath) {
    constexpr std::string_view fields[] = {"fontColor0.R", "fontColor0.G", "fontColor0.B", "fontColor0.A"};
    text::Color color{};
    float* const channels[] = {&color.r, &color.g, &color.b, &color.a};
    unsigned found = 0;
    visitRecordFields(recordPath, [&](const Db&, std::string_view name, uint16_t type, const uint8_t* data) {
        if (type != 1) return false;
        const auto* field = std::find(std::begin(fields), std::end(fields), name);
        if (field == std::end(fields)) return false;
        float value;
        memcpy(&value, data, sizeof(value));
        if (!std::isfinite(value) || value < 0.0f || value > 1.0f) return false;
        const size_t index = field - std::begin(fields);
        *channels[index] = value;
        found |= 1u << index;
        return found == 0xf;
    });
    return (found & 0x7) == 0x7 ? std::optional<text::Color>(color) : std::nullopt;
}

void loadTextStyles() {
    g_textStylesLoaded = true;
    // 取游戏实际配置的样式记录，沿用现有 ARZ 的资料片覆盖顺序。
    visitRecordFields("records/game/gameengine.dbr", [](const Db& db, std::string_view name, uint16_t type, const uint8_t* value) {
        if (type != 2) return false;
        const auto* field = std::find(std::begin(kTextStyleFields), std::end(kTextStyleFields), name);
        const uint32_t index = rd32(value);
        if (field != std::end(kTextStyleFields) && index < db.strings.size())
            g_textStyles[field - std::begin(kTextStyleFields)] = fontColorOf(db.strings[index]);
        return false;
    });
}

}  // namespace

bool scan(const std::string& root, const std::vector<std::string>& overlays, const RecordVisitor& visit) {
    std::vector<std::unique_ptr<Db>> dbs;
    std::unordered_map<std::string, TypedLoc> records;
    const auto load = [&](const auto& path) { return loadDb(path, dbs, records); };
    if (!load(root + "\\database\\database.arz")) return false;
    for (const auto& dir : platform::expansionDirs(root)) loadDirectory(root + "\\" + dir + "\\database", load);
    for (const auto& dir : overlays) loadDirectory(root + "\\" + dir + "\\database", load);

    for (auto& db : dbs) mapRecordData(*db);
    std::vector<uint8_t> data;
    for (const auto& [path, loc] : records) {
        const auto& db = *dbs[loc.db];
        visit(path, loc.type, [&](const FieldVisitor& field) {
            visitFields(db, loc.rec, data, [&](const Db&, auto name, auto type, const uint8_t* values, unsigned count) {
                for (unsigned i = 0; i < count; ++i) {
                    const uint32_t raw = rd32(values + i * 4);
                    if (type == 2) {
                        if (raw < db.strings.size()) field(name, db.strings[raw], 0, true, i);
                    } else if (type == 1) {
                        float value;
                        memcpy(&value, &raw, sizeof(value));
                        if (std::isfinite(value)) field(name, {}, value, false, i);
                    } else {
                        field(name, {}, static_cast<int32_t>(raw), false, i);
                    }
                }
                return false;
            });
        });
    }
    return true;
}

std::string_view classOf(const std::string& recordPath) {
    if (!isOpen()) return {};
    const auto cached = g_itemClasses.find(recordPath);
    if (cached != g_itemClasses.end()) return cached->second;
    return g_itemClasses.emplace(recordPath, stringFieldOf(recordPath, "Class")).first->second;
}

const text::Color* textStyleColor(uint32_t cls) {
    if (!isOpen()) return nullptr;
    if (!g_textStylesLoaded) loadTextStyles();
    if (cls < g_textStyles.size() && g_textStyles[cls]) return &*g_textStyles[cls];
    return g_textStyles[0] ? &*g_textStyles[0] : nullptr;
}

std::string bitmapOf(const std::string& recordPath) { return stringFieldOf(recordPath, "bitmap"); }

std::string relicBitmapOf(const std::string& recordPath) {
    std::string s = stringFieldOf(recordPath, "relicBitmap");
    if (!s.empty()) return s;
    return stringFieldOf(recordPath, "shardBitmap");
}

}  // namespace arz
}  // namespace gdia
