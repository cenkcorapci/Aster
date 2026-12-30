// Random operations on a Db, compared with a map that is obviously right.

#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "aster/db/db.h"
#include "aster/db/db_test_util.h"
#include "aster/vector/distance.h"

namespace aster {
namespace {

struct Config {
  const char* name;
  bool durable;
  Metric metric;
  VectorEncoding encoding;
  bool reuse_graphs;
};

class DbModel : public ::testing::TestWithParam<Config> {
 protected:
  static constexpr uint32_t kDim = 8;
  static constexpr int kIds = 160;
  static constexpr char kEveryRow[] = "every";

  Db::Options MakeOptions() const {
    const Config& c = GetParam();
    Db::Options options;
    options.dimension = kDim;
    options.metric = c.metric;
    options.vector_encoding = c.encoding;
    options.memtable_flush_bytes = 6000;  // about 40 rows
    options.compaction_tier_threshold = 3;
    options.max_segments_before_compact = 6;
    options.idle_compaction_ms = 1;
    options.hnsw_params = {.m = 8, .ef_construction = 64};
    options.hnsw_compaction_insert_into_largest = c.reuse_graphs;
    if (c.durable) {
      options.data_dir = dir_.path();
      options.wal_sync = SyncPolicy::kNever;
    }
    return options;
  }

  void OpenDb() {
    db_.reset();
    if (!GetParam().durable) {
      db_ = std::make_unique<Db>(MakeOptions());
      return;
    }
    auto opened = Db::Open(MakeOptions());
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    db_ = std::move(opened).value();
  }

  Row RandomRow(std::mt19937& rng) {
    std::normal_distribution<float> normal;
    const std::string id = "id" + std::to_string(rng() % kIds);
    Row row;
    row.id = id;
    row.timestamp = ++clock_;
    const auto it = model_.find(id);
    // A late write may lose to the stored row. Not after a delete, though:
    // compaction is free to forget that one.
    if (rng() % 8 == 0 && (it == model_.end() || !it->second.tombstone)) {
      row.timestamp = 1 + rng() % clock_;
    }
    if (rng() % 6 == 0) {
      row.tombstone = true;
      return row;
    }
    for (uint32_t d = 0; d < kDim; ++d) row.vector.push_back(normal(rng));
    row.tags = {kEveryRow, rng() % 2 == 0 ? "even" : "odd"};
    row.metadata = id + "@" + std::to_string(row.timestamp);
    return row;
  }

  void ApplyToModel(const Row& row) {
    const auto [it, inserted] = model_.try_emplace(row.id, row);
    if (!inserted && row.timestamp > it->second.timestamp) it->second = row;
  }

  void CheckGets() {
    for (int i = 0; i < kIds; ++i) {
      const std::string id = "id" + std::to_string(i);
      const auto got = db_->Get(id);
      const auto want = model_.find(id);
      const bool live = want != model_.end() && !want->second.tombstone;
      ASSERT_EQ(got.has_value(), live) << id;
      if (!live) continue;
      EXPECT_EQ(got->timestamp, want->second.timestamp) << id;
      EXPECT_EQ(got->tags, want->second.tags) << id;
      EXPECT_EQ(got->metadata, want->second.metadata) << id;
      ASSERT_EQ(got->vector.size(), kDim);
      for (uint32_t d = 0; d < kDim; ++d) {
        EXPECT_NEAR(got->vector[d], want->second.vector[d], Tolerance()) << id;
      }
    }
  }

  // Scores of the best `k` rows with all of `tags`, by brute force. A graph that
  // a merge extended may have a row that no path leads to. Such a row may be
  // missing from `hits`, but must be stored; it is counted and left out.
  std::vector<float> BestScores(const std::vector<float>& query, size_t k,
                                const std::set<std::string>& tags,
                                const std::vector<SearchHit>& hits) {
    std::set<std::string> found;
    for (const SearchHit& hit : hits) found.insert(hit.id);
    const float last = hits.size() < k || hits.empty()
                           ? -std::numeric_limits<float>::infinity()
                           : hits.back().score + 12 * Tolerance();
    std::vector<float> scores;
    for (const auto& [id, row] : model_) {
      if (row.tombstone) continue;
      if (!std::includes(row.tags.begin(), row.tags.end(), tags.begin(),
                         tags.end())) {
        continue;
      }
      const float score = Score(GetParam().metric, query, row.vector);
      if (GetParam().reuse_graphs && score > last && !found.contains(id)) {
        const auto stored = db_->Get(id);
        EXPECT_TRUE(stored.has_value() && stored->timestamp == row.timestamp)
            << "lost: " << id;
        ++unreachable_;
        continue;
      }
      scores.push_back(score);
    }
    std::sort(scores.rbegin(), scores.rend());
    if (scores.size() > k) scores.resize(k);
    return scores;
  }

  void CheckSearch(std::mt19937& rng, const std::set<std::string>& tags) {
    std::normal_distribution<float> normal;
    SearchRequest request;
    for (uint32_t d = 0; d < kDim; ++d) request.vector.push_back(normal(rng));
    request.top_k = 1 + rng() % 40;
    request.ef_search = 2 * kIds;  // visits all that a graph can reach
    request.tags = tags;
    const std::vector<SearchHit> hits = db_->Search(request);
    const std::vector<float> want =
        BestScores(request.vector, request.top_k, tags, hits);
    ASSERT_EQ(hits.size(), want.size());
    std::set<std::string> seen;
    for (size_t i = 0; i < hits.size(); ++i) {
      EXPECT_TRUE(seen.insert(hits[i].id).second) << "twice: " << hits[i].id;
      EXPECT_NEAR(hits[i].score, want[i], 12 * Tolerance()) << "rank " << i;
      const Row& row = model_.at(hits[i].id);
      ASSERT_FALSE(row.tombstone) << hits[i].id;
      EXPECT_NEAR(hits[i].score,
                  Score(GetParam().metric, request.vector, row.vector),
                  12 * Tolerance());
    }
  }

  float Tolerance() const {
    return GetParam().encoding == VectorEncoding::kFloat32 ? 1e-5f : 0.02f;
  }

  ScopedDir dir_;
  std::unique_ptr<Db> db_;
  std::map<std::string, Row> model_;
  Timestamp clock_ = 0;
  int unreachable_ = 0;  // rows that searches missed
};

TEST_P(DbModel, RandomOperationsMatchAMap) {
  std::mt19937 rng(20261222);
  OpenDb();
  for (int step = 0; step < 4000; ++step) {
    const unsigned dice = rng() % 1000;
    if (dice < 700) {
      Row row = RandomRow(rng);
      ApplyToModel(row);
      if (row.tombstone) {
        ASSERT_TRUE(db_->Delete(row.id, row.timestamp).ok());
      } else {
        ASSERT_TRUE(db_->Upsert(std::move(row)).ok());
      }
    } else if (dice < 750) {
      std::vector<Row> rows;
      for (unsigned n = rng() % 60; n > 0; --n) {
        rows.push_back(RandomRow(rng));
        ApplyToModel(rows.back());
      }
      ASSERT_TRUE(db_->UpsertBatch(std::move(rows)).ok());
    } else if (dice < 770) {
      ASSERT_TRUE(db_->Flush().ok());
    } else if (dice < 780) {
      ASSERT_TRUE(db_->Compact().ok());
    } else if (dice < 790) {
      ASSERT_TRUE(db_->BuildPendingIndexes().ok());
    } else if (dice < 795) {
      if (GetParam().durable) OpenDb();
    } else if (dice < 990) {
      CheckSearch(rng, dice % 3 == 0 ? std::set<std::string>{}
                       : dice % 3 == 1
                           ? std::set<std::string>{kEveryRow}
                           : std::set<std::string>{kEveryRow, "odd"});
    } else {
      CheckGets();
    }
    if (HasFatalFailure() || HasNonfatalFailure()) {
      FAIL() << "first difference at step " << step;
    }
  }
  CheckGets();
  if (GetParam().durable) {
    OpenDb();
    CheckGets();
  }
  EXPECT_EQ(unreachable_, 0);
}

INSTANTIATE_TEST_SUITE_P(
    All, DbModel,
    ::testing::Values(
        Config{"MemoryL2", false, Metric::kL2, VectorEncoding::kFloat32, false},
        Config{"MemoryCosineReuse", false, Metric::kCosine,
               VectorEncoding::kFloat32, true},
        Config{"MemoryInt8", false, Metric::kL2, VectorEncoding::kInt8Sq, true},
        Config{"DurableL2Reuse", true, Metric::kL2, VectorEncoding::kFloat32,
               true},
        Config{"DurableDot", true, Metric::kDot, VectorEncoding::kFloat32,
               false},
        Config{"DurableInt10L2", true, Metric::kL2, VectorEncoding::kInt10,
               true},
        Config{"DurableInt8Cosine", true, Metric::kCosine,
               VectorEncoding::kInt8Sq, true}),
    [](const auto& info) { return info.param.name; });

}  // namespace
}  // namespace aster
