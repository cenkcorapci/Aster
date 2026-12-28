// Readers, writers and background work at the same time, plus the write-path
// behaviour that depends on it. Run it under --config=tsan and --config=asan
// after touching aster/db.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "aster/db/db.h"
#include "aster/db/db_test_util.h"

namespace aster {
namespace {

using std::chrono::milliseconds;

Db::Options BaseOptions() {
  Db::Options options;
  options.dimension = 4;
  options.metric = Metric::kL2;
  options.hnsw_params = {.m = 8, .ef_construction = 48};
  return options;
}

std::unique_ptr<Db> OpenOrDie(Db::Options options) {
  auto opened = Db::Open(std::move(options));
  EXPECT_TRUE(opened.ok()) << opened.status().message();
  return opened.ok() ? std::move(opened).value() : nullptr;
}

struct StressConfig {
  const char* name;
  bool durable;
  SyncPolicy sync;
  VectorEncoding encoding;
};

class DbStress : public ::testing::TestWithParam<StressConfig> {};

// Every key has one writer, which publishes a version once it is acknowledged.
// A read that starts afterwards must see that version or a later one, whatever
// flush, compaction and index builds are doing (tla SearchCompleteness,
// SnapshotReadSafe).
TEST_P(DbStress, ReadersSeeEveryAcknowledgedWrite) {
  constexpr int kWriters = 3;
  constexpr int kReaders = 3;
  constexpr int kKeys = 80;
  constexpr int kWritesPerWriter = 2500;

  ScopedDir dir;
  Db::Options options = BaseOptions();
  options.dimension = 12;
  options.vector_encoding = GetParam().encoding;
  options.memtable_flush_bytes = 12000;
  options.compaction_tier_threshold = 3;
  options.max_segments_before_compact = 5;
  options.idle_compaction_ms = 1;
  options.hnsw_compaction_insert_into_largest = true;
  std::unique_ptr<Db> db;
  if (GetParam().durable) {
    options.data_dir = dir.path();
    options.wal_sync = GetParam().sync;
    db = OpenOrDie(options);
    ASSERT_NE(db, nullptr);
  } else {
    db = std::make_unique<Db>(options);
  }

  // +version: live. -version: deleted. 0: never written.
  std::atomic<int64_t> acked[kWriters][kKeys] = {};
  const auto id_of = [](int w, int k) {
    return "w" + std::to_string(w) + "k" + std::to_string(k);
  };
  // Far enough apart that int8 rounding cannot confuse two keys.
  std::vector<std::vector<float>> vectors(kWriters * kKeys);
  std::mt19937 vector_rng(5);
  std::normal_distribution<float> normal;
  for (auto& v : vectors) {
    for (int d = 0; d < 12; ++d) v.push_back(normal(vector_rng));
  }
  const auto vector_of = [&](int w, int k) { return vectors[w * kKeys + k]; };

  std::atomic<int> writing{kWriters};
  std::atomic<int64_t> reads{0};
  std::vector<std::thread> threads;
  for (int w = 0; w < kWriters; ++w) {
    threads.emplace_back([&, w] {
      std::mt19937 rng(w + 1);
      for (int64_t version = 1; version <= kWritesPerWriter; ++version) {
        const int k = static_cast<int>(rng() % kKeys);
        const auto ts = static_cast<Timestamp>(version);
        const bool remove = rng() % 5 == 0;
        const Status st =
            remove ? db->Delete(id_of(w, k), ts)
                   : db->Upsert(TestRow(id_of(w, k), vector_of(w, k), ts));
        ASSERT_TRUE(st.ok()) << st.message();
        acked[w][k].store(remove ? -version : version);
      }
      --writing;
    });
  }
  for (int r = 0; r < kReaders; ++r) {
    threads.emplace_back([&, r] {
      std::mt19937 rng(100 + r);
      while (writing.load() > 0) {
        const int w = static_cast<int>(rng() % kWriters);
        const int k = static_cast<int>(rng() % kKeys);
        const int64_t before = acked[w][k].load();
        const auto version = static_cast<Timestamp>(std::abs(before));
        const Row row = db->GetRaw(id_of(w, k));
        SearchRequest request;
        request.vector = vector_of(w, k);
        request.top_k = 1 + rng() % 30;
        request.ef_search = 256;
        const auto hits = db->Search(request);
        const bool unchanged = acked[w][k].load() == before;
        ++reads;

        std::set<std::string> seen;
        for (size_t i = 0; i < hits.size(); ++i) {
          EXPECT_TRUE(seen.insert(hits[i].id).second) << "twice " << hits[i].id;
          if (i > 0) EXPECT_GE(hits[i - 1].score, hits[i].score);
        }
        // A forgotten tombstone reads as "never written".
        const bool absent = row.tombstone && row.timestamp == 0;
        if (!absent) EXPECT_GE(row.timestamp, version);
        if (unchanged && before > 0) {
          // The next write may be applied but not acknowledged yet.
          if (row.timestamp == version) {
            EXPECT_FALSE(row.tombstone);
            ASSERT_EQ(row.vector.size(), 12u);
          }
          const bool still = db->GetRaw(id_of(w, k)).timestamp == version;
          if (still) {
            ASSERT_FALSE(hits.empty());
            EXPECT_EQ(hits[0].id, id_of(w, k));
            EXPECT_NEAR(hits[0].score, 0.0f, 0.02f);
          }
        }
        if (unchanged && before < 0 && row.timestamp == version) {
          EXPECT_TRUE(row.tombstone);
        }
        if (::testing::Test::HasFailure()) return;
      }
    });
  }
  while (writing.load() > 0) {
    EXPECT_TRUE(db->Flush().ok());
    EXPECT_TRUE(db->BuildPendingIndexes().ok());
    std::this_thread::sleep_for(milliseconds(3));
    EXPECT_TRUE(db->Compact().ok());
    std::this_thread::sleep_for(milliseconds(3));
  }
  for (auto& t : threads) t.join();
  EXPECT_GT(reads.load(), 0);

  const auto check_final = [&](const Db& final_db) {
    for (int w = 0; w < kWriters; ++w) {
      for (int k = 0; k < kKeys; ++k) {
        const int64_t version = acked[w][k].load();
        const auto row = final_db.Get(id_of(w, k));
        ASSERT_EQ(row.has_value(), version > 0) << id_of(w, k);
        if (row) EXPECT_EQ(row->timestamp, static_cast<Timestamp>(version));
      }
    }
  };
  check_final(*db);
  if (GetParam().durable) {
    db.reset();
    db = OpenOrDie(options);
    ASSERT_NE(db, nullptr);
    check_final(*db);
  }
}

INSTANTIATE_TEST_SUITE_P(
    All, DbStress,
    ::testing::Values(
        StressConfig{"Memory", false, SyncPolicy::kNever,
                     VectorEncoding::kFloat32},
        StressConfig{"MemoryInt8", false, SyncPolicy::kNever,
                     VectorEncoding::kInt8Sq},
        StressConfig{"DurableEveryMs", true, SyncPolicy::kEveryMs,
                     VectorEncoding::kFloat32},
        StressConfig{"DurableNoSync", true, SyncPolicy::kNever,
                     VectorEncoding::kInt8Sq}),
    [](const auto& info) { return info.param.name; });

TEST(DbWrite, ConcurrentSyncedWritersLoseNothing) {
  constexpr int kThreads = 8;
  constexpr int kEach = 40;
  ScopedDir dir;
  Db::Options options = BaseOptions();
  options.data_dir = dir.path();
  options.wal_sync = SyncPolicy::kAlways;
  options.memtable_flush_bytes = 8000;
  auto db = OpenOrDie(options);
  ASSERT_NE(db, nullptr);
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < kEach; ++i) {
        const std::string id = std::to_string(t) + "/" + std::to_string(i);
        ASSERT_TRUE(
            db->Upsert(TestRow(id, {1, 2, static_cast<float>(i), 4}, 1)).ok());
        ASSERT_TRUE(db->Get(id).has_value()) << id;
      }
    });
  }
  for (auto& t : threads) t.join();
  db.reset();
  db = OpenOrDie(options);
  ASSERT_NE(db, nullptr);
  for (int t = 0; t < kThreads; ++t) {
    for (int i = 0; i < kEach; ++i) {
      const std::string id = std::to_string(t) + "/" + std::to_string(i);
      EXPECT_TRUE(db->Get(id).has_value()) << id;
    }
  }
}

TEST(DbWrite, BatchIsAppliedAndSurvivesReopen) {
  ScopedDir dir;
  Db::Options options = BaseOptions();
  options.data_dir = dir.path();
  auto db = OpenOrDie(options);
  ASSERT_NE(db, nullptr);
  std::vector<Row> rows;
  for (int i = 0; i < 1000; ++i) {
    rows.push_back(TestRow("r" + std::to_string(i),
                           {static_cast<float>(i), 0, 0, 0}, 5));
  }
  Row tombstone;
  tombstone.id = "r7";
  tombstone.timestamp = 6;
  tombstone.tombstone = true;
  rows.push_back(tombstone);
  ASSERT_TRUE(db->UpsertBatch(rows).ok());
  EXPECT_TRUE(db->UpsertBatch({}).ok());

  for (int pass = 0; pass < 2; ++pass) {
    EXPECT_EQ(db->memtable_rows(), 1000u);
    EXPECT_FALSE(db->Get("r7").has_value());
    ASSERT_TRUE(db->Get("r999").has_value());
    EXPECT_EQ(db->Get("r999")->vector[0], 999.0f);
    db.reset();
    db = OpenOrDie(options);
    ASSERT_NE(db, nullptr);
  }
}

TEST(DbWrite, BatchWithAWrongDimensionIsRejectedAsAWhole) {
  Db db(BaseOptions());
  std::vector<Row> rows = {TestRow("ok", {1, 2, 3, 4}, 1),
                           TestRow("short", {1, 2, 3}, 1)};
  const Status st = db.UpsertBatch(rows);
  EXPECT_EQ(st.code(), StatusCode::kInvalidArgument);
  EXPECT_EQ(db.memtable_rows(), 0u);
}

TEST(DbWrite, QuotaStopsABatchAtTheFirstRefusedRow) {
  Db::Options options = BaseOptions();
  options.resource_limits.max_vectors = 2;
  Db db(options);
  const Status st = db.UpsertBatch({TestRow("a", {1, 0, 0, 0}, 1),
                                    TestRow("b", {2, 0, 0, 0}, 1),
                                    TestRow("a", {3, 0, 0, 0}, 2),
                                    TestRow("c", {4, 0, 0, 0}, 1),
                                    TestRow("d", {5, 0, 0, 0}, 1)});
  EXPECT_EQ(st.code(), StatusCode::kResourceExhausted);
  EXPECT_EQ(st.message(), "max vectors exceeded");
  EXPECT_EQ(db.Get("a")->vector[0], 3.0f);
  EXPECT_TRUE(db.Get("b").has_value());
  EXPECT_FALSE(db.Get("c").has_value());
}

TEST(DbWrite, QuotaHoldsUnderConcurrentWriters) {
  Db::Options options = BaseOptions();
  options.resource_limits.max_vectors = 100;
  options.memtable_flush_bytes = 4000;
  options.compaction_tier_threshold = 2;
  Db db(options);
  std::atomic<int> accepted{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 60; ++i) {
        Row row = TestRow(std::to_string(t * 1000 + i), {1, 2, 3, 4}, 1);
        if (db.Upsert(std::move(row)).ok()) ++accepted;
      }
    });
  }
  for (auto& t : threads) t.join();
  EXPECT_EQ(accepted.load(), 100);
  ASSERT_TRUE(db.Compact().ok());
  EXPECT_FALSE(db.Upsert(TestRow("one more", {1, 2, 3, 4}, 1)).ok());
  // An update is fine. The first row accepted was the first of some thread.
  std::string stored;
  for (int t = 0; t < 4 && stored.empty(); ++t) {
    if (db.Get(std::to_string(t * 1000))) stored = std::to_string(t * 1000);
  }
  ASSERT_FALSE(stored.empty());
  EXPECT_TRUE(db.Upsert(TestRow(stored, {9, 2, 3, 4}, 2)).ok());
}

// Makes every flush fail while it exists: the segment's temporary file cannot
// be created because a directory has its name.
class FlushBlocker {
 public:
  FlushBlocker(const ScopedDir& dir, int first, int count) {
    for (int i = first; i < first + count; ++i) {
      char name[32];
      std::snprintf(name, sizeof(name), "seg_%06d.ast.tmp", i);
      std::filesystem::create_directory(dir.file(name));
      paths_.push_back(dir.file(name));
    }
  }
  ~FlushBlocker() {
    std::error_code ignored;
    for (const auto& path : paths_) std::filesystem::remove(path, ignored);
  }

 private:
  std::vector<std::string> paths_;
};

TEST(DbWrite, FailingFlushesStallWritersButLoseNothing) {
  ScopedDir dir;
  Db::Options options = BaseOptions();
  options.data_dir = dir.path();
  options.wal_sync = SyncPolicy::kNever;
  options.memtable_flush_bytes = 2000;
  auto db = OpenOrDie(options);
  ASSERT_NE(db, nullptr);

  int written = 0;
  Status refused = Status::Ok();
  {
    FlushBlocker blocker(dir, 1, 3000);
    while (written < 2000) {
      refused = db->Upsert(TestRow("r" + std::to_string(written),
                                   {static_cast<float>(written), 0, 0, 0}, 1));
      if (!refused.ok()) break;
      ++written;
    }
    ASSERT_FALSE(refused.ok()) << "memory use would be unbounded";
    EXPECT_FALSE(db->Flush().ok());
    EXPECT_EQ(db->segment_count(), 0u);
    EXPECT_EQ(db->memtable_rows(), static_cast<size_t>(written));
    // The logs of the frozen memtables must still be there.
    EXPECT_TRUE(dir.has("WAL.1"));
    for (int i = 0; i < written; ++i) {
      ASSERT_TRUE(db->Get("r" + std::to_string(i)).has_value()) << i;
    }
    db.reset();  // cannot flush either
    EXPECT_TRUE(dir.has("WAL.1"));
    db = OpenOrDie(options);
    ASSERT_NE(db, nullptr);
  }

  // Everything acknowledged is back, and with the disk healthy again the
  // rotated logs go away.
  for (int pass = 0; pass < 2; ++pass) {
    for (int i = 0; i < written; ++i) {
      const auto row = db->Get("r" + std::to_string(i));
      ASSERT_TRUE(row.has_value()) << i;
      EXPECT_EQ(row->vector[0], static_cast<float>(i));
    }
    ASSERT_TRUE(db->Upsert(TestRow("later", {1, 1, 1, 1}, 1)).ok());
    ASSERT_TRUE(db->Flush().ok());
    EXPECT_EQ(db->memtable_rows(), 0u);
    EXPECT_FALSE(dir.has("WAL.1"));
    EXPECT_FALSE(dir.has("WAL.2"));
  }
}

TEST(DbWrite, WritesRecoverOnceFlushesWorkAgain) {
  ScopedDir dir;
  Db::Options options = BaseOptions();
  options.data_dir = dir.path();
  options.wal_sync = SyncPolicy::kNever;
  options.memtable_flush_bytes = 2000;
  auto db = OpenOrDie(options);
  ASSERT_NE(db, nullptr);
  int written = 0;
  const auto write = [&] {
    return db->Upsert(
        TestRow("r" + std::to_string(written), {1, 2, 3, 4}, 1));
  };
  {
    FlushBlocker blocker(dir, 1, 3000);
    while (written < 2000 && write().ok()) ++written;
    ASSERT_LT(written, 2000);
  }
  // The refused row is accepted now, without calling Flush() first.
  ASSERT_TRUE(write().ok());
  for (int i = 0; i <= written; ++i) {
    ASSERT_TRUE(db->Get("r" + std::to_string(i)).has_value()) << i;
  }
}

TEST(DbWrite, RecordsWrittenAfterATornTailSurviveTheNextRestart) {
  ScopedDir dir;
  Db::Options options = BaseOptions();
  options.data_dir = dir.path();
  {
    auto db = OpenOrDie(options);
    ASSERT_TRUE(db->Upsert(TestRow("a", {1, 0, 0, 0}, 1)).ok());
    ASSERT_TRUE(db->Upsert(TestRow("torn", {2, 0, 0, 0}, 1)).ok());
  }
  const auto size = std::filesystem::file_size(dir.file("WAL"));
  std::filesystem::resize_file(dir.file("WAL"), size - 3);
  {
    auto db = OpenOrDie(options);
    ASSERT_NE(db, nullptr);
    EXPECT_FALSE(db->Get("torn").has_value());
    ASSERT_TRUE(db->Upsert(TestRow("b", {3, 0, 0, 0}, 1)).ok());
  }
  auto db = OpenOrDie(options);
  ASSERT_NE(db, nullptr);
  EXPECT_TRUE(db->Get("a").has_value());
  EXPECT_TRUE(db->Get("b").has_value());
}

TEST(DbMerge, CompactionKeepsATombstoneTheMemtableStillNeeds) {
  Db db(BaseOptions());
  ASSERT_TRUE(db.Delete("a", 100).ok());
  ASSERT_TRUE(db.Upsert(TestRow("b", {1, 1, 1, 1}, 1)).ok());
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Upsert(TestRow("a", {2, 2, 2, 2}, 50)).ok());  // too late
  EXPECT_FALSE(db.Get("a").has_value());
  ASSERT_TRUE(db.Compact().ok());
  EXPECT_FALSE(db.Get("a").has_value());
  ASSERT_TRUE(db.Flush().ok());
  EXPECT_FALSE(db.Get("a").has_value());
  ASSERT_TRUE(db.Compact().ok());
  EXPECT_FALSE(db.Get("a").has_value());
  EXPECT_EQ(db.approximate_row_count(), 1u);
}

TEST(DbMerge, FirstWriteWinsOnEqualVersionsWhereverTheRowsAre) {
  Db::Options options = BaseOptions();
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;
  Db db(options);
  ASSERT_TRUE(db.Upsert(TestRow("a", {1, 0, 0, 0}, 7)).ok());
  ASSERT_TRUE(db.Upsert(TestRow("a", {2, 0, 0, 0}, 7)).ok());
  const auto check = [&](const char* where) {
    ASSERT_TRUE(db.Get("a").has_value()) << where;
    EXPECT_EQ(db.Get("a")->vector[0], 1.0f) << where;
    SearchRequest request;
    request.vector = {2, 0, 0, 0};
    request.top_k = 5;
    const auto hits = db.Search(request);
    ASSERT_EQ(hits.size(), 1u) << where;
    EXPECT_FLOAT_EQ(hits[0].score, -1.0f) << where;
  };
  check("memtable");
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_TRUE(db.Upsert(TestRow("a", {3, 0, 0, 0}, 7)).ok());
  check("segment and memtable");
  ASSERT_TRUE(db.Flush().ok());
  ASSERT_EQ(db.segment_count(), 2u);
  check("two segments");
  ASSERT_TRUE(db.Compact().ok());
  check("merged");
}

TEST(DbSearch, FindsEnoughRowsWhenMostCandidatesWereReplaced) {
  for (const bool indexed : {false, true}) {
    Db::Options options = BaseOptions();
    options.background_index_build = false;
    Db db(options);
    constexpr int kRows = 1500;
    for (int i = 0; i < kRows; ++i) {
      ASSERT_TRUE(db.Upsert(TestRow("r" + std::to_string(i),
                                    {static_cast<float>(i) * 0.01f, 0, 0, 0},
                                    1))
                      .ok());
    }
    ASSERT_TRUE(db.Flush().ok());
    if (indexed) ASSERT_TRUE(db.BuildPendingIndexes().ok());
    // The 1400 rows closest to the query move away or disappear.
    for (int i = 0; i < 1400; ++i) {
      const std::string id = "r" + std::to_string(i);
      if (i % 2 == 0) {
        ASSERT_TRUE(db.Delete(id, 2).ok());
      } else {
        ASSERT_TRUE(db.Upsert(TestRow(id, {500, 0, 0, 0}, 2)).ok());
      }
    }
    SearchRequest request;
    request.vector = {0, 0, 0, 0};
    request.top_k = 20;
    for (const char* where : {"memtable", "segments"}) {
      const auto hits = db.Search(request);
      ASSERT_EQ(hits.size(), 20u) << where;
      for (int i = 0; i < 20; ++i) {
        EXPECT_EQ(hits[i].id, "r" + std::to_string(1400 + i))
            << where << " indexed=" << indexed;
      }
      ASSERT_TRUE(db.Flush().ok());
    }
  }
}

TEST(DbCompaction, LargeMergesAreSplitIntoSeveralSegments) {
  ScopedDir dir;
  Db::Options options = BaseOptions();
  options.dimension = 64;
  options.data_dir = dir.path();
  options.wal_sync = SyncPolicy::kNever;
  options.compaction_tier_threshold = 0;
  options.max_segments_before_compact = 0;
  options.max_segment_bytes = 64 << 10;
  auto db = OpenOrDie(options);
  ASSERT_NE(db, nullptr);
  std::mt19937 rng(3);
  std::normal_distribution<float> normal;
  std::vector<std::vector<float>> vectors;
  for (int i = 0; i < 900; ++i) {
    vectors.emplace_back(64);
    for (float& x : vectors.back()) x = normal(rng);
    ASSERT_TRUE(
        db->Upsert(TestRow("r" + std::to_string(i), vectors[i], 1)).ok());
    if (i % 300 == 299) ASSERT_TRUE(db->Flush().ok());
  }
  ASSERT_TRUE(db->Compact().ok());
  EXPECT_GE(db->segment_count(), 4u);
  EXPECT_LE(db->segment_count(), 8u);
  for (int pass = 0; pass < 2; ++pass) {
    for (bool ready : db->segment_uses_hnsw()) EXPECT_TRUE(ready);
    for (int i = 0; i < 900; i += 7) {
      SearchRequest request;
      request.vector = vectors[i];
      request.top_k = 1;
      request.ef_search = 128;
      const auto hits = db->Search(request);
      ASSERT_EQ(hits.size(), 1u);
      EXPECT_EQ(hits[0].id, "r" + std::to_string(i));
    }
    for (const auto& file :
         std::filesystem::directory_iterator(dir.path())) {
      if (file.path().extension() == ".ast") {
        EXPECT_LE(file.file_size(), options.max_segment_bytes * 5 / 4);
      }
    }
    db.reset();
    db = OpenOrDie(options);
    ASSERT_NE(db, nullptr);
  }
}

TEST(DbLifecycle, CanBeDestroyedWhileBackgroundWorkIsPending) {
  for (int round = 0; round < 30; ++round) {
    ScopedDir dir;
    Db::Options options = BaseOptions();
    options.memtable_flush_bytes = 3000;
    options.memtable_flush_ms = 1;
    options.compaction_tier_threshold = 2;
    options.idle_compaction_ms = 1;
    std::unique_ptr<Db> db;
    if (round % 2 == 0) {
      options.data_dir = dir.path();
      options.wal_sync =
          round % 4 == 0 ? SyncPolicy::kEveryMs : SyncPolicy::kNever;
      db = OpenOrDie(options);
      ASSERT_NE(db, nullptr);
    } else {
      db = std::make_unique<Db>(options);
    }
    for (int i = 0; i < 40 * round; ++i) {
      ASSERT_TRUE(db->Upsert(TestRow(std::to_string(i),
                                     {static_cast<float>(i), 1, 2, 3}, 1))
                      .ok());
    }
    db.reset();
    if (round % 2 == 0) {
      EXPECT_FALSE(dir.has("WAL.1")) << "a clean shutdown leaves one log";
      db = OpenOrDie(options);
      ASSERT_NE(db, nullptr);
      for (int i = 0; i < 40 * round; ++i) {
        ASSERT_TRUE(db->Get(std::to_string(i)).has_value()) << i;
      }
    }
  }
}

}  // namespace
}  // namespace aster
