#pragma once
#include "core/query_types.h"

namespace gdia {
bool descListTypes(bool hardcore, std::vector<std::string>& outTypes, size_t* modeCount = nullptr);
bool descQueryIds(const DescQueryParams& params, DescQueryIdsResult& out);
bool descFetchRows(const std::vector<uint32_t>& ids, std::vector<DescQueryRow>& outRows);
bool descLoadLines(uint32_t id, std::vector<TextLine>& outLines);
void descInterruptQuery();
void descCloseQueryConn();
}  // namespace gdia
