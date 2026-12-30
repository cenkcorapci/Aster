#pragma once

// The links of an HNSW index, without vectors: in memory, in a mapped file, and
// the conversion between the two. Also the parameters of building and
// searching. Algorithm: docs/indexing.md section 2; file: docs/hnsw-format.md.

#include "aster/core/features.h"

#if ASTER_ENABLE_HNSW

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "aster/core/disk_reads.h"
#include "aster/core/memory.h"
#include "aster/core/status.h"

namespace aster {

// HNSW build/search parameters. See docs/indexing.md for how these interact
// with recall, latency, and memory. Layer 0 uses M0 = 2·M neighbor slots.
struct HnswParams {
  uint32_t m = 16;  // max neighbors per node (layers ≥ 1); layer 0 uses 2·m
  uint32_t ef_construction = 128;
  uint32_t ef_search_default = 64;
  uint32_t max_layers = 16;
};

// Product-level accuracy presets (docs/design.md).
//
// Each profile stands for fixed HNSW build and search parameters:
//   - index build: HnswParams::m, ef_construction, max_layers
//   - query default: HnswParams::ef_search_default (used when ef_search=0)
enum class AccuracyProfile : uint8_t {
  kCostOptimized = 0,
  kBalanced = 1,
  kHighRecall = 2,
  kMaxRecall = 3,
};

inline constexpr const char* ToString(AccuracyProfile p) {
  switch (p) {
    case AccuracyProfile::kCostOptimized:
      return "COST_OPTIMIZED";
    case AccuracyProfile::kBalanced:
      return "BALANCED";
    case AccuracyProfile::kHighRecall:
      return "HIGH_RECALL";
    case AccuracyProfile::kMaxRecall:
      return "MAX_RECALL";
  }
  return "UNKNOWN";
}

// Documented deterministic presets (docs/indexing.md §11).
inline constexpr HnswParams HnswParamsFromAccuracyProfile(
    AccuracyProfile profile) {
  switch (profile) {
    case AccuracyProfile::kCostOptimized:
      // (M=8, efc=50, efs=32)
      return HnswParams{/*m=*/8, /*ef_construction=*/50,
                        /*ef_search_default=*/32, /*max_layers=*/16};
    case AccuracyProfile::kBalanced:
      // Default HNSW params.
      return HnswParams{/*m=*/16, /*ef_construction=*/128,
                        /*ef_search_default=*/64, /*max_layers=*/16};
    case AccuracyProfile::kHighRecall:
      // (M=32, efc=250, efs=256)
      return HnswParams{/*m=*/32, /*ef_construction=*/250,
                        /*ef_search_default=*/256, /*max_layers=*/16};
    case AccuracyProfile::kMaxRecall:
      // (M=48, efc=500, efs=768)
      return HnswParams{/*m=*/48, /*ef_construction=*/500,
                        /*ef_search_default=*/768, /*max_layers=*/16};
  }
  // Unreachable, keeps compilers happy for enums without a default clause.
  return HnswParams{};
}

inline uint32_t HnswLayer0MaxDegree(const HnswParams& p) { return 2u * p.m; }

// View of one node's neighbors on one layer. Valid until the graph changes.
class NeighborList {
 public:
  using value_type = uint32_t;
  using const_iterator = const uint32_t*;
  using iterator = const_iterator;

  NeighborList() = default;
  NeighborList(const uint32_t* data, uint32_t size)
      : data_(data), size_(size) {}

  const uint32_t* begin() const { return data_; }
  const uint32_t* end() const { return data_ + size_; }
  const uint32_t* data() const { return data_; }
  size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  uint32_t operator[](size_t i) const { return data_[i]; }

  operator std::vector<uint32_t>() const { return {begin(), end()}; }
  friend bool operator==(const NeighborList& a, const NeighborList& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end());
  }
  friend bool operator==(const NeighborList& a,
                         const std::vector<uint32_t>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end());
  }

 private:
  const uint32_t* data_ = nullptr;
  uint32_t size_ = 0;
};

// Immutable per-segment HNSW adjacency (topology only). Vectors live in the
// sibling SSTable; `RowOrdinal(i)` is the position of graph node i in the rows
// of the segment (RowTable), tombstones counted.
// On-disk layout: docs/hnsw-format.md. Insert/build: hnsw_build.h;
// search: hnsw_search.h.
//
// All neighbor lists live in one array as [degree, id, id, ...] records, so
// expanding a node reads one short run of memory and never allocates. Graphs
// from Load() and HnswBuilder store layer-0 records back to back; the first
// AddNode/SetNeighbors spreads them out to their maximum degree. The layer-0
// array, the bulk of the graph, may also live in a mapped file; see LoadView().
//
// Any number of threads may read a graph that nobody changes.
class HnswGraph {
 public:
  static constexpr uint32_t kNoEntry = 0xFFFFFFFFu;
  static constexpr uint32_t kMagic = 0x41535448u;        // "ASTH"
  static constexpr uint32_t kFooterMagic = 0x41535447u;  // "ASTG"
  static constexpr uint16_t kFormatVersion = 2;
  static constexpr uint16_t kOldestFormatVersion = 1;
  static constexpr uint16_t kHeaderBytes = 64;
  static constexpr uint16_t kFooterBytes = 16;
  static constexpr uint32_t kMaxNodes = 50'000'000u;

  HnswGraph() = default;
  explicit HnswGraph(HnswParams params);

  const HnswParams& params() const { return params_; }
  uint64_t segment_id() const { return segment_id_; }
  void set_segment_id(uint64_t id) { segment_id_ = id; }

  uint32_t node_count() const { return static_cast<uint32_t>(levels_.size()); }
  uint32_t entry_point() const { return entry_point_; }
  uint16_t max_level() const { return max_level_; }

  uint8_t NodeLevel(uint32_t node) const;
  uint32_t RowOrdinal(uint32_t node) const;
  // Requires layer <= NodeLevel(node).
  NeighborList Neighbors(uint32_t node, uint16_t layer) const {
    const uint32_t* record =
        layer == 0 ? links() + layer0_[node]
                   : upper_links_.data() + upper_[node] +
                         static_cast<size_t>(layer - 1) * (params_.m + 1);
    return {record + 1, record[0]};
  }
  void PrefetchNeighbors(uint32_t node) const {
    __builtin_prefetch(links() + layer0_[node]);
  }
  // The same from the disk, on layer 0.
  void ReadAheadNeighbors(uint32_t node) const {
    if (view_ != nullptr) {
      ReadPages(view_ + layer0_[node],
                (HnswLayer0MaxDegree(params_) + 1) * sizeof(uint32_t));
    }
  }

  // Heap bytes held by the graph.
  size_t MemoryUsage() const;
  // Whether layer 0 is read from bytes that keep_alive of LoadView() owns.
  bool is_view() const { return view_ != nullptr; }
  // Gives back spare capacity.
  void ShrinkToFit();

  // Frees the layer-0 lists, the bulk of the graph, keeping everything needed
  // to descend to layer 0. Neighbors(node, 0) must not be called afterwards.
  void ReleaseLayer0() {
    FreeStorage(links_);
    FreeStorage(layer0_);
    view_ = nullptr;
    keep_alive_ = nullptr;
  }

  // Append a node present on layers 0..level (inclusive). Returns node index.
  // It becomes the entry point if it reaches higher than the present one.
  Result<uint32_t> AddNode(uint32_t row_ordinal, uint8_t level);

  // Replace the neighbor list at (node, layer). Neighbors must be valid node
  // indices; degree must not exceed M0 (layer 0) or M (layer > 0).
  Status SetNeighbors(uint32_t node, uint16_t layer,
                      std::vector<uint32_t> neighbors);

  Status set_entry_point(uint32_t node);

  bool operator==(const HnswGraph& other) const;
  bool operator!=(const HnswGraph& other) const { return !(*this == other); }

  std::string Serialize() const;
  // Same bytes in pieces, without assembling them in memory.
  Status Write(const std::function<Status(std::string_view)>& sink) const;
  // Not atomic: a crash can leave half a file. The database writes through
  // AtomicFile instead.
  Status WriteToFile(const std::string& path) const;

  // Checks CRCs, sizes and every link, so that a search over the result cannot
  // leave the graph. kCorruption when something does not fit.
  static Result<HnswGraph> Load(std::string_view bytes);
  // Like Load, but reads layer 0 from `bytes` in place where the format allows
  // it (version 2, 4-byte aligned, little-endian host). `keep_alive` owns the
  // bytes and is held for as long as they are needed.
  static Result<HnswGraph> LoadView(std::string_view bytes,
                                    std::shared_ptr<const void> keep_alive);
  static Result<HnswGraph> LoadFromFile(const std::string& path);

  // Takes over a builder's lists, all as [degree, ids...] records with room
  // for the maximum degree: base[i * (2M + 1)] is node i's on layer 0, and
  // upper[(upper_at[i] + L - 1) * (M + 1)] on layer L. Works in place.
  static HnswGraph FromRecords(HnswParams params, std::vector<uint8_t> levels,
                               std::vector<uint32_t> row_ordinals,
                               uint32_t entry_point, std::vector<uint32_t> base,
                               std::vector<uint32_t> upper,
                               std::vector<uint32_t> upper_at);

 private:
  // Load() without `keep_alive`, LoadView() with it.
  static Result<HnswGraph> Parse(std::string_view bytes,
                                 std::shared_ptr<const void> keep_alive);
  const uint32_t* links() const {
    return view_ != nullptr ? view_ : links_.data();
  }
  uint32_t MaxDegreeForLayer(uint16_t layer) const;
  // Reserves zero-degree upper-layer records for the next node.
  void BeginNode(uint8_t level) {
    upper_.push_back(static_cast<uint32_t>(upper_links_.size()));
    upper_links_.resize(upper_links_.size() +
                        static_cast<size_t>(level) * (params_.m + 1));
  }
  uint32_t* UpperRecord(uint32_t node, uint16_t layer) {
    return upper_links_.data() + upper_[node] +
           static_cast<size_t>(layer - 1) * (params_.m + 1);
  }
  // Gives every layer-0 record room for the maximum degree.
  void MakeMutable();

  HnswParams params_;
  uint64_t segment_id_ = 0;
  uint32_t entry_point_ = kNoEntry;
  uint16_t max_level_ = 0;
  bool compact_ = false;  // layer-0 records are packed without spare slots
  std::vector<uint8_t> levels_;
  std::vector<uint32_t> row_ordinals_;
  std::vector<uint32_t> links_;     // layer-0 records, unless viewed
  const uint32_t* view_ = nullptr;  // layer-0 records owned by keep_alive_
  std::shared_ptr<const void> keep_alive_;
  std::vector<uint32_t> layer0_;       // node -> record offset in links_
  std::vector<uint32_t> upper_links_;  // records of layers >= 1, m + 1 apart
  std::vector<uint32_t> upper_;        // node -> its layer-1 record
};

}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
