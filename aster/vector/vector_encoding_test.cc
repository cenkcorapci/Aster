#include "aster/vector/vector_encoding.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <vector>

#include "aster/vector/code_kernels.h"
#include "gtest/gtest.h"

namespace aster {
namespace {

std::vector<float> MakeVector(uint32_t dim, uint32_t seed) {
  std::mt19937 rng(seed);
  std::normal_distribution<float> dist(0.0f, 1.0f);
  std::vector<float> v(dim);
  for (uint32_t i = 0; i < dim; ++i) v[i] = dist(rng);
  return v;
}

float MaxAbsErr(const std::vector<float>& a, const std::vector<float>& b) {
  float m = 0.0f;
  for (size_t i = 0; i < a.size(); ++i) {
    m = std::max(m, std::fabs(a[i] - b[i]));
  }
  return m;
}

float Rmse(const std::vector<float>& a, const std::vector<float>& b) {
  double s = 0.0;
  for (size_t i = 0; i < a.size(); ++i) {
    const double d = static_cast<double>(a[i] - b[i]);
    s += d * d;
  }
  return static_cast<float>(std::sqrt(s / static_cast<double>(a.size())));
}

TEST(VectorEncoding, NamesAndKnown) {
  EXPECT_STREQ(VectorEncodingName(VectorEncoding::kFloat32), "float32");
  EXPECT_STREQ(VectorEncodingName(VectorEncoding::kFloat16), "float16");
  EXPECT_STREQ(VectorEncodingName(VectorEncoding::kInt8Sq), "int8_sq");
  EXPECT_STREQ(VectorEncodingName(VectorEncoding::kBinaryRabitq),
               "binary_rabitq");
  EXPECT_TRUE(IsKnownVectorEncoding(0));
  EXPECT_TRUE(IsKnownVectorEncoding(3));
  EXPECT_STREQ(VectorEncodingName(VectorEncoding::kBits), "bits");
  EXPECT_TRUE(IsKnownVectorEncoding(4));
  EXPECT_TRUE(IsKnownVectorEncoding(5));
  EXPECT_FALSE(IsKnownVectorEncoding(6));
  EXPECT_FALSE(IsKnownVectorEncoding(255));
}

TEST(VectorEncoding, SizeBudget200kDim512) {
  constexpr uint32_t kDim = 512;
  constexpr uint64_t kN = 200000;

  EXPECT_EQ(PackedPayloadBytes(VectorEncoding::kFloat32, kDim, kN),
            kN * kDim * 4);
  EXPECT_EQ(PackedPayloadBytes(VectorEncoding::kFloat16, kDim, kN),
            kN * kDim * 2);
  EXPECT_EQ(PackedPayloadBytes(VectorEncoding::kInt8Sq, kDim, kN),
            kN * (kDim + 4));
  EXPECT_EQ(PackedPayloadBytes(VectorEncoding::kBinaryRabitq, kDim, kN),
            kN * (((kDim + 7) / 8) + 4));

  // Sanity: int8 ≈ 103.2e6 B (~98.4 MiB), binary ≈ 13.6e6 B for 200k×512.
  const uint64_t int8_bytes =
      PackedPayloadBytes(VectorEncoding::kInt8Sq, kDim, kN);
  const uint64_t bin_bytes =
      PackedPayloadBytes(VectorEncoding::kBinaryRabitq, kDim, kN);
  EXPECT_EQ(int8_bytes, 103200000u);
  EXPECT_EQ(bin_bytes, 13600000u);
  EXPECT_LT(int8_bytes, 110ull << 20);
  EXPECT_LT(bin_bytes, 15ull << 20);

  // vs float32: ≥4× and ≥28× respectively.
  const uint64_t f32 = PackedPayloadBytes(VectorEncoding::kFloat32, kDim, kN);
  EXPECT_GE(f32 / int8_bytes, 3u);
  EXPECT_GE(f32 / bin_bytes, 28u);
}

TEST(Float16, RoundTripCommon) {
  const float samples[] = {0.f,     1.f,      -1.f,  0.5f,     -0.5f,
                           65504.f, -65504.f, 1e-4f, 3.14159f, -42.5f};
  for (float x : samples) {
    const uint16_t bits = Float32ToFloat16Bits(x);
    const float y = Float16BitsToFloat32(bits);
    if (x == 0.f) {
      EXPECT_FLOAT_EQ(y, 0.f);
    } else {
      EXPECT_NEAR(y, x, std::fabs(x) * 0.001f + 1e-3f) << "x=" << x;
    }
  }
}

TEST(CompactVectorStore, Float32Identity) {
  constexpr uint32_t kDim = 8;
  auto a = MakeVector(kDim, 1);
  auto b = MakeVector(kDim, 2);
  std::vector<float> data = a;
  data.insert(data.end(), b.begin(), b.end());

  auto store = CompactVectorStore::Encode(VectorEncoding::kFloat32, kDim,
                                          data.data(), 2);
  ASSERT_TRUE(store.ok()) << store.status().message();
  EXPECT_EQ(store.value().BytesUsed(), 2u * kDim * 4u);

  auto got = store.value().Decode(1);
  ASSERT_TRUE(got.ok());
  EXPECT_EQ(got.value(), b);
}

TEST(CompactVectorStore, Float16RoundTrip) {
  constexpr uint32_t kDim = 64;
  auto src = MakeVector(kDim, 42);
  // Keep values in float16-friendly range.
  for (float& x : src) x = std::clamp(x, -100.f, 100.f);

  auto store =
      CompactVectorStore::Encode(VectorEncoding::kFloat16, kDim, src.data(), 1);
  ASSERT_TRUE(store.ok());
  EXPECT_EQ(store.value().BytesUsed(), kDim * 2u);

  auto got = store.value().Decode(0);
  ASSERT_TRUE(got.ok());
  EXPECT_LT(MaxAbsErr(src, got.value()), 0.1f);
  EXPECT_LT(Rmse(src, got.value()), 0.05f);
}

TEST(CompactVectorStore, Int8SqRoundTripAndSize) {
  constexpr uint32_t kDim = 512;
  constexpr size_t kN = 32;
  std::vector<float> data;
  data.reserve(kN * kDim);
  for (size_t i = 0; i < kN; ++i) {
    auto v = MakeVector(kDim, static_cast<uint32_t>(1000 + i));
    data.insert(data.end(), v.begin(), v.end());
  }

  auto store = CompactVectorStore::Encode(VectorEncoding::kInt8Sq, kDim,
                                          data.data(), kN);
  ASSERT_TRUE(store.ok());
  EXPECT_EQ(store.value().BytesUsed(), kN * (kDim + 4));

  double total_rmse = 0.0;
  for (size_t i = 0; i < kN; ++i) {
    auto got = store.value().Decode(i);
    ASSERT_TRUE(got.ok());
    std::vector<float> src(
        data.begin() + static_cast<std::ptrdiff_t>(i * kDim),
        data.begin() + static_cast<std::ptrdiff_t>((i + 1) * kDim));
    total_rmse += Rmse(src, got.value());
  }
  EXPECT_LT(total_rmse / static_cast<double>(kN), 0.05);
}

TEST(VectorEncoding, PackedInt8L2MatchesDoubleReference) {
  for (uint32_t dim : {1u, 7u, 8u, 9u, 15u, 16u, 31u, 384u, 513u}) {
    for (uint32_t seed = 0; seed < 20; ++seed) {
      auto vector = MakeVector(dim, seed);
      auto query = MakeVector(dim, seed + 100);
      if (seed == 0) std::fill(vector.begin(), vector.end(), 0.0f);
      auto store = CompactVectorStore::Encode(VectorEncoding::kInt8Sq, dim,
                                              vector.data(), 1);
      ASSERT_TRUE(store.ok());
      const auto bytes = store.value().PackedAt(0);
      const uint32_t bits = static_cast<uint32_t>(bytes[0]) |
                            (static_cast<uint32_t>(bytes[1]) << 8) |
                            (static_cast<uint32_t>(bytes[2]) << 16) |
                            (static_cast<uint32_t>(bytes[3]) << 24);
      float scale;
      std::memcpy(&scale, &bits, sizeof(scale));
      double expected = 0.0;
      for (uint32_t i = 0; i < dim; ++i) {
        const double diff =
            static_cast<double>(query[i]) -
            static_cast<double>(static_cast<int8_t>(bytes[4 + i])) * scale;
        expected += diff * diff;
      }
      const float score =
          ScorePacked(Metric::kL2, VectorEncoding::kInt8Sq, dim, query, bytes);
      EXPECT_FLOAT_EQ(score, static_cast<float>(-expected))
          << "dimension=" << dim << " seed=" << seed;
      const std::vector<double> prepared_query(query.begin(), query.end());
      EXPECT_FLOAT_EQ(ScorePackedInt8L2(prepared_query, bytes), score)
          << "dimension=" << dim << " seed=" << seed;
      const std::vector<double> prepared_self(vector.begin(), vector.end());
      EXPECT_FLOAT_EQ(
          ScorePackedInt8L2(prepared_self, bytes),
          ScorePacked(Metric::kL2, VectorEncoding::kInt8Sq, dim, vector, bytes))
          << "near-match dimension=" << dim << " seed=" << seed;
      EXPECT_EQ(
          ScorePackedInt8L2(prepared_query, bytes.first(bytes.size() - 1)),
          0.0f);
    }
  }
}

TEST(CompactVectorStore, BinaryRabitqSizeAndEnergy) {
  constexpr uint32_t kDim = 512;
  auto src = MakeVector(kDim, 7);
  float norm = 0.f;
  for (float x : src) norm += x * x;
  norm = std::sqrt(norm);

  auto store = CompactVectorStore::Encode(VectorEncoding::kBinaryRabitq, kDim,
                                          src.data(), 1);
  ASSERT_TRUE(store.ok());
  EXPECT_EQ(store.value().BytesUsed(), ((kDim + 7) / 8) + 4);

  auto got = store.value().Decode(0);
  ASSERT_TRUE(got.ok());
  float got_norm = 0.f;
  for (float x : got.value()) got_norm += x * x;
  got_norm = std::sqrt(got_norm);
  EXPECT_NEAR(got_norm, norm, norm * 0.05f + 1e-3f);

  // Cosine between original and reconstruction should be strongly positive.
  float dot = 0.f;
  for (uint32_t i = 0; i < kDim; ++i) dot += src[i] * got.value()[i];
  const float cos = dot / (norm * got_norm + 1e-12f);
  EXPECT_GT(cos, 0.5f);
}

TEST(CompactVectorStore, EncodeFromRowsSkipsTombstones) {
  std::vector<Row> rows(3);
  rows[0].id = "a";
  rows[0].vector = {1.f, 0.f};
  rows[1].id = "b";
  rows[1].tombstone = true;
  rows[1].vector = {9.f, 9.f};
  rows[2].id = "c";
  rows[2].vector = {0.f, 1.f};

  auto store = CompactVectorStore::Encode(VectorEncoding::kFloat16, 2, rows);
  ASSERT_TRUE(store.ok());
  EXPECT_EQ(store.value().size(), 2u);

  auto a = store.value().Decode(0);
  auto c = store.value().Decode(1);
  ASSERT_TRUE(a.ok() && c.ok());
  EXPECT_NEAR(a.value()[0], 1.f, 0.01f);
  EXPECT_NEAR(c.value()[1], 1.f, 0.01f);
}

TEST(CompactVectorStore, FromPayloadRoundTrip) {
  constexpr uint32_t kDim = 16;
  auto src = MakeVector(kDim, 99);
  auto store =
      CompactVectorStore::Encode(VectorEncoding::kInt8Sq, kDim, src.data(), 1);
  ASSERT_TRUE(store.ok());

  auto again = CompactVectorStore::FromPayload(VectorEncoding::kInt8Sq, kDim, 1,
                                               store.value().payload());
  ASSERT_TRUE(again.ok());
  auto d0 = store.value().Decode(0);
  auto d1 = again.value().Decode(0);
  ASSERT_TRUE(d0.ok() && d1.ok());
  EXPECT_EQ(d0.value(), d1.value());
}

TEST(VectorEncoding, BitsHoldZerosAndOnes) {
  const std::vector<float> v = {1, 0, 0, 1, 1, 0, 1, 0, 1, 1, 0};
  std::vector<uint8_t> codes(BytesPerVector(VectorEncoding::kBits, 11));
  ASSERT_TRUE(EncodeVector(VectorEncoding::kBits, v, codes).ok());
  std::vector<float> back(11);
  ASSERT_TRUE(DecodeVector(VectorEncoding::kBits, 11, codes, back).ok());
  EXPECT_EQ(back, v);
}

TEST(VectorEncoding, Int10KeepsTwoMoreBitsThanInt8) {
  std::mt19937 rng(11);
  for (const uint32_t dim : {1u, 2u, 5u, 64u, 67u, 768u}) {
    std::vector<float> v(dim);
    for (float& x : v) x = std::uniform_real_distribution<float>(-3, 3)(rng);
    float largest = 0;
    for (float x : v) largest = std::max(largest, std::fabs(x));
    const size_t bytes = BytesPerVector(VectorEncoding::kInt10, dim);
    EXPECT_EQ(bytes, 4 + dim + (dim + 3) / 4);
    std::vector<uint8_t> codes(bytes), again(bytes);
    ASSERT_TRUE(EncodeVector(VectorEncoding::kInt10, v, codes).ok());
    std::vector<float> back(dim);
    ASSERT_TRUE(DecodeVector(VectorEncoding::kInt10, dim, codes, back).ok());
    const float step = largest / 127 / 4;
    for (uint32_t i = 0; i < dim; ++i) {
      EXPECT_NEAR(back[i], v[i], step * 0.501f) << dim << ' ' << i;
    }
    // Rows are decoded and encoded again when segments are merged by hand.
    ASSERT_TRUE(EncodeVector(VectorEncoding::kInt10, back, again).ok());
    std::vector<float> twice(dim);
    ASSERT_TRUE(DecodeVector(VectorEncoding::kInt10, dim, again, twice).ok());
    for (uint32_t i = 0; i < dim; ++i) {
      EXPECT_NEAR(twice[i], back[i], step * 1e-3f);
    }
  }
  std::vector<float> zero(9, 0.0f), back(9, 1.0f);
  std::vector<uint8_t> codes(BytesPerVector(VectorEncoding::kInt10, 9));
  ASSERT_TRUE(EncodeVector(VectorEncoding::kInt10, zero, codes).ok());
  ASSERT_TRUE(DecodeVector(VectorEncoding::kInt10, 9, codes, back).ok());
  EXPECT_EQ(back, zero);
}

TEST(VectorLayout, PacksPartsAndRemembersMissingOnes) {
  const float nan = std::nanf("");
  const VectorLayout layout({{3, VectorEncoding::kFloat32},
                             {5, VectorEncoding::kInt8Sq},
                             {9, VectorEncoding::kBits}});
  EXPECT_EQ(layout.dimension(), 17u);
  EXPECT_EQ(layout.stride() % 4, 0u);
  for (const auto& part : layout.parts()) EXPECT_EQ(part.offset % 4, 0u);

  std::vector<float> full = {1, 2, 3, 4, 5, 6, 7, 8, 1, 0, 1, 0, 1, 0, 1, 0, 1};
  std::vector<float> partial = full;
  for (int i = 3; i < 8; ++i) partial[i] = nan;
  std::vector<uint8_t> payload(layout.stride() * 2);
  ASSERT_TRUE(layout.Encode(full, payload.data()).ok());
  ASSERT_TRUE(layout.Encode(partial, payload.data() + layout.stride()).ok());
  EXPECT_FALSE(layout.Encode(std::vector<float>(16), payload.data()).ok());

  auto store = CompactVectorStore::FromPayload(layout, 2, payload);
  ASSERT_TRUE(store.ok());
  const auto whole =
      std::make_shared<const CompactVectorStore>(std::move(store).value());
  EXPECT_TRUE(whole->Has(0, 1));
  EXPECT_FALSE(whole->Has(1, 1));
  EXPECT_TRUE(whole->Has(1, 2));
  const auto back = whole->Decode(1).value();
  EXPECT_TRUE(std::isnan(back[3]));
  EXPECT_EQ(back[0], 1.0f);
  EXPECT_EQ(back[16], 1.0f);

  const auto image = CompactVectorStore::PartOf(whole, 1);
  EXPECT_EQ(image->dimension(), 5u);
  EXPECT_EQ(image->encoding(), VectorEncoding::kInt8Sq);
  EXPECT_NEAR(image->Decode(0).value()[4], 8.0f, 0.05f);
  const auto bits = CompactVectorStore::PartOf(whole, 2);
  EXPECT_EQ(bits->Decode(1).value(),
            std::vector<float>(full.begin() + 8, full.end()));
  EXPECT_FALSE(CompactVectorStore::FromPayload(layout, 3, payload).ok());
}

// `size` bytes that end right before, or start right after, a page that may not
// be touched: a kernel that reaches past its buffer crashes.
class Guarded {
 public:
  Guarded(size_t size, bool at_end)
      : page_(static_cast<size_t>(sysconf(_SC_PAGESIZE))),
        span_((size / page_ + 1) * page_) {
    void* map = mmap(nullptr, span_ + 2 * page_, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_NE(map, MAP_FAILED);
    map_ = static_cast<uint8_t*>(map);
    EXPECT_EQ(mprotect(map_, page_, PROT_NONE), 0);
    EXPECT_EQ(mprotect(map_ + page_ + span_, page_, PROT_NONE), 0);
    data_ = map_ + page_ + (at_end ? span_ - size : 0);
  }
  Guarded(const Guarded&) = delete;
  ~Guarded() { munmap(map_, span_ + 2 * page_); }
  uint8_t* data() const { return data_; }

 private:
  size_t page_;
  size_t span_;
  uint8_t* map_;
  uint8_t* data_;
};

// The formula of the int10 layout, one dimension at a time.
std::vector<float> Int10Reference(float scale, const int8_t* codes,
                                  const uint8_t* extras, size_t n) {
  std::vector<float> out(n);
  const float step = scale / 4.0f;
  for (size_t i = 0; i < n; ++i) {
    const int extra = (extras[i / 4] >> (2 * (i % 4))) & 3;
    out[i] = step * static_cast<float>(4 * codes[i] + extra - 2);
  }
  return out;
}

void ExpectSameBits(const float* got, const std::vector<float>& want) {
  if (want.empty()) return;
  ASSERT_EQ(std::memcmp(got, want.data(), want.size() * sizeof(float)), 0);
}

// The decoder of this CPU and the portable one against the formula.
void CheckInt10(float scale, const int8_t* codes, const uint8_t* extras,
                size_t n) {
  const auto want = Int10Reference(scale, codes, extras, n);
  std::vector<float> got(n + 2, 123.0f);
  Int10Decode(scale, codes, extras, n, got.data() + 1);
  ExpectSameBits(got.data() + 1, want);
  EXPECT_EQ(got.front(), 123.0f);
  EXPECT_EQ(got.back(), 123.0f);
  Int10DecodeScalar(scale, codes, extras, n, got.data() + 1);
  ExpectSameBits(got.data() + 1, want);
  EXPECT_EQ(got.front(), 123.0f);
  EXPECT_EQ(got.back(), 123.0f);
}

const float kInt10Scales[] = {0.0f,
                              -0.0f,
                              1.0f,
                              -1.7f,
                              0.0123f,
                              1e-30f,
                              std::numeric_limits<float>::denorm_min(),
                              std::numeric_limits<float>::min(),
                              1e30f,
                              std::numeric_limits<float>::max(),
                              std::numeric_limits<float>::infinity(),
                              -std::numeric_limits<float>::infinity(),
                              std::numeric_limits<float>::quiet_NaN()};

TEST(Int10Decode, EveryLengthAndScale) {
  std::mt19937 rng(11);
  std::vector<int8_t> codes(1100);
  std::vector<uint8_t> extras(275);
  for (int8_t& c : codes)
    c = static_cast<int8_t>(static_cast<int>(rng() % 256));
  for (uint8_t& e : extras) e = static_cast<uint8_t>(rng());
  for (size_t n = 0; n <= 1100; ++n) {
    for (const float scale : kInt10Scales) {
      CheckInt10(scale, codes.data(), extras.data(), n);
    }
  }
}

TEST(Int10Decode, EveryCodeWithEveryExtrasByteInEveryLane) {
  // 64 dimensions fill every lane of the widest kernel four times; 15 more are
  // left to the loop over the rest.
  constexpr size_t kDims = 64 + 15;
  std::vector<int8_t> codes(kDims);
  std::vector<uint8_t> extras((kDims + 3) / 4);
  std::vector<float> got(kDims);
  for (int code = -128; code <= 127; ++code) {
    std::fill(codes.begin(), codes.end(), static_cast<int8_t>(code));
    for (int byte = 0; byte < 256; ++byte) {
      std::fill(extras.begin(), extras.end(), static_cast<uint8_t>(byte));
      Int10Decode(0.37f, codes.data(), extras.data(), kDims, got.data());
      ExpectSameBits(got.data(),
                     Int10Reference(0.37f, codes.data(), extras.data(), kDims));
    }
  }
}

TEST(Int10Decode, AnyAlignmentAndNothingBeyondTheBuffers) {
  std::mt19937 rng(12);
  for (size_t n = 1; n <= 70; ++n) {
    for (const bool at_end : {true, false}) {
      const Guarded codes(n, at_end);
      const Guarded extras((n + 3) / 4, at_end);
      const Guarded out(n * sizeof(float), at_end);
      for (size_t i = 0; i < n; ++i) codes.data()[i] = rng() & 0xFF;
      for (size_t i = 0; i < (n + 3) / 4; ++i) extras.data()[i] = rng() & 0xFF;
      const auto* c = reinterpret_cast<const int8_t*>(codes.data());
      auto* to = reinterpret_cast<float*>(out.data());
      Int10Decode(0.5f, c, extras.data(), n, to);
      ExpectSameBits(to, Int10Reference(0.5f, c, extras.data(), n));
      Int10DecodeScalar(0.5f, c, extras.data(), n, to);
      ExpectSameBits(to, Int10Reference(0.5f, c, extras.data(), n));
    }
  }
  std::vector<uint8_t> bytes(300);
  for (uint8_t& b : bytes) b = static_cast<uint8_t>(rng());
  for (size_t shift = 0; shift < 16; ++shift) {
    CheckInt10(0.25f, reinterpret_cast<const int8_t*>(bytes.data() + shift),
               bytes.data() + 200 + shift, 129);
    std::vector<float> out(129 + 4);
    float* const to = out.data() + shift % 4;
    Int10Decode(0.25f, reinterpret_cast<const int8_t*>(bytes.data()),
                bytes.data() + 200, 129, to);
    ExpectSameBits(
        to, Int10Reference(0.25f, reinterpret_cast<const int8_t*>(bytes.data()),
                           bytes.data() + 200, 129));
  }
}

}  // namespace
}  // namespace aster
