// The scans of a search share what they found (Db::Options::joint_scans). That
// must not change results, so each test asks two Dbs with the same rows, one
// of which scans every segment and memtable on its own.

#include <gtest/gtest.h>

#include <atomic>
#include <limits>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "aster/db/db.h"

namespace aster {
namespace {

struct Config {
  const char* name;
  Metric metric;
  VectorEncoding encoding;
  IndexKind index;
  uint32_t dimension;
  bool fixed_dimension = true;  // else rows of another size are mixed in
};

class JointScans : public ::testing::TestWithParam<Config> {
 protected:
  JointScans() {
    Db::Options options;
    options.dimension = GetParam().fixed_dimension ? GetParam().dimension : 0;
    options.metric = GetParam().metric;
    options.vector_encoding = GetParam().encoding;
    options.index = GetParam().index;
    options.compaction_tier_threshold = 0;
    options.max_segments_before_compact = 0;
    options.idle_compaction_ms = 0;
    options.background_index_build = false;
    options.clock = [this] { return now_; };
    joint_ = std::make_unique<Db>(options);
    options.joint_scans = false;
    apart_ = std::make_unique<Db>(options);
  }

  // Few different values, so that many rows have the same score.
  std::vector<float> RandomVector() {
    uint32_t dimension = GetParam().dimension;
    if (!GetParam().fixed_dimension && rng_() % 5 == 0) ++dimension;
    std::vector<float> v(dimension);
    if (rng_() % 30 == 0) return v;  // the zero vector
    const bool coarse = rng_() % 2 == 0;
    for (float& x : v) {
      x = coarse ? static_cast<float>(rng_() % 3) - 1.0f
                 : static_cast<float>(rng_() % 2001) / 1000.0f - 1.0f;
    }
    return v;
  }

  Row RandomRow() {
    Row row;
    row.id = "id" + std::to_string(rng_() % 600);
    // Some writes are older than the stored row, some just as old.
    row.timestamp = 1 + rng_() % 40 + writes_ / 40;
    ++writes_;
    if (rng_() % 10 == 0) {
      row.tombstone = true;
      return row;
    }
    row.vector = RandomVector();
    if (rng_() % 2 == 0) row.tags.insert("half");
    if (rng_() % 4 == 0) row.expires_at = 1 + rng_() % 200;
    return row;
  }

  void Compare(const SearchRequest& request) {
    const auto want = apart_->Search(request);
    const auto got = joint_->Search(request);
    ASSERT_EQ(got.size(), want.size());
    for (size_t i = 0; i < got.size(); ++i) {
      ASSERT_EQ(got[i].id, want[i].id) << "rank " << i;
      ASSERT_EQ(got[i].score, want[i].score) << "rank " << i;
      ASSERT_EQ(got[i].stamp.timestamp, want[i].stamp.timestamp);
    }
    found_ += got.size();
  }

  std::mt19937 rng_{20270103};
  Timestamp now_ = 1;
  uint64_t writes_ = 0;
  size_t found_ = 0;
  std::unique_ptr<Db> joint_, apart_;
};

TEST_P(JointScans, FindTheSameAsScansOnTheirOwn) {
  for (int step = 0; step < 1500; ++step) {
    const unsigned dice = rng_() % 100;
    if (dice < 40) {
      std::vector<Row> rows(rng_() % 25);
      for (Row& row : rows) row = RandomRow();
      ASSERT_TRUE(joint_->UpsertBatch(rows).ok());
      ASSERT_TRUE(apart_->UpsertBatch(rows).ok());
    } else if (dice < 45) {
      ASSERT_TRUE(joint_->Flush().ok());
      ASSERT_TRUE(apart_->Flush().ok());
    } else if (dice < 47) {
      ASSERT_TRUE(joint_->BuildPendingIndexes().ok());
      ASSERT_TRUE(apart_->BuildPendingIndexes().ok());
    } else if (dice < 48 && joint_->segment_count() > 9) {
      ASSERT_TRUE(joint_->Compact().ok());
      ASSERT_TRUE(apart_->Compact().ok());
    } else if (dice < 52) {
      now_ += rng_() % 3;
    } else {
      SearchRequest request;
      request.vector = RandomVector();
      if (rng_() % 40 == 0) {
        request.vector[0] = std::numeric_limits<float>::quiet_NaN();
      }
      const uint32_t top_k[] = {1, 2, 10, 50, 2000};
      request.top_k = top_k[rng_() % 5];
      request.offset = rng_() % 4 == 0 ? 3 : 0;
      if (rng_() % 3 == 0) request.tags = {"half"};
      request.fast_tags = rng_() % 2 == 0;
      if (rng_() % 4 == 0) request.exclude = "id7";
      Compare(request);
    }
    if (HasFatalFailure()) FAIL() << "first difference at step " << step;
  }
  EXPECT_GT(found_, 5000u);
}

INSTANTIATE_TEST_SUITE_P(
    All, JointScans,
    ::testing::Values(Config{"FlatFloat32Cosine", Metric::kCosine,
                             VectorEncoding::kFloat32, IndexKind::kFlat, 5},
                      Config{"FlatFloat16L2", Metric::kL2,
                             VectorEncoding::kFloat16, IndexKind::kFlat, 7},
                      Config{"FlatInt8Dot", Metric::kDot,
                             VectorEncoding::kInt8Sq, IndexKind::kFlat, 5},
                      Config{"FlatInt8Cosine", Metric::kCosine,
                             VectorEncoding::kInt8Sq, IndexKind::kFlat, 4},
                      Config{"FlatInt10L2", Metric::kL2, VectorEncoding::kInt10,
                             IndexKind::kFlat, 9},
                      Config{"FlatL1", Metric::kL1, VectorEncoding::kFloat32,
                             IndexKind::kFlat, 3},
                      Config{"SeveralDimensions", Metric::kL2,
                             VectorEncoding::kFloat32, IndexKind::kFlat, 5,
                             false},
                      Config{"HnswInt8", Metric::kL2, VectorEncoding::kInt8Sq,
                             IndexKind::kHnsw, 5},
                      Config{"IvfFloat32", Metric::kCosine,
                             VectorEncoding::kFloat32, IndexKind::kIvf, 5}),
    [](const auto& info) { return info.param.name; });

// Segments and a memtable that are large enough to be searched side by side and
// by several threads each, while a writer adds rows that are too far away to be
// found.
TEST(JointScan, FindsTheSameWithThreadsAndWrites) {
  constexpr uint32_t kDim = 512, kRows = 4200;
  std::mt19937 rng(11);
  const auto near = [&] {
    std::vector<float> v(kDim);
    for (float& x : v) x = static_cast<float>(rng() % 5) / 4.0f;
    return v;
  };
  Db::Options options;
  options.dimension = kDim;
  options.metric = Metric::kL2;
  options.index = IndexKind::kFlat;
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;
  options.idle_compaction_ms = 0;
  Db joint(options);
  options.joint_scans = false;
  Db apart(options);
  Timestamp now = 1;
  for (int part = 0; part < 3; ++part) {
    std::vector<Row> rows(kRows);
    for (uint32_t i = 0; i < kRows; ++i) {
      // The last part stays in the memtable and replaces rows of the others.
      const uint32_t id = part < 2 ? part * kRows + i : i * 2;
      rows[i].id = "row" + std::to_string(id);
      rows[i].vector = near();
      rows[i].timestamp = now++;
    }
    ASSERT_TRUE(joint.UpsertBatch(rows).ok());
    ASSERT_TRUE(apart.UpsertBatch(rows).ok());
    if (part == 2) break;
    ASSERT_TRUE(joint.Flush().ok());
    ASSERT_TRUE(apart.Flush().ok());
  }

  std::atomic<bool> stop{false};
  std::thread writer([&] {
    for (Timestamp i = 0; !stop && i < 2000; ++i) {
      Row row;
      row.id = "far" + std::to_string(i % 100);
      row.vector.assign(kDim, 1000.0f);
      row.timestamp = i + 1;
      ASSERT_TRUE(joint.Upsert(std::move(row)).ok());
    }
  });
  for (int q = 0; q < 12; ++q) {
    SearchRequest request;
    request.vector = near();
    request.top_k = q % 3 == 0 ? 200 : 10;
    const auto want = apart.Search(request);
    const auto got = joint.Search(request);
    EXPECT_EQ(got.size(), request.top_k);
    ASSERT_EQ(got.size(), want.size());
    for (size_t i = 0; i < got.size(); ++i) {
      EXPECT_EQ(got[i].id, want[i].id) << "query " << q << " rank " << i;
      EXPECT_EQ(got[i].score, want[i].score);
    }
  }
  stop = true;
  writer.join();

  SearchRequest request;
  request.vector = near();
  request.cancel = &stop;
  EXPECT_TRUE(joint.Search(request).empty());
}

}  // namespace
}  // namespace aster
