// A disk that stops taking files for a while: nothing that was acknowledged is
// lost, reads go on, and writes work again as soon as the disk does.

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "aster/db/db.h"
#include "aster/db/db_test_util.h"

namespace aster {
namespace {

class DbFailure : public ::testing::Test {
 protected:
  void SetUp() override {
    if (::geteuid() == 0) GTEST_SKIP() << "root may write everywhere";
    options_.dimension = 2;
    options_.metric = Metric::kL2;
    options_.data_dir = dir_.path();
    options_.wal_sync = SyncPolicy::kNever;
    options_.compaction_tier_threshold = 0;
    options_.max_segments_before_compact = 0;
    options_.idle_compaction_ms = 0;
    options_.background_index_build = false;
    Open();
  }
  void TearDown() override {
    Writable(true);
    if (db_ != nullptr) Writable(true, "index");
  }

  void Open() {
    db_.reset();
    auto db = Db::Open(options_);
    ASSERT_TRUE(db.ok()) << db.status().message();
    db_ = std::move(db).value();
  }
  void Writable(bool yes, const std::string& below = "") {
    ::chmod(dir_.file(below).c_str(), yes ? 0755 : 0555);
  }
  Status Put(int i) {
    return db_->Upsert(
        TestRow(std::to_string(i), {static_cast<float>(i), 1}, i + 1));
  }
  // Every row below n is there and is the nearest to its own vector.
  void ExpectAll(int n) {
    for (int i = 0; i < n; ++i) {
      ASSERT_TRUE(db_->Get(std::to_string(i)).has_value()) << i;
      SearchRequest request;
      request.vector = {static_cast<float>(i), 1};
      request.top_k = 1;
      const auto hits = db_->TrySearch(request);
      ASSERT_TRUE(hits.ok()) << hits.status().message();
      ASSERT_EQ(hits.value().size(), 1u);
      EXPECT_EQ(hits.value()[0].id, std::to_string(i));
    }
  }

  ScopedDir dir_;
  Db::Options options_;
  std::unique_ptr<Db> db_;
};

TEST_F(DbFailure, AFailedFlushKeepsTheRows) {
  for (int i = 0; i < 20; ++i) ASSERT_TRUE(Put(i).ok());
  Writable(false);
  EXPECT_FALSE(db_->Flush().ok());
  ExpectAll(20);
  // The log is still open, so writing goes on.
  for (int i = 20; i < 30; ++i) EXPECT_TRUE(Put(i).ok()) << i;
  EXPECT_FALSE(db_->Flush().ok());
  ExpectAll(30);

  Writable(true);
  EXPECT_TRUE(db_->Flush().ok());
  ExpectAll(30);
  Open();
  ExpectAll(30);
}

TEST_F(DbFailure, ACrashAfterAFailedFlushLosesNothing) {
  for (int i = 0; i < 20; ++i) ASSERT_TRUE(Put(i).ok());
  Writable(false);
  EXPECT_FALSE(db_->Flush().ok());
  for (int i = 20; i < 25; ++i) ASSERT_TRUE(Put(i).ok());
  // Closing cannot flush either; only the logs are left.
  db_.reset();
  Writable(true);
  Open();
  ExpectAll(25);
}

TEST_F(DbFailure, AFailedCompactionLeavesTheSegments) {
  for (int s = 0; s < 3; ++s) {
    for (int i = 0; i < 10; ++i) ASSERT_TRUE(Put(s * 10 + i).ok());
    ASSERT_TRUE(db_->Flush().ok());
  }
  ASSERT_TRUE(db_->Delete("7", 1000).ok());
  ASSERT_TRUE(db_->Upsert(TestRow("7", {7, 1}, 1001)).ok());
  ASSERT_TRUE(db_->Flush().ok());
  Writable(false);
  EXPECT_FALSE(db_->Compact().ok());
  EXPECT_EQ(db_->segment_count(), 4u);
  ExpectAll(30);
  Writable(true);
  EXPECT_TRUE(db_->Compact().ok());
  EXPECT_EQ(db_->segment_count(), 1u);
  ExpectAll(30);
  Open();
  ExpectAll(30);
}

#if ASTER_ENABLE_HNSW
TEST_F(DbFailure, WithoutRoomForAnIndexSearchesStayExact) {
  for (int i = 0; i < 40; ++i) ASSERT_TRUE(Put(i).ok());
  ASSERT_TRUE(db_->Flush().ok());
  Writable(false, "index");
  const Status st = db_->BuildPendingIndexes();
  EXPECT_FALSE(st.ok());
  EXPECT_NE(st.message().find("index build failed"), std::string::npos)
      << st.message();
  EXPECT_EQ(db_->segment_uses_hnsw(), std::vector<bool>{false});
  ExpectAll(40);
  Writable(true, "index");
  EXPECT_TRUE(db_->BuildPendingIndexes().ok());
  EXPECT_EQ(db_->segment_uses_hnsw(), std::vector<bool>{true});
  ExpectAll(40);
}
#endif

// The disk comes and goes while several threads write and small memtables are
// flushed in the background.
TEST_F(DbFailure, EveryAcknowledgedWriteSurvivesAFlakyDisk) {
  options_.memtable_flush_bytes = 4000;
  options_.compaction_tier_threshold = 3;
  options_.background_index_build = true;
  options_.idle_compaction_ms = 1;
  Open();
  constexpr int kThreads = 4;
  std::vector<std::vector<int>> written(kThreads);
  std::atomic<bool> stop{false};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      for (int i = t; !stop; i += kThreads) {
        if (Put(i).ok()) {
          written[t].push_back(i);
        } else {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (i % 64 < kThreads) std::this_thread::yield();
      }
    });
  }
  for (int round = 0; round < 25; ++round) {
    Writable(round % 2 == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(12));
  }
  stop = true;
  for (std::thread& thread : threads) thread.join();
  Writable(true);
  const auto expect = [&] {
    size_t rows = 0;
    for (const auto& ids : written) {
      for (int i : ids) {
        const auto row = db_->Get(std::to_string(i));
        ASSERT_TRUE(row.has_value()) << i;
        ASSERT_EQ(row->vector[0], static_cast<float>(i));
        ++rows;
      }
    }
    EXPECT_GT(rows, 100u);
  };
  expect();
  Open();
  expect();
  ASSERT_TRUE(db_->Flush().ok());
  ASSERT_TRUE(db_->Compact().ok());
  EXPECT_EQ(db_->segment_count(), 1u);
  expect();
}

}  // namespace
}  // namespace aster
