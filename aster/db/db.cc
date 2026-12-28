#include "aster/db/db.h"

#include <utility>

#include "aster/db/db_impl.h"

namespace aster {

Db::Impl::Impl(Options options)
    : options_(std::move(options)),
      storage_mode_(options_.storage_mode),
      active_(std::make_shared<Stage>(options_.metric)) {
#if ASTER_ENABLE_HNSW
  // Accuracy profiles map onto concrete HNSW params deterministically.
  if (options_.accuracy_profile.has_value()) {
    options_.hnsw_params =
        HnswParamsFromAccuracyProfile(*options_.accuracy_profile);
  }
#endif
  auto view = std::make_shared<View>();
  view->active = active_;
  view_ = std::move(view);

  // Options::memory_budget_bytes predates ResourceLimits; the nested value
  // wins when both are set.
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
  if (auto st = impl->Recover(); !st.ok()) return st;
  impl->StartThreads();
  return std::unique_ptr<Db>(new Db(std::move(impl)));
}

Status Db::Upsert(Row row) { return impl_->Write({&row, 1}); }

Status Db::UpsertBatch(std::vector<Row> rows) { return impl_->Write(rows); }

Status Db::Delete(const RowId& id, Timestamp timestamp) {
  Row tombstone;
  tombstone.id = id;
  tombstone.timestamp = timestamp;
  tombstone.tombstone = true;
  return impl_->Write({&tombstone, 1});
}

std::optional<Row> Db::Get(const RowId& id) const {
  Row row = impl_->GetRaw(id);
  if (row.tombstone) return std::nullopt;
  return row;
}

Row Db::GetRaw(const RowId& id) const { return impl_->GetRaw(id); }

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

bool Db::idle_merge_pending() const { return impl_->idle_merge_pending(); }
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

const std::string& Db::data_dir() const { return impl_->data_dir(); }

}  // namespace aster
