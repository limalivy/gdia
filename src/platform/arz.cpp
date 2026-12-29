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
#include <unordered_map>
#include <vector>

#include "core/item.h"
#include "core/text.h"
#include "platform/arc.h"
#include "platform/paths.h"
#include "platform/win_utf8.h"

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

std::string normalizeRecordPath(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        out.push_back(c);
    }
    return out;
}

struct Loc {
    int db = -1;
    Rec rec;
};

std::vector<std::unique_ptr<Db>> g_dbs;
std::unordered_map<std::string, Loc> g_records;
std::unordered_map<std::string, std::string> g_itemClasses;
std::unordered_map<std::string, std::string> g_itemClassifications;
std::string g_activeMod;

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

bool loadDb(const std::string& path, std::vector<std::unique_ptr<Db>>& dbs,
            std::unordered_map<std::string, Loc>& records) {
    const std::wstring wpath = platform::pathToWide(path);
    HANDLE f = wpath.empty()
                   ? INVALID_HANDLE_VALUE
                   : CreateFileW(wpath.c_str(), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;

    uint8_t head[24];
    if (!readAt(f, 0, head, sizeof(head))) {
        CloseHandle(f);
        return false;
    }
    uint16_t hdrUnknown = 0, hdrVersion = 0;
    memcpy(&hdrUnknown, head, 2);
    memcpy(&hdrVersion, head + 2, 2);
    const uint32_t recStart = rd32(head + 4);
    const uint32_t recSize = rd32(head + 8);
    const uint32_t recCount = rd32(head + 12);
    const uint32_t strStart = rd32(head + 16);
    const uint32_t strSize = rd32(head + 20);
    if (hdrUnknown != 2 || hdrVersion != 3 ||
        recCount == 0 || recCount > 2000000 ||
        recSize == 0 || recSize > 512u * 1024 * 1024 ||
        strSize == 0 || strSize > 256u * 1024 * 1024) {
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
        if (count > 2000000) return false;
        for (uint32_t i = 0; i < count; ++i) {
            if (off + 4 > blob.size()) return false;
            uint32_t len;
            memcpy(&len, blob.data() + off, 4);
            off += 4;
            if (off + len > blob.size()) return false;
            if (len > 10240) {
                db->strings.emplace_back();
            } else {
                db->strings.emplace_back((const char*)blob.data() + off, len);
            }
            off += len;
        }
    }

    // 记录表：按头部的 RecordTableStart / RecordTableSize 读取，不假设 strStart > recStart
    std::vector<uint8_t> table(recSize);
    if (!readAt(f, recStart, table.data(), table.size())) return false;

    const int dbIndex = (int)dbs.size();
    dbs.push_back(std::move(db));

    size_t p = 0;
    for (uint32_t i = 0; i < recCount; ++i) {
        if (p + 8 > table.size()) return false;
        const uint32_t strIdx = rd32(&table[p]);
        p += 4;
        const uint32_t typeLen = rd32(&table[p]);
        p += 4;
        if (p + typeLen + 20 > table.size()) return false;
        Loc loc;
        p += typeLen;
        Rec& r = loc.rec;
        r.offset = rd32(&table[p]);
        r.compSize = rd32(&table[p + 4]);
        r.uncompSize = rd32(&table[p + 8]);
        p += 20;
        const Db& d = *dbs[dbIndex];
        if (strIdx < d.strings.size() && !d.strings[strIdx].empty()) {
            loc.db = dbIndex;
            // 统一规范化路径（ASCII 小写 + '/'），避免 DLC/MOD 大小写或分隔符不同引起主键冲突
            records[normalizeRecordPath(d.strings[strIdx])] = std::move(loc);   // 后打开的（DLC/MOD）覆盖
        }
    }
    return true;
}

template <typename Load>
bool loadDirectory(const std::string& dir, Load load, bool requireAny = false) {
    std::vector<std::string> files;
    const std::wstring wpat = platform::pathToWide(dir + "\\*.arz");
    if (wpat.empty()) return false;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(wpat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        return !requireAny && (err == ERROR_PATH_NOT_FOUND || err == ERROR_FILE_NOT_FOUND);
    }
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string nm = platform::win_utf8::toUtf8(fd.cFileName);
        if (!nm.empty()) files.push_back(std::move(nm));
    } while (FindNextFileW(h, &fd));
    const DWORD err = GetLastError();
    FindClose(h);
    if (err != ERROR_NO_MORE_FILES) return false;
    if (files.empty()) return !requireAny;
    std::sort(files.begin(), files.end());
    for (const auto& name : files) {
        if (!load(dir + "\\" + name)) return false;
    }
    return true;
}

}  // namespace

bool isOpen() { return !g_dbs.empty(); }
size_t recordCount() { return g_records.size(); }
const std::string& activeMod() { return g_activeMod; }

void close() {
    g_textStyles = {};
    g_textStylesLoaded = false;
    g_itemClasses.clear();
    g_itemClassifications.clear();
    g_activeMod.clear();
    g_dbs.clear();
    g_records.clear();
}

bool openAll(const std::string& gameDir, const std::string& modName) {
    // 生存模式/试炼场（survivalmode）已在下方垫底加载，严禁在 mods\ 顶层二次加载倒压资料片。
    const std::string normMod = normalizeModName(modName);
    // 先在局部集合完成全部包验证，坏包不能暴露半张记录表或伪造活跃 Mod。
    decltype(g_dbs) dbs;
    decltype(g_records) records;
    const auto load = [&](const auto& path) { return loadDb(path, dbs, records); };
    for (const auto& dir : platform::survivalDirs(gameDir))
        if (!loadDirectory(gameDir + "\\" + dir + "\\database", load)) return false;
    if (!load(gameDir + "\\database\\database.arz")) return false;
    for (const auto& dir : platform::expansionDirs(gameDir))
        if (!loadDirectory(gameDir + "\\" + dir + "\\database", load)) return false;
    if (!normMod.empty() && (!platform::win_utf8::isSafePathSegment(normMod) ||
        !loadDirectory(gameDir + "\\mods\\" + normMod + "\\database", load, true))) return false;
    close();
    g_dbs.swap(dbs);
    g_records.swap(records);
    g_activeMod = normMod;
    return true;
}

namespace {

template <typename Visit>
bool visitFields(const Db& db, const Rec& r, std::vector<uint8_t>& packedBuf, std::vector<uint8_t>& data, Visit visit) {
    if (r.compSize == 0 || r.compSize > 4u * 1024 * 1024 || r.uncompSize == 0 ||
        r.uncompSize > 4u * 1024 * 1024)
        return false;

    // 统一走 ReadFile 读入复用缓冲，规避 MapViewOfFile 缺 SEH 保护导致 EXCEPTION_IN_PAGE_ERROR 崩溃
    const auto offset = static_cast<uint64_t>(r.offset) + 24;
    packedBuf.resize(r.compSize);
    if (!readAt(db.f, offset, packedBuf.data(), packedBuf.size())) return false;
    if (!arc::lz4Decompress(packedBuf.data(), r.compSize, data, r.uncompSize)) return false;

    size_t off = 0;
    while (off + 8 <= data.size()) {
        const uint32_t header = rd32(data.data() + off);
        const uint16_t type = static_cast<uint16_t>(header);
        const uint16_t numEntries = static_cast<uint16_t>(header >> 16);
        const uint32_t nameIdx = rd32(data.data() + off + 4);
        const size_t vals = off + 8;
        if (vals + (size_t)numEntries * 4 > data.size()) break;
        if (numEntries > 0 && nameIdx < db.strings.size() &&
            visit(db, db.strings[nameIdx], type, data.data() + vals)) return true;
        off = vals + (size_t)numEntries * 4;
    }
    return true;
}

template <typename Visit>
void visitRecordFields(const std::string& path, Visit visit) {
    const auto it = g_records.find(normalizeRecordPath(path));
    if (it == g_records.end()) return;
    std::vector<uint8_t> packedBuf;
    std::vector<uint8_t> data;
    visitFields(*g_dbs[it->second.db], it->second.rec, packedBuf, data, visit);
}

bool boolFlagOf(const std::string& recordPath, const char* fieldName) {
    bool flag = false;
    visitRecordFields(recordPath, [&](const Db&, std::string_view name, uint16_t type, const uint8_t* value) {
        if (name != fieldName) return false;
        if (type == 0) {
            flag = rd32(value) != 0;
            return true;
        }
        if (type == 1) {
            float fv = 0.0f;
            memcpy(&fv, value, sizeof(fv));
            flag = fv != 0.0f;
            return true;
        }
        return false;
    });
    return flag;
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

std::string_view classOf(const std::string& recordPath) {
    if (!isOpen()) return {};
    const std::string norm = normalizeRecordPath(recordPath);
    const auto cached = g_itemClasses.find(norm);
    if (cached != g_itemClasses.end()) return cached->second;
    return g_itemClasses.emplace(norm, stringFieldOf(norm, "Class")).first->second;
}

std::string_view classificationOf(const std::string& recordPath) {
    if (!isOpen()) return {};
    const std::string norm = normalizeRecordPath(recordPath);
    const auto cached = g_itemClassifications.find(norm);
    if (cached != g_itemClassifications.end()) return cached->second;
    return g_itemClassifications.emplace(norm, stringFieldOf(norm, "itemClassification")).first->second;
}

bool isEquipmentClass(std::string_view cls) {
    if (cls.empty()) return false;
    auto starts = [&](std::string_view pfx) {
        return cls.size() >= pfx.size() && cls.compare(0, pfx.size(), pfx) == 0;
    };
    return starts("ArmorProtective_") || starts("ArmorJewelry_") ||
           starts("WeaponMelee_") || starts("WeaponHunting_") ||
           starts("WeaponArmor_") || cls == "ItemArtifact";
}

bool isSoulboundInDbr(const std::string& recordPath) {
    return isOpen() && !recordPath.empty() && boolFlagOf(recordPath, "soulbound");
}

bool findSelfTestSamples(SelfTestSamples& out) {
    out = {};
    if (!isOpen()) return false;

    auto startsWith = [](const std::string& s, const char* pfx) {
        const size_t n = std::strlen(pfx);
        return s.size() >= n && s.compare(0, n, pfx) == 0;
    };

    // 1) 基础样本：优先使用原版出生盐袋，不存在时从 ARZ 中挑一件非绑定可装备项
    const std::string kSaltBag = "records/items/gearaccessories/necklaces/a00_necklace.dbr";
    if (g_records.find(kSaltBag) != g_records.end() &&
        isEquipmentClass(classOf(kSaltBag)) && !isSoulboundInDbr(kSaltBag)) {
        out.baseItem = kSaltBag;
    } else {
        size_t checked = 0;
        for (const auto& kv : g_records) {
            if (!startsWith(kv.first, "records/items/gear")) continue;
            if (++checked > 256) break;
            if (isEquipmentClass(classOf(kv.first)) && !isSoulboundInDbr(kv.first)) {
                out.baseItem = kv.first;
                break;
            }
        }
    }
    if (out.baseItem.empty()) return false;

    // 2) 可选前缀样本：用于语义验证 prefixRecord 偏移 (+0x28)
    auto isUsablePrefix = [](const std::string& recPath) {
        if (recPath.find("blank") != std::string::npos) return false;
        if (classOf(recPath) != "LootRandomizer") return false;
        return !stringFieldOf(recPath, "lootRandomizerName").empty();
    };
    const std::string kDefaultPrefix = "records/items/lootaffixes/prefix/aa002a_exp_01.dbr";
    if (g_records.find(kDefaultPrefix) != g_records.end() && isUsablePrefix(kDefaultPrefix)) {
        out.prefixRecord = kDefaultPrefix;
    } else {
        size_t checked = 0;
        for (const auto& kv : g_records) {
            if (!startsWith(kv.first, "records/items/lootaffixes/prefix/")) continue;
            if (++checked > 64) break;
            if (isUsablePrefix(kv.first)) {
                out.prefixRecord = kv.first;
                break;
            }
        }
    }

    // 3) 可选附魔样本：仅当基础样本为项链时匹配适用项链的灵魂绑定附魔，保证零部位误报
    if (classOf(out.baseItem) == "ArmorJewelry_Amulet") {
        auto isUsableAmuletEnchant = [](const std::string& recPath) {
            return classOf(recPath) == "ItemEnchantment" &&
                   boolFlagOf(recPath, "amulet") &&
                   isSoulboundInDbr(recPath);
        };
        const std::string kDefaultEnchant = "records/items/enchants/a09a_enchant.dbr";
        if (g_records.find(kDefaultEnchant) != g_records.end() && isUsableAmuletEnchant(kDefaultEnchant)) {
            out.amuletEnchant = kDefaultEnchant;
        } else {
            size_t checked = 0;
            for (const auto& kv : g_records) {
                if (!startsWith(kv.first, "records/items/enchants/")) continue;
                if (++checked > 64) break;
                if (isUsableAmuletEnchant(kv.first)) {
                    out.amuletEnchant = kv.first;
                    break;
                }
            }
        }
    }
    return true;
}

const text::Color* textStyleColor(uint32_t cls) {
    if (!isOpen()) return nullptr;
    if (!g_textStylesLoaded) loadTextStyles();
    if (cls < g_textStyles.size() && g_textStyles[cls]) return &*g_textStyles[cls];
    return g_textStyles[0] ? &*g_textStyles[0] : nullptr;
}

std::string bitmapOf(const std::string& recordPath) {
    std::string s = stringFieldOf(recordPath, "bitmap");
    if (!s.empty()) return s;
    return stringFieldOf(recordPath, "artifactBitmap");
}

std::string relicBitmapOf(const std::string& recordPath) {
    std::string s = stringFieldOf(recordPath, "relicBitmap");
    if (!s.empty()) return s;
    return stringFieldOf(recordPath, "shardBitmap");
}

}  // namespace arz
}  // namespace gdia
