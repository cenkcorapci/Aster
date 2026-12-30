#include <gtest/gtest.h>

#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "aster/core/features.h"
#include "aster/core/memory.h"
#include "aster/core/resources.h"
#include "aster/core/status.h"
#include "aster/db/db.h"
#include "aster/index/tags.h"
#include "aster/storage/segment.h"
#include "aster/vector/distance.h"

namespace aster {
namespace {

Row MakeRow(const std::string& id, std::vector<float> vec, Timestamp ts,
            std::set<std::string> tags = {}) {
  Row row;
  row.id = id;
  row.vector = std::move(vec);
  row.timestamp = ts;
  row.tags = std::move(tags);
  return row;
}

Db::Options SmallDb() {
  Db::Options options;
  options.dimension = 2;
  options.metric = Metric::kL2;
  return options;
}

TEST(Db, SegmentPruningSkipsFarSegmentsOnly) {
  Db::Options options = SmallDb();
  options.segment_prune_epsilon = 0.5;
  options.compaction_tier_threshold = 0;
  Db db(options);
  ASSERT_TRUE(db.Upsert(MakeRow("near", {0.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("near2", {0.1f, 0.0f}, 2)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Upsert(MakeRow("far", {100.0f, 100.0f}, 3)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("far2", {100.0f, 101.0f}, 4)).ok());
  ASSERT_TRUE(db.Flush().ok());

  SearchRequest req;
  req.vector = {0.0f, 0.0f};
  req.top_k = 4;
  const auto hits = db.Search(req);
  ASSERT_EQ(hits.size(), 2u);  // far segment pruned
  EXPECT_EQ(hits[0].id, "near");

  req.vector = {100.0f, 100.0f};
  const auto far_hits = db.Search(req);
  ASSERT_FALSE(far_hits.empty());
  EXPECT_EQ(far_hits[0].id, "far");
}

TEST(Db, SearchSpansMemtableAndSegments) {
  Db db(SmallDb());
  ASSERT_TRUE(db.Upsert(MakeRow("seg-row", {1.0f, 0.0f}, 10)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Upsert(MakeRow("mem-row", {0.9f, 0.0f}, 20)).ok());

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.top_k = 2;
  auto hits = db.Search(req);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "seg-row");
  EXPECT_EQ(hits[1].id, "mem-row");
}

#if defined(ASTER_PROFILE_SERVER)
TEST(Db, LargePackedSearchMatchesFilteredScanWithUpdatesAndDeletes) {
  Db::Options options = SmallDb();
  options.vector_encoding = VectorEncoding::kInt8Sq;
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;
#if ASTER_ENABLE_HNSW
  options.background_index_build = false;
#endif
  Db db(options);
  for (int segment = 0; segment < 4; ++segment) {
    for (int i = 0; i < 62500; ++i) {
      const auto id = std::to_string(segment) + "-" + std::to_string(i);
      const float x = i == 0 ? 0.1f * (segment + 1) : 10.0f + i % 10;
      ASSERT_TRUE(db.Upsert(MakeRow(id, {x, 0.0f}, 1, {"all"})).ok());
    }
    ASSERT_TRUE(db.Flush().ok());
  }
  ASSERT_EQ(db.segment_count(), 4u);
  ASSERT_TRUE(db.Upsert(MakeRow("0-0", {2.0f, 0.0f}, 2, {"all"})).ok());
  ASSERT_TRUE(db.Delete("1-0", 2).ok());

  SearchRequest req;
  req.vector = {0.0f, 0.0f};
  req.top_k = 3;
  const auto parallel = db.Search(req);
  req.tags = {"all"};
  const auto filtered = db.Search(req);
  ASSERT_EQ(parallel.size(), 3u);
  ASSERT_EQ(filtered.size(), parallel.size());
  EXPECT_EQ(parallel[0].id, "2-0");
  EXPECT_EQ(parallel[1].id, "3-0");
  EXPECT_EQ(parallel[2].id, "0-0");
  for (size_t i = 0; i < parallel.size(); ++i) {
    EXPECT_EQ(parallel[i].id, filtered[i].id);
    EXPECT_FLOAT_EQ(parallel[i].score, filtered[i].score);
  }
}
#endif

TEST(Db, DeleteHidesRowEvenIfIndexedInSegment) {
  Db db(SmallDb());
  ASSERT_TRUE(db.Upsert(MakeRow("a", {1.0f, 0.0f}, 10)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Delete("a", 20).ok());

  EXPECT_FALSE(db.Get("a").has_value());
  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  auto hits = db.Search(req);
  EXPECT_TRUE(hits.empty());
}

TEST(Db, UpdateInMemtableShadowsSegmentVersion) {
  Db db(SmallDb());
  ASSERT_TRUE(db.Upsert(MakeRow("a", {1.0f, 0.0f}, 10)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Upsert(MakeRow("a", {-1.0f, 0.0f}, 20)).ok());

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.top_k = 1;
  auto hits = db.Search(req);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_FLOAT_EQ(hits[0].score, -4.0f);
}

TEST(Db, TagFiltering) {
  Db db(SmallDb());
  ASSERT_TRUE(db.Upsert(MakeRow("x", {1.0f, 0.0f}, 10, {"red", "sale"})).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("y", {1.0f, 0.1f}, 10, {"blue"})).ok());

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.tags = {"red"};
  auto hits = db.Search(req);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, "x");
}

TEST(Db, CompactionPurgesTombstonesAndKeepsLatest) {
  Db db(SmallDb());
  ASSERT_TRUE(db.Upsert(MakeRow("a", {1.0f, 0.0f}, 10)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("b", {0.0f, 1.0f}, 10)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Delete("b", 20).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("a", {0.5f, 0.5f}, 30)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_EQ(db.segment_count(), 2u);

  ASSERT_TRUE(db.Compact().ok());
  ASSERT_EQ(db.segment_count(), 1u);
  EXPECT_FALSE(db.Get("b").has_value());
  ASSERT_TRUE(db.Get("a").has_value());
  EXPECT_FLOAT_EQ(db.Get("a")->vector[0], 0.5f);

  SearchRequest req;
  req.vector = {0.5f, 0.5f};
  auto hits = db.Search(req);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, "a");
}

TEST(Db, DimensionValidation) {
  Db db(SmallDb());
  EXPECT_FALSE(db.Upsert(MakeRow("bad", {1.0f}, 10)).ok());
}

TEST(Db, DurableOpenRecoversFlushedAndWalRows) {
  const std::string dir = ::testing::TempDir() + "/aster_db_durable";
  std::filesystem::remove_all(dir);
  {
    Db::Options options = SmallDb();
    options.data_dir = dir;
    options.wal_sync = SyncPolicy::kNever;
    auto db = Db::Open(options);
    ASSERT_TRUE(db.ok()) << db.status().message();
    ASSERT_TRUE(db.value()->Upsert(MakeRow("flushed", {1.0f, 0.0f}, 10)).ok());
    ASSERT_TRUE(db.value()->Flush().ok());
    ASSERT_TRUE(db.value()->Upsert(MakeRow("wal-only", {0.0f, 1.0f}, 20)).ok());
  }

  Db::Options options = SmallDb();
  options.data_dir = dir;
  options.wal_sync = SyncPolicy::kNever;
  auto db = Db::Open(options);
  ASSERT_TRUE(db.ok()) << db.status().message();
  EXPECT_EQ(db.value()->segment_count(), 1u);
  ASSERT_TRUE(db.value()->Get("flushed").has_value());
  ASSERT_TRUE(db.value()->Get("wal-only").has_value());
  EXPECT_FLOAT_EQ(db.value()->Get("wal-only")->vector[1], 1.0f);
}

TEST(Db, OpenRequiresDataDir) {
  Db::Options options = SmallDb();
  auto db = Db::Open(options);
  ASSERT_FALSE(db.ok());
  EXPECT_EQ(db.status().code(), StatusCode::kInvalidArgument);
}

TEST(Db, AutoCompactOnMaxSegments) {
  Db::Options options = SmallDb();
  options.compaction_tier_threshold = 0;  // force the hard-cap path
  options.max_segments_before_compact = 2;
  Db db(options);
  ASSERT_TRUE(db.Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.Flush().ok());
  EXPECT_EQ(db.segment_count(), 1u);
  ASSERT_TRUE(db.Upsert(MakeRow("b", {0.0f, 1.0f}, 2)).ok());
  ASSERT_TRUE(db.Flush().ok());
  // Second flush trips auto-compact into a single segment.
  EXPECT_EQ(db.segment_count(), 1u);
  EXPECT_TRUE(db.Get("a").has_value());
  EXPECT_TRUE(db.Get("b").has_value());
}

bool WaitFor(const std::function<bool()>& done) {
  for (int i = 0; i < 2000 && !done(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return done();
}

TEST(Db, MergesLeftoverSegmentsWhenIdle) {
  Db::Options options = SmallDb();
  options.data_dir = ::testing::TempDir() + "/aster_db_idle_merge";
  std::filesystem::remove_all(options.data_dir);
  options.idle_compaction_ms = 20;
  auto opened = Db::Open(options);
  ASSERT_TRUE(opened.ok());
  Db& db = *opened.value();
  for (int s = 0; s < 3; ++s) {
    for (int i = 0; i < 50; ++i) {
      const float x = static_cast<float>(s * 40 + i);
      ASSERT_TRUE(db.Upsert(MakeRow("r" + std::to_string(s * 40 + i),
                                    {x, static_cast<float>(s)}, s + 1))
                      .ok());
    }
    if (s == 2) ASSERT_TRUE(db.Delete("r0", 9).ok());
    ASSERT_TRUE(db.Flush().ok());
  }
  ASSERT_TRUE(WaitFor([&] { return db.segment_count() == 1; }));
  EXPECT_FALSE(db.idle_merge_pending());
  EXPECT_EQ(db.approximate_row_count(), 129u);  // 130 ids, one deleted
  EXPECT_FALSE(db.Get("r0").has_value());
  ASSERT_TRUE(db.Get("r45").has_value());
  EXPECT_EQ(db.Get("r45")->vector[1], 1.0f);  // the newer of two versions

  opened.value().reset();
  auto reopened = Db::Open(options);
  ASSERT_TRUE(reopened.ok());
  EXPECT_EQ(reopened.value()->segment_count(), 1u);
  EXPECT_EQ(reopened.value()->approximate_row_count(), 129u);
}

TEST(Db, IdleMergeLeavesUnevenSegmentsAndCanBeOff) {
  const auto fill = [](Db& db, int from, int n) {
    for (int i = from; i < from + n; ++i) {
      ASSERT_TRUE(db.Upsert(MakeRow("r" + std::to_string(i),
                                    {static_cast<float>(i), 0.0f}, 1))
                      .ok());
    }
    ASSERT_TRUE(db.Flush().ok());
  };
  Db::Options options = SmallDb();
  options.idle_compaction_ms = 10;
  Db uneven(options);
  fill(uneven, 0, 500);
  fill(uneven, 500, 20);  // far below a quarter of the first
  EXPECT_FALSE(uneven.idle_merge_pending());
  fill(uneven, 520, 25);  // merges with the 20, still not with the 500
  EXPECT_TRUE(WaitFor([&] { return uneven.segment_count() == 2; }));
  EXPECT_FALSE(uneven.idle_merge_pending());

  options.idle_compaction_ms = 0;
  Db off(options);
  fill(off, 0, 20);
  fill(off, 20, 20);
  EXPECT_FALSE(off.idle_merge_pending());
}

TEST(Db, FlushesALargeMemtableWhenIdle) {
  const auto fill = [](Db& db, int n) {
    std::vector<Row> rows;
    for (int i = 0; i < n; ++i) {
      rows.push_back(
          MakeRow("r" + std::to_string(i), {static_cast<float>(i), 1.0f}, 1));
    }
    ASSERT_TRUE(db.UpsertBatch(std::move(rows)).ok());
  };
  Db::Options options = SmallDb();
  options.data_dir = ::testing::TempDir() + "/aster_db_idle_flush";
  std::filesystem::remove_all(options.data_dir);
  options.idle_compaction_ms = 60000;
  {
    auto opened = Db::Open(options);
    ASSERT_TRUE(opened.ok());
    fill(*opened.value(), 3000);
    EXPECT_TRUE(opened.value()->idle_merge_pending());
    EXPECT_EQ(opened.value()->memtable_rows(), 3000u);
  }
  // Also what a restart read back from the log.
  options.idle_compaction_ms = 50;
  auto opened = Db::Open(options);
  ASSERT_TRUE(opened.ok());
  Db& db = *opened.value();
  ASSERT_TRUE(WaitFor([&] { return db.memtable_rows() == 0; }));
  EXPECT_FALSE(db.idle_merge_pending());
  EXPECT_EQ(db.approximate_row_count(), 3000u);
  EXPECT_TRUE(db.Get("r2999").has_value());

  // Writes that go on put it off; few rows are left where they are.
  options.data_dir.clear();
  options.idle_compaction_ms = 500;
  Db busy(options);
  fill(busy, 3000);
  for (int i = 0; i < 100; ++i) {  // one second
    ASSERT_TRUE(busy.Upsert(MakeRow("w", {1, 2}, i + 1)).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(busy.memtable_rows(), 3001u);
  EXPECT_TRUE(WaitFor([&] { return busy.memtable_rows() == 0; }));
  Db few(options);
  fill(few, 100);
  EXPECT_FALSE(few.idle_merge_pending());
}

TEST(Db, IdleMergeWaitsForWritesToPause) {
  Db::Options options = SmallDb();
  options.idle_compaction_ms = 400;
  Db db(options);
  for (int s = 0; s < 2; ++s) {
    ASSERT_TRUE(db.Upsert(MakeRow("s" + std::to_string(s), {1, 2}, 1)).ok());
    ASSERT_TRUE(db.Flush().ok());
  }
  EXPECT_TRUE(db.idle_merge_pending());
  for (int i = 0; i < 100; ++i) {  // one second
    ASSERT_TRUE(db.Upsert(MakeRow("w", {1, 2}, i + 1)).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(db.segment_count(), 2u);
  EXPECT_TRUE(WaitFor([&] { return db.segment_count() == 1; }));
}

TEST(Db, FlushEmptyAndCompactSingleAreNoops) {
  Db db(SmallDb());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Compact().ok());
  EXPECT_EQ(db.segment_count(), 0u);
  ASSERT_TRUE(db.Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Compact().ok());  // single segment: no-op
  EXPECT_EQ(db.segment_count(), 1u);
}

TEST(Db, AutoFlushOnMemtableSize) {
  Db::Options options = SmallDb();
  options.memtable_flush_bytes = 64;  // tiny threshold
  Db db(options);
  ASSERT_TRUE(db.Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
  // Background flush thread should seal without an explicit Flush().
  for (int i = 0; i < 200 && db.segment_count() < 1; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_GE(db.segment_count(), 1u);
  EXPECT_EQ(db.memtable_rows(), 0u);
  EXPECT_TRUE(db.Get("a").has_value());
}

TEST(Db, AutoFlushOnMemtableAge) {
  Db::Options options = SmallDb();
  options.memtable_flush_bytes = 1u << 30;  // size trigger off
  options.memtable_flush_ms = 50;
  Db db(options);
  ASSERT_TRUE(db.Upsert(MakeRow("aged", {0.0f, 1.0f}, 1)).ok());
  EXPECT_EQ(db.segment_count(), 0u);
  for (int i = 0; i < 200 && db.segment_count() < 1; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_GE(db.segment_count(), 1u);
  EXPECT_EQ(db.memtable_rows(), 0u);
  EXPECT_TRUE(db.Get("aged").has_value());
}

TEST(Db, DurableAutoFlushUnderWriteLoad) {
  const std::string dir = ::testing::TempDir() + "/aster_db_autoflush";
  std::filesystem::remove_all(dir);
  Db::Options options = SmallDb();
  options.data_dir = dir;
  options.wal_sync = SyncPolicy::kNever;
  options.memtable_flush_bytes = 64;
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;  // keep segments visible
  auto db = Db::Open(options);
  ASSERT_TRUE(db.ok());
  for (int i = 0; i < 8; ++i) {
    ASSERT_TRUE(
        db.value()
            ->Upsert(MakeRow("r" + std::to_string(i), {1.0f, 0.0f}, i + 1))
            .ok());
  }
  for (int i = 0; i < 200 && db.value()->memtable_rows() != 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(db.value()->memtable_rows(), 0u);
  EXPECT_GE(db.value()->segment_count(), 1u);
  EXPECT_TRUE(db.value()->Get("r0").has_value());
  EXPECT_TRUE(db.value()->Get("r7").has_value());
}

TEST(Db, MissingGetAndEmptySearch) {
  Db db(SmallDb());
  EXPECT_FALSE(db.Get("missing").has_value());
  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  EXPECT_TRUE(db.Search(req).empty());
}

TEST(Db, DurableDeleteSurvivesReopen) {
  const std::string dir = ::testing::TempDir() + "/aster_db_del";
  std::filesystem::remove_all(dir);
  {
    Db::Options options = SmallDb();
    options.data_dir = dir;
    options.wal_sync = SyncPolicy::kNever;
    auto db = Db::Open(options);
    ASSERT_TRUE(db.ok());
    ASSERT_TRUE(db.value()->Upsert(MakeRow("a", {1.0f, 0.0f}, 10)).ok());
    ASSERT_TRUE(db.value()->Flush().ok());
    ASSERT_TRUE(db.value()->Delete("a", 20).ok());
    ASSERT_TRUE(db.value()->Flush().ok());
  }
  Db::Options options = SmallDb();
  options.data_dir = dir;
  auto db = Db::Open(options);
  ASSERT_TRUE(db.ok());
  EXPECT_FALSE(db.value()->Get("a").has_value());
}

TEST(Db, DurableCompactRewritesManifest) {
  const std::string dir = ::testing::TempDir() + "/aster_db_compact";
  std::filesystem::remove_all(dir);
  Db::Options options = SmallDb();
  options.data_dir = dir;
  options.wal_sync = SyncPolicy::kNever;
  auto db = Db::Open(options);
  ASSERT_TRUE(db.ok());
  ASSERT_TRUE(db.value()->Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.value()->Flush().ok());
  ASSERT_TRUE(db.value()->Upsert(MakeRow("b", {0.0f, 1.0f}, 2)).ok());
  ASSERT_TRUE(db.value()->Flush().ok());
  ASSERT_EQ(db.value()->segment_count(), 2u);
  ASSERT_TRUE(db.value()->Compact().ok());
  EXPECT_EQ(db.value()->segment_count(), 1u);

  // Reopen and confirm both rows still visible from compacted SSTable.
  db.value().reset();
  auto reopened = Db::Open(options);
  ASSERT_TRUE(reopened.ok());
  EXPECT_EQ(reopened.value()->segment_count(), 1u);
  EXPECT_TRUE(reopened.value()->Get("a").has_value());
  EXPECT_TRUE(reopened.value()->Get("b").has_value());
}

TEST(Db, TagFilterRequiresAllTags) {
  Db db(SmallDb());
  ASSERT_TRUE(db.Upsert(MakeRow("x", {1.0f, 0.0f}, 1, {"red"})).ok());
  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.tags = {"red", "sale"};
  EXPECT_TRUE(db.Search(req).empty());
}

TEST(Db, FilteredSearchMatchesExactSemanticsOnSegment) {
  // Many near-query rows without the filter tag; one far tagged row.
  // Unfiltered top-k never sees the tagged row; bitmap-driven filtered
  // search must still return it (docs/indexing.md §7).
  Db db(SmallDb());
  for (int i = 0; i < 40; ++i) {
    ASSERT_TRUE(db.Upsert(MakeRow("near-" + std::to_string(i),
                                  {1.0f, static_cast<float>(i) * 0.001f},
                                  static_cast<Timestamp>(i + 1)))
                    .ok());
  }
  ASSERT_TRUE(db.Upsert(MakeRow("tagged", {-1.0f, 0.0f}, 100, {"rare"})).ok());
  ASSERT_TRUE(db.Flush().ok());

  SearchRequest unfiltered;
  unfiltered.vector = {1.0f, 0.0f};
  unfiltered.top_k = 5;
  auto plain = db.Search(unfiltered);
  ASSERT_FALSE(plain.empty());
  for (const auto& hit : plain) {
    EXPECT_NE(hit.id, "tagged");
  }

  SearchRequest filtered;
  filtered.vector = {1.0f, 0.0f};
  filtered.top_k = 5;
  filtered.tags = {"rare"};
  auto hits = db.Search(filtered);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, "tagged");
}

TEST(Db, AdaptiveFetchKUsedForSelectiveFilter) {
  // Fixture where σ is low enough that AdaptiveFetchK exceeds BaseFetchK.
  // Pin the policy function against the segment tag index selectivity.
  std::vector<Row> rows;
  for (int i = 0; i < 100; ++i) {
    Row row;
    row.id = "r" + std::to_string(i);
    row.vector = {1.0f, 0.0f};
    row.timestamp = static_cast<Timestamp>(i + 1);
    if (i == 0) row.tags = {"needle"};
    rows.push_back(std::move(row));
  }
  auto segment = Segment::Build(1, Metric::kL2, std::move(rows));
  const double sigma = segment->tag_index().Selectivity({"needle"});
  EXPECT_DOUBLE_EQ(sigma, 0.01);
  const uint32_t k = 10;
  const uint32_t ef = 128;
  EXPECT_GT(AdaptiveFetchK(k, ef, sigma), BaseFetchK(k));
  EXPECT_EQ(AdaptiveFetchK(k, ef, sigma), ef);

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.top_k = k;
  req.ef_search = ef;
  req.tags = {"needle"};
  Db db(SmallDb());
  for (const Row& row : segment->MaterializedRows()) {
    ASSERT_TRUE(db.Upsert(row).ok());
  }
  ASSERT_TRUE(db.Flush().ok());
  auto hits = db.Search(req);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, "r0");
}

TEST(Db, TombstoneUpsertAllowedWithoutDimension) {
  Db db(SmallDb());
  ASSERT_TRUE(db.Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
  // Delete path uses tombstone with empty vector.
  ASSERT_TRUE(db.Delete("a", 2).ok());
  EXPECT_FALSE(db.Get("a").has_value());
}

TEST(Db, CorruptWalRowIsBoundsChecked) {
  // Open a durable db, write one row, then corrupt the WAL to verify that
  // DecodeRow returns Corruption rather than reading out-of-bounds.
  const std::string dir = ::testing::TempDir() + "/aster_db_corrupt_wal";
  std::filesystem::remove_all(dir);
  Db::Options options;
  options.dimension = 2;
  options.metric = Metric::kL2;
  options.data_dir = dir;
  options.wal_sync = SyncPolicy::kNever;
  {
    auto db = Db::Open(options);
    ASSERT_TRUE(db.ok());
    ASSERT_TRUE(db.value()->Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
  }
  // Truncate the WAL to create a torn record.
  const std::string wal_path = dir + "/WAL";
  {
    std::FILE* f = std::fopen(wal_path.c_str(), "r+b");
    ASSERT_TRUE(f != nullptr);
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    ASSERT_GT(sz, 0);
    ::ftruncate(::fileno(f), sz / 2);
    std::fclose(f);
  }
  // Open should succeed (partial WAL is tolerated — torn record is silently
  // dropped, matching the same behaviour as ReplayWal's CRC stop).
  auto reopened = Db::Open(options);
  EXPECT_TRUE(reopened.ok());

  // Also verify a checksum-valid but malformed payload is rejected by
  // DecodeRow.
  ::remove(wal_path.c_str());
  auto wal = WalWriter::Open(wal_path, SyncPolicy::kNever);
  ASSERT_TRUE(wal.ok());
  std::string corrupt(4, static_cast<char>(0xff));  // id_len=0xffffffff
  ASSERT_TRUE(wal.value().Append(corrupt).ok());
  auto bad = Db::Open(options);
  EXPECT_FALSE(bad.ok());
  EXPECT_EQ(bad.status().code(), StatusCode::kCorruption);
}

TEST(Db, CompactRemovesOrphanedSSTables) {
  const std::string dir = ::testing::TempDir() + "/aster_db_compact_cleanup";
  std::filesystem::remove_all(dir);
  Db::Options options;
  options.dimension = 2;
  options.metric = Metric::kL2;
  options.data_dir = dir;
  options.wal_sync = SyncPolicy::kNever;
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;  // disable auto-compact

  auto db = Db::Open(options);
  ASSERT_TRUE(db.ok());
  ASSERT_TRUE(db.value()->Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.value()->Flush().ok());
  ASSERT_TRUE(db.value()->Upsert(MakeRow("b", {0.0f, 1.0f}, 2)).ok());
  ASSERT_TRUE(db.value()->Flush().ok());
  ASSERT_EQ(db.value()->segment_count(), 2u);

  // Both SSTable files must exist before compaction.
  EXPECT_EQ(access((dir + "/seg_000001.ast").c_str(), F_OK), 0);
  EXPECT_EQ(access((dir + "/seg_000002.ast").c_str(), F_OK), 0);

  ASSERT_TRUE(db.value()->Compact().ok());
  ASSERT_EQ(db.value()->segment_count(), 1u);

  // After compaction the old SSTable files must have been deleted.
  EXPECT_NE(access((dir + "/seg_000001.ast").c_str(), F_OK), 0);
  EXPECT_NE(access((dir + "/seg_000002.ast").c_str(), F_OK), 0);
  // The merged SSTable must be present.
  EXPECT_EQ(access((dir + "/seg_000003.ast").c_str(), F_OK), 0);
}

TEST(Db, CompactPurgesTombstonesInSingleSegment) {
  const std::string dir = ::testing::TempDir() + "/aster_db_single_tomb";
  std::filesystem::remove_all(dir);
  Db::Options options = SmallDb();
  options.data_dir = dir;
  options.wal_sync = SyncPolicy::kNever;
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;

  auto db = Db::Open(options);
  ASSERT_TRUE(db.ok());
  ASSERT_TRUE(db.value()->Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.value()->Delete("a", 2).ok());
  ASSERT_TRUE(db.value()->Flush().ok());
  ASSERT_EQ(db.value()->segment_count(), 1u);
  EXPECT_EQ(db.value()->approximate_row_count(), 1u);  // tombstone retained
  EXPECT_EQ(access((dir + "/seg_000001.ast").c_str(), F_OK), 0);

  ASSERT_TRUE(db.value()->Compact().ok());
  EXPECT_EQ(db.value()->segment_count(), 0u);
  EXPECT_EQ(db.value()->approximate_row_count(), 0u);
  EXPECT_NE(access((dir + "/seg_000001.ast").c_str(), F_OK), 0);
}

TEST(Db, OpenGarbageCollectsOrphanSegmentsAndTmp) {
  const std::string dir = ::testing::TempDir() + "/aster_db_orphan_gc";
  std::filesystem::remove_all(dir);
  Db::Options options = SmallDb();
  options.data_dir = dir;
  options.wal_sync = SyncPolicy::kNever;

  {
    auto db = Db::Open(options);
    ASSERT_TRUE(db.ok());
    ASSERT_TRUE(db.value()->Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
    ASSERT_TRUE(db.value()->Flush().ok());
  }

  // Simulate a crashed flush/compaction leaving orphans behind.
  {
    std::FILE* f = std::fopen((dir + "/seg_009999.ast").c_str(), "wb");
    ASSERT_NE(f, nullptr);
    std::fputs("orphan", f);
    std::fclose(f);
  }
  {
    std::FILE* f = std::fopen((dir + "/seg_000001.ast.tmp").c_str(), "wb");
    ASSERT_NE(f, nullptr);
    std::fputs("tmp", f);
    std::fclose(f);
  }
  {
    std::FILE* f = std::fopen((dir + "/MANIFEST.tmp").c_str(), "wb");
    ASSERT_NE(f, nullptr);
    std::fputs("tmp", f);
    std::fclose(f);
  }

  auto reopened = Db::Open(options);
  ASSERT_TRUE(reopened.ok());
  EXPECT_TRUE(reopened.value()->Get("a").has_value());
  EXPECT_EQ(access((dir + "/seg_000001.ast").c_str(), F_OK), 0);
  EXPECT_NE(access((dir + "/seg_009999.ast").c_str(), F_OK), 0);
  EXPECT_NE(access((dir + "/seg_000001.ast.tmp").c_str(), F_OK), 0);
  EXPECT_NE(access((dir + "/MANIFEST.tmp").c_str(), F_OK), 0);
}

TEST(Db, SizeTieredMergesWhenTierThresholdHit) {
  Db::Options options = SmallDb();
  options.compaction_tier_threshold = 4;
  options.compaction_bucket_ratio = 4;
  options.max_segments_before_compact = 0;  // size-tiered only
  Db db(options);

  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(
        db.Upsert(MakeRow("r" + std::to_string(i), {1.0f, 0.0f}, i + 1)).ok());
    ASSERT_TRUE(db.Flush().ok());
  }
  EXPECT_EQ(db.segment_count(), 3u);

  ASSERT_TRUE(db.Upsert(MakeRow("r3", {0.0f, 1.0f}, 4)).ok());
  ASSERT_TRUE(db.Flush().ok());
  // Fourth same-sized flush trips a tier merge into one larger segment.
  EXPECT_EQ(db.segment_count(), 1u);
  EXPECT_TRUE(db.Get("r0").has_value());
  EXPECT_TRUE(db.Get("r3").has_value());
}

TEST(Db, SizeTieredBoundsSegmentCountUnderWriteSoak) {
  Db::Options options = SmallDb();
  options.memtable_flush_bytes = 32;  // force many small flushes
  options.compaction_tier_threshold = 4;
  options.max_segments_before_compact = 0;
  Db db(options);

  constexpr int kWrites = 200;
  size_t peak_segments = 0;
  for (int i = 0; i < kWrites; ++i) {
    ASSERT_TRUE(
        db.Upsert(MakeRow("w" + std::to_string(i), {1.0f, 0.0f}, i + 1)).ok());
    // Drain background flush so each tiny memtable seals promptly.
    for (int j = 0; j < 50 && db.memtable_rows() != 0; ++j) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (db.memtable_rows() != 0) {
      ASSERT_TRUE(db.Flush().ok());
    }
    peak_segments = std::max(peak_segments, db.segment_count());
  }
  if (db.memtable_rows() != 0) {
    ASSERT_TRUE(db.Flush().ok());
  }
  peak_segments = std::max(peak_segments, db.segment_count());

  // Without compaction, ~200 flush-sized segments would accumulate.
  // Size-tiered keeps live fan-out O(threshold × tiers).
  EXPECT_LT(db.segment_count(), 20u);
  EXPECT_LT(peak_segments, 20u);
  EXPECT_TRUE(db.Get("w0").has_value());
  EXPECT_TRUE(db.Get("w199").has_value());
}

TEST(Db, SizeTieredPartialMergeLeavesOlderTierIntact) {
  Db::Options options = SmallDb();
  options.compaction_tier_threshold = 4;
  options.max_segments_before_compact = 0;
  Db db(options);

  // One segment larger than all that a later L0 merge takes, which must
  // survive it.
  for (int i = 0; i < 8; ++i) {
    ASSERT_TRUE(
        db.Upsert(MakeRow("big" + std::to_string(i), {1.0f, 0.0f}, i + 1))
            .ok());
  }
  ASSERT_TRUE(db.Flush().ok());
  EXPECT_EQ(db.segment_count(), 1u);

  for (int i = 0; i < 4; ++i) {
    ASSERT_TRUE(
        db.Upsert(MakeRow("s" + std::to_string(i), {0.0f, 1.0f}, 10 + i)).ok());
    ASSERT_TRUE(db.Flush().ok());
  }
  // Four size-1 segments merge; the size-8 segment stays.
  EXPECT_EQ(db.segment_count(), 2u);
  EXPECT_TRUE(db.Get("big0").has_value());
  EXPECT_TRUE(db.Get("s3").has_value());
}

// An indexed segment that is not larger than the merged ones joins them.
TEST(Db, SizeTieredMergeTakesIndexedSegmentAlong) {
  Db::Options options = SmallDb();
  options.compaction_tier_threshold = 4;
  options.max_segments_before_compact = 0;
  Db db(options);
  const auto add = [&](const std::string& id, float x) {
    ASSERT_TRUE(db.Upsert(MakeRow(id, {x, 1.0f}, 1)).ok());
  };
  for (int i = 0; i < 4; ++i) add("old" + std::to_string(i), i);
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.BuildPendingIndexes().ok());
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(db.segment_count(), 1u + i);
    add("new" + std::to_string(i), 10.0f + i);
    ASSERT_TRUE(db.Flush().ok());
  }
  EXPECT_EQ(db.segment_count(), 1u);
  ASSERT_TRUE(db.BuildPendingIndexes().ok());
  for (int i = 0; i < 4; ++i) {
    EXPECT_TRUE(db.Get("old" + std::to_string(i)).has_value());
    EXPECT_TRUE(db.Get("new" + std::to_string(i)).has_value());
  }
}

// Vectors that do not fit into the memory: the graph is built from a smaller
// copy of them, which leaves no file behind.
TEST(Db, BuildsGraphsLargerThanMemory) {
  const std::string dir = ::testing::TempDir() + "/aster_db_small_memory";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  SetUsableMemory(1 << 20);
  std::mt19937 rng(7);
  std::normal_distribution<float> normal;
  std::vector<std::vector<float>> vectors(6000, std::vector<float>(48));
  for (auto& v : vectors) {
    for (float& x : v) x = normal(rng);
  }
  for (const Metric metric : {Metric::kL2, Metric::kCosine}) {
    Db::Options options;
    options.dimension = 48;
    options.metric = metric;
    options.hnsw_params.ef_construction = 100;
    options.data_dir = dir + "/" + std::to_string(static_cast<int>(metric));
    auto db = Db::Open(options);
    ASSERT_TRUE(db.ok()) << db.status().message();
    for (size_t i = 0; i < vectors.size(); ++i) {
      ASSERT_TRUE(
          db.value()->Upsert(MakeRow(std::to_string(i), vectors[i], 1)).ok());
      if (i == 3000) ASSERT_TRUE(db.value()->Flush().ok());
    }
    ASSERT_TRUE(db.value()->Flush().ok());
    ASSERT_TRUE(db.value()->Compact().ok());
    ASSERT_TRUE(db.value()->BuildPendingIndexes().ok());
    size_t files = 0;
    for (const auto& f :
         std::filesystem::directory_iterator(options.data_dir + "/index")) {
      EXPECT_EQ(f.path().string().find(".codes"), std::string::npos);
      ++files;
    }
    // Nor are they merged into one that takes too much memory to index.
    EXPECT_GT(files, 1u);
    EXPECT_LT(files, 6u);
    int found = 0;
    for (size_t i = 0; i < vectors.size(); i += 20) {
      SearchRequest request;
      request.vector = vectors[i];
      request.top_k = 1;
      request.ef_search = 100;
      auto hits = db.value()->Search(request);
      ASSERT_EQ(hits.size(), 1u);
      found += hits[0].id == std::to_string(i);
      // Scores are those of the vectors as they are stored.
      EXPECT_NEAR(hits[0].score, metric == Metric::kL2 ? 0.0f : 1.0f, 1e-5f);
    }
    EXPECT_GE(found, 297);  // of 300
  }
  SetUsableMemory(0);
  std::filesystem::remove_all(dir);
}

// Segments left to the next merge get their graphs in the end, whatever comes
// in between.
TEST(Db, BulkLoadEndsWithEverySegmentIndexed) {
  Db::Options options;
  options.dimension = 8;
  options.memtable_flush_bytes = 64 << 10;
  options.idle_compaction_ms = 20;
  Db db(options);
  for (int i = 0; i < 20000; ++i) {
    std::vector<float> v(8);
    for (int d = 0; d < 8; ++d) v[d] = static_cast<float>((i * (d + 3)) % 997);
    ASSERT_TRUE(db.Upsert(MakeRow(std::to_string(i), v, i + 1)).ok());
  }
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.BuildPendingIndexes().ok());
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (db.idle_merge_pending() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_FALSE(db.idle_merge_pending());
  ASSERT_TRUE(db.BuildPendingIndexes().ok());
  EXPECT_EQ(db.approximate_row_count(), 20000u);
}

// NoResurrection in tla/: size-tiered partial merge must keep
// tombstones so an older live row in a non-participating segment cannot
// resurface; full Compact() may purge them.
TEST(Db, SizeTieredPartialMergeKeepsTombstonesFullCompactPurges) {
  Db::Options options = SmallDb();
  options.compaction_tier_threshold = 4;
  options.max_segments_before_compact = 0;
  Db db(options);

  // Older tier: live "victim" plus fillers (size 8).
  ASSERT_TRUE(db.Upsert(MakeRow("victim", {1.0f, 0.0f}, 1)).ok());
  for (int i = 0; i < 7; ++i) {
    ASSERT_TRUE(
        db.Upsert(MakeRow("big" + std::to_string(i), {1.0f, 0.0f}, 2 + i))
            .ok());
  }
  ASSERT_TRUE(db.Flush().ok());
  EXPECT_EQ(db.segment_count(), 1u);
  EXPECT_TRUE(db.Get("victim").has_value());

  // Newer tier: tombstone for victim, then three size-1 flushes to trip merge.
  ASSERT_TRUE(db.Delete("victim", 100).ok());
  ASSERT_TRUE(db.Flush().ok());
  EXPECT_FALSE(db.Get("victim").has_value());

  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(
        db.Upsert(MakeRow("s" + std::to_string(i), {0.0f, 1.0f}, 110 + i))
            .ok());
    ASSERT_TRUE(db.Flush().ok());
  }
  // Partial merge of the four size-1 segments; older size-8 segment remains.
  EXPECT_EQ(db.segment_count(), 2u);
  // Tombstone must still win — dropping it would resurrect victim@1.
  EXPECT_FALSE(db.Get("victim").has_value());
  EXPECT_TRUE(db.Get("s2").has_value());
  // Row count still accounts for the retained tombstone (+ older live copy).
  EXPECT_GE(db.approximate_row_count(), 12u);

  ASSERT_TRUE(db.Compact().ok());
  EXPECT_EQ(db.segment_count(), 1u);
  EXPECT_FALSE(db.Get("victim").has_value());
  EXPECT_TRUE(db.Get("s2").has_value());
  // Full-overlap purge dropped victim's tombstone (and shadowed big rows).
  EXPECT_EQ(db.approximate_row_count(), 10u);
}

#if ASTER_ENABLE_HNSW
// Flushed segments start PENDING (exact search); BuildPendingIndexes
// advances PENDING→BUILDING→READY and switches Search onto the HNSW graph.
TEST(Db, SegStatePendingThenReadySwitchesSearchPath) {
  Db::Options options = SmallDb();
  options.background_index_build = false;
  options.max_segments_before_compact = 0;
  Db db(options);

  ASSERT_TRUE(db.Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("b", {0.0f, 1.0f}, 2)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_EQ(db.segment_count(), 1u);

  auto states = db.segment_index_states();
  ASSERT_EQ(states.size(), 1u);
  EXPECT_EQ(states[0], SegState::kPending);
  EXPECT_FALSE(db.segment_uses_hnsw()[0]);

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.top_k = 1;
  req.ef_search = 64;
  auto pending_hits = db.Search(req);
  ASSERT_EQ(pending_hits.size(), 1u);
  EXPECT_EQ(pending_hits[0].id, "a");

  ASSERT_TRUE(db.BuildPendingIndexes().ok());
  states = db.segment_index_states();
  ASSERT_EQ(states.size(), 1u);
  EXPECT_EQ(states[0], SegState::kReady);
  EXPECT_TRUE(db.segment_uses_hnsw()[0]);

  auto ready_hits = db.Search(req);
  ASSERT_EQ(ready_hits.size(), 1u);
  EXPECT_EQ(ready_hits[0].id, "a");
}

TEST(Db, BackgroundIndexBuildReachesReady) {
  Db::Options options = SmallDb();
  options.background_index_build = true;
  options.max_segments_before_compact = 0;
  Db db(options);

  ASSERT_TRUE(db.Upsert(MakeRow("x", {1.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.Flush().ok());

  bool ready = false;
  for (int i = 0; i < 200; ++i) {
    auto states = db.segment_index_states();
    if (!states.empty() && states[0] == SegState::kReady) {
      ready = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(ready);
  EXPECT_TRUE(db.segment_uses_hnsw()[0]);

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.top_k = 1;
  req.ef_search = 32;
  auto hits = db.Search(req);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, "x");
}

TEST(Db, DurableReadyGraphSurvivesReopen) {
  const std::string dir = ::testing::TempDir() + "/aster_m2t04_hnsw";
  std::filesystem::remove_all(dir);

  {
    Db::Options options = SmallDb();
    options.data_dir = dir;
    options.background_index_build = false;
    options.max_segments_before_compact = 0;
    options.wal_sync = SyncPolicy::kNever;
    auto db = Db::Open(options);
    ASSERT_TRUE(db.ok()) << db.status().message();
    ASSERT_TRUE(db.value()->Upsert(MakeRow("r", {1.0f, 0.0f}, 1)).ok());
    ASSERT_TRUE(db.value()->Flush().ok());
    ASSERT_TRUE(db.value()->BuildPendingIndexes().ok());
    EXPECT_EQ(db.value()->segment_index_states()[0], SegState::kReady);
  }

  Db::Options reopen = SmallDb();
  reopen.data_dir = dir;
  reopen.background_index_build = false;
  reopen.wal_sync = SyncPolicy::kNever;
  auto db = Db::Open(reopen);
  ASSERT_TRUE(db.ok()) << db.status().message();
  ASSERT_EQ(db.value()->segment_count(), 1u);
  EXPECT_EQ(db.value()->segment_index_states()[0], SegState::kReady);
  EXPECT_TRUE(db.value()->segment_uses_hnsw()[0]);

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.top_k = 1;
  auto hits = db.value()->Search(req);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, "r");
}

// Compact rebuilds one READY graph over live rows (no background
// index thread required). Deleted rows are not searchable after compact.
TEST(Db, CompactRebuildsSingleReadyGraphOverLiveRows) {
  Db::Options options = SmallDb();
  options.background_index_build = false;
  options.max_segments_before_compact = 0;
  options.compaction_tier_threshold = 0;
  Db db(options);

  ASSERT_TRUE(db.Upsert(MakeRow("a", {1.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("b", {0.0f, 1.0f}, 2)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Upsert(MakeRow("c", {0.5f, 0.5f}, 3)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_EQ(db.segment_count(), 2u);
  // Flushed segments stay PENDING without background builds.
  EXPECT_EQ(db.segment_index_states()[0], SegState::kPending);
  EXPECT_EQ(db.segment_index_states()[1], SegState::kPending);

  ASSERT_TRUE(db.Delete("b", 10).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Compact().ok());

  ASSERT_EQ(db.segment_count(), 1u);
  EXPECT_EQ(db.segment_index_states()[0], SegState::kReady);
  EXPECT_TRUE(db.segment_uses_hnsw()[0]);
  EXPECT_FALSE(db.Get("b").has_value());
  EXPECT_TRUE(db.Get("a").has_value());
  EXPECT_TRUE(db.Get("c").has_value());

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.top_k = 10;
  req.ef_search = 32;
  auto hits = db.Search(req);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "a");
  for (const auto& h : hits) {
    EXPECT_NE(h.id, "b");
  }
}

// Insert-into-largest can keep deleted ids as traversal ghosts.
// With staleness debt threshold = 0, compaction must force rebuild-from-rows.
TEST(Db, CompactInsertIntoLargestStalenessDebtForcesRebuild) {
  Db::Options options = SmallDb();
  options.background_index_build = false;
  options.max_segments_before_compact = 0;
  options.compaction_tier_threshold = 0;
  options.hnsw_compaction_insert_into_largest = true;
  options.hnsw_compaction_staleness_debt_threshold = 0.0;
  Db db(options);

  // Segment A: 4 live vectors.
  ASSERT_TRUE(db.Upsert(MakeRow("a0", {1.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("a1", {0.8f, 0.2f}, 2)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("a2", {0.2f, 0.8f}, 3)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("a3", {0.0f, 1.0f}, 4)).ok());
  ASSERT_TRUE(db.Flush().ok());

  // Segment B: tombstones for 2 of them.
  ASSERT_TRUE(db.Delete("a2", 100).ok());
  ASSERT_TRUE(db.Delete("a3", 100).ok());
  ASSERT_TRUE(db.Flush().ok());

  ASSERT_EQ(db.segment_count(), 2u);
  ASSERT_TRUE(db.Compact().ok());
  ASSERT_EQ(db.segment_count(), 1u);
  EXPECT_TRUE(db.segment_uses_hnsw()[0]);

  // Rebuild skips deleted ids → 2 live nodes.
  EXPECT_EQ(db.segment_hnsw_index_sizes()[0], 2u);

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.top_k = 2;
  req.ef_search = 64;
  auto hits = db.Search(req);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "a0");
  EXPECT_EQ(hits[1].id, "a1");
}

// Below the staleness threshold a compaction continues from the largest input
// graph. Deleted rows are unlinked from it instead of staying as ghosts.
TEST(Db, CompactInsertIntoLargestDropsDeletedNodes) {
  Db::Options options = SmallDb();
  options.background_index_build = false;
  options.max_segments_before_compact = 0;
  options.compaction_tier_threshold = 0;
  options.hnsw_compaction_insert_into_largest = true;
  options.hnsw_compaction_staleness_debt_threshold = 1.0;
  Db db(options);

  ASSERT_TRUE(db.Upsert(MakeRow("a0", {1.0f, 0.0f}, 1)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("a1", {0.8f, 0.2f}, 2)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("a2", {0.2f, 0.8f}, 3)).ok());
  ASSERT_TRUE(db.Upsert(MakeRow("a3", {0.0f, 1.0f}, 4)).ok());
  ASSERT_TRUE(db.Flush().ok());

  ASSERT_TRUE(db.Delete("a2", 100).ok());
  ASSERT_TRUE(db.Delete("a3", 100).ok());
  ASSERT_TRUE(db.Flush().ok());

  ASSERT_TRUE(db.Compact().ok());
  EXPECT_EQ(db.segment_count(), 1u);
  EXPECT_TRUE(db.segment_uses_hnsw()[0]);

  EXPECT_EQ(db.segment_hnsw_index_sizes()[0], 2u);

  SearchRequest req;
  req.vector = {1.0f, 0.0f};
  req.top_k = 2;
  req.ef_search = 64;
  auto hits = db.Search(req);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "a0");
  EXPECT_EQ(hits[1].id, "a1");
}
#endif  // ASTER_ENABLE_HNSW

TEST(Db, MemoryBudgetRejectsOversizedWrite) {
  Db::Options options = SmallDb();
  options.dimension = 0;  // allow large vectors for this budget check
  options.memory_budget_bytes = 64;
  options.memtable_flush_bytes = 1u << 30;
  Db db(options);

  Row huge = MakeRow("huge", std::vector<float>(64, 1.0f), 1);
  ASSERT_GT(EstimateRowBytes(huge), options.memory_budget_bytes);

  Status st = db.Upsert(std::move(huge));
  ASSERT_FALSE(st.ok());
  EXPECT_EQ(st.code(), StatusCode::kResourceExhausted);
  EXPECT_EQ(st.message(), "memory budget exceeded");
  EXPECT_EQ(db.memtable_rows(), 0u);
  EXPECT_EQ(db.approximate_write_memory_bytes(), 0u);
}

TEST(Db, MemoryBudgetFlushReclaimsThenAccepts) {
  Db::Options options = SmallDb();
  // Budget fits a few small rows but not many without a flush.
  options.memory_budget_bytes = 512;
  options.memtable_flush_bytes = 1u << 30;  // size trigger off
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;
  Db db(options);

  int accepted = 0;
  for (int i = 0; i < 40; ++i) {
    Status st =
        db.Upsert(MakeRow("r" + std::to_string(i), {1.0f, 0.0f}, i + 1));
    if (!st.ok()) {
      EXPECT_EQ(st.code(), StatusCode::kResourceExhausted);
      break;
    }
    ++accepted;
    EXPECT_LE(db.approximate_write_memory_bytes(), options.memory_budget_bytes);
  }
  // Synchronous flush inside EnsureWriteMemory should keep accepting until
  // a single row cannot fit — with these sizes all rows fit after flush.
  EXPECT_GE(accepted, 40);
  EXPECT_LE(db.approximate_write_memory_bytes(), options.memory_budget_bytes);
}

TEST(Db, MemoryBudgetBoundedUnderWriteSoak) {
  Db::Options options = SmallDb();
  options.memory_budget_bytes = 4096;
  options.memtable_flush_bytes = 512;
  options.compaction_tier_threshold = 4;
  options.max_segments_before_compact = 0;
  Db db(options);

  constexpr int kWrites = 300;
  size_t peak_write_mem = 0;
  size_t rejected = 0;
  for (int i = 0; i < kWrites; ++i) {
    // Rotate over a small key set so flushes + LWW keep working set bounded.
    const std::string id = "k" + std::to_string(i % 16);
    Status st =
        db.Upsert(MakeRow(id, {1.0f, 0.0f}, static_cast<Timestamp>(i + 1)));
    if (!st.ok()) {
      EXPECT_EQ(st.code(), StatusCode::kResourceExhausted);
      ++rejected;
      continue;
    }
    peak_write_mem =
        std::max(peak_write_mem, db.approximate_write_memory_bytes());
    EXPECT_LE(db.approximate_write_memory_bytes(), options.memory_budget_bytes);
  }

  // Drain any pending background flush.
  if (db.memtable_rows() != 0) {
    ASSERT_TRUE(db.Flush().ok());
  }
  peak_write_mem =
      std::max(peak_write_mem, db.approximate_write_memory_bytes());

  EXPECT_LE(peak_write_mem, options.memory_budget_bytes);
  EXPECT_EQ(rejected, 0u);
  EXPECT_TRUE(db.Get("k0").has_value());
}

// What replicas in a cluster use: versions, deletes included, without the
// vectors.
TEST(DbTest, ReplicasCompareAndMergeRows) {
  Timestamp purge_before = 0;
  Db::Options options;
  options.dimension = 2;
  options.metric = Metric::kL2;
  options.resource_limits.max_vectors = 1;
  options.purge_tombstones_before = [&] { return purge_before; };
  Db db(options);
  Row dead = MakeRow("dead", {0, 0}, 20);
  dead.tombstone = true;
  // Limits are for clients.
  ASSERT_TRUE(db.Merge({MakeRow("a", {1, 0}, 10), MakeRow("b", {2, 0}, 11),
                        MakeRow("dead", {0, 0}, 5), dead})
                  .ok());
  ASSERT_TRUE(db.Flush().ok());
  // An older version from another replica changes nothing.
  ASSERT_TRUE(
      db.Merge({MakeRow("a", {9, 0}, 9), MakeRow("b", {3, 0}, 12)}).ok());
  const auto rows = [&] {
    std::map<std::string, std::pair<Timestamp, bool>> out;
    db.ForEachRow(
        [&](std::string_view id, const RowStamp& stamp, bool tombstone) {
          EXPECT_TRUE(
              out.emplace(id, std::pair(stamp.timestamp, tombstone)).second);
        });
    return out;
  };
  const std::map<std::string, std::pair<Timestamp, bool>> all = {
      {"a", {10, false}}, {"b", {12, false}}, {"dead", {20, true}}};
  EXPECT_EQ(rows(), all);
  const std::vector<RowId> ids = {"b", "none", "dead"};
  const auto states = db.States(ids);
  ASSERT_EQ(states.size(), 3u);
  EXPECT_EQ(states[0].stamp.timestamp, 12);
  EXPECT_FALSE(states[1].found);
  EXPECT_TRUE(states[2].found && states[2].tombstone);

  // A delete stays until every replica knows of it.
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Compact().ok());
  EXPECT_EQ(rows(), all);
  purge_before = 21;
  ASSERT_TRUE(db.Merge({MakeRow("c", {4, 0}, 30)}).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Compact().ok());
  EXPECT_EQ(rows().count("dead"), 0u);

  SearchRequest request;
  request.vector = {1, 0};
  request.exclude = "a";
  request.top_k = 2;
  const auto hits = db.Search(request);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "b");
  EXPECT_EQ(hits[0].stamp.timestamp, 12);
}

}  // namespace
// Asking for a large part of a collection compares everything, so nothing is
// missed.
TEST(Db, WideSearchesAreExact) {
  Db::Options options;
  options.dimension = 16;
  options.metric = Metric::kL2;
  Db db(options);
  std::mt19937 rng(3);
  std::normal_distribution<float> normal;
  std::vector<std::vector<float>> all;
  for (int i = 0; i < 8000; ++i) {
    std::vector<float> v(16);
    for (float& x : v) x = normal(rng);
    all.push_back(v);
    ASSERT_TRUE(
        db.Upsert({.id = std::to_string(i), .vector = v, .timestamp = 1}).ok());
  }
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.BuildPendingIndexes().ok());
  const std::vector<float> query(16, 0.1f);
  std::vector<std::pair<float, int>> exact;
  for (int i = 0; i < 8000; ++i) {
    exact.push_back({-Score(Metric::kL2, query, all[i]), i});
  }
  std::sort(exact.begin(), exact.end());
  const auto hits = db.TrySearch({.vector = query, .top_k = 2000});
  ASSERT_TRUE(hits.ok());
  ASSERT_EQ(hits.value().size(), 2000u);
  for (size_t i = 0; i < 2000; ++i) {
    ASSERT_EQ(hits.value()[i].id, std::to_string(exact[i].second)) << i;
  }
}

}  // namespace aster
