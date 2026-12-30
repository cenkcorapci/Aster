// Fields are added up one after the other. The formulas are at enum Fusion in
// aster/core/types.h.

#include "aster/query/fusion.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>

#include "aster/vector/distance.h"

namespace aster {

std::vector<double> FuseScores(Fusion how,
                               const std::vector<FusionField>& fields,
                               std::span<const float> scores) {
  const size_t n = fields.size();
  const size_t rows = n == 0 ? 0 : scores.size() / n;
  double total_weight = 0.0;
  for (const FusionField& field : fields) total_weight += field.weight;
  std::vector<double> fused(rows, 0.0);
  std::vector<float> sorted;
  for (size_t f = 0; f < n; ++f) {
    const double weight = fields[f].weight;
    sorted.clear();
    for (size_t i = 0; i < rows; ++i) {
      if (!std::isnan(scores[i * n + f])) sorted.push_back(scores[i * n + f]);
    }
    if (how == Fusion::kScore) {
      if (total_weight == 0.0 || sorted.empty()) continue;
      // Scores of words have no upper bound, so the best one counts as 1.
      const float best = *std::max_element(sorted.begin(), sorted.end());
      for (size_t i = 0; i < rows; ++i) {
        const float s = scores[i * n + f];
        if (std::isnan(s)) continue;
        const float normal =
            fields[f].metric.has_value()
                ? NormalizedScore(*fields[f].metric, s, fields[f].dimension)
            : best > 0.0f ? std::max(s / best, 0.0f)
                          : 0.0f;
        fused[i] += weight / total_weight * normal;
      }
      continue;
    }
    std::sort(sorted.begin(), sorted.end(), std::greater<>());
    for (size_t i = 0; i < rows; ++i) {
      const float s = scores[i * n + f];
      if (std::isnan(s)) continue;
      // Equal scores share the best rank among them.
      const auto better =
          std::lower_bound(sorted.begin(), sorted.end(), s, std::greater<>()) -
          sorted.begin();
      // 1 / (60 + rank), with ranks from 1.
      fused[i] += weight / (61.0 + static_cast<double>(better));
    }
  }
  return fused;
}

void FuseHits(Fusion how, const std::vector<FusionField>& fields,
              uint32_t top_k, std::vector<SearchHit>* hits) {
  const size_t n = fields.size();
  std::vector<float> scores(hits->size() * n,
                            std::numeric_limits<float>::quiet_NaN());
  for (size_t i = 0; i < hits->size(); ++i) {
    for (const FieldScore& field : (*hits)[i].field_scores) {
      for (size_t f = 0; f < n; ++f) {
        if (fields[f].name == field.field) scores[i * n + f] = field.score;
      }
    }
  }
  const std::vector<double> fused = FuseScores(how, fields, scores);
  for (size_t i = 0; i < hits->size(); ++i) {
    (*hits)[i].score = static_cast<float>(fused[i]);
  }
  std::sort(hits->begin(), hits->end(),
            [](const SearchHit& a, const SearchHit& b) {
              return a.score != b.score ? a.score > b.score : a.id < b.id;
            });
  if (hits->size() > top_k) hits->resize(top_k);
}

}  // namespace aster
