#include "aster/storage/segment_merge.h"

#include <algorithm>
#include <utility>

namespace aster {
namespace {

constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

// Visits a segment's visible rows in id order.
class Cursor {
 public:
  Cursor(const Segment& segment, const RowMask* hidden)
      : rows_(segment.rows()), hidden_(hidden) {
    const auto by_id = [](const Row& a, const Row& b) { return a.id < b.id; };
    // Segments are sorted; tolerate hand-made ones that are not.
    if (!std::is_sorted(rows_.begin(), rows_.end(), by_id)) {
      order_.resize(rows_.size());
      for (uint32_t i = 0; i < order_.size(); ++i) order_[i] = i;
      std::sort(order_.begin(), order_.end(), [&](uint32_t a, uint32_t b) {
        return by_id(rows_[a], rows_[b]);
      });
    }
    SkipHidden();
  }

  bool done() const { return next_ >= rows_.size(); }
  uint32_t ordinal() const {
    return order_.empty() ? static_cast<uint32_t>(next_) : order_[next_];
  }
  const Row& row() const { return rows_[ordinal()]; }
  void Advance() {
    ++next_;
    SkipHidden();
  }

 private:
  void SkipHidden() {
    while (hidden_ != nullptr && !done() && hidden_->Contains(ordinal())) {
      ++next_;
    }
  }

  const std::vector<Row>& rows_;
  const RowMask* hidden_;
  std::vector<uint32_t> order_;
  size_t next_ = 0;
};

}  // namespace

SegmentMerge::SegmentMerge(
    Inputs inputs, std::vector<const RowMask*> hidden,
    const std::function<bool(const Row&)>& drop_tombstone)
    : inputs_(std::move(inputs)) {
  size_t total = 0;
  std::vector<Cursor> cursors;
  std::vector<uint32_t> heap;  // inputs, smallest current id in front
  cursors.reserve(inputs_.size());
  for (uint32_t i = 0; i < inputs_.size(); ++i) {
    cursors.emplace_back(*inputs_[i], hidden.empty() ? nullptr : hidden[i]);
    if (!cursors[i].done()) heap.push_back(i);
    total += inputs_[i]->row_count();
  }
  rows_.reserve(total);
  // Equal ids leave the heap in input order, so of two rows with the same
  // timestamp and version the one written first wins, as in a memtable.
  const auto later = [&](uint32_t a, uint32_t b) {
    const int order = cursors[a].row().id.compare(cursors[b].row().id);
    return order != 0 ? order > 0 : a > b;
  };
  std::make_heap(heap.begin(), heap.end(), later);
  // Moves the input in front to its next row.
  const auto advance = [&] {
    std::pop_heap(heap.begin(), heap.end(), later);
    cursors[heap.back()].Advance();
    if (cursors[heap.back()].done()) {
      heap.pop_back();
    } else {
      std::push_heap(heap.begin(), heap.end(), later);
    }
  };

  while (!heap.empty()) {
    Source newest{heap.front(), cursors[heap.front()].ordinal()};
    const Row* row = &cursors[heap.front()].row();
    advance();
    while (!heap.empty() && cursors[heap.front()].row().id == row->id) {
      const Row& other = cursors[heap.front()].row();
      if (NewerThan(other, *row)) {
        newest = {heap.front(), cursors[heap.front()].ordinal()};
        row = &other;
      }
      advance();
    }
    if (row->tombstone) {
      if (!drop_tombstone(*row)) rows_.push_back(newest);
      continue;
    }
    const Segment& input = *inputs_[newest.input];
    const uint32_t dimension = row->vector.empty()
                                   ? input.dimension()
                                   : static_cast<uint32_t>(row->vector.size());
    if (dimension_ == 0) dimension_ = dimension;
    if (dimension != dimension_) uniform_dimension_ = false;
    rows_.push_back(newest);
  }
}

std::vector<SegmentMerge::Range> SegmentMerge::Split(
    uint64_t max_bytes, VectorEncoding encoding) const {
  // Id, metadata and tag blocks have their own overhead per row.
  constexpr uint64_t kRowOverhead = 64;
  const uint64_t vector_bytes = BytesPerVector(encoding, dimension_);
  std::vector<Range> ranges;
  size_t begin = 0;
  uint64_t bytes = 0;
  for (size_t i = 0; i < rows_.size(); ++i) {
    const Row& row = RowAt(i);
    uint64_t size = kRowOverhead + row.id.size() + row.metadata.size();
    if (!row.tombstone) size += vector_bytes;
    if (i > begin && bytes + size > max_bytes) {
      ranges.push_back({begin, i});
      begin = i;
      bytes = 0;
    }
    bytes += size;
  }
  if (begin < rows_.size()) ranges.push_back({begin, rows_.size()});
  return ranges;
}

std::vector<Row> SegmentMerge::CopyRows(Range range) const {
  std::vector<Row> out(range.end - range.begin);
  for (size_t i = range.begin; i < range.end; ++i) {
    const Row& from = RowAt(i);
    Row& to = out[i - range.begin];
    to.id = from.id;
    to.metadata = from.metadata;
    to.tags = from.tags;
    to.timestamp = from.timestamp;
    to.version = from.version;
    to.tombstone = from.tombstone;
  }
  return out;
}

std::vector<uint32_t> SegmentMerge::LiveSlots(Range range) const {
  std::vector<uint32_t> slots(range.end - range.begin, kNoSlot);
  uint32_t next = 0;
  for (size_t i = range.begin; i < range.end; ++i) {
    if (!RowAt(i).tombstone) slots[i - range.begin] = next++;
  }
  return slots;
}

std::vector<float> SegmentMerge::VectorOf(size_t row) const {
  return inputs_[rows_[row].input]->MaterializeRow(rows_[row].ordinal).vector;
}

Status SegmentMerge::AppendCodes(size_t row, VectorEncoding encoding,
                                 std::string* out) const {
  return inputs_[rows_[row].input]->AppendCodes(rows_[row].ordinal, encoding,
                                                out);
}

Result<std::shared_ptr<const CompactVectorStore>> SegmentMerge::Pack(
    Range range, VectorEncoding encoding) const {
  std::vector<uint8_t> payload;
  payload.reserve(static_cast<size_t>(PackedPayloadBytes(
      encoding, dimension_, range.end - range.begin)));
  std::string codes;
  uint64_t count = 0;
  for (size_t i = range.begin; i < range.end; ++i) {
    if (RowAt(i).tombstone) continue;
    codes.clear();
    if (auto st = AppendCodes(i, encoding, &codes); !st.ok()) return st;
    payload.insert(payload.end(), codes.begin(), codes.end());
    ++count;
  }
  auto store = CompactVectorStore::FromPayload(encoding, dimension_, count,
                                               std::move(payload));
  if (!store.ok()) return store.status();
  return std::shared_ptr<const CompactVectorStore>(
      std::make_shared<CompactVectorStore>(std::move(store).value()));
}

#if ASTER_ENABLE_HNSW
Result<HnswGraph> SegmentMerge::BuildGraph(Range range, const Segment& output,
                                           HnswBuilder& builder,
                                           double max_removed) const {
  const CompactVectorStore& vectors = *output.packed_vectors();
  const std::vector<uint32_t>& slots = *output.ShareLiveSlots();
  std::vector<uint32_t> ordinals(vectors.size());
  std::vector<size_t> survivors(inputs_.size());
  for (size_t i = range.begin; i < range.end; ++i) {
    const uint32_t slot = slots[i - range.begin];
    if (slot == kNoSlot) continue;
    ordinals[slot] = static_cast<uint32_t>(i - range.begin);
    ++survivors[rows_[i].input];
  }

  const HnswGraph* base = nullptr;
  uint32_t base_input = 0;
  for (uint32_t i = 0; i < inputs_.size() && max_removed >= 0.0; ++i) {
    const VectorIndex* index = inputs_[i]->hnsw_index();
    const HnswGraph* graph = index != nullptr ? index->graph() : nullptr;
    if (graph == nullptr || survivors[i] == 0) continue;
    const double removed =
        1.0 - static_cast<double>(survivors[i]) / graph->node_count();
    if (removed > max_removed) continue;
    if (base == nullptr || survivors[i] > survivors[base_input]) {
      base = graph;
      base_input = i;
    }
  }
  if (base == nullptr) return builder.Build(vectors, std::move(ordinals));

  std::vector<uint32_t> slot_of_row(inputs_[base_input]->row_count(),
                                    HnswBuilder::kRemoved);
  for (size_t i = range.begin; i < range.end; ++i) {
    if (rows_[i].input == base_input && slots[i - range.begin] != kNoSlot) {
      slot_of_row[rows_[i].ordinal] = slots[i - range.begin];
    }
  }
  std::vector<uint32_t> base_slots(base->node_count());
  for (uint32_t node = 0; node < base_slots.size(); ++node) {
    base_slots[node] = slot_of_row[base->RowOrdinal(node)];
  }
  return builder.Extend(*base, base_slots, vectors, std::move(ordinals));
}
#endif  // ASTER_ENABLE_HNSW

}  // namespace aster
