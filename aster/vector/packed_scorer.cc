// Preparing a query or a segment for the scorers of the header: rounding,
// tables and norms are computed once here. The scorers that decode a vector are
// here as well.

#include "aster/vector/packed_scorer.h"

#include <algorithm>
#include <atomic>
#include <limits>

namespace aster {
namespace {

constexpr bool kLittleEndian =
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    true;
#else
    false;
#endif

bool CanReadFloat32InPlace(const CompactVectorStore& store) {
  return kLittleEndian && store.encoding() == VectorEncoding::kFloat32 &&
         store.stride() % sizeof(float) == 0 &&
         reinterpret_cast<uintptr_t>(store.data()) % alignof(float) == 0;
}

float InverseNorm(float norm2) {
  return norm2 > 0.0f ? 1.0f / std::sqrt(norm2) : 0.0f;
}

// A code of all ones with scale 1 decodes to the sign the encoder applied to
// each dimension, so the preconditioner stays private to vector_encoding.cc.
std::vector<float> BinarySigns(uint32_t dim) {
  std::vector<uint8_t> codes(BytesPerVector(VectorEncoding::kBinaryRabitq, dim),
                             0xFF);
  const float one = 1.0f;
  std::memcpy(codes.data(), &one, sizeof(one));
  std::vector<float> signs(dim);
  (void)DecodeVector(VectorEncoding::kBinaryRabitq, dim, codes, signs);
  return signs;
}

}  // namespace

float packed_internal::DecodeScorer::operator()(uint32_t slot) const {
  thread_local std::vector<float> scratch;
  scratch.resize(store->dimension());
  if (!store->Decode(slot, scratch).ok()) {
    return -std::numeric_limits<float>::infinity();
  }
  return Score(metric, VectorView(query, scratch.size()), scratch);
}

float packed_internal::Int10Scorer::operator()(uint32_t slot) const {
  thread_local std::vector<float> row;
  row.resize(dim);
  const uint8_t* p = base + slot * stride;
  Int10Decode(LoadF32(p), reinterpret_cast<const int8_t*>(p + 4), p + 4 + dim,
              dim, row.data());
  if (metric == Metric::kL2) return -KernelFor(metric)(query, row.data(), dim);
  static const FloatKernel dot = DotKernel();
  const float product = dot(query, row.data(), dim);
  if (metric != Metric::kCosine) return product;
  const float norm2 = dot(row.data(), row.data(), dim);
  return norm2 > 0.0f ? product * inverse_query_norm / std::sqrt(norm2) : 0.0f;
}

PackedQuery::PackedQuery(Metric metric, const CompactVectorStore& store,
                         VectorView query)
    : metric_(metric), store_(&store), original_(query), query_(query) {
  if (query.empty() || query.size() != store.dimension()) return;
  ok_ = true;
  const uint32_t dim = store.dimension();
  double norm2 = 0.0;
  for (float x : query) norm2 += static_cast<double>(x) * x;
  query_norm2_ = static_cast<float>(norm2);
  inverse_query_norm_ = InverseNorm(query_norm2_);
  if (metric == Metric::kL1 && store.encoding() != VectorEncoding::kFloat32) {
    decode_ = true;
    return;
  }

  switch (store.encoding()) {
    case VectorEncoding::kFloat32:
    case VectorEncoding::kFloat16:
      direct_float32_ = CanReadFloat32InPlace(store);
      if (metric == Metric::kCosine) {
        normalized_.assign(query.begin(), query.end());
        for (float& x : normalized_) x *= inverse_query_norm_;
        query_ = normalized_;
        inverse_ = store.InverseNorms().data();
      }
      break;
    case VectorEncoding::kInt10:
      // Half an int8 step in every dimension: sqrt(dim) / 2 steps in length.
      beyond_codes_ = 0.5f * std::sqrt(static_cast<float>(dim)) * 1.001f;
      [[fallthrough]];
    case VectorEncoding::kInt8Sq: {
      std::vector<uint8_t> packed(BytesPerVector(VectorEncoding::kInt8Sq, dim));
      (void)EncodeVector(VectorEncoding::kInt8Sq, query, packed);
      query_scale_ = packed_internal::LoadF32(packed.data());
      codes_.resize(dim);
      std::memcpy(codes_.data(), packed.data() + 4, dim);
      double error2 = 0.0;
      for (uint32_t i = 0; i < dim; ++i) {
        const double e = static_cast<double>(query[i]) -
                         static_cast<double>(query_scale_) * codes_[i];
        error2 += e * e;
      }
      // Rounded up, as it is used as a bound.
      residual_ = static_cast<float>(std::sqrt(error2) * (1.0 + 1e-6));
      // Typical embeddings round to within 1% of their length. Beyond 3% the
      // query is not rounded.
      constexpr double kMaxRelativeError = 0.03;
      round_query_ = error2 <= kMaxRelativeError * kMaxRelativeError * norm2;
      break;
    }
    case VectorEncoding::kBinaryRabitq: {
      // For 4 dimensions each, the 16 possible sums of ±x. Entry v is entry v
      // without its lowest set bit, plus twice the x of that bit, whose sign
      // changes from - to +.
      const std::vector<float> signs = BinarySigns(dim);
      const size_t bytes = store.code_bytes() - 4;
      table_.assign(bytes * 32, 0.0f);
      for (size_t group = 0; group < bytes * 2; ++group) {
        float* t = table_.data() + group * 16;
        float x[4] = {0, 0, 0, 0};
        for (size_t bit = 0; bit < 4; ++bit) {
          const size_t i = group * 4 + bit;
          if (i < dim) x[bit] = query[i] * signs[i];
        }
        t[0] = -(x[0] + x[1] + x[2] + x[3]);
        for (unsigned v = 1; v < 16; ++v) {
          t[v] = t[v & (v - 1)] + 2.0f * x[__builtin_ctz(v)];
        }
      }
      break;
    }
    case VectorEncoding::kBits:
      decode_ = !IsBitMetric(metric);
      bits_.resize(store.code_bytes());
      (void)EncodeVector(VectorEncoding::kBits, query, bits_);
      break;
  }
}

float PackedQuery::Precise(uint32_t slot) const {
  if (store_->encoding() == VectorEncoding::kInt8Sq && !decode_) {
    return FloatScorerForInt8()(slot);
  }
  if (store_->encoding() == VectorEncoding::kInt10 && !decode_) {
    return ScorerForInt10()(slot);
  }
  return Visit([slot](const auto& scorer) { return scorer(slot); });
}

float PackedPairs::DecodedPairs::operator()(uint32_t a, uint32_t b) const {
  thread_local std::vector<float> x, y;
  x.resize(store->dimension());
  y.resize(store->dimension());
  if (!store->Decode(a, x).ok() || !store->Decode(b, y).ok()) {
    return -std::numeric_limits<float>::infinity();
  }
  return Score(metric, x, y);
}

const float* PackedPairs::HalfPairs::Row(uint32_t a) const {
  struct Decoded {
    uint64_t owner = 0;
    uint32_t slot = 0;
    std::vector<float> values;
  };
  // Valid for the last row of the last owner only, so memory stays small
  // however many segments a thread builds.
  thread_local Decoded last;
  if (last.owner != owner || last.slot != a) {
    last.values.resize(dim);
    Float16Decode(base + a * stride, dim, last.values.data());
    last.owner = owner;
    last.slot = a;
  }
  return last.values.data();
}

PackedPairs::PackedPairs(Metric metric, const float* rows, size_t count,
                         uint32_t dim)
    : metric_(metric), dim_(dim), rows_(rows), row_stride_(dim) {
  InitFloat(count);
}

PackedPairs::PackedPairs(Metric metric, const CompactVectorStore& store)
    : metric_(metric), dim_(store.dimension()) {
  const size_t count = store.size();
  const VectorEncoding enc = store.encoding();
  if (enc == VectorEncoding::kFloat16 && metric != Metric::kL1) {
    // Starts at 1: 0 means that rows are not float16 read in place.
    static std::atomic<uint64_t> owners{0};
    half_owner_ = ++owners;
    base_ = store.data();
    stride_ = store.stride();
    if (metric != Metric::kCosine) return;
    weight_.resize(count);
    std::vector<float> row(dim_);
    const FloatKernel dot = DotKernel();
    PassAhead ahead(base_, count * stride_);
    for (size_t i = 0; i < count; ++i) {
      ahead.At(i * stride_);
      Float16Decode(base_ + i * stride_, dim_, row.data());
      weight_[i] = InverseNorm(dot(row.data(), row.data(), dim_));
    }
    return;
  }
  if (enc == VectorEncoding::kFloat32 || enc == VectorEncoding::kFloat16) {
    if (CanReadFloat32InPlace(store)) {
      rows_ = reinterpret_cast<const float*>(store.data());
      row_stride_ = store.stride() / sizeof(float);
    } else {
      auto decoded = store.DecodeAll();
      if (decoded.ok()) decoded_ = std::move(decoded).value();
      decoded_.resize(std::max<size_t>(count * dim_, 1));
      rows_ = decoded_.data();
      row_stride_ = dim_;
    }
    InitFloat(count);
    return;
  }

  base_ = store.data();
  stride_ = store.stride();
  store_ = &store;
  if (enc == VectorEncoding::kBits) {
    bits_ = IsBitMetric(metric);
    decode_ = !bits_;
    bytes_ = store.code_bytes();
    return;
  }
  if (metric == Metric::kL1) {
    decode_ = true;
    return;
  }
  // Of int10 codes, the first 8 bits: enough to link neighbors.
  bytes_ = enc == VectorEncoding::kInt10 ? dim_ : store.code_bytes() - 4;
  binary_ = enc == VectorEncoding::kBinaryRabitq;
  weight_.resize(count);
  if (metric == Metric::kL2) norm2_.resize(count);
  PassAhead ahead(base_, count * stride_);
  for (size_t i = 0; i < count; ++i) {
    ahead.At(i * stride_);
    const uint8_t* p = base_ + i * stride_;
    const float scale = packed_internal::LoadF32(p);
    float code_norm2;
    if (binary_) {
      code_norm2 = static_cast<float>(dim_);
    } else {
      const auto* codes = reinterpret_cast<const int8_t*>(p + 4);
      code_norm2 = static_cast<float>(Int8Dot(codes, codes, dim_));
    }
    if (metric == Metric::kCosine) {
      weight_[i] = scale > 0.0f ? InverseNorm(code_norm2) : 0.0f;
    } else {
      weight_[i] = scale;
      if (metric == Metric::kL2) norm2_[i] = scale * scale * code_norm2;
    }
  }
}

void PackedPairs::InitFloat(size_t count) {
  if (metric_ != Metric::kCosine) return;
  weight_.resize(count);
  const FloatKernel dot = DotKernel();
  const size_t stride = row_stride_ * sizeof(float);
  PassAhead ahead(rows_, count * stride);
  for (size_t i = 0; i < count; ++i) {
    ahead.At(i * stride);
    const float* v = rows_ + i * row_stride_;
    weight_[i] = InverseNorm(dot(v, v, dim_));
  }
}

}  // namespace aster
