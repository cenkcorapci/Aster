#pragma once

// The JSON of columns: their definition, their values, and the "match" and
// "refine" parts of searches. api_json uses it for the bodies that contain
// them.

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "aster/columns/column.h"
#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/query/refine.h"
#include "aster/server/json.h"

namespace aster {

// Columns, their values, and what searches do with them, as the HTTP API
// writes them (docs/columns.md).

// {"price": "float", "title": {"type": "string", "search": true, ...}}
Result<std::vector<ColumnInfo>> ParseColumns(const json::Object& columns);
// The same, with every setting in effect.
void AppendColumns(const std::vector<ColumnInfo>& columns, std::string* out);

// {"price": 9.99, "title": "Lamp"}: Row::fields. Members that are null are
// left out.
Result<std::string> ParseFields(const json::Object& values,
                                const ColumnSchema& schema);
// The reverse of ParseFields(), and for a single value. `fields` and `value`
// are encoded as rows store them.
void AppendFields(std::string_view fields, const ColumnSchema& schema,
                  std::string* out);
void AppendValue(ColumnType type, std::string_view value, std::string* out);

// One of these, or an array of them:
// {"column": "title", "text": "desk lamp", "weight": 1, "all": false}
// {"column": "splade", "sparse": {"indices": [...], "values": [...]}}
Status ParseMatch(std::string_view match, std::vector<MatchQuery>* out);

// {"candidates": 500, "where": {...}, "sort": [...], "group_by": "brand",
//  "group_size": 1, "aggregate": {"cheapest": {"min": "price"}}}
Status ParseRefinement(const json::Object& refine, const ColumnSchema& schema,
                       Refinement* out);

// The most rows that a search with refinement looks at.
inline constexpr uint32_t kMaxCandidates = 10'000;

}  // namespace aster
