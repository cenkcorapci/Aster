#pragma once

// Scores against encoded vectors without decoding them first
// (docs/vector-encoding.md). PackedQuery compares a query with stored vectors,
// for exact, HNSW and IVF search; PackedPairs compares stored vectors with each
// other, to build HNSW graphs. Both hand a small scorer struct for the encoding
// to a generic function, so that hot loops are compiled for each encoding and
// branch on nothing. All scores are "higher is better". Slots are not checked.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include "aster/core/disk_reads.h"
#include "aster/core/types.h"
#include "aster/vector/code_kernels.h"
#include "aster/vector/distance.h"
#include "aster/vector/vector_encoding.h"

namespace aster {
namespace packed_internal {

// Each vector of int8, int10 and binary codes begins with its scale, a float32.
inline float LoadF32(const uint8_t* p) {
  float v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

// Requests a whole vector, so scoring it does not wait on one cache line after
// another. Capped: past that the hardware prefetcher keeps up by itself.
inline void PrefetchBytes(const void* data, size_t bytes) {
#if defined(__APPLE__) && defined(__aarch64__)
  constexpr size_t kLine = 128;
#else
  constexpr size_t kLine = 64;
#endif
  constexpr size_t kMax = 4096;
  const char* p = static_cast<const char*>(data);
  for (size_t at = 0; at < std::min(bytes, kMax); at += kLine) {
    __builtin_prefetch(p + at);
  }
}

// Scorers have, besides Prefetch(slot) for the caches of the processor,
// ReadAhead(slot, count) for vectors that may still be on the disk. The first
// is a hint without a system call, the second is one: see disk_reads.h.

// Calls fn(i, score of slot_of(i)) for i in [begin, end), in order, with four
// vectors at a time where `scorer` can do that (it then has a method Four).
template <typename Scorer, typename SlotOf, typename Fn>
void ScoreEach(const Scorer& scorer, const SlotOf& slot_of, size_t begin,
               size_t end, Fn&& fn) {
  size_t i = begin;
  if constexpr (requires(const uint32_t* s, float* f) { scorer.Four(s, f); }) {
    for (; i + 4 <= end; i += 4) {
      const uint32_t slots[4] = {slot_of(i), slot_of(i + 1), slot_of(i + 2),
                                 slot_of(i + 3)};
      float scores[4];
      scorer.Four(slots, scores);
      for (size_t j = 0; j < 4; ++j) fn(i + j, scores[j]);
    }
  }
  for (; i < end; ++i) fn(i, scorer(slot_of(i)));
}

// Query against float32 codes, aligned and little-endian.
struct Float32Scorer {
  static constexpr bool kApproximate = false;
  FloatKernel kernel;
  FloatKernel4 kernel4;
  const float* query;
  const uint8_t* base;
  size_t stride;
  size_t dim;
  float sign;            // -1 for L2, 1 for dot
  const float* inverse;  // cosine: 1/|v| per slot (query is normalized)

  float operator()(uint32_t slot) const {
    const float raw = kernel(
        query, reinterpret_cast<const float*>(base + slot * stride), dim);
    return inverse != nullptr ? raw * inverse[slot] : raw * sign;
  }
  void Four(const uint32_t* slots, float* out) const {
    const float* vectors[4];
    for (size_t j = 0; j < 4; ++j) {
      vectors[j] = reinterpret_cast<const float*>(base + slots[j] * stride);
    }
    kernel4(query, vectors, dim, out);
    for (size_t j = 0; j < 4; ++j) {
      out[j] *= inverse != nullptr ? inverse[slots[j]] : sign;
    }
  }
  void Prefetch(uint32_t slot) const {
    PrefetchBytes(base + slot * stride, stride);
  }
  void ReadAhead(uint32_t slot, size_t count = 1) const {
    ReadPages(base + slot * stride, (count - 1) * stride + stride);
  }
};

// Query against float16 codes. `inverse` as above.
struct Float16Scorer {
  static constexpr bool kApproximate = false;
  const float* query;
  const uint8_t* base;
  size_t stride;
  size_t dim;
  Metric metric;
  const float* inverse;

  float operator()(uint32_t slot) const {
    const uint8_t* codes = base + slot * stride;
    if (metric == Metric::kL2) return -Float16L2Squared(query, codes, dim);
    const float dot = Float16Dot(query, codes, dim);
    return inverse != nullptr ? dot * inverse[slot] : dot;
  }
  void Four(const uint32_t* slots, float* out) const {
    const uint8_t* codes[4];
    for (size_t j = 0; j < 4; ++j) codes[j] = base + slots[j] * stride;
    if (metric == Metric::kL2) {
      Float16L2Squared4(query, codes, dim, out);
      for (size_t j = 0; j < 4; ++j) out[j] = -out[j];
      return;
    }
    Float16Dot4(query, codes, dim, out);
    if (inverse == nullptr) return;
    for (size_t j = 0; j < 4; ++j) out[j] *= inverse[slots[j]];
  }
  void Prefetch(uint32_t slot) const {
    PrefetchBytes(base + slot * stride, stride);
  }
  void ReadAhead(uint32_t slot, size_t count = 1) const {
    ReadPages(base + slot * stride, (count - 1) * stride + stride);
  }
};

// int8 query codes against int8 codes. The stored vector is used exactly; only
// the query is rounded, so with e = query - quantized(query) the error of
// query·v is e·v, at most |e||v| (Cauchy-Schwarz). WithSlack() reports that
// bound, which lets an exact scan skip a vector without rescoring it. A record
// is the scale (4 bytes), then one code per dimension.
struct Int8Scorer {
  static constexpr bool kApproximate = true;
  const int8_t* query;
  const uint8_t* base;
  size_t stride;
  size_t dim;
  Metric metric;
  float query_scale;
  float query_norm2;
  float inverse_query_norm;
  float residual;  // |e|, rounded up
  float rounding;  // relative float32 error of either score, generously
  // int10: how far a stored vector is from its int8 codes at most, as a
  // multiple of its scale. Otherwise 0.
  float beyond_codes;

  float operator()(uint32_t slot) const {
    const uint8_t* p = base + slot * stride;
    const float scale = LoadF32(p);
    const Int8DotResult r =
        Int8DotNorm(query, reinterpret_cast<const int8_t*>(p + 4), dim);
    return Combine(r, scale);
  }

  // The fast score. The one of PackedQuery::Precise() differs from it by at
  // most *slack.
  float WithSlack(uint32_t slot, float* slack) const {
    const uint8_t* p = base + slot * stride;
    const float scale = LoadF32(p);
    const Int8DotResult r =
        Int8DotNorm(query, reinterpret_cast<const int8_t*>(p + 4), dim);
    const float norm2 = scale * scale * static_cast<float>(r.norm2);
    // The true score is that of query + e and code vector + d, |d| <= off.
    const float off = beyond_codes * scale;
    switch (metric) {
      case Metric::kL2:
        *slack = 2.0f * residual * std::sqrt(norm2) +
                 rounding * (query_norm2 + norm2);
        if (off > 0.0f) {
          *slack +=
              off * (2.0f * (std::sqrt(query_norm2) + std::sqrt(norm2)) + off);
        }
        break;
      case Metric::kDot:
        *slack =
            (residual + rounding * std::sqrt(query_norm2)) * std::sqrt(norm2);
        if (off > 0.0f) *slack += off * std::sqrt(query_norm2);
        break;
      case Metric::kCosine:
        *slack = residual * inverse_query_norm + rounding;
        // Turning a vector by moving its tip.
        if (off > 0.0f) *slack += 2.0f * off / std::sqrt(norm2);
        break;
      default:
        *slack = 0.0f;
        break;
    }
    return Combine(r, scale);
  }

  void Prefetch(uint32_t slot) const {
    PrefetchBytes(base + slot * stride, stride);
  }
  void ReadAhead(uint32_t slot, size_t count = 1) const {
    ReadPages(base + slot * stride, (count - 1) * stride + stride);
  }

 private:
  // The score from sums over codes. L2 as 2 q·v - |q|^2 - |v|^2.
  float Combine(const Int8DotResult& r, float scale) const {
    const float dot = static_cast<float>(r.dot);
    const float norm2 = static_cast<float>(r.norm2);
    switch (metric) {
      case Metric::kL2:
        return 2.0f * query_scale * scale * dot - query_norm2 -
               scale * scale * norm2;
      case Metric::kDot:
        return query_scale * scale * dot;
      case Metric::kCosine:
        return norm2 > 0.0f && scale > 0.0f
                   ? query_scale * inverse_query_norm * dot / std::sqrt(norm2)
                   : 0.0f;
      default:
        break;
    }
    return 0.0f;
  }
};

// Float query against int8 codes: exact with respect to the query, and the
// definition of the scores int8 searches return.
struct Int8FloatScorer {
  static constexpr bool kApproximate = false;
  const float* query;
  const uint8_t* base;
  size_t stride;
  size_t dim;
  Metric metric;
  float inverse_query_norm;

  float operator()(uint32_t slot) const {
    const uint8_t* p = base + slot * stride;
    const float scale = LoadF32(p);
    const auto* codes = reinterpret_cast<const int8_t*>(p + 4);
    switch (metric) {
      case Metric::kL2:
        return -Int8L2Squared(query, scale, codes, dim);
      case Metric::kDot:
        return scale * Int8FloatDot(query, codes, dim);
      case Metric::kCosine: {
        const int64_t norm2 = Int8Dot(codes, codes, dim);
        if (norm2 == 0 || !(scale > 0.0f)) return 0.0f;
        return Int8FloatDot(query, codes, dim) * inverse_query_norm /
               std::sqrt(static_cast<float>(norm2));
      }
      default:
        break;
    }
    return 0.0f;
  }
  void Prefetch(uint32_t slot) const {
    PrefetchBytes(base + slot * stride, stride);
  }
  void ReadAhead(uint32_t slot, size_t count = 1) const {
    ReadPages(base + slot * stride, (count - 1) * stride + stride);
  }
};

// Float query against int10 codes with all of their bits.
struct Int10Scorer {
  static constexpr bool kApproximate = false;
  const float* query;
  const uint8_t* base;
  size_t stride;
  size_t dim;
  Metric metric;
  float inverse_query_norm;

  float operator()(uint32_t slot) const;
  void Prefetch(uint32_t slot) const {
    PrefetchBytes(base + slot * stride, stride);
  }
  void ReadAhead(uint32_t slot, size_t count = 1) const {
    ReadPages(base + slot * stride, (count - 1) * stride + stride);
  }
};

// Float query against 1-bit codes through a 16-entry table per 4 dimensions.
struct BinaryScorer {
  static constexpr bool kApproximate = false;
  const float* table;  // 32 floats per code byte: low nibble, then high nibble
  const uint8_t* base;
  size_t stride;
  size_t bytes;
  float dim;
  Metric metric;
  float query_norm2;
  float inverse_query_norm;

  float operator()(uint32_t slot) const {
    const uint8_t* p = base + slot * stride;
    const float scale = LoadF32(p);
    const uint8_t* codes = p + 4;
    // Four sums, so that additions do not wait for each other.
    float a = 0.0f, b = 0.0f, c = 0.0f, d = 0.0f;
    const float* t = table;
    size_t i = 0;
    for (; i + 2 <= bytes; i += 2, t += 64) {
      a += t[codes[i] & 15];
      b += t[16 + (codes[i] >> 4)];
      c += t[32 + (codes[i + 1] & 15)];
      d += t[48 + (codes[i + 1] >> 4)];
    }
    if (i < bytes) {
      a += t[codes[i] & 15];
      b += t[16 + (codes[i] >> 4)];
    }
    const float signs = (a + b) + (c + d);  // query · (±1 pattern)
    switch (metric) {
      case Metric::kL2:
        return 2.0f * scale * signs - query_norm2 - scale * scale * dim;
      case Metric::kDot:
        return scale * signs;
      case Metric::kCosine:
        return scale > 0.0f ? signs * inverse_query_norm / std::sqrt(dim)
                            : 0.0f;
      default:
        break;
    }
    return 0.0f;
  }
  void Prefetch(uint32_t slot) const {
    __builtin_prefetch(base + slot * stride);
  }
  void ReadAhead(uint32_t slot, size_t count = 1) const {
    ReadPages(base + slot * stride, (count - 1) * stride + stride);
  }
};

// Bit query against bit codes.
struct BitScorer {
  static constexpr bool kApproximate = false;
  const uint8_t* query;
  const uint8_t* base;
  size_t stride;
  size_t bytes;
  bool jaccard;

  // Jaccard: the bits set in either are the common and the differing ones.
  static float Compare(const uint8_t* a, const uint8_t* b, size_t bytes,
                       bool jaccard) {
    const auto differing = static_cast<float>(HammingDistance(a, b, bytes));
    if (!jaccard) return -differing;
    const auto common = static_cast<float>(CommonBits(a, b, bytes));
    const float all = common + differing;
    return all > 0.0f ? common / all : 1.0f;
  }
  float operator()(uint32_t slot) const {
    return Compare(query, base + slot * stride, bytes, jaccard);
  }
  void Prefetch(uint32_t slot) const {
    PrefetchBytes(base + slot * stride, bytes);
  }
  void ReadAhead(uint32_t slot, size_t count = 1) const {
    ReadPages(base + slot * stride, (count - 1) * stride + bytes);
  }
};

// Fallback for payloads the float32 kernels cannot read in place, and for L1
// distance over compressed codes.
struct DecodeScorer {
  static constexpr bool kApproximate = false;
  const CompactVectorStore* store;
  const float* query;
  Metric metric;

  float operator()(uint32_t slot) const;
  void Prefetch(uint32_t) const {}
};

}  // namespace packed_internal

// One query prepared for scoring many vectors of a CompactVectorStore.
// Immutable after construction, so threads may share it; the store and the
// query must outlive it.
class PackedQuery {
 public:
  PackedQuery(Metric metric, const CompactVectorStore& store, VectorView query);

  PackedQuery(const PackedQuery&) = delete;
  PackedQuery& operator=(const PackedQuery&) = delete;

  // False when the query's dimension differs from the store's; nothing can be
  // scored then and the other methods must not be called.
  bool ok() const { return ok_; }

  // Score of one slot without the rounding described at approximate().
  float Precise(uint32_t slot) const;

  // True when Visit()'s scorer rounds the query to int8, or reads only the
  // first 8 bits of int10 codes, so the caller should rescore what it returns
  // with Precise(). Queries that would lose too much to rounding (a few huge
  // components) are scored in float instead.
  bool approximate() const { return round_query_; }

  // Calls fn(scorer) with the scorer for this encoding; scorer(slot) is the
  // fast score. Keeps the encoding switch out of hot loops.
  template <typename Fn>
  decltype(auto) Visit(Fn&& fn) const {
    using namespace packed_internal;
    if (decode_) return fn(DecodeScorer{store_, original_.data(), metric_});
    switch (store_->encoding()) {
      case VectorEncoding::kFloat32:
        if (!direct_float32_) break;
        return fn(Float32Scorer{KernelFor(metric_), KernelFor4(metric_),
                                query_.data(), store_->data(), store_->stride(),
                                store_->dimension(),
                                IsDistance(metric_) ? -1.0f : 1.0f, inverse_});
      case VectorEncoding::kFloat16:
        return fn(Float16Scorer{query_.data(), store_->data(), store_->stride(),
                                store_->dimension(), metric_, inverse_});
      case VectorEncoding::kInt10:
        if (!round_query_) return fn(ScorerForInt10());
        [[fallthrough]];
      case VectorEncoding::kInt8Sq:
        if (!round_query_) return fn(FloatScorerForInt8());
        return fn(
            Int8Scorer{codes_.data(), store_->data(), store_->stride(),
                       store_->dimension(), metric_, query_scale_, query_norm2_,
                       inverse_query_norm_, residual_,
                       1.2e-7f * static_cast<float>(store_->dimension() + 8),
                       beyond_codes_});
      case VectorEncoding::kBinaryRabitq:
        return fn(BinaryScorer{table_.data(), store_->data(), store_->stride(),
                               store_->code_bytes() - 4,
                               static_cast<float>(store_->dimension()), metric_,
                               query_norm2_, inverse_query_norm_});
      case VectorEncoding::kBits:
        return fn(BitScorer{bits_.data(), store_->data(), store_->stride(),
                            store_->code_bytes(), metric_ == Metric::kJaccard});
    }
    return fn(DecodeScorer{store_, original_.data(), metric_});
  }

 private:
  packed_internal::Int8FloatScorer FloatScorerForInt8() const {
    return {original_.data(),    store_->data(), store_->stride(),
            store_->dimension(), metric_,        inverse_query_norm_};
  }
  packed_internal::Int10Scorer ScorerForInt10() const {
    return {original_.data(),    store_->data(), store_->stride(),
            store_->dimension(), metric_,        inverse_query_norm_};
  }

  Metric metric_;
  const CompactVectorStore* store_;
  VectorView original_;
  VectorView query_;  // original_, or normalized_ for cosine over floats
  bool ok_ = false;
  bool direct_float32_ = false;
  bool round_query_ = false;
  bool decode_ = false;
  const float* inverse_ = nullptr;
  std::vector<float> normalized_;
  std::vector<int8_t> codes_;
  std::vector<float> table_;
  std::vector<uint8_t> bits_;
  float query_scale_ = 0.0f;
  float query_norm2_ = 0.0f;
  float inverse_query_norm_ = 0.0f;
  float residual_ = 0.0f;
  float beyond_codes_ = 0.0f;
};

// Scores stored vectors against each other for HNSW construction, as if both
// were decoded first. int8 and binary codes are compared directly, which is
// exact and avoids a float32 copy of the segment. Of int10 codes only the first
// 8 bits are used. The store must outlive the object; threads may share it.
class PackedPairs {
 public:
  PackedPairs(Metric metric, const CompactVectorStore& store);
  // Row-major float matrix (not owned).
  PackedPairs(Metric metric, const float* rows, size_t count, uint32_t dim);

  PackedPairs(const PackedPairs&) = delete;
  PackedPairs& operator=(const PackedPairs&) = delete;

  struct FloatPairs {
    FloatKernel kernel;
    FloatKernel4 kernel4;
    const float* rows;
    size_t stride;  // in floats
    size_t dim;
    float sign;
    const float* inverse;
    float operator()(uint32_t a, uint32_t b) const {
      const float raw = kernel(rows + a * stride, rows + b * stride, dim);
      return inverse != nullptr ? raw * inverse[a] * inverse[b] : raw * sign;
    }
    // Scores of `a` with each of b[0..3].
    void Four(uint32_t a, const uint32_t* b, float* out) const {
      const float* vectors[4];
      for (size_t j = 0; j < 4; ++j) vectors[j] = rows + b[j] * stride;
      kernel4(rows + a * stride, vectors, dim, out);
      for (size_t j = 0; j < 4; ++j) {
        out[j] = inverse != nullptr ? out[j] * inverse[a] * inverse[b[j]]
                                    : out[j] * sign;
      }
    }
    void Prefetch(uint32_t b) const {
      packed_internal::PrefetchBytes(rows + b * stride, dim * sizeof(float));
    }
    void ReadAhead(uint32_t b, size_t count = 1) const {
      ReadPages(rows + b * stride,
                (count - 1) * stride * sizeof(float) + dim * sizeof(float));
    }
  };

  // int8 or binary codes. The dot product of the codes, times a weight per
  // vector: its scale, or for cosine 1 / |codes|.
  template <bool kBinary>
  struct CodePairs {
    const uint8_t* base;
    size_t stride;
    size_t bytes;  // of the codes, without the scale
    size_t dim;
    const float* weight;
    const float* norm2;  // L2 only
    float operator()(uint32_t a, uint32_t b) const {
      const uint8_t* x = base + a * stride + 4;
      const uint8_t* y = base + b * stride + 4;
      float dot;
      if constexpr (kBinary) {
        // Of vectors of ±1: equal signs minus different ones.
        dot = static_cast<float>(dim) -
              2.0f * static_cast<float>(HammingDistance(x, y, bytes));
      } else {
        dot = static_cast<float>(Int8Dot(reinterpret_cast<const int8_t*>(x),
                                         reinterpret_cast<const int8_t*>(y),
                                         dim));
      }
      dot *= weight[a] * weight[b];
      return norm2 != nullptr ? 2.0f * dot - norm2[a] - norm2[b] : dot;
    }
    void Prefetch(uint32_t b) const {
      packed_internal::PrefetchBytes(base + b * stride, stride);
    }
    void ReadAhead(uint32_t b, size_t count = 1) const {
      ReadPages(base + b * stride, (count - 1) * stride + stride);
    }
  };

  struct BitPairs {
    const uint8_t* base;
    size_t stride;
    size_t bytes;
    bool jaccard;
    float operator()(uint32_t a, uint32_t b) const {
      return packed_internal::BitScorer::Compare(
          base + a * stride, base + b * stride, bytes, jaccard);
    }
    void Prefetch(uint32_t b) const {
      packed_internal::PrefetchBytes(base + b * stride, bytes);
    }
    void ReadAhead(uint32_t b, size_t count = 1) const {
      ReadPages(base + b * stride, (count - 1) * stride + bytes);
    }
  };

  // float16 rows. The builder compares one row with many, so each thread keeps
  // the last `a` as float32 and reads the others as they are stored.
  struct HalfPairs {
    const uint8_t* base;
    size_t stride;
    size_t dim;
    Metric metric;
    const float* inverse;  // cosine
    uint64_t owner;        // unique per PackedPairs, unlike its address
    float operator()(uint32_t a, uint32_t b) const {
      return packed_internal::Float16Scorer{
          Row(a), base, stride, dim, metric, nullptr}(b)*Weight(a, b);
    }
    // Scores of `a` with each of b[0..3].
    void Four(uint32_t a, const uint32_t* b, float* out) const {
      packed_internal::Float16Scorer{Row(a), base, stride, dim, metric, nullptr}
          .Four(b, out);
      for (size_t j = 0; j < 4; ++j) out[j] *= Weight(a, b[j]);
    }
    void Prefetch(uint32_t b) const {
      packed_internal::PrefetchBytes(base + b * stride, stride);
    }
    void ReadAhead(uint32_t b, size_t count = 1) const {
      ReadPages(base + b * stride, (count - 1) * stride + stride);
    }

   private:
    float Weight(uint32_t a, uint32_t b) const {
      return inverse != nullptr ? inverse[a] * inverse[b] : 1.0f;
    }
    const float* Row(uint32_t a) const;
  };

  // Slow, but needs no float copy of the segment.
  struct DecodedPairs {
    const CompactVectorStore* store;
    Metric metric;
    float operator()(uint32_t a, uint32_t b) const;
    void Prefetch(uint32_t) const {}
  };

  // As PackedQuery::Visit(), with scorers that take two slots.
  template <typename Fn>
  decltype(auto) Visit(Fn&& fn) const {
    if (rows_ != nullptr) {
      return fn(
          FloatPairs{KernelFor(metric_), KernelFor4(metric_), rows_,
                     row_stride_, dim_, IsDistance(metric_) ? -1.0f : 1.0f,
                     metric_ == Metric::kCosine ? weight_.data() : nullptr});
    }
    if (bits_) {
      return fn(BitPairs{base_, stride_, bytes_, metric_ == Metric::kJaccard});
    }
    if (decode_) return fn(DecodedPairs{store_, metric_});
    if (half_owner_ != 0) {
      return fn(HalfPairs{base_, stride_, dim_, metric_,
                          metric_ == Metric::kCosine ? weight_.data() : nullptr,
                          half_owner_});
    }
    const float* norm2 = metric_ == Metric::kL2 ? norm2_.data() : nullptr;
    if (binary_) {
      return fn(
          CodePairs<true>{base_, stride_, bytes_, dim_, weight_.data(), norm2});
    }
    return fn(
        CodePairs<false>{base_, stride_, bytes_, dim_, weight_.data(), norm2});
  }

 private:
  void InitFloat(size_t count);

  Metric metric_;
  size_t dim_ = 0;
  const float* rows_ = nullptr;
  size_t row_stride_ = 0;
  std::vector<float> decoded_;
  const uint8_t* base_ = nullptr;
  size_t stride_ = 0;
  size_t bytes_ = 0;
  bool binary_ = false;
  bool bits_ = false;
  bool decode_ = false;
  uint64_t half_owner_ = 0;  // set for float16 rows read in place
  const CompactVectorStore* store_ = nullptr;
  std::vector<float> weight_;  // per vector: code scale, or 1/|v| for cosine
  std::vector<float> norm2_;   // per vector |v|^2, L2 over codes only
};

}  // namespace aster
