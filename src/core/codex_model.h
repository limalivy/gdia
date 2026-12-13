#pragma once

#include <array>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/item.h"

namespace gdia::codex {

enum class Kind { Base, Prefix, Suffix, UniquePrefix, UniqueSuffix, Ascended, Craft, Relic, Component };
enum Flag { Monster = 1, Awakened = 2, Unreferenced = 4, Shield = 8 };
enum class Carrier { General, Shield, Relic, Count };
enum class Slot { Prefix, RarePrefix, Suffix, RareSuffix, Relic, Ascended };

struct Interval {
    double low = 0;
    double high = 0;
};

struct Property {
    std::string key, label, value;
    Interval range;
    bool numeric = false;
    size_t valueIndex = 0, valueCount = 1;
};

struct Entry {
    Kind kind = Kind::Base;
    std::string path, family, name, slot, icon, style, description, set, dropInfo;
    int level = 0, itemLevel = 0, grade = 0, flags = 0;
    double jitter = 0, scale = 0;
    int skillLevel = 1;
    std::vector<Property> properties;
};

struct Band {
    int low = 0, high = 0; // 上限为 0 表示未限定
    double weight = 0;
};

struct Pool {
    std::string base, table, source;
    Slot slot = Slot::Prefix;
    Band band;
};

struct Member {
    std::string table, affix;
    Band band;
};

struct Source {
    std::string target, record, label;
    bool monster = false;
    bool table = false;
};

struct PoolScope {
    std::string table, source, slot, label;
};

using Tags = std::unordered_map<std::string, std::string>;

struct Catalog {
    std::vector<Entry> entries;
    std::vector<Pool> pools;
    std::vector<Member> members;
    std::vector<Source> sources;
    std::unordered_map<std::string, std::string> sourceNames;
    std::vector<PoolScope> scopes;
    std::unordered_map<std::string, std::vector<Property>> sets;
    std::array<std::string, static_cast<size_t>(Carrier::Count)> carriers;
};

struct Fields {
    std::unordered_map<std::string, std::vector<std::string>> strings;
    std::unordered_map<std::string, std::vector<double>> numbers;
    std::string_view str(const std::string& key, size_t i = 0) const;
    double num(const std::string& key, double fallback = 0, size_t i = 0) const;
};

std::string canonical(std::string_view value);
std::string cleanName(std::string_view value);
void addTags(Tags& tags, std::string_view buffer);
std::string translate(const Tags& tags, std::string_view key);
const char* kindLabel(Kind kind, int grade = 0);
const char* slotLabel(Slot slot);
bool wantsRecord(std::string_view path, std::string_view cls);
Interval rollRange(double value, double jitter, double scale, bool integral);
bool isPreviewProperty(const TextLine& line);
std::vector<TextLine> removeBaseline(std::vector<TextLine> lines, const std::vector<TextLine>& baseline);
std::string searchText(std::string_view name);

class Builder {
public:
    explicit Builder(const Tags& tags, bool simplifiedChinese = false)
        : tags_(tags), simplifiedChinese_(simplifiedChinese) {}
    void add(std::string path, std::string_view cls, const Fields& fields);
    Catalog finish();

private:
    struct DropMeta {
        double noAffix = 0, magicOnly = 0, oneRare = 0, bothRare = 0;
        std::vector<std::pair<std::string, double>> items;
    };
    struct LevelEntry {
        std::string record;
        int minLevel = 0;
    };

    void addEquipment(std::string path, std::string_view cls, const Fields& fields);
    void addPools(const std::string& path, const Fields& fields);
    void addMembers(const std::string& path, const Fields& fields);
    void addReferences(const std::string& path, std::string_view cls, const Fields& fields);
    void addScopes(const std::string& path, std::string_view cls, const Fields& fields);
    void addSourceName(const std::string& path, std::string_view cls, const Fields& fields);
    std::string localizedSkillName(std::string_view path) const;
    std::string localizedTag(std::string_view tag) const;
    void localizeProperty(Property& prop, int itemLevel) const;
    void expandProperties(std::vector<Property>& props, int itemLevel, int skillLevel) const;

    const Tags& tags_;
    bool simplifiedChinese_;
    Catalog out_;
    std::unordered_map<std::string, std::string> skillNames_;
    std::unordered_map<std::string, std::string> skillLinks_;
    std::unordered_map<std::string, std::string> controllers_;
    std::unordered_map<std::string, std::vector<Property>> skillDetails_;
    std::unordered_map<std::string, std::string> setNames_;
    std::unordered_map<std::string, std::string> materialNames_;
    std::unordered_map<std::string, std::pair<std::string, std::string>> altarInfo_;
    std::unordered_map<std::string, std::string> factionTier_;
    std::unordered_map<std::string, DropMeta> dropTables_;
    std::unordered_map<std::string, std::vector<LevelEntry>> levelTables_;
    std::array<double, static_cast<size_t>(Carrier::Count)> carrierScores_{{1e9, 1e9, 1e9}};
};

}  // namespace gdia::codex
