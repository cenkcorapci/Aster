#include <gtest/gtest.h>

#include <sys/stat.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "aster/core/hash.h"
#include "aster/storage/atomic_file.h"
#include "aster/storage/concurrent_memtable.h"
#include "aster/storage/id_filter.h"
#include "aster/storage/segment.h"
#include "aster/storage/segment_merge.h"

namespace aster {
namespace {

Row MakeRow(const std::string& id, std::vector<float> vec, Timestamp ts,
            Version version = 0, bool tombstone = false,
            std::set<std::string> tags = {}) {
  Row row;
  row.id = id;
  row.vector = std::move(vec);
  row.timestamp = ts;
  row.version = version;
  row.tombstone = tombstone;
  row.tags = std::move(tags);
  return row;
}

std::string TempPath(const char* name) {
  const char* dir = std::getenv("TEST_TMPDIR");
  std::filesystem::path base =
      dir ? dir : std::filesystem::temp_directory_path();
  return (base / name).string();
}

std::string ReadAll(const std::string& path) {
  std::ifstream in(path);
  return std::string(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
}

TEST(ConcurrentMemtable, LastWriteWinsAndTieKeepsTheFirst) {
  ConcurrentMemtable mem(Metric::kL2);
  EXPECT_TRUE(mem.Apply(MakeRow("a", {1.0f, 0.0f}, 1)));
  EXPECT_FALSE(mem.Apply(MakeRow("a", {0.0f, 1.0f}, 1)));  // equal version
  EXPECT_TRUE(mem.Apply(MakeRow("a", {0.0f, 1.0f}, 2)));
  const uint32_t snap = mem.snapshot();
  const uint32_t entry = mem.Find("a", Hash64("a"), snap);
  ASSERT_NE(entry, ConcurrentMemtable::kNone);
  const Row got = mem.Materialize(entry);
  EXPECT_EQ(got.timestamp, 2u);
  ASSERT_EQ(got.vector.size(), 2u);
  EXPECT_EQ(got.vector[0], 0.0f);
  EXPECT_EQ(mem.row_count(), 1u);
}

TEST(ConcurrentMemtable, SnapshotHidesLaterWrites) {
  ConcurrentMemtable mem(Metric::kL2);
  ASSERT_TRUE(mem.Apply(MakeRow("a", {1.0f, 0.0f}, 1)));
  const uint32_t snap = mem.snapshot();
  ASSERT_TRUE(mem.Apply(MakeRow("b", {0.0f, 1.0f}, 2)));
  EXPECT_EQ(mem.Find("b", Hash64("b"), snap), ConcurrentMemtable::kNone);
  EXPECT_NE(mem.Find("b", Hash64("b"), mem.snapshot()),
            ConcurrentMemtable::kNone);
  const std::vector<float> query = {1.0f, 0.0f};
  const auto hits = mem.Search(query, 5, {}, snap);
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(mem.row(hits[0].ordinal).id, "a");
}

TEST(ConcurrentMemtable, SearchHonorsTagsAndTombstones) {
  ConcurrentMemtable mem(Metric::kCosine);
  ASSERT_TRUE(mem.Apply(MakeRow("keep", {1.0f, 0.0f}, 1, 0, false, {"x"})));
  ASSERT_TRUE(mem.Apply(MakeRow("drop", {0.9f, 0.1f}, 2, 0, false, {"y"})));
  ASSERT_TRUE(mem.Apply(MakeRow("keep", {}, 3, 0, true, {"x"})));
  const std::vector<float> query = {1.0f, 0.0f};
  const auto hits = mem.Search(query, 5, {"x"}, mem.snapshot());
  EXPECT_TRUE(hits.empty());
  const auto sorted = mem.SortedEntries();
  ASSERT_EQ(sorted.size(), 2u);
  EXPECT_EQ(mem.row(sorted[0]).id, "drop");
  EXPECT_EQ(mem.row(sorted[1]).id, "keep");
  EXPECT_TRUE(mem.row(sorted[1]).tombstone);
}

TEST(ConcurrentMemtable, JointScansKeepRowsAtTheCut) {
  ConcurrentMemtable mem(Metric::kL2);
  for (int i = 0; i < 5; ++i) {  // scores 0, -1, -1, -4, -9
    Row row;
    row.id = std::to_string(i);
    row.vector = {std::vector<float>{0, 1, 1, 2, 3}[i]};
    row.timestamp = 1;
    ASSERT_TRUE(mem.Apply(std::move(row)));
  }
  const std::vector<float> query = {0.0f};
  const auto found = [&](const JointScan& joint) {
    std::vector<uint32_t> out;
    for (const RowHit& hit :
         mem.Search(query, 100, {}, mem.snapshot(), 0, &joint)) {
      out.push_back(hit.ordinal);
    }
    return out;
  };
  SharedCut cut;
  cut.Raise(-4.0f);
  EXPECT_EQ(found({10, {}, &cut}), (std::vector<uint32_t>{0, 1, 2, 3}));
  EXPECT_EQ(found({2, [](uint32_t row) { return row != 1; }, &cut}),
            (std::vector<uint32_t>{0, 2}));
  EXPECT_EQ(cut.value(), -1.0f);
}

TEST(ConcurrentMemtable, ReadersSeeConsistentSnapshots) {
  ConcurrentMemtable mem(Metric::kL2);
  std::atomic<bool> writer_done{false};
  std::atomic<int> reads{0};
  std::thread reader([&] {
    while (!writer_done.load() || reads.load() == 0) {
      const uint32_t snap = mem.snapshot();
      if (snap == 0) continue;
      const uint32_t entry = mem.Find("k", Hash64("k"), snap);
      if (entry == ConcurrentMemtable::kNone) continue;
      const Row row = mem.Materialize(entry);
      EXPECT_EQ(row.id, "k");
      EXPECT_EQ(row.vector.size(), 2u);
      if (entry < snap) EXPECT_LE(row.timestamp, static_cast<Timestamp>(snap));
      reads.fetch_add(1);
    }
  });
  for (int i = 1; i <= 200; ++i) {
    ASSERT_TRUE(mem.Apply(MakeRow("k", {static_cast<float>(i), 0.0f},
                                  static_cast<Timestamp>(i))));
  }
  writer_done.store(true);
  reader.join();
  EXPECT_GT(reads.load(), 0);
  const Row last = mem.Materialize(mem.Find("k", Hash64("k"), mem.snapshot()));
  EXPECT_EQ(last.timestamp, 200u);
}

TEST(SegmentMerge, KeepsNewestAndFirstOnATie) {
  auto older = Segment::Build(
      1, Metric::kL2,
      {MakeRow("a", {1.0f, 0.0f}, 1), MakeRow("b", {0.0f, 1.0f}, 1)});
  auto newer = Segment::Build(
      2, Metric::kL2,
      {MakeRow("a", {0.0f, 1.0f}, 2), MakeRow("c", {0.5f, 0.5f}, 1)});
  auto tie_first =
      Segment::Build(3, Metric::kL2, {MakeRow("d", {1.0f, 1.0f}, 4)});
  auto tie_second =
      Segment::Build(4, Metric::kL2, {MakeRow("d", {0.0f, 0.0f}, 4)});
  SegmentMerge merge({older, newer, tie_first, tie_second}, {},
                     [](std::string_view, const RowStamp&) { return false; });
  ASSERT_EQ(merge.row_count(), 4u);
  const auto rows = merge.Rows({0, merge.row_count()});
  ASSERT_TRUE(rows.ok());
  const RowTable& table = *rows.value();
  ASSERT_EQ(table.size(), 4u);
  EXPECT_EQ(table.id(0), "a");
  EXPECT_EQ(table.stamp(0).timestamp, 2u);
  EXPECT_EQ(table.id(1), "b");
  EXPECT_EQ(table.id(2), "c");
  EXPECT_EQ(table.id(3), "d");
  // Rows() omits vectors; the surviving payload is read with VectorOf.
  EXPECT_EQ(merge.VectorOf(3)[0], 1.0f);  // first input wins the tie
  EXPECT_TRUE(merge.uniform_dimension());
  EXPECT_EQ(merge.dimension(), 2u);
}

TEST(SegmentMerge, HiddenRowsAndDroppedTombstones) {
  auto segment = Segment::Build(
      1, Metric::kL2,
      {MakeRow("a", {1.0f, 0.0f}, 1), MakeRow("b", {}, 2, 0, true),
       MakeRow("c", {0.0f, 1.0f}, 3)});
  RowMask hidden(segment->row_count());
  // Rows are stored sorted by id: a, b, c.
  ASSERT_TRUE(hidden.Insert(0));
  SegmentMerge merge({segment}, {&hidden},
                     [](std::string_view, const RowStamp&) { return true; });
  ASSERT_EQ(merge.row_count(), 1u);
  const auto rows = merge.Rows({0, 1});
  ASSERT_TRUE(rows.ok());
  EXPECT_EQ(rows.value()->id(0), "c");
  const auto slots = merge.LiveSlots({0, 1});
  ASSERT_EQ(slots.size(), 1u);
  EXPECT_EQ(slots[0], 0u);
  const auto vector = merge.VectorOf(0);
  ASSERT_EQ(vector.size(), 2u);
  EXPECT_EQ(vector[1], 1.0f);
}

TEST(AtomicFile, CommitReplacesAndAbortLeavesTheOldFile) {
  const std::string path = TempPath("atomic_target");
  ASSERT_TRUE(WriteFileAtomic(path, "old", false).ok());
  {
    auto file = AtomicFile::Create(path);
    ASSERT_TRUE(file.ok());
    ASSERT_TRUE(file.value().Append("new").ok());
  }
  EXPECT_EQ(ReadAll(path), "old");
  EXPECT_FALSE(std::filesystem::exists(path + ".tmp"));

  ASSERT_TRUE(WriteFileAtomic(path, "new", true).ok());
  EXPECT_EQ(ReadAll(path), "new");

  ASSERT_TRUE(WriteFileAtomic(path, "secret", true, 0600).ok());
  struct stat st{};
  ASSERT_EQ(::stat(path.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600);
}

TEST(IdFilter, InsertedHashesMayMatchAndEmptyDoesNot) {
  IdFilter empty;
  EXPECT_FALSE(empty.MayContain(Hash64("a")));
  IdFilter filter(8);
  filter.Insert(Hash64("a"));
  EXPECT_TRUE(filter.MayContain(Hash64("a")));
}

}  // namespace
}  // namespace aster
