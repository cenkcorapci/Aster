// Read path of aster::Db. Everything here works on one immutable View.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <unordered_map>
#include <utility>

#include "aster/core/features.h"
#include "aster/core/hash.h"
#include "aster/core/thread_pool.h"
#include "aster/db/db_impl.h"
#include "aster/index/distance.h"
#include "aster/index/packed_scorer.h"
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

std::vector<Db::RowState> Db::Impl::States(std::span<const RowId> ids) const {
  const std::shared_ptr<const View> view = CurrentView();
  std::vector<RowState> out;
  out.reserve(ids.size());
  for (const RowId& id : ids) {
    const Located row = FindNewest(*view, id);
    out.push_back({row.stamp, row.found(), row.tombstone});
  }
  return out;
}

void Db::Impl::ForEachRow(const RowVisitor& visit) const {
  const std::shared_ptr<const View> view = CurrentView();
  struct Table {
    const ConcurrentMemtable* rows;
    uint32_t snapshot;  // one for all of the scan
  };
  std::vector<Table> tables;  // oldest first
  for (const auto& stage : view->frozen) {
    tables.push_back({&stage->rows, stage->rows.snapshot()});
  }
  tables.push_back({&view->active->rows, view->active->rows.snapshot()});

  // On equal versions the earlier write wins.
  for (const LiveSegment& s : view->segments) {
    const RowTable& rows = s.segment->rows();
    for (uint32_t i = 0; i < rows.size(); ++i) {
      if (s.hidden != nullptr && s.hidden->Contains(i)) continue;
      const std::string_view id = rows.id(i);
      const RowStamp stamp = rows.stamp(i);
      const uint64_t hash = Hash64(id);
      const bool replaced = std::any_of(
          tables.begin(), tables.end(), [&](const Table& table) {
            const uint32_t entry = table.rows->Find(id, hash, table.snapshot);
            return entry != ConcurrentMemtable::kNone &&
                   NewerThan(StampOf(table.rows->row(entry)), stamp);
          });
      if (!replaced) visit(id, stamp, rows.tombstone(i));
    }
  }
  for (size_t t = 0; t < tables.size(); ++t) {
    for (uint32_t entry = 0; entry < tables[t].snapshot; ++entry) {
      const Row& row = tables[t].rows->row(entry);
      const uint64_t hash = Hash64(row.id);
      if (tables[t].rows->Find(row.id, hash, tables[t].snapshot) != entry) {
        continue;
      }
      const RowStamp stamp = StampOf(row);
      const Located sealed = FindInSegments(*view, row.id, hash);
      bool replaced = sealed.found() && !NewerThan(stamp, sealed.stamp);
      for (size_t other = 0; other < tables.size() && !replaced; ++other) {
        if (other == t) continue;
        const uint32_t found =
            tables[other].rows->Find(row.id, hash, tables[other].snapshot);
        if (found == ConcurrentMemtable::kNone) continue;
        const RowStamp theirs = StampOf(tables[other].rows->row(found));
        replaced = other < t ? !NewerThan(stamp, theirs)
                             : NewerThan(theirs, stamp);
      }
      if (!replaced) visit(row.id, stamp, row.tombstone);
    }
  }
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
  if (request.top_k == 0) return std::vector<SearchHit>{};

  struct Running {
    explicit Running(std::atomic<unsigned>& n) : count(n) { ++count; }
    ~Running() { --count; }
    std::atomic<unsigned>& count;
  } running(active_searches_);
  const std::shared_ptr<const View> view = CurrentView();
  auto resolved = ResolveTargets(*view, request);
  if (!resolved.ok()) return resolved.status();
  const std::vector<Target>& targets = resolved.value();
  if (targets.empty()) return std::vector<SearchHit>{};

  const auto want = static_cast<uint32_t>(std::min<uint64_t>(
      uint64_t{request.top_k} + request.offset +
          (request.like.empty() ? 0 : 1) + (request.exclude.empty() ? 0 : 1),
      0x7FFFFFFFu));
  std::vector<SearchHit> hits =
      targets.size() == 1
          ? SearchField(*view, targets[0], want, request)
          : SearchFields(*view, targets, want, request);
  for (const RowId& id : {request.like, request.exclude}) {
    if (id.empty()) continue;
    std::erase_if(hits, [&](const SearchHit& hit) { return hit.id == id; });
  }
  if (request.min_score.has_value()) {
    std::erase_if(hits, [&](const SearchHit& hit) {
      return !(hit.score >= *request.min_score);
    });
  }
  hits.erase(hits.begin(),
             hits.begin() + std::min<size_t>(request.offset, hits.size()));
  if (hits.size() > request.top_k) hits.resize(request.top_k);
  return hits;
}

Result<std::vector<Db::Impl::Target>> Db::Impl::ResolveTargets(
    const View& view, const SearchRequest& request) const {
  if (!setup_.ok()) return setup_;
  const bool like = !request.like.empty();
  if (int{like} + int{!request.vector.empty()} > 1) {
    return Status::InvalidArgument("search by vector or like, not both");
  }
  std::vector<Target> targets;
  if (!schema_.named()) {
    if (!request.fields.empty()) {
      return Status::InvalidArgument("vectors of this collection have no names");
    }
    if (!like && request.vector.empty()) return targets;
    Target target;
    target.vector = request.vector;
    if (like) {
      Located row = FindNewest(view, request.like);
      if (!row.live()) return Status::NotFound("document not found");
      target.vector =
          row.memtable != nullptr
              ? row.memtable->Materialize(row.position).vector
              : row.segment->MaterializeRow(row.position).vector;
    } else if (IsBitMetric(schema_.metrics()[0])) {
      if (auto st = schema_.CheckField(0, target.vector); !st.ok()) return st;
    }
    targets.push_back(std::move(target));
    return targets;
  }

  if (!request.vector.empty()) {
    return Status::InvalidArgument("name the vector to search");
  }
  std::vector<float> joined;
  if (like) {
    const Located row = FindNewest(view, request.like);
    if (!row.live()) return Status::NotFound("document not found");
    joined = row.memtable != nullptr
                 ? row.memtable->Materialize(row.position).vector
                 : row.segment->MaterializeRow(row.position).vector;
  }
  const auto add_part = [&](size_t field, float weight) {
    const VectorView v = schema_.PartOf(joined, field);
    if (!v.empty()) targets.push_back({field, {v.begin(), v.end()}, weight});
  };
  if (like && request.fields.empty()) {
    for (size_t i = 0; i < schema_.fields().size(); ++i) add_part(i, 1.0f);
    return targets;
  }
  if (request.fields.empty()) {
    return Status::InvalidArgument("name the vector to search");
  }
  for (const FieldQuery& query : request.fields) {
    const size_t field = schema_.IndexOf(query.field);
    if (field == VectorSchema::kNone) {
      return Status::InvalidArgument("unknown vector field: " + query.field);
    }
    if (!(query.weight >= 0.0f) || !std::isfinite(query.weight)) {
      return Status::InvalidArgument("weights must not be negative");
    }
    for (const Target& other : targets) {
      if (other.field == field) {
        return Status::InvalidArgument("vector field given twice");
      }
    }
    if (like) {
      if (!query.vector.empty()) {
        return Status::InvalidArgument("search by vector or like, not both");
      }
      add_part(field, query.weight);
      continue;
    }
    if (auto st = schema_.CheckField(field, query.vector); !st.ok()) return st;
    targets.push_back({field, query.vector, query.weight});
  }
  if (targets.empty()) {
    return Status::InvalidArgument("the document has none of these vectors");
  }
  return targets;
}

std::vector<SearchHit> Db::Impl::SearchFields(
    const View& view, const std::vector<Target>& targets, uint32_t top_k,
    const SearchRequest& request) const {
  // Deep enough that a row which is good in every field, but best in none, is
  // among the candidates.
  constexpr uint32_t kMinDepth = 100;
  const uint32_t depth = static_cast<uint32_t>(
      std::min<uint64_t>(std::max<uint64_t>(uint64_t{top_k} * 2, kMinDepth),
                         0x7FFFFFFFu));
  const size_t n = targets.size();
  constexpr float kMissing = std::numeric_limits<float>::quiet_NaN();

  std::unordered_map<RowId, size_t> position;
  std::vector<SearchHit> rows;
  std::vector<float> field_scores;  // n of each row
  for (size_t t = 0; t < n; ++t) {
    if (targets[t].weight == 0.0f && n > 1) continue;
    for (SearchHit& hit : SearchField(view, targets[t], depth, request)) {
      const auto [it, added] = position.try_emplace(hit.id, rows.size());
      if (added) {
        rows.push_back({std::move(hit.id), 0.0f});
      }
    }
  }

  // Score every candidate in every field: they all store their vectors
  // together, so this costs one lookup each.
  std::unordered_map<const Segment*, std::vector<std::unique_ptr<PackedQuery>>>
      prepared;
  field_scores.assign(rows.size() * n, kMissing);
  for (size_t i = 0; i < rows.size(); ++i) {
    const Located row = FindNewest(view, rows[i].id);
    rows[i].stamp = row.stamp;
    for (size_t t = 0; t < n; ++t) {
      const Target& target = targets[t];
      float& score = field_scores[i * n + t];
      if (!row.live()) continue;
      if (row.memtable != nullptr) {
        const VectorView v =
            schema_.PartOf(row.memtable->vector(row.position), target.field);
        if (!v.empty()) {
          score = Score(schema_.metrics()[target.field], target.vector, v);
        }
        continue;
      }
      const auto slots = row.segment->FieldSlots(target.field);
      const auto vectors = row.segment->FieldVectors(target.field);
      const uint32_t slot = (*slots)[row.position];
      if (slot >= vectors->size()) continue;
      auto& queries = prepared[row.segment];
      queries.resize(n);
      if (queries[t] == nullptr) {
        // The segment keeps the vectors, and the view the segment.
        queries[t] = std::make_unique<PackedQuery>(
            schema_.metrics()[target.field], *vectors, target.vector);
      }
      if (queries[t]->ok()) score = queries[t]->Precise(slot);
    }
  }

  double total_weight = 0.0;
  for (const Target& target : targets) total_weight += target.weight;
  std::vector<double> fused(rows.size(), 0.0);
  std::vector<float> scores;
  for (size_t t = 0; t < n; ++t) {
    const double weight = targets[t].weight;
    if (request.fusion == Fusion::kScore) {
      const VectorField& field = schema_.fields()[targets[t].field];
      for (size_t i = 0; i < rows.size(); ++i) {
        const float s = field_scores[i * n + t];
        if (std::isnan(s) || total_weight == 0.0) continue;
        fused[i] += weight / total_weight *
                    NormalizedScore(field.metric, s, field.dimension);
      }
      continue;
    }
    scores.clear();
    for (size_t i = 0; i < rows.size(); ++i) {
      const float s = field_scores[i * n + t];
      if (!std::isnan(s)) scores.push_back(s);
    }
    std::sort(scores.begin(), scores.end(), std::greater<>());
    for (size_t i = 0; i < rows.size(); ++i) {
      const float s = field_scores[i * n + t];
      if (std::isnan(s)) continue;
      // Equal scores share the best rank among them.
      const auto better = std::lower_bound(scores.begin(), scores.end(), s,
                                           std::greater<>()) -
                          scores.begin();
      fused[i] += weight / (61.0 + static_cast<double>(better));
    }
  }
  for (size_t i = 0; i < rows.size(); ++i) {
    rows[i].score = static_cast<float>(fused[i]);
    for (size_t t = 0; t < n; ++t) {
      const float s = field_scores[i * n + t];
      if (std::isnan(s)) continue;
      rows[i].field_scores.push_back(
          {schema_.fields()[targets[t].field].name, s});
    }
  }
  std::sort(rows.begin(), rows.end(),
            [](const SearchHit& a, const SearchHit& b) {
              return a.score != b.score ? a.score > b.score : a.id < b.id;
            });
  if (rows.size() > top_k) rows.resize(top_k);
  return rows;
}

std::vector<bool> Db::Impl::FarSegments(const View& view,
                                        VectorView query) const {
  // SPANN query-aware pruning: a segment is far when
  // dist(q, centroid) > (1 + eps) * min dist(q, centroid).
  const size_t n = view.segments.size();
  std::vector<bool> far(n, false);
  if (!(options_.segment_prune_epsilon > 0.0) || n < 2 ||
      schema_.named() ||
      (options_.metric != Metric::kL2 && options_.metric != Metric::kCosine)) {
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

std::vector<SearchHit> Db::Impl::SearchField(
    const View& view, const Target& target, uint32_t top_k,
    const SearchRequest& request) const {
  const VectorView query = target.vector;
  const VectorField& field = schema_.fields()[target.field];
  uint32_t effort = request.ef_search;
  if (field.index == IndexKind::kIvf) {
    effort = request.probes > 0 ? request.probes
                                : probes_[target.field].load();
  } else if (effort == 0) {
    effort = ef_search_[target.field].load();
  }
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
                 ? s.memtable->Search(query, want, request.tags, s.snapshot,
                                      target.field)
                 : s.segment->SearchRows(query, want, effort, request.tags,
                                         s.hidden, target.field);
  };

  // Extra hits stand in for ones replaced in a memtable, and keep the HNSW
  // beam from getting too narrow for a large top_k.
  for (Source& s : sources) {
    s.want = std::min(uint64_t{top_k} * 2 + 16, kMaxHits);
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
  while (results.size() < top_k) {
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
    if (!replaced(best, hit, id)) {
      results.push_back(
          {RowId(id), hit.score, {}, sources[best].StampOfHit(hit)});
    }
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
