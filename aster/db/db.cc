// The public class hands every call to Db::Impl. The constructor of Impl,
// which turns the options into schemas and defaults, is here too.

#include "aster/db/db.h"

#include <utility>

#include "aster/db/db_impl.h"

namespace aster {

Db::Impl::Impl(Options options)
    : options_(std::move(options)), storage_mode_(options_.storage_mode) {
  // The options for a single vector become a field like any other; Make()
  // ignores it when there are named ones.
  VectorField unnamed;
  unnamed.dimension = options_.dimension;
  unnamed.metric = options_.metric;
  unnamed.encoding = options_.vector_encoding;
  unnamed.index = options_.index;
  unnamed.ivf = options_.ivf_params;
#if ASTER_ENABLE_HNSW
  // Accuracy profiles map onto concrete HNSW params deterministically.
  if (options_.accuracy_profile.has_value()) {
    options_.hnsw_params =
        HnswParamsFromAccuracyProfile(*options_.accuracy_profile);
    for (VectorField& field : options_.vectors) {
      field.hnsw = options_.hnsw_params;
    }
  }
  unnamed.hnsw = options_.hnsw_params;
#endif
  auto columns = ColumnSchema::Make(options_.columns);
  auto schema =
      VectorSchema::Make(unnamed, options_.vectors, !options_.columns.empty());
  if (schema.ok()) {
    schema_ = std::move(schema).value();
  } else {
    setup_ = schema.status();
    // Something valid, so that the members below can be built. Writes and
    // searches return setup_.
    schema_ = VectorSchema::Make({}, {}).value();
  }
  if (columns.ok()) {
    columns_ = std::move(columns).value();
  } else {
    setup_ = columns.status();
  }
  search_terms_ = std::make_unique<SearchTerms>(columns_);
  active_ = std::make_shared<Stage>(schema_);
  for (size_t i = 0; i < schema_.fields().size(); ++i) {
    const VectorField& field = schema_.fields()[i];
#if ASTER_ENABLE_HNSW
    ef_search_[i] = field.hnsw.ef_search_default;
#endif
    probes_[i] = field.ivf.probes;
  }
  auto view = std::make_shared<View>();
  view->active = active_;
  view_ = std::move(view);

  // The budget can be given in two places; resource_limits wins when both
  // are set.
  ResourceLimits limits = options_.resource_limits;
  if (limits.memory_budget_bytes == 0) {
    limits.memory_budget_bytes = options_.memory_budget_bytes;
  }
  (void)SetResourceLimits(limits);
}

Db::Db(Options options) : impl_(std::make_unique<Impl>(std::move(options))) {
  impl_->StartThreads();
}

Db::Db(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Db::~Db() = default;

Result<std::unique_ptr<Db>> Db::Open(Options options) {
  if (options.data_dir.empty()) {
    return Status::InvalidArgument("Open requires data_dir");
  }
  auto impl = std::make_unique<Impl>(std::move(options));
  if (auto st = impl->setup(); !st.ok()) return st;
  if (auto st = impl->Recover(); !st.ok()) return st;
  impl->StartThreads();
  return std::unique_ptr<Db>(new Db(std::move(impl)));
}

Status Db::Upsert(Row row) { return impl_->Write({&row, 1}); }

Status Db::UpsertBatch(std::vector<Row> rows) { return impl_->Write(rows); }

Status Db::JoinVectors(const NamedVectors& vectors, Row* row) const {
  return impl_->schema().Join(vectors, &row->vector);
}

NamedVectors Db::SplitVectors(const Row& row) const {
  return impl_->schema().Split(row.vector);
}

Status Db::Delete(const RowId& id, Timestamp timestamp) {
  Row tombstone;
  tombstone.id = id;
  tombstone.timestamp = timestamp;
  tombstone.tombstone = true;
  return impl_->Write({&tombstone, 1});
}

std::optional<Row> Db::Get(const RowId& id) const {
  Row row = impl_->GetRaw(id);  // expired rows are tombstones in it
  if (row.tombstone) return std::nullopt;
  return row;
}

Row Db::GetRaw(const RowId& id) const { return impl_->GetRaw(id); }

Status Db::Merge(std::vector<Row> rows) {
  return impl_->Write(rows, /*limited=*/false);
}

std::vector<Db::RowState> Db::States(std::span<const RowId> ids) const {
  return impl_->States(ids);
}

void Db::ForEachRow(const RowVisitor& visit) const { impl_->ForEachRow(visit); }

Result<std::vector<SearchHit>> Db::TrySearch(
    const SearchRequest& request) const {
  return impl_->Search(request);
}

std::vector<SearchHit> Db::Search(const SearchRequest& request) const {
  auto got = impl_->Search(request);
  if (!got.ok()) return {};
  return std::move(got).value();
}

Status Db::Flush() { return impl_->Flush(); }
Status Db::Compact() { return impl_->Compact(); }
Status Db::BuildPendingIndexes() { return impl_->BuildPendingIndexes(); }

size_t Db::segment_count() const { return impl_->segment_count(); }

size_t Db::column_bytes() const { return impl_->column_bytes(); }
bool Db::idle_merge_pending() const { return impl_->idle_work_pending(); }
size_t Db::memtable_rows() const { return impl_->memtable_rows(); }
size_t Db::approximate_row_count() const {
  return impl_->approximate_row_count();
}
size_t Db::approximate_write_memory_bytes() const {
  return impl_->approximate_write_memory_bytes();
}

std::vector<SegState> Db::segment_index_states() const {
  std::vector<SegState> out;
  for (const auto& s : impl_->segments()) out.push_back(s->index_state());
  return out;
}

std::vector<bool> Db::segment_uses_hnsw() const {
  std::vector<bool> out;
  for (const auto& s : impl_->segments()) out.push_back(s->search_uses_hnsw());
  return out;
}

std::vector<size_t> Db::segment_hnsw_index_sizes() const {
  std::vector<size_t> out;
  for (const auto& s : impl_->segments()) out.push_back(s->hnsw_index_size());
  return out;
}

StorageMode Db::storage_mode() const { return impl_->storage_mode(); }
Status Db::SetStorageMode(StorageMode mode) {
  return impl_->SetStorageMode(mode);
}

ResourceLimits Db::resource_limits() const { return impl_->resource_limits(); }
Status Db::SetResourceLimits(ResourceLimits limits) {
  return impl_->SetResourceLimits(limits);
}

void Db::SetSearchDefaults(size_t field, uint32_t ef_search, uint32_t probes) {
  impl_->SetSearchDefaults(field, ef_search, probes);
}

const VectorSchema& Db::vector_schema() const { return impl_->schema(); }
const ColumnSchema& Db::column_schema() const { return impl_->columns(); }

const std::string& Db::data_dir() const { return impl_->data_dir(); }

}  // namespace aster
