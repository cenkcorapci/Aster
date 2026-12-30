#pragma once

// Combines the scores of several searches into one ranking: named vectors,
// full-text and sparse columns. aster/db/db_read.cc uses it, and
// aster/server/partitioned_store.cc over the parts of a collection. For users:
// docs/columns.md, "Several searches in one".

#include <optional>
#include <span>
#include <string>
#include <vector>

#include "aster/core/types.h"

namespace aster {

// Something that rows are scored by in a search: a vector field, or a
// searchable column.
struct FusionField {
  std::string name;
  float weight = 1.0f;
  std::optional<Metric> metric;  // of a vector field; columns have none
  uint32_t dimension = 0;
};

// One score per row, higher is better, out of `scores`, which has fields.size()
// of each row, row after row: NaN where a row has none. Such a field adds
// nothing. Scores depend on the other rows given: compare them only with each
// other.
std::vector<double> FuseScores(Fusion how,
                               const std::vector<FusionField>& fields,
                               std::span<const float> scores);

// Ranks hits, possibly found in several places, by their field_scores and keeps
// the best top_k, best first. Replaces their scores by the combined ones. Does
// not merge hits with the same id.
void FuseHits(Fusion how, const std::vector<FusionField>& fields,
              uint32_t top_k, std::vector<SearchHit>* hits);

}  // namespace aster
