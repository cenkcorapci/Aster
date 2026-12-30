#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <type_traits>
#include <vector>

#include "aster/core/row_mask.h"
#include "aster/core/topk_heap.h"
#include "aster/vector/code_kernels.h"
#include "aster/vector/distance.h"
#include "aster/vector/packed_scorer.h"
#include "aster/vector/vector_encoding.h"

namespace aster {
namespace {

std::vector<int8_t> RandomInt8(size_t n, std::mt19937& rng) {
  std::uniform_int_distribution<int> dist(-127, 127);
  std::vector<int8_t> v(n);
  for (int8_t& x : v) x = static_cast<int8_t>(dist(rng));
  return v;
}

std::vector<float> RandomFloat(size_t n, std::mt19937& rng) {
  std::uniform_real_distribution<float> dist(-1.0f, 1.0f);
  std::vector<float> v(n);
  for (float& x : v) x = dist(rng);
  return v;
}

TEST(CodeKernels, Int8MatchesScalarAcrossLengths) {
  std::mt19937 rng(7);
  for (size_t n :
       {0u, 1u, 7u, 8u, 15u, 16u, 31u, 32u, 63u, 64u, 127u, 128u, 255u, 384u}) {
    const auto a = RandomInt8(n, rng);
    const auto b = RandomInt8(n, rng);
    const Int8DotResult scalar = Int8DotNormScalar(a.data(), b.data(), n);
    const Int8DotResult simd = Int8DotNorm(a.data(), b.data(), n);
    EXPECT_EQ(simd.dot, scalar.dot) << n;
    EXPECT_EQ(simd.norm2, scalar.norm2) << n;
    EXPECT_EQ(Int8Dot(a.data(), b.data(), n), scalar.dot) << n;
  }
}

TEST(CodeKernels, FloatKernelsMatchDecodedReference) {
  std::mt19937 rng(11);
  constexpr size_t kN = 48;
  const auto query = RandomFloat(kN, rng);
  const auto codes_i8 = RandomInt8(kN, rng);
  float scale = 0.25f;
  float l2 = 0.0f;
  float dot = 0.0f;
  for (size_t i = 0; i < kN; ++i) {
    const float decoded = scale * static_cast<float>(codes_i8[i]);
    const float d = query[i] - decoded;
    l2 += d * d;
    dot += query[i] * static_cast<float>(codes_i8[i]);
  }
  // Kernels accumulate in float; large int8 magnitudes make the absolute
  // gap bigger than a tight absolute epsilon even when the result matches.
  EXPECT_NEAR(Int8L2Squared(query.data(), scale, codes_i8.data(), kN), l2,
              1e-4f * std::max(1.0f, std::fabs(l2)));
  EXPECT_NEAR(Int8FloatDot(query.data(), codes_i8.data(), kN), dot,
              1e-4f * std::max(1.0f, std::fabs(dot)));

  std::vector<uint8_t> half(kN * 2);
  // IEEE binary16 of 1.0 is 0x3c00; store a few exact values and zeros.
  for (size_t i = 0; i < kN; ++i) {
    half[2 * i] = 0;
    half[2 * i + 1] = 0;
  }
  half[0] = 0x00;
  half[1] = 0x3c;  // 1.0 little-endian
  float expect_l2 = 0.0f;
  float expect_dot = 0.0f;
  for (size_t i = 0; i < kN; ++i) {
    const float v = (i == 0) ? 1.0f : 0.0f;
    const float d = query[i] - v;
    expect_l2 += d * d;
    expect_dot += query[i] * v;
  }
  EXPECT_NEAR(Float16L2Squared(query.data(), half.data(), kN), expect_l2,
              1e-4f * std::max(1.0f, std::fabs(expect_l2)));
  EXPECT_NEAR(Float16Dot(query.data(), half.data(), kN), expect_dot,
              1e-4f * std::max(1.0f, std::fabs(expect_dot)));
}

TEST(CodeKernels, HammingDistanceCountsBits) {
  const uint8_t a[] = {0x00, 0xFF, 0x0F};
  const uint8_t b[] = {0xFF, 0xFF, 0xF0};
  EXPECT_EQ(HammingDistance(a, b, 3), 8u + 0u + 8u);
  EXPECT_STREQ(Int8KernelName()[0] == '\0' ? "" : Int8KernelName(),
               Int8KernelName());
}

TEST(TopKHeap, KeepsBestAndPrefersLowerOrdinalOnTies) {
  TopKHeap heap(3);
  heap.Push(1.0f, 4);
  heap.Push(3.0f, 2);
  heap.Push(2.0f, 1);
  heap.Push(3.0f, 1);  // ties the current best, lower ordinal wins in
  heap.Push(0.5f, 0);
  heap.Push(std::numeric_limits<float>::quiet_NaN(), 9);
  ASSERT_TRUE(heap.full());
  const auto got = heap.TakeSorted();
  ASSERT_EQ(got.size(), 3u);
  EXPECT_EQ(got[0].ordinal, 1u);
  EXPECT_EQ(got[0].score, 3.0f);
  EXPECT_EQ(got[1].ordinal, 2u);
  EXPECT_EQ(got[2].ordinal, 1u);
  EXPECT_EQ(got[2].score, 2.0f);
}

TEST(TopKHeap, MergeMatchesASingleScan) {
  TopKHeap all(4);
  TopKHeap left(4);
  TopKHeap right(4);
  for (uint32_t i = 0; i < 20; ++i) {
    const float score = static_cast<float>((i * 7) % 11);
    all.Push(score, i);
    (i < 10 ? left : right).Push(score, i);
  }
  left.Merge(right);
  const auto a = all.TakeSorted();
  const auto b = left.TakeSorted();
  ASSERT_EQ(a.size(), b.size());
  for (size_t i = 0; i < a.size(); ++i) {
    EXPECT_EQ(a[i].ordinal, b[i].ordinal);
    EXPECT_EQ(a[i].score, b[i].score);
  }
}

TEST(RowMask, InsertAndContains) {
  RowMask mask(130);
  EXPECT_FALSE(mask.Contains(0));
  EXPECT_TRUE(mask.Insert(0));
  EXPECT_FALSE(mask.Insert(0));
  EXPECT_TRUE(mask.Insert(64));
  EXPECT_TRUE(mask.Insert(129));
  EXPECT_TRUE(mask.Contains(0));
  EXPECT_TRUE(mask.Contains(64));
  EXPECT_TRUE(mask.Contains(129));
  EXPECT_FALSE(mask.Contains(1));
  EXPECT_EQ(mask.count(), 3u);
}

float ReferenceScore(Metric metric, VectorEncoding enc, uint32_t dim,
                     const std::vector<float>& query,
                     const CompactVectorStore& store, uint32_t slot) {
  return ScorePacked(metric, enc, dim, query, store.PackedAt(slot));
}

TEST(PackedQuery, PreciseMatchesScorePacked) {
  constexpr uint32_t kDim = 16;
  std::mt19937 rng(3);
  std::vector<float> rows(4 * kDim);
  for (float& x : rows) x = std::uniform_real_distribution<float>(-1, 1)(rng);
  const auto query = RandomFloat(kDim, rng);

  for (VectorEncoding enc : {VectorEncoding::kFloat32, VectorEncoding::kFloat16,
                             VectorEncoding::kInt8Sq, VectorEncoding::kInt10,
                             VectorEncoding::kBinaryRabitq}) {
    auto store = CompactVectorStore::Encode(enc, kDim, rows.data(), 4);
    ASSERT_TRUE(store.ok()) << store.status().message();
    for (Metric metric : {Metric::kL2, Metric::kDot, Metric::kCosine}) {
      PackedQuery packed(metric, store.value(), query);
      ASSERT_TRUE(packed.ok());
      for (uint32_t slot = 0; slot < 4; ++slot) {
        const float got = packed.Precise(slot);
        const float want =
            ReferenceScore(metric, enc, kDim, query, store.value(), slot);
        EXPECT_NEAR(got, want, 2e-3f)
            << static_cast<int>(enc) << " " << static_cast<int>(metric) << " "
            << slot;
      }
    }
  }
}

TEST(PackedQuery, Int8SlackCoversQuantizationError) {
  constexpr uint32_t kDim = 32;
  std::mt19937 rng(5);
  std::vector<float> rows(8 * kDim);
  for (float& x : rows) x = std::uniform_real_distribution<float>(-1, 1)(rng);
  auto store =
      CompactVectorStore::Encode(VectorEncoding::kInt8Sq, kDim, rows.data(), 8);
  ASSERT_TRUE(store.ok());
  const auto query = RandomFloat(kDim, rng);
  for (Metric metric : {Metric::kL2, Metric::kDot, Metric::kCosine}) {
    PackedQuery packed(metric, store.value(), query);
    ASSERT_TRUE(packed.ok());
    if (!packed.approximate()) continue;
    packed.Visit([&](const auto& scorer) {
      using S = std::decay_t<decltype(scorer)>;
      if constexpr (std::is_same_v<S, packed_internal::Int8Scorer>) {
        for (uint32_t slot = 0; slot < 8; ++slot) {
          float slack = 0.0f;
          const float approx = scorer.WithSlack(slot, &slack);
          const float precise = packed.Precise(slot);
          EXPECT_LE(std::fabs(approx - precise), slack + 1e-4f)
              << static_cast<int>(metric) << " " << slot;
        }
      }
    });
  }
}

TEST(PackedQuery, Int10SlackCoversWhatTheScanLeavesOut) {
  std::mt19937 rng(7);
  for (const uint32_t dim : {1u, 3u, 13u, 64u, 130u, 768u}) {
    constexpr size_t kRows = 50;
    std::vector<float> rows(kRows * dim);
    for (size_t i = 0; i < rows.size(); ++i) {
      const float size = std::pow(10.0f, static_cast<float>(i / dim % 5) - 2);
      rows[i] = size * std::normal_distribution<float>()(rng);
    }
    std::fill(rows.begin(), rows.begin() + dim, 0.0f);
    auto store = CompactVectorStore::Encode(VectorEncoding::kInt10, dim,
                                            rows.data(), kRows);
    ASSERT_TRUE(store.ok());
    const auto query = RandomFloat(dim, rng);
    for (Metric metric : {Metric::kL2, Metric::kDot, Metric::kCosine}) {
      PackedQuery packed(metric, store.value(), query);
      ASSERT_TRUE(packed.ok());
      packed.Visit([&](const auto& scorer) {
        if constexpr (std::is_same_v<std::decay_t<decltype(scorer)>,
                                     packed_internal::Int8Scorer>) {
          for (uint32_t slot = 0; slot < kRows; ++slot) {
            float slack = 0.0f;
            const float fast = scorer.WithSlack(slot, &slack);
            const float precise = packed.Precise(slot);
            // Written so that NaN fails.
            EXPECT_TRUE(std::fabs(fast - precise) <=
                        slack + 1e-5f * std::fabs(precise))
                << dim << ' ' << static_cast<int>(metric) << ' ' << slot << ' '
                << fast << ' ' << precise << ' ' << slack;
          }
        }
      });
    }
  }
}

TEST(PackedQuery, RejectsWrongDimension) {
  std::vector<float> row = {1.0f, 0.0f};
  auto store =
      CompactVectorStore::Encode(VectorEncoding::kFloat32, 2, row.data(), 1);
  ASSERT_TRUE(store.ok());
  const std::vector<float> query = {1.0f};
  PackedQuery packed(Metric::kL2, store.value(), query);
  EXPECT_FALSE(packed.ok());
}

TEST(CodeKernels, Float16KernelsAgreeWithEachOther) {
  std::mt19937 rng(5);
  std::normal_distribution<float> normal;
  for (size_t n : {1u, 7u, 8u, 15u, 16u, 17u, 100u, 128u, 771u}) {
    std::vector<float> query(n);
    for (float& x : query) x = normal(rng);
    std::vector<uint8_t> codes(4 * 2 * n + 1);
    const uint8_t* rows[4];
    for (size_t j = 0; j < 4; ++j) {
      uint8_t* row = codes.data() + 1 + j * 2 * n;  // not aligned
      rows[j] = row;
      for (size_t i = 0; i < n; ++i) {
        // Zero, the largest and a subnormal value among ordinary ones.
        const float x = i == 3   ? 65504.0f
                        : i == 5 ? 3e-6f
                        : i == 6 ? 0.0f
                                 : normal(rng);
        const uint16_t bits = Float32ToFloat16Bits(x);
        row[2 * i] = static_cast<uint8_t>(bits);
        row[2 * i + 1] = static_cast<uint8_t>(bits >> 8);
      }
    }
    float l2[4], dot[4];
    Float16L2Squared4(query.data(), rows, n, l2);
    Float16Dot4(query.data(), rows, n, dot);
    std::vector<float> decoded(n);
    for (size_t j = 0; j < 4; ++j) {
      EXPECT_EQ(l2[j], Float16L2Squared(query.data(), rows[j], n)) << n;
      EXPECT_EQ(dot[j], Float16Dot(query.data(), rows[j], n)) << n;
      Float16Decode(rows[j], n, decoded.data());
      for (size_t i = 0; i < n; ++i) {
        EXPECT_EQ(decoded[i], Float16BitsToFloat32(static_cast<uint16_t>(
                                  rows[j][2 * i] | rows[j][2 * i + 1] << 8)));
      }
    }
  }
}

TEST(PackedPairs, Float16PairsNeedNoDecodedCopy) {
  constexpr uint32_t kDim = 37, kRows = 9;
  std::mt19937 rng(6);
  std::normal_distribution<float> normal;
  std::vector<float> rows(kRows * kDim);
  for (float& x : rows) x = normal(rng);
  std::fill_n(rows.begin() + 2 * kDim, kDim, 0.0f);          // no direction
  std::copy_n(rows.begin(), kDim, rows.begin() + 5 * kDim);  // a copy of row 0
  auto store = CompactVectorStore::Encode(VectorEncoding::kFloat16, kDim,
                                          rows.data(), kRows);
  ASSERT_TRUE(store.ok());
  const auto decoded = store.value().DecodeAll();
  ASSERT_TRUE(decoded.ok());
  const auto row = [&](uint32_t i) {
    return VectorView(decoded.value().data() + i * kDim, kDim);
  };
  for (Metric metric :
       {Metric::kL2, Metric::kDot, Metric::kCosine, Metric::kL1}) {
    PackedPairs pairs(metric, store.value());
    pairs.Visit([&](const auto& scorer) {
      for (uint32_t a = 0; a < kRows; ++a) {
        for (uint32_t b = 0; b < kRows; ++b) {
          const float want = Score(metric, row(a), row(b));
          EXPECT_NEAR(scorer(a, b), want, 1e-4f * (1.0f + std::fabs(want)));
          EXPECT_EQ(scorer(a, b), scorer(b, a));
        }
        if constexpr (requires(uint32_t* b, float* f) {
                        scorer.Four(a, b, f);
                      }) {
          const uint32_t others[4] = {a, 5, 2, 8};
          float scores[4];
          scorer.Four(a, others, scores);
          for (int j = 0; j < 4; ++j)
            EXPECT_EQ(scores[j], scorer(a, others[j]));
        }
      }
      // The builder knows copies by this.
      EXPECT_EQ(scorer(0, 5), scorer(0, 0));
    });
  }
  // Another store must not see rows that the thread has decoded before.
  std::reverse(rows.begin(), rows.end());
  auto other = CompactVectorStore::Encode(VectorEncoding::kFloat16, kDim,
                                          rows.data(), kRows);
  ASSERT_TRUE(other.ok());
  PackedPairs first(Metric::kDot, store.value());
  PackedPairs second(Metric::kDot, other.value());
  const auto score = [](const PackedPairs& p) {
    return p.Visit([](const auto& scorer) { return scorer(0, 1); });
  };
  const float before = score(first);
  EXPECT_NE(score(second), before);
  EXPECT_EQ(score(first), before);
}

TEST(PackedPairs, Int8PairScoreMatchesDecodedVectors) {
  constexpr uint32_t kDim = 8;
  std::vector<float> rows = {1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0};
  auto store =
      CompactVectorStore::Encode(VectorEncoding::kInt8Sq, kDim, rows.data(), 2);
  ASSERT_TRUE(store.ok());
  auto decoded = store.value().DecodeAll();
  ASSERT_TRUE(decoded.ok());
  PackedPairs pairs(Metric::kL2, store.value());
  pairs.Visit([&](const auto& scorer) {
    const float got = scorer(0, 1);
    const float want =
        Score(Metric::kL2, VectorView(decoded.value().data(), kDim),
              VectorView(decoded.value().data() + kDim, kDim));
    EXPECT_NEAR(got, want, 1e-4f);
  });
}

}  // namespace
}  // namespace aster
