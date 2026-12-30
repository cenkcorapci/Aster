#include "aster/index/ivf.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "aster/core/crc32.h"
#include "aster/index/row_table.h"
#include "aster/vector/distance.h"

namespace aster {
namespace {

std::shared_ptr<const CompactVectorStore> Vectors(size_t n, uint32_t dim) {
  std::mt19937 rng(3);
  std::normal_distribution<float> normal;
  std::vector<float> data(n * dim);
  for (float& x : data) x = normal(rng);
  return std::make_shared<const CompactVectorStore>(
      CompactVectorStore::Encode(VectorEncoding::kFloat32, dim, data.data(), n)
          .value());
}

std::vector<uint32_t> Range(size_t n) {
  std::vector<uint32_t> out(n);
  std::iota(out.begin(), out.end(), 0u);
  return out;
}

Result<IvfLists> Build(const CompactVectorStore& vectors, IvfParams params,
                       unsigned threads = 1,
                       const std::atomic<bool>* cancel = nullptr) {
  const auto rows = Range(vectors.size());
  return IvfLists::Build(Metric::kL2, params, vectors, rows, rows, 1, threads,
                         cancel);
}

std::string FileOf(const IvfLists& lists) {
  std::string out;
  EXPECT_TRUE(lists
                  .Write([&](std::string_view piece) {
                    out += piece;
                    return Status::Ok();
                  })
                  .ok());
  return out;
}

TEST(Ivf, EveryRowIsInTheListOfItsNearestCentroid) {
  const auto vectors = Vectors(1000, 8);
  const auto built = Build(*vectors, {.lists = 20, .probes = 3});
  ASSERT_TRUE(built.ok());
  const IvfLists& lists = built.value();
  EXPECT_EQ(lists.list_count(), 20u);
  EXPECT_EQ(lists.default_probes(), 3u);
  EXPECT_EQ(lists.row_count(), 1000u);
  std::vector<int> seen(1000);
  for (uint32_t c = 0; c < lists.list_count(); ++c) {
    for (uint32_t row : lists.list(c)) {
      ++seen[row];
      const auto v = vectors->Decode(row).value();
      const float own = Score(Metric::kL2, v, lists.centroid(c));
      for (uint32_t other = 0; other < lists.list_count(); ++other) {
        EXPECT_GE(own + 1e-3f, Score(Metric::kL2, v, lists.centroid(other)));
      }
    }
  }
  EXPECT_EQ(seen, std::vector<int>(1000, 1));
}

TEST(Ivf, DefaultsFollowTheSize) {
  EXPECT_EQ(Build(*Vectors(10000, 2), {}).value().list_count(), 100u);
  EXPECT_EQ(Build(*Vectors(10000, 2), {}).value().default_probes(), 10u);
  EXPECT_EQ(Build(*Vectors(3, 2), {.lists = 50}).value().list_count(), 3u);
  EXPECT_EQ(Build(*Vectors(1, 2), {}).value().list_count(), 1u);
}

TEST(Ivf, SameWithAnyNumberOfThreads) {
  const auto vectors = Vectors(3000, 16);
  const std::string one = FileOf(Build(*vectors, {}, 1).value());
  EXPECT_EQ(one, FileOf(Build(*vectors, {}, 4).value()));
}

TEST(Ivf, IdenticalVectorsAndCancelling) {
  std::vector<float> same(500 * 4, 1.0f);
  const auto store =
      CompactVectorStore::Encode(VectorEncoding::kFloat32, 4, same.data(), 500);
  EXPECT_EQ(Build(store.value(), {}).value().row_count(), 500u);
  const std::atomic<bool> cancel{true};
  EXPECT_EQ(Build(store.value(), {}, 1, &cancel).status().code(),
            StatusCode::kUnavailable);
}

TEST(Ivf, FileRoundTripAndDamage) {
  const auto vectors = Vectors(200, 4);
  auto lists = Build(*vectors, {.lists = 6});
  lists.value().set_segment_id(uint64_t{1} << 40 | 7);
  const std::string file = FileOf(lists.value());
  const auto keep = std::make_shared<std::string>(file);
  const auto loaded = IvfLists::Load(*keep, keep);
  ASSERT_TRUE(loaded.ok());
  EXPECT_EQ(loaded.value().segment_id(), uint64_t{1} << 40 | 7);
  EXPECT_EQ(FileOf(loaded.value()), file);
  EXPECT_EQ(FileOf(IvfLists::Load(file, nullptr).value()), file);

  for (size_t i = 0; i < file.size(); ++i) {
    std::string bad = file;
    bad[i] = static_cast<char>(bad[i] ^ 0x10);
    EXPECT_FALSE(IvfLists::Load(bad, nullptr).ok()) << i;
  }
  for (size_t n = 0; n < file.size(); n += 3) {
    EXPECT_FALSE(IvfLists::Load(file.substr(0, n), nullptr).ok()) << n;
  }

  // With a matching checksum the numbers themselves must be checked.
  const auto rows = RowTable::FromRows(std::vector<Row>{}).value();
  const auto slots =
      std::make_shared<const std::vector<uint32_t>>(Range(vectors->size()));
  std::mt19937 rng(5);
  for (int i = 0; i < 3000; ++i) {
    std::string bad = file;
    const size_t word = rng() % (bad.size() / 4 - 1);
    const uint32_t values[] = {0u, 1u, 0xFFFFFFFFu, 0x7FFFFFFFu, 65536u,
                               static_cast<uint32_t>(rng())};
    std::memcpy(&bad[word * 4], &values[rng() % 6], 4);
    const uint32_t crc = Crc32(bad.data(), bad.size() - 4);
    std::memcpy(&bad[bad.size() - 4], &crc, 4);
    auto read = IvfLists::Load(bad, nullptr);
    if (!read.ok()) continue;
    const auto index = MakeIvfIndex(Metric::kL2, std::move(read).value(), rows,
                                    vectors, slots);
    if (index == nullptr) continue;
    (void)index->SearchRows(std::vector<float>(4, 0.5f), 10, 100, nullptr);
  }
}

}  // namespace
}  // namespace aster
