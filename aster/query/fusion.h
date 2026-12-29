#pragma once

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

// One score per row out of `scores`, which has fields.size() of each row: NaN
// where a row has none.
std::vector<double> FuseScores(Fusion how,
                               const std::vector<FusionField>& fields,
                               std::span<const float> scores);

// Ranks hits, possibly found in several places, by their field_scores and keeps
// the best top_k.
void FuseHits(Fusion how, const std::vector<FusionField>& fields,
              uint32_t top_k, std::vector<SearchHit>* hits);

}  // namespace aster
