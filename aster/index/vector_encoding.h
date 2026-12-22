#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "aster/core/status.h"
#include "aster/core/types.h"

namespace aster {

// On-disk / in-memory vector payload encodings (SSTable header byte
// `vector_encoding`, docs/sstable-format.md §5 and docs/vector-encoding.md).
enum class VectorEncoding : uint8_t {
  kFloat32 = 0,
  kFloat16 = 1,
  kInt8Sq = 2,        // per-vector scalar int8 + f32 scale
  kBinaryRabitq = 3,  // 1-bit RaBitQ-style codes + f32 scale
};

const char* VectorEncodingName(VectorEncoding enc);
bool IsKnownVectorEncoding(uint8_t raw);

// Bytes of packed payload for `count` vectors of dimension `dim`
// (excludes SSTable framing / compression).
uint64_t PackedPayloadBytes(VectorEncoding enc, uint32_t dim, uint64_t count);

// Bytes for a single vector's codes (excluding shared headers).
uint64_t BytesPerVector(VectorEncoding enc, uint32_t dim);

// Encode one vector into `out` (must have capacity BytesPerVector).
// Returns bytes written.
Result<size_t> EncodeVector(VectorEncoding enc, VectorView src,
                            std::span<uint8_t> out);

// Decode one packed vector into `out` (size == dim).
Status DecodeVector(VectorEncoding enc, uint32_t dim,
                    std::span<const uint8_t> packed, std::span<float> out);

// Scores one packed vector; higher is better, matching Score(metric, …) on the
// decoded vector. This is the reference definition (int8 and binary sum in
// double precision). Searches go through PackedQuery (packed_scorer.h).
float ScorePacked(Metric metric, VectorEncoding enc, uint32_t dim,
                  VectorView query, std::span<const uint8_t> packed);

// Same int8 L2 score with a query already converted to double.
float ScorePackedInt8L2(std::span<const double> query,
                        std::span<const uint8_t> packed);

// Contiguous packed store for N vectors — RAM or file-backed counterpart of
// the SSTable vector block. Sealed segments prefer a MappedFile view so the
// payload is not duplicated into anonymous RSS.
class CompactVectorStore {
 public:
  CompactVectorStore() = default;
  // Movable only: a copy would keep pointing at the source's payload.
  CompactVectorStore(CompactVectorStore&&) = default;
  CompactVectorStore& operator=(CompactVectorStore&&) = default;
  CompactVectorStore(const CompactVectorStore&) = delete;
  CompactVectorStore& operator=(const CompactVectorStore&) = delete;

  static Result<CompactVectorStore> Encode(VectorEncoding enc, uint32_t dim,
                                           const float* data, size_t count);
  static Result<CompactVectorStore> Encode(VectorEncoding enc, uint32_t dim,
                                           const std::vector<Row>& rows);

  // Deserialize a previously serialized payload (heap-owned).
  static Result<CompactVectorStore> FromPayload(VectorEncoding enc,
                                                uint32_t dim, uint64_t count,
                                                std::vector<uint8_t> payload);

  // Zero-copy view into immutable storage. `keep_alive` must outlive all
  // uses of this store (typically a MappedFile shared_ptr).
  static Result<CompactVectorStore> FromMappedPayload(
      VectorEncoding enc, uint32_t dim, uint64_t count,
      std::span<const uint8_t> payload, std::shared_ptr<void> keep_alive);

  // Materialise a heap copy (for Residency::kPinned).
  Result<CompactVectorStore> PinToHeap() const;

  VectorEncoding encoding() const { return encoding_; }
  uint32_t dimension() const { return dim_; }
  size_t size() const { return count_; }
  bool empty() const { return count_ == 0; }

  // Exact packed payload size (logical / on-disk size).
  size_t BytesUsed() const { return payload_size_; }
  // Anonymous heap bytes retaining the payload (0 when file-backed).
  size_t HeapBytesUsed() const { return owned_.size(); }
  bool is_file_backed() const {
    return keep_alive_ != nullptr && owned_.empty();
  }

  // Heap-owned payload only; empty when file-backed.
  const std::vector<uint8_t>& payload() const { return owned_; }

  Status Decode(size_t index, std::span<float> out) const;
  Result<std::vector<float>> Decode(size_t index) const;

  // Expand all vectors to a dense float32 matrix (row-major). Expensive;
  // used for HNSW build and tests — avoid on the reopen hot path.
  Result<std::vector<float>> DecodeAll() const;

  // Span covering codes for vector `index`.
  std::span<const uint8_t> PackedAt(size_t index) const;

  // Full payload view (owned or mapped).
  std::span<const uint8_t> PayloadSpan() const {
    return {payload_ptr_, payload_size_};
  }
  // Codes of vector i start at data() + i * stride().
  const uint8_t* data() const { return payload_ptr_; }
  size_t stride() const { return stride_; }

  // 1 / |v| for every decoded vector (0 for a zero vector), computed on first
  // use and shared by every index over this store. Cosine search over float
  // encodings needs it; int8 and binary codes yield their norm while scoring.
  const std::vector<float>& InverseNorms() const;

 private:
  struct NormCache {
    std::once_flag once;
    std::vector<float> inverse;
  };

  VectorEncoding encoding_ = VectorEncoding::kFloat32;
  uint32_t dim_ = 0;
  size_t count_ = 0;
  size_t stride_ = 0;  // bytes per vector
  std::vector<uint8_t> owned_;
  const uint8_t* payload_ptr_ = nullptr;
  size_t payload_size_ = 0;
  std::shared_ptr<void> keep_alive_;
  std::shared_ptr<NormCache> norms_ = std::make_shared<NormCache>();
};

// IEEE-754 binary16 helpers (public for tests).
uint16_t Float32ToFloat16Bits(float value);
float Float16BitsToFloat32(uint16_t bits);

}  // namespace aster
