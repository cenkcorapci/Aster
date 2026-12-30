#pragma once

// The IVF index: k-means over the vectors of a segment, its file, and the
// search. The alternative to an HNSW graph; docs/indexing.md section 1.2
// compares them.

#include "aster/core/features.h"

#if ASTER_ENABLE_HNSW

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "aster/core/status.h"
#include "aster/core/types.h"
#include "aster/index/vector_field.h"
#include "aster/index/vector_index.h"
#include "aster/vector/vector_encoding.h"

namespace aster {

// Inverted lists over the vectors of one segment (docs/ivf-format.md): every
// row is in the list of its nearest centroid, and a search reads only the lists
// whose centroids are nearest to the query. Like a graph this is derived data,
// but it takes 4 bytes per vector plus the centroids, and all of it can be read
// from the mapped file.
class IvfLists {
 public:
  static constexpr uint32_t kMaxLists = 65536;

  // Clusters the vectors of `rows`; rows[i] is stored in slots[i]. The result
  // depends only on the input, the seed and the CPU's float kernels, not on
  // `threads` (which counts the calling thread; 0 uses every hardware thread).
  // Returns kUnavailable soon after *cancel becomes true.
  static Result<IvfLists> Build(Metric metric, const IvfParams& params,
                                const CompactVectorStore& vectors,
                                std::span<const uint32_t> rows,
                                std::span<const uint32_t> slots, uint64_t seed,
                                unsigned threads,
                                const std::atomic<bool>* cancel = nullptr);

  // Reads a file image in place; `keep_alive` keeps it valid. Null: copies.
  static Result<IvfLists> Load(std::string_view bytes,
                               std::shared_ptr<const void> keep_alive);

  // Hands the file image to `sink` in pieces and stops at its first error.
  Status Write(const std::function<Status(std::string_view)>& sink) const;

  uint32_t list_count() const { return lists_; }
  uint32_t dimension() const { return dimension_; }
  uint32_t row_count() const { return static_cast<uint32_t>(rows_.size()); }
  // Lists to read when the search does not say: as configured, or a tenth of
  // them and at least 8.
  uint32_t default_probes() const;
  uint64_t segment_id() const { return segment_id_; }
  void set_segment_id(uint64_t id) { segment_id_ = id; }

  std::span<const float> centroid(uint32_t list) const {
    return centroids_.subspan(size_t{list} * dimension_, dimension_);
  }
  // Rows of a list, ascending.
  std::span<const uint32_t> list(uint32_t i) const {
    return rows_.subspan(starts_[i], starts_[i + 1] - starts_[i]);
  }
  size_t HeapBytesUsed() const { return owned_ ? owned_->size() * 4 : 0; }

 private:
  // Sets the three spans to their places in `body` and checks the starts. The
  // rows are checked by MakeIvfIndex(), which knows how many there are.
  Status Point(std::span<const uint32_t> body);

  Metric metric_ = Metric::kL2;
  uint32_t dimension_ = 0;
  uint32_t lists_ = 0;
  uint32_t probes_ = 0;  // as configured
  uint64_t segment_id_ = 0;
  std::span<const float> centroids_;
  std::span<const uint32_t> starts_;  // lists_ + 1 positions in rows_
  std::span<const uint32_t> rows_;
  std::shared_ptr<const std::vector<uint32_t>> owned_;  // backs the spans, or
  std::shared_ptr<const void> keep_alive_;              // this does
};

// Search over `lists`, which hold positions in `rows`. SearchRows' ef_search is
// the number of lists to read; lists that yield too few hits make it read more.
// Null when the lists do not fit the rows.
std::unique_ptr<VectorIndex> MakeIvfIndex(
    Metric metric, IvfLists lists, std::shared_ptr<const RowTable> rows,
    std::shared_ptr<const CompactVectorStore> vectors,
    std::shared_ptr<const std::vector<uint32_t>> live_slots);

}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
