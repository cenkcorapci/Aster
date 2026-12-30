#pragma once

// Filter, sort, group and aggregate the hits of a search by their columns: the
// `refine` part of a request, described in docs/columns.md, "Refining".
// aster/server/http_api.cc calls it, with more candidates if too few remain.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "aster/columns/column.h"
#include "aster/core/types.h"

namespace aster {

// Works on the best rows of a search, the candidates, by the values of their
// columns: keeps some, sorts them, and puts them into groups. Looks at nothing
// but the hits, whose `fields` must have the columns used here.
struct Refinement {
  // All but kMissing are false for a row without a value.
  enum class Op : uint8_t {
    kEq,
    kNe,
    kLt,
    kLe,
    kGt,
    kGe,
    kIn,
    kNotIn,
    kPrefix,    // by bytes, for strings and text
    kContains,  // likewise
    kMissing,
    kPresent,
  };
  struct Condition {
    size_t column = 0;
    Op op = Op::kEq;
    // Encoded like those of rows. One, or any number for kIn and kNotIn.
    std::vector<std::string> values = {};
  };
  struct SortKey {
    static constexpr size_t kScore = static_cast<size_t>(-1);
    size_t column = kScore;
    bool descending = false;
  };
  // Over rows with a value. The average is a float; so is a sum of ints that
  // does not fit into 64 bits.
  enum class Function : uint8_t { kCount, kSum, kAvg, kMin, kMax };
  struct Aggregate {
    std::string name;
    Function function = Function::kCount;
    size_t column = 0;  // of kCount: rows with a value; kNoColumn: all rows
  };
  static constexpr size_t kNoColumn = static_cast<size_t>(-1);

  // How many rows to look at; 0 = as many as it takes to fill the result.
  uint32_t candidates = 0;
  // A row stays if it meets all conditions of any of these; no lists = all do.
  std::vector<std::vector<Condition>> where;
  std::vector<SortKey> sort;  // empty = by score. Rows without a value go last
  std::optional<size_t> group_by;
  uint32_t group_size = 1;  // rows to return of each group
  std::vector<Aggregate> aggregates;

  bool active() const {
    return !where.empty() || !sort.empty() || group_by || !aggregates.empty();
  }
  // The columns that it needs, ascending.
  std::vector<size_t> Columns() const;
};

// Rows with the same value of a column, or none.
struct HitGroup {
  std::optional<std::string> value;  // encoded; nullopt = rows without one
  uint32_t hits = 0;                 // how many of RefinedHits::hits it has
  uint64_t count = 0;                // of candidates
  struct Number {
    ColumnType type = ColumnType::kInt;  // of the value
    std::optional<std::string> value;    // nullopt: no row had any
  };
  std::vector<Number> aggregates;  // as in Refinement::aggregates
};

struct RefinedHits {
  std::vector<SearchHit> hits;  // of the first group, then of the next, ...
  // One for each group; without group_by, one for all if there are aggregates.
  std::vector<HitGroup> groups;
  // Whether there were enough rows, or groups, for `offset` and `limit`. If
  // not, more candidates might give more.
  bool full = false;
};

// Skips `offset` and returns `limit` hits; of groups with group_by. Groups come
// in the order of their first row. `candidates` come best first. Columns are
// positions in `schema`, which are not checked. Once `cancel` is true, the
// result is of no use.
RefinedHits Refine(const Refinement& refinement, const ColumnSchema& schema,
                   std::vector<SearchHit> candidates, size_t offset,
                   size_t limit, const std::atomic<bool>* cancel = nullptr);

}  // namespace aster
