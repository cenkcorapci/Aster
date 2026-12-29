// Read path of aster::Db. Everything here works on one immutable View.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

#include "aster/core/features.h"
#include "aster/core/hash.h"
#include "aster/core/thread_pool.h"
#include "aster/db/db_impl.h"
#include "aster/index/distance.h"
#include "aster/index/tags.h"
#include "aster/platform/s3_storage.h"

namespace aster {

std::shared_ptr<const Db::Impl::View> Db::Impl::CurrentView() const {
  std::lock_guard lock(view_mu_);
  return view_;
}

void Db::Impl::UpdateView(const std::function<void(View&)>& change) {
  std::shared_ptr<const View> retired;  // may own whole segments; free unlocked
  std::lock_guard lock(view_mu_);
  auto next = std::make_shared<View>(*view_);
  change(*next);
  retired = std::exchange(view_, std::move(next));
}

Db::Impl::Located Db::Impl::FindInSegments(const View& view,
                                           std::string_view id, uint64_t hash) {
  for (const LiveSegment& s : view.segments) {
    const uint32_t row = s.segment->Find(id, hash);
    if (row == Segment::kNoRow) continue;
    if (s.hidden != nullptr && s.hidden->Contains(row)) continue;
    const RowTable& rows = s.segment->rows();
    return {nullptr, s.segment.get(), row, rows.stamp(row),
            rows.tombstone(row)};
  }
  return {};
}

Db::Impl::Located Db::Impl::FindNewest(const View& view, const RowId& id) {
  const uint64_t hash = Hash64(id);
  Located newest = FindInSegments(view, id, hash);
  // Oldest memtable first: on equal versions the earlier write wins.
  const auto look = [&](const ConcurrentMemtable& memtable) {
    const uint32_t entry = memtable.Find(id, hash, memtable.snapshot());
    if (entry == ConcurrentMemtable::kNone) return;
    const Row& row = memtable.row(entry);
    if (!newest.found() || NewerThan(StampOf(row), newest.stamp)) {
      newest = {&memtable, nullptr, entry, StampOf(row), row.tombstone};
    }
  };
  for (const auto& stage : view.frozen) look(stage->rows);
  look(view.active->rows);
  return newest;
}

Row Db::Impl::GetRaw(const RowId& id) const {
  const std::shared_ptr<const View> view = CurrentView();
  const Located newest = FindNewest(*view, id);
  if (newest.memtable != nullptr) {
    return newest.memtable->Materialize(newest.position);
  }
  if (newest.segment != nullptr) {
    return newest.segment->MaterializeRow(newest.position);
  }
  Row missing;
  missing.tombstone = true;
  return missing;
}

Status Db::Impl::AdmitSearch() const {
  const uint32_t max_qps = max_qps_.load(std::memory_order_acquire);
  if (max_qps == 0) return Status::Ok();

  std::lock_guard lock(qps_mu_);
  const auto now = std::chrono::steady_clock::now();
  if (now - qps_window_start_ >= std::chrono::seconds(1)) {
    qps_window_start_ = now;
    qps_window_count_ = 0;
  }
  if (qps_window_count_ >= max_qps) {
    return Status::ResourceExhausted("max QPS exceeded");
  }
  ++qps_window_count_;
  return Status::Ok();
}

Result<std::vector<SearchHit>> Db::Impl::Search(
    const SearchRequest& request) const {
  if (auto st = AdmitSearch(); !st.ok()) return st;
  // COLD workers drop the LRU block cache before each search; non-evictable
  // upper-layer pins remain (docs/indexing.md §10.3.1).
  if (ClearsBlockCacheOnSearch(storage_mode()) && options_.object_store) {
    options_.object_store->ClearCache();
  }
  if (request.top_k == 0 || request.vector.empty()) {
    return std::vector<SearchHit>{};
  }

  struct Running {
    explicit Running(std::atomic<unsigned>& n) : count(n) { ++count; }
    ~Running() { --count; }
    std::atomic<unsigned>& count;
  } running(active_searches_);
  const std::shared_ptr<const View> view = CurrentView();
  return SearchView(*view, request);
}

std::vector<bool> Db::Impl::FarSegments(const View& view,
                                        VectorView query) const {
  // SPANN query-aware pruning: a segment is far when
  // dist(q, centroid) > (1 + eps) * min dist(q, centroid).
  const size_t n = view.segments.size();
  std::vector<bool> far(n, false);
  if (!(options_.segment_prune_epsilon > 0.0) || n < 2 ||
      options_.metric == Metric::kDot) {
    return far;
  }
  std::vector<double> dist(n, -1.0);
  double best = std::numeric_limits<double>::infinity();
  for (size_t i = 0; i < n; ++i) {
    const std::vector<float>& centroid = view.segments[i].segment->Centroid();
    if (centroid.size() != query.size()) continue;
    dist[i] = options_.metric == Metric::kL2
                  ? std::sqrt(double{L2Squared(query, centroid)})
                  : 1.0 - double{CosineSimilarity(query, centroid)};
    best = std::min(best, dist[i]);
  }
  if (!std::isfinite(best)) return far;
  const double limit = (1.0 + options_.segment_prune_epsilon) * best;
  for (size_t i = 0; i < n; ++i) far[i] = dist[i] > limit;
  return far;
}

namespace {

// A memtable or segment taking part in a search.
struct Source {
  const ConcurrentMemtable* memtable = nullptr;
  uint32_t snapshot = 0;
  const Segment* segment = nullptr;
  const RowMask* hidden = nullptr;

  uint64_t want = 0;         // hits asked for
  std::vector<RowHit> hits;  // best first
  size_t next = 0;           // first hit not merged yet

  std::string_view IdOf(const RowHit& hit) const {
    return memtable != nullptr ? std::string_view(memtable->row(hit.ordinal).id)
                               : segment->rows().id(hit.ordinal);
  }
  RowStamp StampOfHit(const RowHit& hit) const {
    return memtable != nullptr ? StampOf(memtable->row(hit.ordinal))
                               : segment->rows().stamp(hit.ordinal);
  }
  size_t row_count() const {
    return memtable != nullptr ? snapshot : segment->row_count();
  }
  bool RanDry() const { return next >= hits.size() && hits.size() >= want; }
};

}  // namespace

std::vector<SearchHit> Db::Impl::SearchView(const View& view,
                                            const SearchRequest& request) const {
  const VectorView query = request.vector;
  constexpr uint64_t kMaxHits = 0xFFFFFFFEu;

  // Oldest first: on equal versions the lower index wins.
  std::vector<Source> sources;
  sources.reserve(view.segments.size() + view.frozen.size() + 1);
  const std::vector<bool> far =
      request.tags.empty() ? FarSegments(view, query)
                           : std::vector<bool>(view.segments.size(), false);
  for (size_t i = 0; i < view.segments.size(); ++i) {
    const LiveSegment& s = view.segments[i];
    if (far[i] || s.live_rows == 0) continue;
    Source source;
    source.segment = s.segment.get();
    source.hidden = s.hidden.get();
    sources.push_back(std::move(source));
  }
  const size_t first_memtable = sources.size();
  const auto add_memtable = [&](const Stage& stage) {
    Source source;
    source.memtable = &stage.rows;
    source.snapshot = stage.rows.snapshot();
    if (source.snapshot > 0) sources.push_back(std::move(source));
  };
  for (const auto& stage : view.frozen) add_memtable(*stage);
  add_memtable(*view.active);
  const bool has_memtable = sources.size() > first_memtable;

  // Segments never return rows replaced within other segments, so only
  // memtables can invalidate a hit.
  const auto replaced = [&](size_t from, const RowHit& hit,
                            std::string_view id) {
    if (!has_memtable) return false;
    const RowStamp stamp = sources[from].StampOfHit(hit);
    const uint64_t hash = Hash64(id);
    for (size_t i = first_memtable; i < sources.size(); ++i) {
      if (i == from) continue;
      const uint32_t entry =
          sources[i].memtable->Find(id, hash, sources[i].snapshot);
      if (entry == ConcurrentMemtable::kNone) continue;
      const RowStamp other = StampOf(sources[i].memtable->row(entry));
      if (i < from ? !NewerThan(stamp, other) : NewerThan(other, stamp)) {
        return true;
      }
    }
    if (from < first_memtable) return false;
    const Located sealed = FindInSegments(view, id, hash);
    return sealed.found() && !NewerThan(stamp, sealed.stamp);
  };

  const auto fetch = [&](Source& s) {
    const auto want = static_cast<uint32_t>(s.want);
    s.hits = s.memtable != nullptr
                 ? s.memtable->Search(query, want, request.tags, s.snapshot)
                 : s.segment->SearchRows(query, want, request.ef_search,
                                         request.tags, s.hidden);
  };

  // Extra hits stand in for ones replaced in a memtable, and keep the HNSW
  // beam from getting too narrow for a large top_k.
  for (Source& s : sources) {
    s.want = std::min(uint64_t{request.top_k} * 2 + 16, kMaxHits);
  }
  unsigned helpers = 0;
#if defined(ASTER_PROFILE_SERVER) && !defined(ASTER_BAREMETAL)
  // Use idle cores to search segments side by side, but leave a loaded server
  // to its queries.
  size_t large = 0;
  for (const Source& s : sources) {
    if (s.row_count() >= 4096) ++large;
  }
  const unsigned running = std::max(1u, active_searches_.load());
  const unsigned share = ThreadPool::HardwareThreads() / running;
  if (large > 1 && share > 1) {
    helpers = static_cast<unsigned>(std::min<size_t>(large, share)) - 1;
  }
#endif
  if (helpers > 0) {
    ThreadPool::Shared().ParallelFor(
        sources.size(), 1,
        [&](size_t begin, size_t end) {
          for (size_t i = begin; i < end; ++i) fetch(sources[i]);
        },
        helpers);
  } else {
    for (Source& s : sources) fetch(s);
  }

  std::vector<SearchHit> results;
  while (results.size() < request.top_k) {
    size_t best = sources.size();
    bool refetched = false;
    for (size_t i = 0; i < sources.size(); ++i) {
      Source& s = sources[i];
      if (s.RanDry()) {
        // Replaced rows used up the list, and what follows it is unknown. Ask
        // for more and merge again from the start.
        s.want = std::min(s.want * 4, kMaxHits);
        fetch(s);
        refetched = true;
      }
      if (s.next >= s.hits.size()) continue;
      if (best == sources.size() ||
          s.hits[s.next].score > sources[best].hits[sources[best].next].score) {
        best = i;
      }
    }
    if (refetched) {
      results.clear();
      for (Source& s : sources) s.next = 0;
      continue;
    }
    if (best == sources.size()) break;
    const RowHit hit = sources[best].hits[sources[best].next++];
    const std::string_view id = sources[best].IdOf(hit);
    if (!replaced(best, hit, id)) results.push_back({RowId(id), hit.score});
  }
  return results;
}

size_t Db::Impl::segment_count() const { return CurrentView()->segments.size(); }

size_t Db::Impl::memtable_rows() const {
  const auto view = CurrentView();
  size_t rows = view->active->rows.row_count();
  for (const auto& stage : view->frozen) rows += stage->rows.row_count();
  return rows;
}

size_t Db::Impl::approximate_row_count() const {
  const auto view = CurrentView();
  size_t rows = view->active->rows.row_count();
  for (const auto& stage : view->frozen) rows += stage->rows.row_count();
  for (const LiveSegment& s : view->segments) rows += s.segment->row_count();
  return rows;
}

size_t Db::Impl::approximate_write_memory_bytes() const {
  const auto view = CurrentView();
  size_t bytes = view->active->rows.approximate_bytes();
  for (const auto& stage : view->frozen) {
    bytes += stage->rows.approximate_bytes();
  }
  return bytes;
}

std::vector<std::shared_ptr<const Segment>> Db::Impl::segments() const {
  const auto view = CurrentView();  // must outlive the loop
  std::vector<std::shared_ptr<const Segment>> out;
  out.reserve(view->segments.size());
  for (const LiveSegment& s : view->segments) out.push_back(s.segment);
  return out;
}

}  // namespace aster
