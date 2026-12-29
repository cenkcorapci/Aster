#include "aster/storage/segment.h"

#include <algorithm>
#include <string_view>
#include <utility>

#include "aster/core/features.h"
#include "aster/core/hash.h"
#include "aster/core/memory.h"
#include "aster/core/status.h"
#include "aster/index/vector_encoding.h"
#include "aster/storage/segment_merge.h"

namespace aster {
namespace {

constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

}  // namespace

Segment::Segment(uint64_t id, Metric metric,
                 std::shared_ptr<const RowTable> rows,
                 std::unique_ptr<VectorIndex> index, VectorEncoding encoding,
                 std::shared_ptr<const CompactVectorStore> packed,
                 std::shared_ptr<const std::vector<uint32_t>> live_slots)
    : id_(id),
      metric_(metric),
      rows_(std::move(rows)),
      id_filter_(rows_->size()),
      index_(std::move(index)),
      vector_encoding_(encoding),
      packed_(std::move(packed)),
      live_slots_(std::move(live_slots)) {
  if (packed_ != nullptr) dimension_ = packed_->dimension();
  for (uint32_t row = 0; row < rows_->size(); ++row) {
    id_filter_.Insert(Hash64(rows_->id(row)));
    if (dimension_ == 0 && !rows_->tombstone(row)) {
      dimension_ = static_cast<uint32_t>(rows_->vector(row).size());
    }
  }
}

std::shared_ptr<const Segment> Segment::Build(
    uint64_t id, Metric metric, std::shared_ptr<std::vector<Row>> rows) {
  auto built = Build(id, metric, std::move(rows), VectorEncoding::kFloat32);
  return built.ok() ? std::move(built.value()) : nullptr;
}

std::shared_ptr<const Segment> Segment::Build(uint64_t id, Metric metric,
                                              std::vector<Row> rows) {
  return Build(id, metric,
               std::make_shared<std::vector<Row>>(std::move(rows)));
}

std::shared_ptr<const Segment> Segment::Build(
    uint64_t id, Metric metric, std::shared_ptr<const RowTable> rows) {
  auto index = BuildExactIndex(metric, rows);
  return std::shared_ptr<const Segment>(
      new Segment(id, metric, std::move(rows), std::move(index),
                  VectorEncoding::kFloat32, nullptr, nullptr));
}

Result<std::shared_ptr<const Segment>> Segment::Build(
    uint64_t id, Metric metric, std::shared_ptr<std::vector<Row>> rows,
    VectorEncoding encoding) {
  if (!rows) return Status::InvalidArgument("rows required");
  if (!IsKnownVectorEncoding(static_cast<uint8_t>(encoding))) {
    return Status::InvalidArgument("unknown vector encoding");
  }

  std::shared_ptr<const CompactVectorStore> packed;
  std::shared_ptr<const std::vector<uint32_t>> live_slots;
  if (encoding != VectorEncoding::kFloat32) {
    uint32_t dim = 0;
    for (const Row& row : *rows) {
      if (!row.tombstone && !row.vector.empty()) {
        dim = static_cast<uint32_t>(row.vector.size());
        break;
      }
    }
    auto encoded = CompactVectorStore::Encode(encoding, dim, *rows);
    if (!encoded.ok()) return encoded.status();
    packed =
        std::make_shared<const CompactVectorStore>(std::move(encoded.value()));

    auto slots = std::make_shared<std::vector<uint32_t>>(rows->size(), kNoSlot);
    uint32_t slot = 0;
    for (size_t i = 0; i < rows->size(); ++i) {
      FreeStorage((*rows)[i].vector);
      if (!(*rows)[i].tombstone) (*slots)[i] = slot++;
    }
    live_slots = std::move(slots);
  }

  auto table = RowTable::FromRows(std::move(*rows));
  if (!table.ok()) return table.status();
  if (packed == nullptr) return Build(id, metric, std::move(table).value());
  return BuildFromPacked(id, metric, std::move(table).value(),
                         std::move(packed), std::move(live_slots), encoding);
}

Result<std::shared_ptr<const Segment>> Segment::BuildFromPacked(
    uint64_t id, Metric metric, std::shared_ptr<const RowTable> rows,
    std::shared_ptr<const CompactVectorStore> packed,
    std::shared_ptr<const std::vector<uint32_t>> live_slots,
    VectorEncoding encoding) {
  if (!rows) return Status::InvalidArgument("rows required");
  if (!packed) return Status::InvalidArgument("packed store required");
  if (!live_slots) return Status::InvalidArgument("live_slots required");
  if (live_slots->size() != rows->size()) {
    return Status::InvalidArgument("live_slots size mismatch");
  }
  if (!IsKnownVectorEncoding(static_cast<uint8_t>(encoding))) {
    return Status::InvalidArgument("unknown vector encoding");
  }
  auto index = BuildExactIndex(metric, rows, packed, live_slots);
  return std::shared_ptr<const Segment>(
      new Segment(id, metric, std::move(rows), std::move(index), encoding,
                  std::move(packed), std::move(live_slots)));
}

bool Segment::TryBeginIndexBuild() const {
  SegState expected = SegState::kPending;
  return index_state_.compare_exchange_strong(expected, SegState::kBuilding,
                                              std::memory_order_acq_rel);
}

void Segment::CompleteIndexBuild(std::unique_ptr<VectorIndex> hnsw) const {
  if (index_state() != SegState::kBuilding) return;
  hnsw_index_ = std::move(hnsw);
  index_state_.store(SegState::kReady, std::memory_order_release);
}

void Segment::AbortIndexBuild() const {
  if (index_state() != SegState::kBuilding) return;
  index_state_.store(SegState::kPending, std::memory_order_release);
}

Status Segment::DecodeRowVector(size_t ordinal, std::vector<float>* out) const {
  if (!out) return Status::InvalidArgument("out required");
  if (ordinal >= rows_->size()) {
    return Status::InvalidArgument("row ordinal OOB");
  }
  const VectorView own = rows_->vector(static_cast<uint32_t>(ordinal));
  if (!own.empty()) {
    out->assign(own.begin(), own.end());
    return Status::Ok();
  }
  if (!packed_ || !live_slots_ || ordinal >= live_slots_->size()) {
    out->clear();
    return Status::Ok();
  }
  const uint32_t slot = (*live_slots_)[ordinal];
  if (slot == kNoSlot) {
    out->clear();
    return Status::Ok();
  }
  out->assign(packed_->dimension(), 0.0f);
  return packed_->Decode(slot, *out);
}

uint64_t Segment::VectorBytesUsed() const {
  if (packed_) return packed_->BytesUsed();
  uint64_t bytes = 0;
  for (uint32_t row = 0; row < rows_->size(); ++row) {
    if (rows_->tombstone(row)) continue;
    bytes += rows_->vector(row).size() * sizeof(float);
  }
  return bytes;
}

uint64_t Segment::VectorHeapBytesUsed() const {
  if (packed_) return packed_->HeapBytesUsed();
  return VectorBytesUsed();
}

Row Segment::MaterializeRow(uint32_t ordinal) const {
  Row row = rows_->Materialize(ordinal);
  if (!row.tombstone && row.vector.empty()) {
    (void)DecodeRowVector(ordinal, &row.vector);
  }
  return row;
}

std::vector<Row> Segment::MaterializedRows() const {
  std::vector<Row> out;
  out.reserve(rows_->size());
  for (uint32_t i = 0; i < rows_->size(); ++i) out.push_back(MaterializeRow(i));
  return out;
}

Status Segment::AppendCodes(uint32_t ordinal, VectorEncoding encoding,
                            std::string* out) const {
  if (packed_ != nullptr && packed_->encoding() == encoding &&
      (*live_slots_)[ordinal] != kNoSlot) {
    const auto codes = packed_->PackedAt((*live_slots_)[ordinal]);
    out->append(reinterpret_cast<const char*>(codes.data()), codes.size());
    return Status::Ok();
  }
  std::vector<float> decoded;
  VectorView vector = rows_->vector(ordinal);
  if (vector.empty()) {
    if (auto st = DecodeRowVector(ordinal, &decoded); !st.ok()) return st;
    vector = decoded;
  }
  const size_t begin = out->size();
  const size_t bytes = static_cast<size_t>(
      BytesPerVector(encoding, static_cast<uint32_t>(vector.size())));
  out->resize(begin + bytes);
  auto encoded = EncodeVector(
      encoding, vector,
      {reinterpret_cast<uint8_t*>(out->data()) + begin, bytes});
  return encoded.ok() ? Status::Ok() : encoded.status();
}

const std::vector<float>& Segment::Centroid() const {
  std::call_once(centroid_once_, [this] {
    std::vector<double> sum;
    std::vector<float> tmp;
    size_t live = 0;
    for (uint32_t i = 0; i < rows_->size(); ++i) {
      if (rows_->tombstone(i)) continue;
      VectorView v = rows_->vector(i);
      if (v.empty()) {
        if (!DecodeRowVector(i, &tmp).ok()) continue;
        v = VectorView{tmp};
      }
      if (sum.empty()) sum.assign(v.size(), 0.0);
      if (v.size() != sum.size()) continue;
      for (size_t d = 0; d < v.size(); ++d) sum[d] += v[d];
      ++live;
    }
    if (live == 0) return;
    centroid_.resize(sum.size());
    for (size_t d = 0; d < sum.size(); ++d) {
      centroid_[d] = static_cast<float>(sum[d] / static_cast<double>(live));
    }
  });
  return centroid_;
}

uint32_t Segment::Find(std::string_view id) const {
  return Find(id, Hash64(id));
}

uint32_t Segment::Find(std::string_view id, uint64_t hash) const {
  if (!id_filter_.MayContain(hash)) return kNoRow;
  return rows_->Find(id);
}

std::optional<Row> Segment::Get(const RowId& row_id) const {
  const uint32_t ordinal = Find(row_id);
  if (ordinal == kNoRow) return std::nullopt;
  return MaterializeRow(ordinal);
}

std::vector<RowHit> Segment::SearchRows(VectorView query, uint32_t top_k,
                                        uint32_t ef_search,
                                        const std::set<std::string>& tags,
                                        const RowMask* hidden) const {
  if (!tags.empty()) {
    // Tag predicate: score only bitmap-matching ordinals so non-matches never
    // consume fetch_k slots (docs/indexing.md §7).
    return ExactSearchOrdinals(metric_, *rows_, packed_.get(),
                               live_slots_.get(),
                               tag_index().Matching(tags).ordinals(), query,
                               top_k, hidden);
  }
  // docs/indexing.md §4.2: READY → HNSW; otherwise exact scan.
  const VectorIndex* index = hnsw_index();
  if (index == nullptr) index = index_.get();
  return index->SearchRows(query, top_k, ef_search, hidden);
}

std::vector<SearchHit> Segment::Search(
    VectorView query, uint32_t top_k, uint32_t ef_search,
    const std::set<std::string>& tags) const {
  std::vector<SearchHit> hits;
  for (const RowHit& hit : SearchRows(query, top_k, ef_search, tags)) {
    hits.push_back({RowId(rows_->id(hit.ordinal)), hit.score});
  }
  return hits;
}

std::shared_ptr<const Segment> CompactSegments(
    uint64_t new_id, Metric metric,
    const std::vector<std::shared_ptr<const Segment>>& inputs,
    bool drop_tombstones
#if ASTER_ENABLE_HNSW
    ,
    HnswParams hnsw_params, uint64_t hnsw_rng_seed,
    bool enable_insert_into_largest, double insert_largest_staleness_debt_threshold
#endif
) {
  SegmentMerge merge(inputs, {}, [&](std::string_view, const RowStamp&) {
    return drop_tombstones;
  });
  const SegmentMerge::Range all{0, merge.row_count()};
  // Vectors of several sizes cannot share a packed store.
  auto rows = merge.Rows(all, /*with_vectors=*/!merge.uniform_dimension());
  if (!rows.ok()) return nullptr;
  if (!merge.uniform_dimension()) {
    return Segment::Build(new_id, metric, std::move(rows).value());
  }

  auto packed = merge.Pack(all, VectorEncoding::kFloat32);
  if (!packed.ok()) return nullptr;
  auto built = Segment::BuildFromPacked(
      new_id, metric, std::move(rows).value(), std::move(packed).value(),
      std::make_shared<const std::vector<uint32_t>>(merge.LiveSlots(all)),
      VectorEncoding::kFloat32);
  if (!built.ok()) return nullptr;
  std::shared_ptr<const Segment> segment = std::move(built).value();
#if ASTER_ENABLE_HNSW
  if (segment->TryBeginIndexBuild()) {
    HnswBuilder builder(metric, hnsw_params, hnsw_rng_seed);
    auto graph = merge.BuildGraph(
        all, *segment, builder,
        enable_insert_into_largest ? insert_largest_staleness_debt_threshold
                                   : -1.0);
    if (graph.ok()) {
      segment->CompleteIndexBuild(LoadHnswIndexFromGraph(
          metric, std::move(graph).value(), segment->ShareRows(),
          segment->SharePackedVectors(), segment->ShareLiveSlots()));
    } else {
      segment->AbortIndexBuild();
    }
  }
#endif
  return segment;
}

}  // namespace aster
