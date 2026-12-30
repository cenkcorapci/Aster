#pragma once

#include <vector>

#include "aster/core/types.h"

namespace aster {

// Merges the candidate lists of several sources, in any order, into a single
// top-k result, best first. Duplicate ids can appear when the same row lives in
// several sources (memtable + segment before compaction); the highest-scoring
// instance wins, which need not be the newest version. Scores are "higher is
// better". Used by the embedded Db; aster::Db merges in aster/db/db_read.cc.
std::vector<SearchHit> MergeTopK(
    const std::vector<std::vector<SearchHit>>& candidate_lists, uint32_t top_k);

}  // namespace aster
