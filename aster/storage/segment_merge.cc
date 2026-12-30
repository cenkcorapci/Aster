// A k-way merge by id over the inputs, which are sorted. It runs once, in the
// constructor, and records only where each surviving row lies.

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
    // Segments are sorted; tolerate hand-made ones that are not.
    bool sorted = true;
    for (uint32_t i = 1; i < rows_.size() && sorted; ++i) {
      sorted = rows_.id(i - 1) <= rows_.id(i);
    }
    if (!sorted) {
      order_.resize(rows_.size());
      for (uint32_t i = 0; i < order_.size(); ++i) order_[i] = i;
      std::sort(order_.begin(), order_.end(), [&](uint32_t a, uint32_t b) {
        return rows_.id(a) < rows_.id(b);
      });
    }
    SkipHidden();
  }

  bool done() const { return next_ >= rows_.size(); }
  uint32_t ordinal() const {
    return order_.empty() ? static_cast<uint32_t>(next_) : order_[next_];
  }
  std::string_view id() const { return rows_.id(ordinal()); }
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

  const RowTable& rows_;
  const RowMask* hidden_;
  std::vector<uint32_t> order_;
  size_t next_ = 0;
};

}  // namespace

SegmentMerge::SegmentMerge(Inputs inputs, std::vector<const RowMask*> hidden,
                           const DropTombstone& drop_tombstone, Timestamp now)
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
    const int order = cursors[a].id().compare(cursors[b].id());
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

  // Take the smallest id, then every other version of it, and keep the newest.
  bool seen = false;  // a row with a vector
  while (!heap.empty()) {
    Source newest{heap.front(), cursors[heap.front()].ordinal()};
    const std::string_view id = cursors[heap.front()].id();
    RowStamp stamp = inputs_[newest.input]->rows().stamp(newest.ordinal);
    advance();
    while (!heap.empty() && cursors[heap.front()].id() == id) {
      const Source other{heap.front(), cursors[heap.front()].ordinal()};
      const RowStamp written =
          inputs_[other.input]->rows().stamp(other.ordinal);
      if (NewerThan(written, stamp)) {
        newest = other;
        stamp = written;
      }
      advance();
    }
    const Segment& input = *inputs_[newest.input];
    const Timestamp expires = input.rows().expires_at(newest.ordinal);
    newest.tombstone = input.rows().tombstone(newest.ordinal) ||
                       (expires != 0 && expires <= now);
    if (newest.tombstone) {
      if (!drop_tombstone(id, stamp)) rows_.push_back(newest);
      continue;
    }
    const VectorView own = input.rows().vector(newest.ordinal);
    const uint32_t dimension =
        own.empty() ? input.dimension() : static_cast<uint32_t>(own.size());
    if (!seen) dimension_ = dimension;
    seen = true;
    if (dimension != dimension_) uniform_dimension_ = false;
    rows_.push_back(newest);
  }
}

std::vector<SegmentMerge::Range> SegmentMerge::Split(
    uint64_t max_bytes, uint64_t vector_bytes) const {
  // Id, metadata and tag blocks have their own overhead per row.
  constexpr uint64_t kRowOverhead = 64;
  std::vector<Range> ranges;
  size_t begin = 0;
  uint64_t bytes = 0;
  for (size_t i = 0; i < rows_.size(); ++i) {
    const RowTable& table = TableOf(i);
    const uint32_t row = rows_[i].ordinal;
    uint64_t size = kRowOverhead + table.id(row).size();
    if (!IsTombstone(i)) {
      size += table.metadata(row).size() + vector_bytes +
              table.columns().BytesBefore(row + 1) -
              table.columns().BytesBefore(row);
    }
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

Result<std::shared_ptr<const RowTable>> SegmentMerge::Rows(
    Range range, bool with_vectors, const ColumnSchema& columns) const {
  RowTableBuilder out;
  out.Reserve(range.end - range.begin);
  for (size_t i = range.begin; i < range.end; ++i) {
    const RowTable& table = TableOf(i);
    const uint32_t row = rows_[i].ordinal;
    // A row that expired becomes a bare tombstone: its metadata and tags go.
    // One that was a tombstone already is copied as it is.
    if (IsTombstone(i)) {
      out.Add(table.id(row), table.stamp(row), true,
              table.tombstone(row) ? table.metadata(row) : std::string_view());
      if (!table.tombstone(row)) continue;
    } else {
      out.Add(table.id(row), table.stamp(row), false, table.metadata(row));
    }
    table.tag_index().ForEachTagOf(
        row, [&](const std::string& tag) { out.AddTag(tag); });
    if (with_vectors && !IsTombstone(i)) out.SetVector(VectorOf(i));
  }
  out.SetColumns(ColumnsOf(range, columns));
  return std::move(out).Finish();
}

std::string SegmentMerge::ColumnsOf(Range range,
                                    const ColumnSchema& columns) const {
  const auto has_columns = [](const std::shared_ptr<const Segment>& input) {
    return !input->rows().columns().empty();
  };
  if (std::none_of(inputs_.begin(), inputs_.end(), has_columns)) return {};
  std::vector<ColumnStore::Reader> readers;
  for (const auto& input : inputs_)
    readers.emplace_back(input->rows().columns());
  ColumnStoreBuilder out(columns.columns());
  for (size_t i = range.begin; i < range.end; ++i) {
    if (IsTombstone(i)) {
      out.Add({}, 0);
      continue;
    }
    const uint32_t row = rows_[i].ordinal;
    out.Add(readers[rows_[i].input].Fields(row), TableOf(i).expires_at(row));
  }
  // Inverted indexes are merged as they are: no text is read again. now[i][r]
  // is the position in the output of row r of input i.
  std::vector<std::vector<uint32_t>> now(inputs_.size());
  for (size_t column = 0; column < columns.columns().size(); ++column) {
    const ColumnInfo& info = columns.columns()[column];
    if (!info.searchable()) continue;
    if (now[0].empty()) {
      for (size_t i = 0; i < inputs_.size(); ++i) {
        now[i].assign(inputs_[i]->row_count(), PostingMergeInput::kGone);
      }
      for (size_t i = range.begin; i < range.end; ++i) {
        if (IsTombstone(i)) continue;
        now[rows_[i].input][rows_[i].ordinal] =
            static_cast<uint32_t>(i - range.begin);
      }
    }
    std::vector<PostingMergeInput> lists;
    for (size_t i = 0; i < inputs_.size(); ++i) {
      if (const PostingIndex* index = inputs_[i]->rows().postings(column)) {
        lists.push_back({index, &now[i]});
      }
    }
    out.AddPostings(
        column,
        MergePostings(info.type != ColumnType::kSparse,
                      static_cast<uint32_t>(range.end - range.begin), lists));
  }
  return std::move(out).Finish();
}

std::vector<uint32_t> SegmentMerge::LiveSlots(Range range) const {
  std::vector<uint32_t> slots(range.end - range.begin, kNoSlot);
  uint32_t next = 0;
  for (size_t i = range.begin; i < range.end; ++i) {
    if (!IsTombstone(i)) slots[i - range.begin] = next++;
  }
  return slots;
}

std::vector<float> SegmentMerge::VectorOf(size_t row) const {
  return inputs_[rows_[row].input]->MaterializeRow(rows_[row].ordinal).vector;
}

Status SegmentMerge::AppendCodes(size_t row, const VectorLayout& layout,
                                 std::string* out) const {
  return inputs_[rows_[row].input]->AppendCodes(rows_[row].ordinal, layout,
                                                out);
}

Result<std::shared_ptr<const CompactVectorStore>> SegmentMerge::Pack(
    Range range, VectorEncoding encoding) const {
  std::vector<uint8_t> payload;
  payload.reserve(static_cast<size_t>(
      PackedPayloadBytes(encoding, dimension_, range.end - range.begin)));
  const VectorLayout layout(encoding, dimension_);
  std::string codes;
  uint64_t count = 0;
  for (size_t i = range.begin; i < range.end; ++i) {
    if (IsTombstone(i)) continue;
    codes.clear();
    if (auto st = AppendCodes(i, layout, &codes); !st.ok()) return st;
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
                                           double max_removed,
                                           size_t field) const {
  const auto vectors = output.FieldVectors(field);
  const auto field_slots = output.FieldSlots(field);
  const std::vector<uint32_t>& slots = *field_slots;
  // Nodes are the rows that have a vector, in order.
  std::vector<uint32_t> ordinals;
  std::vector<uint32_t> node_slots;
  std::vector<size_t> survivors(inputs_.size());
  ordinals.reserve(vectors->size());
  bool identity = true;
  for (uint32_t row = 0; row < slots.size(); ++row) {
    if (slots[row] == kNoSlot) continue;
    identity = identity && slots[row] == ordinals.size();
    ordinals.push_back(row);
    ++survivors[rows_[range.begin + row].input];
  }
  // Without slots the builder takes every vector of the store as a node.
  identity = identity && ordinals.size() == vectors->size();
  if (!identity) {
    node_slots.reserve(ordinals.size());
    for (uint32_t row : ordinals) node_slots.push_back(slots[row]);
  }

  // Continue from the graph with the most survivors, if enough of it is left.
  const HnswGraph* base = nullptr;
  uint32_t base_input = 0;
  for (uint32_t i = 0; i < inputs_.size() && max_removed >= 0.0; ++i) {
    const VectorIndex* index = inputs_[i]->hnsw_index(field);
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
  if (base == nullptr) {
    return builder.Build(*vectors, std::move(ordinals), node_slots);
  }

  // Translate: node of the base graph -> its row -> node of the output.
  std::vector<uint32_t> node_of_row(inputs_[base_input]->row_count(),
                                    HnswBuilder::kRemoved);
  for (uint32_t node = 0; node < ordinals.size(); ++node) {
    const Source& source = rows_[range.begin + ordinals[node]];
    if (source.input == base_input) node_of_row[source.ordinal] = node;
  }
  std::vector<uint32_t> base_nodes(base->node_count());
  for (uint32_t node = 0; node < base_nodes.size(); ++node) {
    base_nodes[node] = node_of_row[base->RowOrdinal(node)];
  }
  return builder.Extend(*base, base_nodes, *vectors, std::move(ordinals),
                        node_slots);
}
#endif  // ASTER_ENABLE_HNSW

}  // namespace aster
