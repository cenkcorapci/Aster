#pragma once

// Segment files (.ast): writes them, and opens them for reading through a
// memory map. The layout is specified in docs/sstable-format.md, and how a file
// becomes visible in its section 10. Every segment of a durable aster::Db has
// one.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/index/bloom.h"
#include "aster/index/row_table.h"
#include "aster/platform/mapped_file.h"
#include "aster/storage/storage_policy.h"
#include "aster/vector/vector_encoding.h"

namespace aster {

// How a block is compressed; the values are those of the block directory.
enum class CompressionCodec : uint8_t {
  kNone = 0,
  kLz4 = 1,
  kZstd = 2,
};

struct SstableWriteOptions {
  uint32_t sparse_stride = 16;  // rows per sparse index entry; at least 1
  // Default None keeps Tiny / uncompressed layouts as the common path.
  // Non-None requires ASTER_ENABLE_COMPRESSION (Edge/Server profiles).
  CompressionCodec compression = CompressionCodec::kNone;
  // Packed vector payload encoding (header byte `vector_encoding`).
  VectorEncoding vector_encoding = VectorEncoding::kFloat32;
  // fsync the file and its directory entry before returning.
  bool sync = false;
};

// Largest file a reader accepts; block lengths are 32-bit.
inline constexpr uint64_t kMaxSstableFileBytes = 4ull << 30;  // 4 GiB

// Vectors of the rows being written, when they are not stored in Row::vector.
struct SstableVectors {
  uint32_t dimension = 0;
  // Appends the packed codes (SstableWriteOptions::vector_encoding) of
  // rows[row] to `out`. Called once per live row, in row order. All must have
  // the same size.
  std::function<Status(size_t row, std::string* out)> append_codes;
  // For rows with named vectors: how they are packed. Replaces `dimension` and
  // SstableWriteOptions::vector_encoding.
  VectorLayout layout = {};
};

// Writes an immutable segment file. Rows must already be sorted by id with
// at most one version per id (including tombstones), which is checked. The file
// appears under `path` only when it is complete (AtomicFile). Row::fields and
// Row::expires_at are not written by this overload.
Status WriteSstable(const std::string& path, uint64_t segment_id, Metric metric,
                    const std::vector<Row>& rows,
                    const SstableWriteOptions& options = {});

// Same file, but reads vectors through `vectors`, and includes the columns.
// Uncompressed vector blocks are streamed, so no copy of them is held.
Status WriteSstable(const std::string& path, uint64_t segment_id, Metric metric,
                    const RowTable& rows, const SstableVectors& vectors,
                    const SstableWriteOptions& options);

// Memory-mapped SSTable for point lookups and segment reopen.
// Uncompressed id, metadata and vector blocks are viewed in place, without a
// heap copy, unless the policy pins them. Compressed blocks keep a decompressed
// heap image for that block only. Immutable, so any thread may read, until
// TakeAll() or ReleaseForSegment() empties it.
class SstableReader {
 public:
  // Checks every CRC, so this reads the whole file once. kCorruption when
  // anything in it does not fit.
  static Result<std::unique_ptr<SstableReader>> Open(
      const std::string& path, const StoragePolicy& policy = {});

  uint64_t segment_id() const { return segment_id_; }
  uint64_t row_count() const { return row_count_; }
  uint32_t dimension() const { return dimension_; }
  Metric metric() const { return metric_; }
  // float32 for rows with named vectors; see packed_vectors()->layout().
  VectorEncoding vector_encoding() const { return vector_encoding_; }
  const BloomFilter& bloom() const { return bloom_; }
  const StoragePolicy& storage_policy() const { return policy_; }

  // Packed live vectors as stored on disk. Null when no live vectors.
  const CompactVectorStore* packed_vectors() const {
    return packed_vectors_ ? packed_vectors_.get() : nullptr;
  }
  std::shared_ptr<const CompactVectorStore> SharePackedVectors() const {
    return packed_vectors_;
  }
  bool vectors_file_backed() const {
    return packed_vectors_ && packed_vectors_->is_file_backed();
  }

  // False when the bloom filter confidently excludes the id (negative lookup).
  bool MayContain(const RowId& id) const { return bloom_.MayContain(id); }

  // The row, tombstones included, with its vector decoded.
  std::optional<Row> Get(const RowId& id) const;

  // Materialize all rows (including tombstones) in id order. Decodes vectors.
  std::vector<Row> LoadAll() const;

  // LoadAll, after which the reader is empty.
  std::vector<Row> TakeAll();

  // Lowest-RAM reopen handoff: rows and packed vectors, both viewing the mapped
  // file where possible, + live_slots parallel to rows. Clears reader state.
  struct SegmentPayload {
    std::shared_ptr<const RowTable> rows;
    std::shared_ptr<const CompactVectorStore> packed;
    std::shared_ptr<const std::vector<uint32_t>> live_slots;
    VectorEncoding encoding = VectorEncoding::kFloat32;
    Metric metric = Metric::kL2;
    uint64_t segment_id = 0;
  };
  Result<SegmentPayload> ReleaseForSegment();

 private:
  SstableReader() = default;

  Row MaterializeRow(uint32_t row) const;
  void Clear();

  StoragePolicy policy_{};
  uint64_t segment_id_ = 0;
  uint64_t row_count_ = 0;
  uint32_t dimension_ = 0;
  Metric metric_ = Metric::kL2;
  VectorEncoding vector_encoding_ = VectorEncoding::kFloat32;
  BloomFilter bloom_;
  // Both keep the mapping, or their decompressed blocks, alive.
  std::shared_ptr<const RowTable> rows_;  // null once released
  std::shared_ptr<CompactVectorStore> packed_vectors_;
};

}  // namespace aster
