#pragma once
#include <algorithm>
#include <string>
#include <vector>
#include "core/text.h"

namespace gdia {
namespace panel {
constexpr int kStatMinDefault = -999999;
constexpr int kStatMaxDefault = 999999;
}

struct DescQueryParams {
    std::string search;
    std::string statName;
    int statMin = panel::kStatMinDefault;
    int statMax = panel::kStatMaxDefault;
    std::string typeLabel;   // 空 = 全部
    bool rar[5] = {true, true, true, true, true};
    bool socketedOnly = false;
    bool ascendedOnly = false;
    uint32_t pinnedId = 0;
    int levelMin = 0;
    int levelMax = 100;
    bool hardcore = false;
    int sort = 0;            // 0=等级降序 1=等级升序 2=名称 3=最近入库 4=数量（先按等级，分组时计数）
    bool grouped = false;
    bool restrictToSnapshot = false;

    bool sameOptions(const DescQueryParams& o) const {
        return levelMin == o.levelMin && levelMax == o.levelMax && typeLabel == o.typeLabel &&
               sort == o.sort && hardcore == o.hardcore && socketedOnly == o.socketedOnly &&
               ascendedOnly == o.ascendedOnly && grouped == o.grouped && pinnedId == o.pinnedId &&
               restrictToSnapshot == o.restrictToSnapshot && std::equal(rar, rar + 5, o.rar);
    }
    bool operator==(const DescQueryParams& o) const {
        return sameOptions(o) && search == o.search && statName == o.statName &&
               statMin == o.statMin && statMax == o.statMax;
    }
    bool textOnlyChanged(const DescQueryParams& o) const { return sameOptions(o) && !(*this == o); }
};

struct DescQueryRow {
    uint32_t id = 0;
    uint32_t level = 0;
    uint32_t rarityClass = text::kNormalClass;
    std::string name;
};

enum class DescQueryError : uint8_t {
    None = 0,
    Missing,         // 缓存文件缺失（例如被手动删除）
    BusyOrLocked,    // 缓存文件被外部程序占用或锁定
    CorruptOrBad,    // 缓存文件损坏或 schema 不合法
    IdentityBlocked, // 启动时缓存身份同步与自动重建均失败
    IoOrOther,       // 其他读写/权限错误
};

struct DescQueryIdsResult {
    bool ok = false;
    bool interrupted = false;
    DescQueryError error = DescQueryError::None;
    size_t modeCount = 0;
    std::vector<uint32_t> ids;
};

}  // namespace gdia
