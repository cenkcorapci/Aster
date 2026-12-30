#include "aster/index/ivf.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <utility>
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

// What IvfLists::Build did before training skipped any comparison: every round
// compares every sampled vector with every centroid. It is what the build must
// still write, byte for byte.
struct ReferenceBuild {
  std::string file;
  int reseeds = 0;  // lists that were empty and started over
  int settled = 0;  // rounds after which nothing changed
};

void Unit(std::span<float> v) {
  const float norm = std::sqrt(Dot(v, v));
  if (norm > 0.0f) {
    for (float& x : v) x /= norm;
  }
}

ReferenceBuild Reference(Metric metric, const IvfParams& params,
                         const CompactVectorStore& vectors,
                         std::span<const uint32_t> rows,
                         std::span<const uint32_t> slots, uint64_t seed) {
  ReferenceBuild out;
  const size_t n = rows.size();
  const uint32_t dim = vectors.dimension();
  const auto wanted = params.lists > 0
                          ? params.lists
                          : static_cast<uint32_t>(
                                std::lround(std::sqrt(static_cast<double>(n))));
  const uint32_t lists = static_cast<uint32_t>(std::min<size_t>(
      {std::max(wanted, 1u), IvfLists::kMaxLists, std::max<size_t>(n, 1)}));
  const bool unit = metric == Metric::kCosine || metric == Metric::kJaccard;
  const Metric grouping = unit                    ? Metric::kDot
                          : metric == Metric::kL1 ? Metric::kL1
                                                  : Metric::kL2;
  const FloatKernel kernel = KernelFor(grouping);
  const float sign = IsDistance(grouping) ? -1.0f : 1.0f;
  const auto load = [&](size_t i, std::span<float> v) {
    (void)vectors.Decode(slots[i], v);
    if (unit) Unit(v);
  };

  std::mt19937_64 rng(seed);
  size_t sample_size = std::min(n, size_t{lists} * 64);
  sample_size = std::min(
      sample_size, std::max<size_t>(size_t{lists} * 4,
                                    (size_t{32} << 20) /
                                        (std::max(dim, 1u) * sizeof(float))));
  sample_size = std::min(sample_size, n);
  std::vector<uint32_t> picks;
  if (sample_size == n) {
    picks = Range(n);
  } else {
    for (size_t i = 0; i < sample_size; ++i) {
      const size_t begin = i * n / sample_size;
      const size_t end = (i + 1) * n / sample_size;
      picks.push_back(static_cast<uint32_t>(begin + rng() % (end - begin)));
    }
  }
  for (size_t i = picks.size(); i > 1; --i) {
    std::swap(picks[i - 1], picks[rng() % i]);
  }
  std::vector<float> sample(sample_size * dim);
  const auto sample_at = [&](size_t i) {
    return std::span<float>(sample.data() + i * dim, dim);
  };
  for (size_t i = 0; i < sample_size; ++i) load(picks[i], sample_at(i));

  const size_t words = size_t{lists} * dim;
  std::vector<float> centroids(words, 0.0f);
  std::copy_n(sample.begin(), std::min(words, sample.size()),
              centroids.begin());
  const auto nearest_to = [&](std::span<const float> v) {
    uint32_t best = 0;
    float best_score = -std::numeric_limits<float>::infinity();
    for (uint32_t c = 0; c < lists; ++c) {
      const float score =
          sign * kernel(centroids.data() + size_t{c} * dim, v.data(), dim);
      if (score > best_score) {
        best_score = score;
        best = c;
      }
    }
    return best;
  };
  std::vector<uint32_t> nearest(sample_size);
  for (int round = 0; round < 10 && lists > 1; ++round) {
    for (size_t i = 0; i < sample_size; ++i) {
      nearest[i] = nearest_to(sample_at(i));
    }
    std::vector<double> sums(words, 0.0);
    std::vector<uint32_t> counts(lists, 0);
    for (size_t i = 0; i < sample_size; ++i) {
      for (uint32_t d = 0; d < dim; ++d) {
        sums[size_t{nearest[i]} * dim + d] += sample_at(i)[d];
      }
      ++counts[nearest[i]];
    }
    const std::vector<float> before = centroids;
    bool reseeded = false;
    for (uint32_t c = 0; c < lists; ++c) {
      const std::span<float> centroid(centroids.data() + size_t{c} * dim, dim);
      if (counts[c] == 0) {
        const std::span<float> v = sample_at(rng() % sample_size);
        std::copy(v.begin(), v.end(), centroid.begin());
        reseeded = true;
        ++out.reseeds;
        continue;
      }
      for (uint32_t d = 0; d < dim; ++d) {
        centroid[d] = static_cast<float>(sums[size_t{c} * dim + d] / counts[c]);
      }
      if (unit) Unit(centroid);
    }
    if (!reseeded &&
        std::memcmp(before.data(), centroids.data(), words * 4) == 0) {
      ++out.settled;
    }
  }

  std::vector<std::vector<uint32_t>> members(lists);
  std::vector<float> v(dim);
  for (size_t i = 0; i < n; ++i) {
    load(i, v);
    members[nearest_to(v)].push_back(rows[i]);
  }
  const auto put = [&out](const void* data, size_t bytes) {
    out.file.append(static_cast<const char*>(data), bytes);
  };
  const uint32_t header[16] = {
      0x41495646u,  1,     static_cast<uint32_t>(metric),
      dim,          lists, static_cast<uint32_t>(n),
      params.probes};
  put(header, sizeof(header));
  put(centroids.data(), words * 4);
  uint32_t start = 0;
  put(&start, 4);
  for (const auto& list : members) {
    start += static_cast<uint32_t>(list.size());
    put(&start, 4);
  }
  for (const auto& list : members) put(list.data(), list.size() * 4);
  const uint32_t crc = Crc32(out.file.data(), out.file.size());
  put(&crc, 4);
  return out;
}

enum class Shape { kClusters, kNoise, kCopies, kGrid, kExtreme };

std::vector<float> Data(Shape shape, size_t n, uint32_t dim, uint32_t seed) {
  std::mt19937 rng(seed);
  std::normal_distribution<float> normal;
  std::vector<float> centers(12 * size_t{dim});
  for (float& x : centers) x = 3.0f * normal(rng);
  std::vector<float> data(n * dim);
  for (size_t i = 0; i < n; ++i) {
    float* const row = data.data() + i * dim;
    const size_t center = rng() % 12;
    for (uint32_t d = 0; d < dim; ++d) {
      switch (shape) {
        case Shape::kClusters:
        case Shape::kExtreme:
          row[d] = centers[center * dim + d] + 0.2f * normal(rng);
          break;
        case Shape::kNoise:
          row[d] = normal(rng);
          break;
        case Shape::kCopies:  // 5 vectors over and over, one of them zero
          row[d] = center % 5 == 0 ? 0.0f : centers[(center % 5) * dim + d];
          break;
        case Shape::kGrid:  // many exactly equal scores
          row[d] = static_cast<float>(static_cast<int>(rng() % 3) - 1);
          break;
      }
    }
    if (shape == Shape::kExtreme) {
      // Scores that overflow or are no numbers, next to ordinary ones.
      const float kinds[] = {1e30f, -1e30f, 3e19f,
                             std::numeric_limits<float>::infinity(),
                             std::numeric_limits<float>::quiet_NaN()};
      if (i % 17 == 3) row[rng() % dim] = kinds[rng() % 5];
      if (i % 41 == 0) std::fill(row, row + dim, 0.0f);
    }
  }
  return data;
}

// Builds with 1, 2 and 4 threads and compares each file with the reference's.
ReferenceBuild ExpectAsBefore(Metric metric, const IvfParams& params,
                              const CompactVectorStore& vectors,
                              std::span<const uint32_t> rows,
                              std::span<const uint32_t> slots, uint64_t seed) {
  ReferenceBuild reference =
      Reference(metric, params, vectors, rows, slots, seed);
  for (const unsigned threads : {1u, 2u, 4u}) {
    const auto built =
        IvfLists::Build(metric, params, vectors, rows, slots, seed, threads);
    EXPECT_TRUE(built.ok());
    if (!built.ok()) break;
    EXPECT_TRUE(FileOf(built.value()) == reference.file)
        << "metric " << static_cast<int>(metric) << " encoding "
        << static_cast<int>(vectors.encoding()) << " rows " << rows.size()
        << " lists " << params.lists << " seed " << seed << " threads "
        << threads;
  }
  return reference;
}

CompactVectorStore Encode(VectorEncoding encoding, uint32_t dim,
                          const std::vector<float>& data) {
  return CompactVectorStore::Encode(encoding, dim, data.data(),
                                    data.size() / dim)
      .value();
}

TEST(Ivf, TrainingWritesWhatFullScansWrite) {
  int reseeds = 0, settled = 0;
  for (const Shape shape :
       {Shape::kClusters, Shape::kNoise, Shape::kCopies, Shape::kGrid}) {
    for (const auto encoding :
         {VectorEncoding::kFloat32, VectorEncoding::kFloat16,
          VectorEncoding::kInt8Sq, VectorEncoding::kInt10}) {
      const uint32_t dim = 129;
      const auto store = Encode(encoding, dim, Data(shape, 400, dim, 5));
      const auto rows = Range(store.size());
      for (const Metric metric : {Metric::kL2, Metric::kCosine, Metric::kDot,
                                  Metric::kL1, Metric::kJaccard}) {
        for (const uint64_t seed : {1u, 99u}) {
          const auto r =
              ExpectAsBefore(metric, {.lists = 12}, store, rows, rows, seed);
          reseeds += r.reseeds;
          settled += r.settled;
        }
      }
    }
  }
  // Both ways out of a round were taken.
  EXPECT_GT(reseeds, 0);
  EXPECT_GT(settled, 0);
}

TEST(Ivf, TrainingWithFewManyOrNoLists) {
  for (const uint32_t dim : {1u, 3u, 65u}) {
    for (const size_t n : {0u, 1u, 2u, 7u, 40u, 300u}) {
      const auto data = Data(Shape::kClusters, std::max<size_t>(n, 1), dim, 8);
      const auto store = Encode(VectorEncoding::kFloat32, dim, data);
      const auto rows = Range(n);
      for (const uint32_t lists : {0u, 1u, 2u, 3u, 1000u}) {
        ExpectAsBefore(Metric::kL2, {.lists = lists, .probes = 2}, store, rows,
                       rows, 4);
      }
    }
  }
  // Rows that are not their own slots, with vectors left out.
  const auto store =
      Encode(VectorEncoding::kInt8Sq, 8, Data(Shape::kClusters, 1200, 8, 2));
  std::vector<uint32_t> rows, slots;
  for (uint32_t i = 0; i < 1200; i += 3) {
    rows.push_back(i / 3);
    slots.push_back(1199 - i);
  }
  ExpectAsBefore(Metric::kCosine, {}, store, rows, slots, 6);
}

TEST(Ivf, TrainingWithScoresThatAreNotFinite) {
  for (const auto encoding :
       {VectorEncoding::kFloat32, VectorEncoding::kFloat16}) {
    for (const uint32_t seed : {1u, 2u, 3u}) {
      const auto store =
          Encode(encoding, 132, Data(Shape::kExtreme, 400, 132, seed));
      const auto rows = Range(store.size());
      for (const Metric metric : {Metric::kL2, Metric::kCosine, Metric::kL1}) {
        for (const uint32_t lists : {2u, 9u, 40u}) {
          ExpectAsBefore(metric, {.lists = lists}, store, rows, rows, seed);
        }
      }
    }
  }
}

// Small inputs on which a shortcut too many shows.
TEST(Ivf, TrainingWhereShortcutsGoWrong) {
  const float inf = std::numeric_limits<float>::infinity();
  const float nan = std::numeric_limits<float>::quiet_NaN();
  const auto check = [](Metric metric, uint32_t dim, uint32_t lists,
                        uint64_t seed, const std::vector<float>& data) {
    const auto store = Encode(VectorEncoding::kFloat32, dim, data);
    const auto rows = Range(store.size());
    ExpectAsBefore(metric, {.lists = lists}, store, rows, rows, seed);
  };
  // A list that was reseeded may draw another vector in the next round, even if
  // no centroid changed in this one.
  check(Metric::kL1, 1, 3, 2, {0, 3, 3, 3, 3, 0, 3});
  // A centroid that stayed but scores no number cannot be compared with.
  check(Metric::kL1, 1, 4, 1, {-1, inf, -1, nan, 2});
  check(Metric::kL2, 3, 5, 5, {nan, 0, 2, 0, -inf, 2, 1, 0, 2});
}

TEST(Ivf, CancelledAtAnyMomentOrNotAtAll) {
  const auto store =
      Encode(VectorEncoding::kFloat32, 32, Data(Shape::kClusters, 3000, 32, 9));
  const auto rows = Range(store.size());
  const std::string whole =
      Reference(Metric::kL2, {}, store, rows, rows, 1).file;
  for (int i = 0; i < 40; ++i) {
    std::atomic<bool> cancel{false};
    std::thread canceller([&] {
      std::this_thread::sleep_for(std::chrono::microseconds(i * i * 20));
      cancel = true;
    });
    const auto built = IvfLists::Build(Metric::kL2, {}, store, rows, rows, 1,
                                       1 + i % 4, &cancel);
    canceller.join();
    if (built.ok()) {
      EXPECT_TRUE(FileOf(built.value()) == whole);
    } else {
      EXPECT_EQ(built.status().code(), StatusCode::kUnavailable);
    }
  }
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
    const uint32_t values[] = {
        0u, 1u, 0xFFFFFFFFu, 0x7FFFFFFFu, 65536u, static_cast<uint32_t>(rng())};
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
