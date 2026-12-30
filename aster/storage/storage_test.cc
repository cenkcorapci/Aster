#include <gtest/gtest.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "aster/vector/vector_encoding.h"

#include "aster/core/features.h"
#include "aster/index/bloom.h"
#include "aster/index/vector_index.h"
#include "aster/storage/compaction.h"
#include "aster/storage/manifest.h"
#include "aster/storage/memtable.h"
#include "aster/storage/segment.h"
#include "aster/storage/sstable.h"
#include "aster/storage/wal.h"

#if ASTER_ENABLE_HNSW
#include "aster/index/hnsw_graph.h"
#endif

namespace aster {
namespace {

Row MakeRow(const std::string& id, std::vector<float> vec, Timestamp ts,
            bool tombstone = false, std::set<std::string> tags = {}) {
  Row row;
  row.id = id;
  row.vector = std::move(vec);
  row.timestamp = ts;
  row.tombstone = tombstone;
  row.tags = std::move(tags);
  return row;
}

TEST(Memtable, LastWriteWins) {
  Memtable mt;
  EXPECT_TRUE(mt.Apply(MakeRow("a", {1.0f}, 10)));
  EXPECT_FALSE(mt.Apply(MakeRow("a", {2.0f}, 5)));
  EXPECT_TRUE(mt.Apply(MakeRow("a", {3.0f}, 20)));
  auto row = mt.Get("a");
  ASSERT_TRUE(row.has_value());
  EXPECT_FLOAT_EQ(row->vector[0], 3.0f);
  EXPECT_EQ(mt.row_count(), 1u);
  EXPECT_GT(mt.approximate_bytes(), 0u);
}

TEST(Memtable, TakeMovesRowsAndClears) {
  Memtable mt;
  mt.Apply(MakeRow("a", {1.0f}, 1));
  mt.Apply(MakeRow("b", {2.0f}, 2));
  auto rows = mt.Take();
  ASSERT_EQ(rows.size(), 2u);
  EXPECT_TRUE(mt.empty());
  EXPECT_EQ(mt.approximate_bytes(), 0u);
  EXPECT_EQ(rows[0].id, "a");
  EXPECT_EQ(rows[1].id, "b");
}

TEST(Memtable, TombstonesAreKept) {
  Memtable mt;
  mt.Apply(MakeRow("a", {1.0f}, 10));
  mt.Apply(MakeRow("a", {}, 20, /*tombstone=*/true));
  auto row = mt.Get("a");
  ASSERT_TRUE(row.has_value());
  EXPECT_TRUE(row->tombstone);
  EXPECT_EQ(mt.Scan().size(), 1u);
}

TEST(Memtable, MissingGetAndEmpty) {
  Memtable mt;
  EXPECT_TRUE(mt.empty());
  EXPECT_FALSE(mt.Get("nope").has_value());
  EXPECT_TRUE(mt.Scan().empty());
  EXPECT_EQ(mt.approximate_bytes(), 0u);
}

TEST(Memtable, VersionTieBreak) {
  Memtable mt;
  Row a = MakeRow("a", {1.0f}, 10);
  a.version = 1;
  Row b = MakeRow("a", {2.0f}, 10);
  b.version = 2;
  EXPECT_TRUE(mt.Apply(a));
  EXPECT_TRUE(mt.Apply(b));
  EXPECT_FLOAT_EQ(mt.Get("a")->vector[0], 2.0f);
  EXPECT_FALSE(mt.Apply(a));  // older version rejected
}

TEST(Wal, AppendReplayRoundTrip) {
  std::string path = ::testing::TempDir() + "/aster_wal_test.log";
  std::remove(path.c_str());
  {
    auto writer = WalWriter::Open(path, SyncPolicy::kNever);
    ASSERT_TRUE(writer.ok());
    ASSERT_TRUE(writer.value().Append("first").ok());
    ASSERT_TRUE(writer.value().Append("second").ok());
    ASSERT_TRUE(writer.value().Append("").ok());
  }
  auto records = ReplayWal(path);
  ASSERT_TRUE(records.ok());
  ASSERT_EQ(records.value().size(), 3u);
  EXPECT_EQ(records.value()[0], "first");
  EXPECT_EQ(records.value()[1], "second");
  EXPECT_EQ(records.value()[2], "");
  std::remove(path.c_str());
}

TEST(Wal, TornTailIsDropped) {
  std::string path = ::testing::TempDir() + "/aster_wal_torn.log";
  std::remove(path.c_str());
  {
    auto writer = WalWriter::Open(path, SyncPolicy::kNever);
    ASSERT_TRUE(writer.ok());
    ASSERT_TRUE(writer.value().Append("intact").ok());
  }
  FILE* f = ::fopen(path.c_str(), "ab");
  ASSERT_NE(f, nullptr);
  ::fwrite("\x01\x02\x03", 1, 3, f);
  ::fclose(f);

  auto records = ReplayWal(path);
  ASSERT_TRUE(records.ok());
  ASSERT_EQ(records.value().size(), 1u);
  EXPECT_EQ(records.value()[0], "intact");
  std::remove(path.c_str());
}

TEST(Wal, TruncateAfterFlush) {
  std::string path = ::testing::TempDir() + "/aster_wal_trunc.log";
  std::remove(path.c_str());
  {
    auto writer = WalWriter::Open(path, SyncPolicy::kNever);
    ASSERT_TRUE(writer.ok());
    ASSERT_TRUE(writer.value().Append("old").ok());
    ASSERT_TRUE(writer.value().Truncate().ok());
    ASSERT_TRUE(writer.value().Append("new").ok());
  }
  auto records = ReplayWal(path);
  ASSERT_TRUE(records.ok());
  ASSERT_EQ(records.value().size(), 1u);
  EXPECT_EQ(records.value()[0], "new");
  std::remove(path.c_str());
}

TEST(Wal, AlwaysAndEveryMsAndSync) {
  std::string path = ::testing::TempDir() + "/aster_wal_sync.log";
  std::remove(path.c_str());
  {
    auto writer = WalWriter::Open(path, SyncPolicy::kAlways);
    ASSERT_TRUE(writer.ok());
    ASSERT_TRUE(writer.value().Append("a").ok());
    ASSERT_TRUE(writer.value().Sync().ok());
  }
  {
    auto writer = WalWriter::Open(path, SyncPolicy::kEveryMs);
    ASSERT_TRUE(writer.ok());
    ASSERT_TRUE(writer.value().Append("b").ok());
  }
  auto records = ReplayWal(path);
  ASSERT_TRUE(records.ok());
  EXPECT_GE(records.value().size(), 2u);
  std::remove(path.c_str());
}

TEST(Wal, CorruptCrcStopsReplay) {
  std::string path = ::testing::TempDir() + "/aster_wal_crc.log";
  std::remove(path.c_str());
  {
    auto writer = WalWriter::Open(path, SyncPolicy::kNever);
    ASSERT_TRUE(writer.ok());
    ASSERT_TRUE(writer.value().Append("good").ok());
  }
  // Flip a payload byte after the 12-byte header of the first record.
  {
    std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
    f.seekp(12);
    char x = 'X';
    f.write(&x, 1);
  }
  auto records = ReplayWal(path);
  ASSERT_TRUE(records.ok());
  EXPECT_TRUE(records.value().empty());  // corrupt first record stops replay
  std::remove(path.c_str());
}

TEST(Wal, TruncateWalFileUtility) {
  std::string path = ::testing::TempDir() + "/aster_wal_util.log";
  std::remove(path.c_str());
  {
    auto writer = WalWriter::Open(path, SyncPolicy::kNever);
    ASSERT_TRUE(writer.value().Append("x").ok());
  }
  ASSERT_TRUE(TruncateWalFile(path).ok());
  auto records = ReplayWal(path);
  ASSERT_TRUE(records.ok());
  EXPECT_TRUE(records.value().empty());
  std::remove(path.c_str());
}

TEST(Wal, OpenMissingDirectoryFails) {
  auto writer = WalWriter::Open("/no/such/dir/wal.log", SyncPolicy::kNever);
  EXPECT_FALSE(writer.ok());
}

TEST(Wal, ReplayMissingFails) {
  auto records = ReplayWal("/no/such/wal.log");
  EXPECT_FALSE(records.ok());
}

TEST(Segment, GetAndSearchSkipTombstones) {
  std::vector<Row> rows = {
      MakeRow("a", {1.0f, 0.0f}, 10),
      MakeRow("b", {0.0f, 1.0f}, 10, /*tombstone=*/true),
      MakeRow("c", {0.9f, 0.1f}, 10),
  };
  auto segment = Segment::Build(1, Metric::kL2, std::move(rows));
  ASSERT_TRUE(segment->Get("a").has_value());
  ASSERT_TRUE(segment->Get("b").has_value());
  EXPECT_TRUE(segment->Get("b")->tombstone);
  EXPECT_FALSE(segment->Get("zzz").has_value());
  EXPECT_EQ(segment->id(), 1u);
  EXPECT_EQ(segment->row_count(), 3u);

  const std::vector<float> query = {0.0f, 1.0f};
  auto hits = segment->Search(query, 10, 0);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "c");
}

TEST(Segment, EmptySegment) {
  auto segment = Segment::Build(7, Metric::kCosine, std::vector<Row>{});
  EXPECT_EQ(segment->row_count(), 0u);
  EXPECT_TRUE(segment->Search(std::vector<float>{1.0f}, 5, 0).empty());
}

// Pins tla/AsterLsmIndex.tla SegState: PENDING → BUILDING → READY, with
// BUILDING → PENDING on abort. Search stays exact until READY+HNSW.
TEST(Segment, IndexBuildStateMachine) {
  auto segment = Segment::Build(
      1, Metric::kL2,
      {MakeRow("a", {1.0f, 0.0f}, 10), MakeRow("b", {0.0f, 1.0f}, 10)});
  EXPECT_EQ(segment->index_state(), SegState::kPending);
  EXPECT_FALSE(segment->search_uses_hnsw());

  const std::vector<float> query = {1.0f, 0.0f};
  auto pending_hits = segment->Search(query, 1, 32);
  ASSERT_EQ(pending_hits.size(), 1u);
  EXPECT_EQ(pending_hits[0].id, "a");

  ASSERT_TRUE(segment->TryBeginIndexBuild());
  EXPECT_EQ(segment->index_state(), SegState::kBuilding);
  EXPECT_FALSE(segment->TryBeginIndexBuild());  // not PENDING
  auto building_hits = segment->Search(query, 1, 32);
  ASSERT_EQ(building_hits.size(), 1u);
  EXPECT_EQ(building_hits[0].id, "a");

  segment->AbortIndexBuild();
  EXPECT_EQ(segment->index_state(), SegState::kPending);

  ASSERT_TRUE(segment->TryBeginIndexBuild());
#if ASTER_ENABLE_HNSW
  std::vector<IndexEntry> entries = {{"a", segment->rows().vector(0)},
                                     {"b", segment->rows().vector(1)}};
  auto hnsw = BuildHnswIndex(Metric::kL2, HnswParams{}, std::move(entries), 1);
  segment->CompleteIndexBuild(std::move(hnsw));
  EXPECT_EQ(segment->index_state(), SegState::kReady);
  EXPECT_TRUE(segment->search_uses_hnsw());
#else
  segment->CompleteIndexBuild(nullptr);
  EXPECT_EQ(segment->index_state(), SegState::kReady);
  EXPECT_FALSE(segment->search_uses_hnsw());
#endif
  auto ready_hits = segment->Search(query, 1, 32);
  ASSERT_EQ(ready_hits.size(), 1u);
  EXPECT_EQ(ready_hits[0].id, "a");
}

TEST(Compaction, LwwMergeAndTombstonePurge) {
  auto old_seg = Segment::Build(
      1, Metric::kL2, {MakeRow("a", {1.0f}, 10), MakeRow("b", {2.0f}, 10)});
  auto new_seg = Segment::Build(
      2, Metric::kL2,
      {MakeRow("a", {9.0f}, 20), MakeRow("b", {}, 20, /*tombstone=*/true)});

  // Full-overlap Compact (tla CompactFull): safe to drop tombstones.
  auto full = CompactSegments(3, Metric::kL2, {old_seg, new_seg},
                              /*drop_tombstones=*/true);
  EXPECT_EQ(full->row_count(), 1u);
  ASSERT_TRUE(full->Get("a").has_value());
  EXPECT_FLOAT_EQ(full->Get("a")->vector[0], 9.0f);

  // Partial Compact (tla CompactPartial): must keep tombstones.
  auto partial = CompactSegments(4, Metric::kL2, {old_seg, new_seg},
                                 /*drop_tombstones=*/false);
  EXPECT_EQ(partial->row_count(), 2u);
  EXPECT_TRUE(partial->Get("b")->tombstone);
}

// Pins tla/AsterLsmIndex.tla NoResurrection: the CompactPartialDropTombstones
// counterexample. Purging a tombstone when an older live version lives
// outside the input set resurrects the delete.
TEST(Compaction, PartialCompactKeepsTombstoneToPreventResurrection) {
  auto older_live = Segment::Build(1, Metric::kL2, {MakeRow("k", {1.0f}, 10)});
  auto tomb = Segment::Build(2, Metric::kL2,
                             {MakeRow("k", {}, 20, /*tombstone=*/true)});
  auto unrelated =
      Segment::Build(3, Metric::kL2, {MakeRow("other", {3.0f}, 15)});

  // Size-tiered / partial merge of {tomb, unrelated} must retain k's tombstone.
  auto partial = CompactSegments(4, Metric::kL2, {tomb, unrelated},
                                 /*drop_tombstones=*/false);
  ASSERT_TRUE(partial->Get("k").has_value());
  EXPECT_TRUE(partial->Get("k")->tombstone);
  EXPECT_TRUE(partial->Get("other").has_value());

  // Reconcile across older_live + partial: tombstone still wins (no
  // resurrection).
  auto visible = CompactSegments(5, Metric::kL2, {older_live, partial},
                                 /*drop_tombstones=*/false);
  ASSERT_TRUE(visible->Get("k").has_value());
  EXPECT_TRUE(visible->Get("k")->tombstone);

  // Full-overlap over every segment that could hold k: tombstone may be
  // dropped.
  auto full = CompactSegments(6, Metric::kL2, {older_live, partial},
                              /*drop_tombstones=*/true);
  EXPECT_FALSE(full->Get("k").has_value());
  EXPECT_TRUE(full->Get("other").has_value());
}

TEST(Compaction, SingleInputIsIdentityMerge) {
  auto seg = Segment::Build(1, Metric::kL2, {MakeRow("a", {1.0f}, 10)});
  auto out = CompactSegments(2, Metric::kL2, {seg}, /*drop_tombstones=*/true);
  EXPECT_EQ(out->row_count(), 1u);
  EXPECT_EQ(out->Get("a")->id, "a");
}

#if ASTER_ENABLE_HNSW
// Compaction rebuilds one READY HNSW over live rows (not graph merge).
TEST(Compaction, RebuildsReadyHnswOverLiveRows) {
  auto s1 = Segment::Build(
      1, Metric::kL2,
      {MakeRow("a", {1.0f, 0.0f}, 10), MakeRow("b", {0.0f, 1.0f}, 10)});
  auto s2 = Segment::Build(2, Metric::kL2,
                           {MakeRow("b", {}, 20, /*tombstone=*/true),
                            MakeRow("c", {0.5f, 0.5f}, 20)});

  // Inputs may already be READY with their own graphs; compact must not
  // merge those graphs — rebuild from the LWW live row set instead.
  ASSERT_TRUE(s1->TryBeginIndexBuild());
  s1->CompleteIndexBuild(RebuildHnswFromLiveRows(Metric::kL2, HnswParams{},
                                                 s1->MaterializedRows(), 1));
  ASSERT_TRUE(s2->TryBeginIndexBuild());
  s2->CompleteIndexBuild(RebuildHnswFromLiveRows(Metric::kL2, HnswParams{},
                                                 s2->MaterializedRows(), 2));
  EXPECT_TRUE(s1->search_uses_hnsw());
  EXPECT_TRUE(s2->search_uses_hnsw());

  auto out = CompactSegments(3, Metric::kL2, {s1, s2},
                             /*drop_tombstones=*/true);
  EXPECT_EQ(out->row_count(), 2u);  // a + c; b purged
  EXPECT_EQ(out->index_state(), SegState::kReady);
  EXPECT_TRUE(out->search_uses_hnsw());
  EXPECT_TRUE(out->Get("a").has_value());
  EXPECT_TRUE(out->Get("c").has_value());
  EXPECT_FALSE(out->Get("b").has_value());

  const std::vector<float> query = {1.0f, 0.0f};
  auto hits = out->Search(query, 10, /*ef_search=*/32);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "a");
  for (const auto& h : hits) {
    EXPECT_NE(h.id, "b");
  }
}
#endif  // ASTER_ENABLE_HNSW

TEST(Bloom, NegativesAreExcluded) {
  BloomFilter bloom = BloomFilter::Build({"a", "b", "c"});
  EXPECT_TRUE(bloom.MayContain("a"));
  EXPECT_FALSE(bloom.MayContain("definitely-missing-key-xyz"));
}

TEST(Sstable, WriteReadRoundTrip) {
  const std::string path = ::testing::TempDir() + "/seg_000001.ast";
  std::remove(path.c_str());

  std::vector<Row> rows = {
      MakeRow("a", {1.0f, 0.0f}, 10, false, {"even", "hot"}),
      MakeRow("b", {0.0f, 1.0f}, 11, /*tombstone=*/true),
      MakeRow("c", {0.5f, 0.5f}, 12, false, {"odd"}),
  };
  rows[0].metadata = "meta-a";
  ASSERT_TRUE(WriteSstable(path, /*segment_id=*/1, Metric::kL2, rows).ok());

  auto reader = SstableReader::Open(path);
  ASSERT_TRUE(reader.ok()) << reader.status().message();
  EXPECT_EQ(reader.value()->segment_id(), 1u);
  EXPECT_EQ(reader.value()->row_count(), 3u);
  EXPECT_EQ(reader.value()->dimension(), 2u);
  EXPECT_EQ(reader.value()->metric(), Metric::kL2);
  EXPECT_EQ(reader.value()->vector_encoding(), VectorEncoding::kFloat32);

  auto a = reader.value()->Get("a");
  ASSERT_TRUE(a.has_value());
  EXPECT_FALSE(a->tombstone);
  ASSERT_EQ(a->vector.size(), 2u);
  EXPECT_FLOAT_EQ(a->vector[0], 1.0f);
  EXPECT_EQ(a->metadata, "meta-a");
  EXPECT_EQ(a->tags, (std::set<std::string>{"even", "hot"}));

  auto b = reader.value()->Get("b");
  ASSERT_TRUE(b.has_value());
  EXPECT_TRUE(b->tombstone);

  auto c = reader.value()->Get("c");
  ASSERT_TRUE(c.has_value());
  EXPECT_EQ(c->tags, (std::set<std::string>{"odd"}));

  EXPECT_FALSE(reader.value()->Get("zzz").has_value());
  EXPECT_FALSE(reader.value()->MayContain("zzz"));

  auto all = reader.value()->LoadAll();
  EXPECT_EQ(all.size(), 3u);
  std::remove(path.c_str());
}

class SstableEncodingTest : public ::testing::TestWithParam<VectorEncoding> {};

TEST_P(SstableEncodingTest, WriteReadPreservesNeighbors) {
  const VectorEncoding enc = GetParam();
  const std::string path = ::testing::TempDir() + "/seg_enc_" +
                           std::to_string(static_cast<int>(enc)) + ".ast";
  std::remove(path.c_str());

  std::vector<Row> rows = {
      MakeRow("a", {1.0f, 0.0f, 0.0f, 0.0f}, 1),
      MakeRow("b", {0.0f, 1.0f, 0.0f, 0.0f}, 2),
      MakeRow("c", {0.9f, 0.1f, 0.0f, 0.0f}, 3),
  };
  SstableWriteOptions opts;
  opts.vector_encoding = enc;
  ASSERT_TRUE(WriteSstable(path, 7, Metric::kL2, rows, opts).ok());

  auto reader = SstableReader::Open(path);
  ASSERT_TRUE(reader.ok()) << reader.status().message();
  EXPECT_EQ(reader.value()->vector_encoding(), enc);
  ASSERT_NE(reader.value()->packed_vectors(), nullptr);
  EXPECT_EQ(reader.value()->packed_vectors()->BytesUsed(),
            PackedPayloadBytes(enc, 4, 3));

  auto a = reader.value()->Get("a");
  ASSERT_TRUE(a.has_value());
  ASSERT_EQ(a->vector.size(), 4u);
  // float16/int8 should keep the unit axis dominant; binary is coarser.
  if (enc != VectorEncoding::kBinaryRabitq) {
    EXPECT_GT(a->vector[0], 0.5f);
  }
  std::remove(path.c_str());
}

INSTANTIATE_TEST_SUITE_P(AllEncodings, SstableEncodingTest,
                         ::testing::Values(VectorEncoding::kFloat32,
                                           VectorEncoding::kFloat16,
                                           VectorEncoding::kInt8Sq,
                                           VectorEncoding::kInt10,
                                           VectorEncoding::kBinaryRabitq));

TEST(Segment, PackedInt8SavesMemoryAndSearches) {
  constexpr uint32_t kDim = 512;
  constexpr size_t kN = 200;
  auto rows = std::make_shared<std::vector<Row>>();
  rows->reserve(kN);
  for (size_t i = 0; i < kN; ++i) {
    std::vector<float> v(kDim, 0.0f);
    v[i % kDim] = 1.0f;
    // Zero-pad so ids stay lexicographically sorted (Segment contract).
    char id[32];
    std::snprintf(id, sizeof(id), "id%04zu", i);
    rows->push_back(MakeRow(id, std::move(v), static_cast<Timestamp>(i + 1)));
  }
  const uint64_t f32_bytes = kN * kDim * sizeof(float);
  auto built =
      Segment::Build(/*id=*/1, Metric::kL2, rows, VectorEncoding::kInt8Sq);
  ASSERT_TRUE(built.ok()) << built.status().message();
  EXPECT_EQ(built.value()->vector_encoding(), VectorEncoding::kInt8Sq);
  EXPECT_LT(built.value()->VectorBytesUsed(), f32_bytes / 3);
  EXPECT_EQ(built.value()->VectorBytesUsed(),
            PackedPayloadBytes(VectorEncoding::kInt8Sq, kDim, kN));

  std::vector<float> q(kDim, 0.0f);
  q[7] = 1.0f;
  auto hits = built.value()->Search(q, /*top_k=*/1, /*ef_search=*/0);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, "id0007");

  auto got = built.value()->Get("id0007");
  ASSERT_TRUE(got.has_value());
  ASSERT_EQ(got->vector.size(), kDim);
  EXPECT_GT(got->vector[7], 0.5f);
}

TEST(Sstable, TakeAllMovesVectors) {
  const std::string path = ::testing::TempDir() + "/seg_takeall.ast";
  std::remove(path.c_str());
  std::vector<Row> rows = {
      MakeRow("a", {1.0f, 0.0f}, 10, false, {"t"}),
      MakeRow("b", {0.0f, 1.0f}, 11),
  };
  ASSERT_TRUE(WriteSstable(path, 2, Metric::kCosine, rows).ok());
  auto reader = SstableReader::Open(path);
  ASSERT_TRUE(reader.ok());
  auto taken = reader.value()->TakeAll();
  ASSERT_EQ(taken.size(), 2u);
  EXPECT_EQ(taken[0].id, "a");
  ASSERT_EQ(taken[0].vector.size(), 2u);
  EXPECT_FLOAT_EQ(taken[0].vector[0], 1.0f);
  EXPECT_EQ(taken[0].tags, (std::set<std::string>{"t"}));
  EXPECT_EQ(taken[1].id, "b");
  EXPECT_EQ(reader.value()->row_count(), 0u);
  EXPECT_FALSE(reader.value()->Get("a").has_value());
  std::remove(path.c_str());
}

TEST(Sstable, MmapColdVectorsAvoidHeapPayload) {
  constexpr uint32_t kDim = 128;
  constexpr size_t kN = 2000;
  const std::string path = ::testing::TempDir() + "/seg_mmap_cold.ast";
  std::remove(path.c_str());

  std::vector<Row> rows;
  rows.reserve(kN);
  for (size_t i = 0; i < kN; ++i) {
    std::vector<float> v(kDim, 0.0f);
    v[i % kDim] = 1.0f;
    char id[32];
    std::snprintf(id, sizeof(id), "id%05zu", i);
    rows.push_back(MakeRow(id, std::move(v), static_cast<Timestamp>(i + 1)));
  }
  SstableWriteOptions opts;
  opts.vector_encoding = VectorEncoding::kInt8Sq;
  ASSERT_TRUE(WriteSstable(path, 9, Metric::kL2, rows, opts).ok());

  StoragePolicy cold;
  cold.vectors = Residency::kCold;
  auto reader = SstableReader::Open(path, cold);
  ASSERT_TRUE(reader.ok()) << reader.status().message();
  ASSERT_NE(reader.value()->packed_vectors(), nullptr);
  EXPECT_TRUE(reader.value()->vectors_file_backed());
  EXPECT_EQ(reader.value()->packed_vectors()->HeapBytesUsed(), 0u);
  EXPECT_EQ(reader.value()->packed_vectors()->BytesUsed(),
            PackedPayloadBytes(VectorEncoding::kInt8Sq, kDim, kN));

  auto payload = reader.value()->ReleaseForSegment();
  ASSERT_TRUE(payload.ok()) << payload.status().message();
  auto built = Segment::BuildFromPacked(
      9, Metric::kL2, payload.value().rows, payload.value().packed,
      payload.value().live_slots, VectorEncoding::kInt8Sq);
  ASSERT_TRUE(built.ok()) << built.status().message();
  EXPECT_EQ(built.value()->VectorHeapBytesUsed(), 0u);
  EXPECT_EQ(built.value()->VectorBytesUsed(),
            PackedPayloadBytes(VectorEncoding::kInt8Sq, kDim, kN));

  std::vector<float> q(kDim, 0.0f);
  q[42] = 1.0f;
  auto hits = built.value()->Search(q, /*top_k=*/1, /*ef_search=*/0);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].id, "id00042");
  std::remove(path.c_str());
}

TEST(Sstable, RowsAreReadFromTheFile) {
  const std::string path = ::testing::TempDir() + "/seg_row_views.ast";
  constexpr size_t kN = 1000;
  std::vector<Row> rows;
  for (size_t i = 0; i < kN; ++i) {
    char id[32];
    std::snprintf(id, sizeof(id), "document-%06zu", i);
    rows.push_back(MakeRow(id, {static_cast<float>(i), 1.0f}, i + 1));
    rows.back().metadata = std::string(200, 'm');
  }
  ASSERT_TRUE(WriteSstable(path, 4, Metric::kL2, rows).ok());
  for (const Residency residency : {Residency::kCold, Residency::kPinned}) {
    StoragePolicy policy;
    policy.vectors = residency;
    auto reader = SstableReader::Open(path, policy);
    ASSERT_TRUE(reader.ok());
    auto payload = std::move(reader).value()->ReleaseForSegment();
    ASSERT_TRUE(payload.ok());
    const RowTable& table = *payload.value().rows;
    ASSERT_EQ(table.size(), kN);
    EXPECT_EQ(table.Materialize(777).metadata, rows[777].metadata);
    EXPECT_EQ(table.Find("document-000777"), 777u);
    if (residency == Residency::kCold) {
      EXPECT_EQ(table.HeapBytesUsed(), kN * sizeof(uint32_t));
    }
  }
  std::remove(path.c_str());
}

TEST(Sstable, ManyRareTagsStaySmall) {
  const std::string path = ::testing::TempDir() + "/seg_rare_tags.ast";
  constexpr size_t kN = 5000;  // bitsets would take kN * kN / 8 = 3 MB
  std::vector<Row> rows;
  for (size_t i = 0; i < kN; ++i) {
    char id[32];
    std::snprintf(id, sizeof(id), "id%06zu", i);
    rows.push_back(MakeRow(id, {static_cast<float>(i)}, i + 1));
    rows.back().tags = {"user-" + std::to_string(i)};
  }
  for (const CompressionCodec codec :
       {CompressionCodec::kNone, CompressionCodec::kLz4}) {
    if (codec != CompressionCodec::kNone && !CompressionEnabled()) continue;
    SstableWriteOptions options;
    options.compression = codec;
    ASSERT_TRUE(WriteSstable(path, 5, Metric::kL2, rows, options).ok());
    EXPECT_LT(std::filesystem::file_size(path), size_t{1} << 20);
    auto reader = SstableReader::Open(path);
    ASSERT_TRUE(reader.ok()) << reader.status().message();
    const auto row = reader.value()->Get("id004321");
    ASSERT_TRUE(row.has_value());
    EXPECT_EQ(row->tags, std::set<std::string>{"user-4321"});
  }
  std::remove(path.c_str());
}

TEST(Sstable, MmapPinnedCopiesPayloadToHeap) {
  const std::string path = ::testing::TempDir() + "/seg_mmap_pin.ast";
  std::remove(path.c_str());
  std::vector<Row> rows = {
      MakeRow("a", {1.0f, 0.0f, 0.0f, 0.0f}, 1),
      MakeRow("b", {0.0f, 1.0f, 0.0f, 0.0f}, 2),
  };
  SstableWriteOptions opts;
  opts.vector_encoding = VectorEncoding::kFloat16;
  ASSERT_TRUE(WriteSstable(path, 3, Metric::kL2, rows, opts).ok());

  StoragePolicy pinned;
  pinned.vectors = Residency::kPinned;
  auto reader = SstableReader::Open(path, pinned);
  ASSERT_TRUE(reader.ok());
  ASSERT_NE(reader.value()->packed_vectors(), nullptr);
  EXPECT_FALSE(reader.value()->vectors_file_backed());
  EXPECT_EQ(reader.value()->packed_vectors()->HeapBytesUsed(),
            PackedPayloadBytes(VectorEncoding::kFloat16, 4, 2));
  std::remove(path.c_str());
}

TEST(Sstable, EmptyAndUnsortedRejected) {
  const std::string path = ::testing::TempDir() + "/seg_empty.ast";
  std::remove(path.c_str());
  ASSERT_TRUE(WriteSstable(path, 1, Metric::kDot, {}).ok());
  auto reader = SstableReader::Open(path);
  ASSERT_TRUE(reader.ok());
  EXPECT_EQ(reader.value()->row_count(), 0u);
  EXPECT_TRUE(reader.value()->LoadAll().empty());
  std::remove(path.c_str());

  std::vector<Row> bad = {MakeRow("b", {1.0f}, 1), MakeRow("a", {1.0f}, 1)};
  EXPECT_FALSE(WriteSstable(path, 2, Metric::kL2, bad).ok());
}

TEST(Sstable, DimensionMismatchRejected) {
  const std::string path = ::testing::TempDir() + "/seg_bad_dim.ast";
  std::vector<Row> bad = {MakeRow("a", {1.0f}, 1),
                          MakeRow("b", {1.0f, 2.0f}, 2)};
  EXPECT_FALSE(WriteSstable(path, 1, Metric::kL2, bad).ok());
}

TEST(Sstable, OpenMissingAndCorruptMagic) {
  EXPECT_FALSE(SstableReader::Open("/no/such.ast").ok());
  const std::string path = ::testing::TempDir() + "/seg_bad.ast";
  {
    std::ofstream out(path, std::ios::binary);
    out << "not-an-sstable-file-content-padding-xxxxxxxxxx";
  }
  EXPECT_FALSE(SstableReader::Open(path).ok());
  std::remove(path.c_str());
}

TEST(Sstable, CustomSparseStride) {
  const std::string path = ::testing::TempDir() + "/seg_stride.ast";
  std::vector<Row> rows;
  for (int i = 0; i < 40; ++i) {
    char id[32];
    std::snprintf(id, sizeof(id), "id-%03d", i);  // lexicographic == numeric
    rows.push_back(
        MakeRow(id, {static_cast<float>(i)}, static_cast<Timestamp>(i + 1)));
  }
  SstableWriteOptions opts;
  opts.sparse_stride = 5;
  ASSERT_TRUE(WriteSstable(path, 9, Metric::kL2, rows, opts).ok());
  auto reader = SstableReader::Open(path);
  ASSERT_TRUE(reader.ok()) << reader.status().message();
  EXPECT_EQ(reader.value()->Get("id-039")->vector[0], 39.0f);
  std::remove(path.c_str());
}

std::vector<Row> MakeCompressibleRows(int n) {
  std::vector<Row> rows;
  rows.reserve(static_cast<size_t>(n));
  const std::string meta(512, 'm');  // highly compressible CBOR-ish blob
  for (int i = 0; i < n; ++i) {
    char id[32];
    std::snprintf(id, sizeof(id), "row-%04d", i);
    // Repeated float pattern compresses well vs random noise.
    std::vector<float> vec(32, 0.125f);
    Row row = MakeRow(id, std::move(vec), static_cast<Timestamp>(i + 1));
    row.metadata = meta;
    rows.push_back(std::move(row));
  }
  return rows;
}

#if ASTER_ENABLE_COMPRESSION

TEST(Sstable, Lz4RoundTripAndSmaller) {
  const auto rows = MakeCompressibleRows(64);
  const std::string none_path = ::testing::TempDir() + "/seg_none.ast";
  const std::string lz4_path = ::testing::TempDir() + "/seg_lz4.ast";
  std::remove(none_path.c_str());
  std::remove(lz4_path.c_str());

  ASSERT_TRUE(WriteSstable(none_path, 1, Metric::kL2, rows).ok());
  SstableWriteOptions opts;
  opts.compression = CompressionCodec::kLz4;
  ASSERT_TRUE(WriteSstable(lz4_path, 1, Metric::kL2, rows, opts).ok());

  auto none_sz = [&](const std::string& p) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    return static_cast<size_t>(in.tellg());
  };
  EXPECT_LT(none_sz(lz4_path), none_sz(none_path));

  auto reader = SstableReader::Open(lz4_path);
  ASSERT_TRUE(reader.ok()) << reader.status().message();
  EXPECT_EQ(reader.value()->row_count(), rows.size());
  auto got = reader.value()->Get("row-0000");
  ASSERT_TRUE(got.has_value());
  EXPECT_EQ(got->metadata, rows[0].metadata);
  ASSERT_EQ(got->vector.size(), 32u);
  EXPECT_FLOAT_EQ(got->vector[0], 0.125f);
  auto last = reader.value()->Get("row-0063");
  ASSERT_TRUE(last.has_value());
  EXPECT_EQ(last->metadata.size(), 512u);

  std::remove(none_path.c_str());
  std::remove(lz4_path.c_str());
}

// Such a block shrinks to less than a hundredth.
TEST(Sstable, ReadsBlocksThatCompressVeryWell) {
  const std::string path = ::testing::TempDir() + "/seg_dense.ast";
  Row row;
  row.id = "a";
  row.timestamp = 1;
  row.vector = {1.0f};
  row.metadata.assign(20 << 20, '\0');
  for (const auto codec : {CompressionCodec::kLz4, CompressionCodec::kZstd}) {
    SstableWriteOptions opts;
    opts.compression = codec;
    ASSERT_TRUE(WriteSstable(path, 1, Metric::kL2, {row}, opts).ok());
    auto reader = SstableReader::Open(path);
    ASSERT_TRUE(reader.ok()) << reader.status().message();
    EXPECT_EQ(reader.value()->Get("a")->metadata, row.metadata);
  }
  std::remove(path.c_str());
}

TEST(Sstable, ZstdRoundTripAndSmaller) {
  const auto rows = MakeCompressibleRows(64);
  const std::string none_path = ::testing::TempDir() + "/seg_none_z.ast";
  const std::string zstd_path = ::testing::TempDir() + "/seg_zstd.ast";
  std::remove(none_path.c_str());
  std::remove(zstd_path.c_str());

  ASSERT_TRUE(WriteSstable(none_path, 2, Metric::kCosine, rows).ok());
  SstableWriteOptions opts;
  opts.compression = CompressionCodec::kZstd;
  ASSERT_TRUE(WriteSstable(zstd_path, 2, Metric::kCosine, rows, opts).ok());

  auto file_sz = [](const std::string& p) {
    std::ifstream in(p, std::ios::binary | std::ios::ate);
    return static_cast<size_t>(in.tellg());
  };
  EXPECT_LT(file_sz(zstd_path), file_sz(none_path));

  auto reader = SstableReader::Open(zstd_path);
  ASSERT_TRUE(reader.ok()) << reader.status().message();
  auto all = reader.value()->LoadAll();
  ASSERT_EQ(all.size(), rows.size());
  for (size_t i = 0; i < rows.size(); ++i) {
    EXPECT_EQ(all[i].id, rows[i].id);
    EXPECT_EQ(all[i].metadata, rows[i].metadata);
    ASSERT_EQ(all[i].vector.size(), rows[i].vector.size());
    EXPECT_FLOAT_EQ(all[i].vector[0], rows[i].vector[0]);
  }

  std::remove(none_path.c_str());
  std::remove(zstd_path.c_str());
}

#else

TEST(Sstable, CompressionRejectedWhenDisabled) {
  const auto rows = MakeCompressibleRows(4);
  const std::string path = ::testing::TempDir() + "/seg_comp_off.ast";
  SstableWriteOptions opts;
  opts.compression = CompressionCodec::kLz4;
  EXPECT_FALSE(WriteSstable(path, 1, Metric::kL2, rows, opts).ok());
  opts.compression = CompressionCodec::kZstd;
  EXPECT_FALSE(WriteSstable(path, 1, Metric::kL2, rows, opts).ok());
}

#endif

TEST(Manifest, AtomicSwapLeavesPriorGeneration) {
  const std::string dir = ::testing::TempDir();
  const std::string path = dir + "/MANIFEST";
  std::remove(path.c_str());

  Manifest m1;
  m1.generation = 1;
  m1.segments.push_back({1, "seg_000001.ast", ""});
  ASSERT_TRUE(WriteManifest(path, m1).ok());

  {
    std::ofstream out(path + ".tmp");
    out << "ASTMANIFEST1\ngeneration=2\nsegment=2\tseg_000002.ast\n";
  }

  auto loaded = ReadManifest(path);
  ASSERT_TRUE(loaded.ok());
  EXPECT_EQ(loaded.value().generation, 1u);
  ASSERT_EQ(loaded.value().segments.size(), 1u);
  EXPECT_EQ(loaded.value().segments[0].segment_id, 1u);
  EXPECT_TRUE(loaded.value().segments[0].hnsw_path.empty());

  Manifest m2;
  m2.generation = 2;
  m2.segments.push_back({2, "seg_000002.ast", "index/seg_000002.hnsw"});
  ASSERT_TRUE(WriteManifest(path, m2).ok());
  loaded = ReadManifest(path);
  ASSERT_TRUE(loaded.ok());
  EXPECT_EQ(loaded.value().generation, 2u);
  ASSERT_EQ(loaded.value().segments.size(), 1u);
  EXPECT_EQ(loaded.value().segments[0].hnsw_path, "index/seg_000002.hnsw");
  std::remove(path.c_str());
  std::remove((path + ".tmp").c_str());
}

TEST(Manifest, CorruptAndMissing) {
  EXPECT_FALSE(ReadManifest("/no/such/MANIFEST").ok());
  const std::string path = ::testing::TempDir() + "/MANIFEST_BAD";
  {
    std::ofstream out(path);
    out << "NOTMAGIC\n";
  }
  EXPECT_FALSE(ReadManifest(path).ok());
  std::remove(path.c_str());
}

TEST(Crc32, KnownEmptyAndNonEmpty) {
  EXPECT_NE(Crc32("", 0), Crc32("a", 1));
  EXPECT_EQ(Crc32("abc", 3), Crc32("abc", 3));
}

TEST(SizeTiered, BucketByExponentialSize) {
  EXPECT_EQ(SizeTieredBucket(0), 0);
  EXPECT_EQ(SizeTieredBucket(1), 0);
  EXPECT_EQ(SizeTieredBucket(3), 0);
  EXPECT_EQ(SizeTieredBucket(4), 1);
  EXPECT_EQ(SizeTieredBucket(15), 1);
  EXPECT_EQ(SizeTieredBucket(16), 2);
  EXPECT_EQ(SizeTieredBucket(64), 3);
}

TEST(SizeTiered, NoPickBelowThreshold) {
  std::vector<size_t> sizes = {1, 1, 1};
  EXPECT_FALSE(
      SelectSizeTieredCompaction(sizes, /*tier_threshold=*/4).has_value());
  EXPECT_FALSE(
      SelectSizeTieredCompaction(sizes, /*tier_threshold=*/0).has_value());
  EXPECT_FALSE(
      SelectSizeTieredCompaction({1}, /*tier_threshold=*/4).has_value());
}

TEST(SizeTiered, SelectsLowestOverflowingTier) {
  // Four flush-sized segments → pick all of tier 0.
  std::vector<size_t> sizes = {1, 1, 1, 1};
  auto pick = SelectSizeTieredCompaction(sizes, 4);
  ASSERT_TRUE(pick.has_value());
  EXPECT_EQ(pick->tier, 0);
  ASSERT_EQ(pick->input_indices.size(), 4u);
  EXPECT_EQ(pick->input_indices[0], 0u);
  EXPECT_EQ(pick->input_indices[3], 3u);

  // Mixed tiers: three small + four medium-sized → pick the medium tier (4).
  sizes = {1, 1, 1, 8, 8, 8, 8};
  pick = SelectSizeTieredCompaction(sizes, 4);
  ASSERT_TRUE(pick.has_value());
  EXPECT_EQ(pick->tier, SizeTieredBucket(8));
  ASSERT_EQ(pick->input_indices.size(), 4u);
  EXPECT_EQ(pick->input_indices[0], 3u);
  EXPECT_EQ(pick->input_indices[3], 6u);
}

TEST(SizeTiered, PrefersLowerTierWhenBothOverflow) {
  // Both tier 0 and tier 1 overflow; lowest tier wins.
  std::vector<size_t> sizes = {1, 1, 1, 1, 8, 8, 8, 8};
  auto pick = SelectSizeTieredCompaction(sizes, 4);
  ASSERT_TRUE(pick.has_value());
  EXPECT_EQ(pick->tier, 0);
  EXPECT_EQ(pick->input_indices.size(), 4u);
}

#if ASTER_ENABLE_HNSW
TEST(Compaction, InsertIntoLargestWhenGhostFractionLow) {
  std::vector<Row> big;
  for (int i = 0; i < 40; ++i) {
    big.push_back(MakeRow("id" + std::to_string(i),
                          {static_cast<float>(i), static_cast<float>(i % 3)},
                          static_cast<Timestamp>(i)));
  }
  std::vector<Row> small;
  for (int i = 0; i < 5; ++i) {
    small.push_back(MakeRow("new" + std::to_string(i),
                            {static_cast<float>(i + 1), 0.5f},
                            static_cast<Timestamp>(100 + i)));
  }
  auto seg_big = Segment::Build(1, Metric::kL2, std::move(big));
  auto seg_small = Segment::Build(2, Metric::kL2, std::move(small));

  HnswParams params;
  params.m = 8;
  params.ef_construction = 32;
  params.ef_search_default = 32;
  auto merged =
      CompactSegments(99, Metric::kL2, {seg_big, seg_small},
                      /*drop_tombstones=*/true, params, 42,
                      /*enable_insert_into_largest=*/true,
                      /*insert_largest_staleness_debt_threshold=*/0.5);
  EXPECT_EQ(merged->row_count(), 45u);
  EXPECT_TRUE(merged->search_uses_hnsw());
  const std::vector<float> query = {1.0f, 0.5f};
  auto hits = merged->Search(query, 3, 32);
  EXPECT_FALSE(hits.empty());
}
#endif

#if ASTER_ENABLE_HNSW
TEST(Segment, FastTagsUseTheGraphAndMissLittle) {
  constexpr uint32_t kDim = 8, kRows = 6000, kTop = 5, kEf = 16;
  std::mt19937 rng(3);
  std::normal_distribution<float> normal;
  std::vector<Row> rows;
  for (uint32_t i = 0; i < kRows; ++i) {
    std::vector<float> v(kDim);
    for (float& x : v) x = normal(rng);
    std::set<std::string> tags = {i % 2 == 0 ? "even" : "odd"};
    if (i % 10 != 0) tags.insert("most");
    if (i % 500 == 0) tags.insert("rare");
    // Many rows, none of them near a query on the other side.
    if (v[0] > 0) tags.insert("right");
    char id[16];
    std::snprintf(id, sizeof(id), "%05u", i);
    rows.push_back(MakeRow(id, std::move(v), 1 + i, false, std::move(tags)));
  }
  for (const auto encoding :
       {VectorEncoding::kFloat32, VectorEncoding::kInt10}) {
    auto made = Segment::Build(
        4, Metric::kL2, std::make_shared<std::vector<Row>>(rows), encoding);
    ASSERT_TRUE(made.ok());
    const auto segment = made.value();
    ASSERT_TRUE(segment->TryBeginIndexBuild());
    segment->CompleteIndexBuild(RebuildHnswFromLiveRows(
        Metric::kL2, HnswParams{}, segment->MaterializedRows(), 1));
    RowMask hidden(kRows);
    for (uint32_t i = 0; i < kRows; i += 7) (void)hidden.Insert(i);

    size_t found = 0, asked = 0, differs = 0;
    for (int q = 0; q < 100; ++q) {
      std::vector<float> query(kDim);
      for (float& x : query) x = normal(rng);
      for (const std::set<std::string>& tags :
           std::vector<std::set<std::string>>{{"even"},
                                              {"most"},
                                              {"even", "most"},
                                              {"rare"},
                                              {"right"},
                                              {"even", "none"}}) {
        const auto exact = segment->SearchRows(query, kTop, kEf, tags, &hidden);
        const auto fast = segment->SearchRows(query, kTop, kEf, tags, &hidden,
                                              0, /*fast_tags=*/true);
        ASSERT_EQ(fast.size(), exact.size());
        std::set<uint32_t> truth;
        for (const RowHit& hit : exact) truth.insert(hit.ordinal);
        for (size_t i = 0; i < fast.size(); ++i) {
          const uint32_t row = fast[i].ordinal;
          EXPECT_FALSE(hidden.Contains(row));
          const TagIndex::Filter filter(segment->tag_index(), tags);
          EXPECT_TRUE(filter.Matches(row));
          if (i > 0) {
            EXPECT_GE(fast[i - 1].score, fast[i].score);
          }
          found += truth.count(row);
          ++asked;
          differs += truth.count(row) == 0;
        }
        if (tags.contains("rare")) {
          for (size_t i = 0; i < fast.size(); ++i) {
            EXPECT_EQ(fast[i].ordinal, exact[i].ordinal);
          }
        }
      }
    }
    EXPECT_GE(static_cast<double>(found), 0.95 * static_cast<double>(asked));
    EXPECT_GT(differs, 0u) << "the graph was not used";
  }
}
#endif  // ASTER_ENABLE_HNSW

TEST(Segment, TaggedSearchFiltersNonMatches) {
  std::vector<Row> rows = {
      MakeRow("a", {1.0f, 0.0f}, 1, false, {"keep"}),
      MakeRow("b", {0.0f, 1.0f}, 2, false, {"drop"}),
      MakeRow("c", {0.9f, 0.1f}, 3, false, {"keep"}),
  };
  auto segment = Segment::Build(3, Metric::kCosine, std::move(rows));
  const std::set<std::string> tags = {"keep"};
  const std::vector<float> query = {1.0f, 0.0f};
  auto hits = segment->Search(query, 5, 0, tags);
  ASSERT_EQ(hits.size(), 2u);
  EXPECT_EQ(hits[0].id, "a");
}

}  // namespace
}  // namespace aster
