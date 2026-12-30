#pragma once

// The forms in which vectors are stored: the encodings of a single vector, the
// layout of a row with one or several vectors, and CompactVectorStore, the
// packed vectors of a segment.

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
  kBits = 4,          // vectors of 0 and 1, one bit each; set when above 0
  kInt10 = 5,         // as kInt8Sq, then 2 more bits per dimension
};

const char* VectorEncodingName(VectorEncoding enc);
bool IsKnownVectorEncoding(uint8_t raw);

// Bytes of packed payload for `count` vectors of dimension `dim`
// (excludes SSTable framing / compression).
uint64_t PackedPayloadBytes(VectorEncoding enc, uint32_t dim, uint64_t count);

// Bytes for a single vector's codes (excluding shared headers).
uint64_t BytesPerVector(VectorEncoding enc, uint32_t dim);

// How the vectors of one row are packed. Usually that is a single vector, whose
// codes are stored as they are. Rows with named vectors have one part per
// field: their float vectors are joined end to end, NaN standing for one the
// row does not have, and their codes are preceded by a u32 mask of the parts
// present. Codes of each part start 4-byte aligned; those of a missing one are
// zero.
class VectorLayout {
 public:
  static constexpr size_t kMaxParts = 16;
  struct Part {
    uint32_t dimension = 0;
    VectorEncoding encoding = VectorEncoding::kFloat32;
    uint32_t first = 0;  // position of the part in the joined float vector
    size_t offset = 0;   // and of its codes among the row's

    bool operator==(const Part&) const = default;
  };

  VectorLayout() = default;
  VectorLayout(VectorEncoding encoding, uint32_t dimension);
  // Named vectors. `parts` needs dimension and encoding only.
  explicit VectorLayout(std::vector<Part> parts);

  bool named() const { return named_; }
  const std::vector<Part>& parts() const { return parts_; }
  uint32_t dimension() const { return dimension_; }  // of all parts together
  size_t stride() const { return stride_; }          // bytes per row

  // `out` must have room for stride() bytes.
  Status Encode(VectorView joined, uint8_t* out) const;
  Status Decode(const uint8_t* codes, std::span<float> joined) const;
  // Whether the row with these codes has a vector for the part.
  bool Has(const uint8_t* codes, size_t part) const;
  // The same for a joined float vector.
  static bool Has(VectorView joined, const Part& part);

  bool operator==(const VectorLayout&) const = default;

 private:
  bool named_ = false;
  std::vector<Part> parts_;
  uint32_t dimension_ = 0;
  size_t stride_ = 0;
};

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
// payload is not duplicated into anonymous RSS. Does not change once made, so
// threads may share it.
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
  // Only the rows that are no tombstones, one after the other. Missing
  // dimensions become 0.
  static Result<CompactVectorStore> Encode(VectorEncoding enc, uint32_t dim,
                                           const std::vector<Row>& rows);

  // Deserialize a previously serialized payload (heap-owned).
  static Result<CompactVectorStore> FromPayload(VectorEncoding enc,
                                                uint32_t dim, uint64_t count,
                                                std::vector<uint8_t> payload);

  // Zero-copy view into immutable storage. The store holds `keep_alive`, the
  // owner of that memory (typically a MappedFile shared_ptr).
  static Result<CompactVectorStore> FromMappedPayload(
      VectorEncoding enc, uint32_t dim, uint64_t count,
      std::span<const uint8_t> payload, std::shared_ptr<void> keep_alive);

  // The same for rows packed by any layout. kCorruption when the size does not
  // match, kInvalidArgument for a mapped payload without `keep_alive`.
  static Result<CompactVectorStore> FromPayload(const VectorLayout& layout,
                                                uint64_t count,
                                                std::vector<uint8_t> payload);
  static Result<CompactVectorStore> FromMappedPayload(
      const VectorLayout& layout, uint64_t count,
      std::span<const uint8_t> payload, std::shared_ptr<void> keep_alive);

  // One part of every row, viewed in `whole`, which it keeps alive. That is
  // `whole` itself unless its layout has named parts. Rows without the part
  // read as zeros; see Has().
  static std::shared_ptr<const CompactVectorStore> PartOf(
      std::shared_ptr<const CompactVectorStore> whole, size_t part);
  const VectorLayout& layout() const { return layout_; }
  bool Has(size_t index, size_t part) const {
    return layout_.Has(payload_ptr_ + index * stride_, part);
  }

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

  // A vector as float32; kInvalidArgument when there is no such index.
  Status Decode(size_t index, std::span<float> out) const;
  Result<std::vector<float>> Decode(size_t index) const;

  // Expand all vectors to a dense float32 matrix (row-major). Expensive;
  // used for HNSW builds over float codes that cannot be read in place, and by
  // tests.
  Result<std::vector<float>> DecodeAll() const;

  // Span covering codes for vector `index`; empty when there is none.
  std::span<const uint8_t> PackedAt(size_t index) const;

  // Full payload view (owned or mapped).
  std::span<const uint8_t> PayloadSpan() const {
    return {payload_ptr_, payload_size_};
  }
  // Codes of vector i are the code_bytes() at data() + i * stride().
  const uint8_t* data() const { return payload_ptr_; }
  size_t stride() const { return stride_; }
  size_t code_bytes() const { return layout_.stride(); }

  // 1 / |v| for every decoded vector (0 for a zero vector), computed on first
  // use and shared by every index over this store. Cosine search over float
  // encodings needs it; int8 and binary codes yield their norm while scoring.
  const std::vector<float>& InverseNorms() const;

 private:
  void SetLayout(const VectorLayout& layout, uint64_t count);

  struct NormCache {
    std::once_flag once;
    std::vector<float> inverse;
  };

  VectorEncoding encoding_ = VectorEncoding::kFloat32;
  uint32_t dim_ = 0;
  VectorLayout layout_;
  size_t count_ = 0;
  size_t stride_ = 0;  // from one vector to the next
  std::vector<uint8_t> owned_;
  const uint8_t* payload_ptr_ = nullptr;
  size_t payload_size_ = 0;
  std::shared_ptr<void> keep_alive_;
  std::shared_ptr<NormCache> norms_ = std::make_shared<NormCache>();
};

// IEEE-754 binary16 helpers, also for the weights of sparse vectors. Rounds to
// the nearest value, ties away from zero; what is too large becomes infinite.
uint16_t Float32ToFloat16Bits(float value);
float Float16BitsToFloat32(uint16_t bits);

}  // namespace aster
