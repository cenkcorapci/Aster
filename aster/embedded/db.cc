// A search asks the memtable and every segment for candidates, then looks each
// one up again, as a source may hold a version that another has replaced.

#include "aster/embedded/db.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>

#include "aster/index/tags.h"
#include "aster/query/topk.h"
#include "aster/vector/distance.h"

namespace aster {
namespace embedded {
namespace {

bool HasAllTags(const Row& row, const std::set<std::string>& wanted) {
  return std::includes(row.tags.begin(), row.tags.end(), wanted.begin(),
                       wanted.end());
}

// Exact top_k over the live rows of the memtable, best first.
std::vector<SearchHit> MemtableTopK(const Memtable& memtable, Metric metric,
                                    VectorView query, uint32_t top_k,
                                    const std::set<std::string>& tags) {
  if (top_k == 0 || query.empty() || memtable.empty()) return {};

  float qnorm = 0.0f;
  if (metric == Metric::kCosine) {
    for (float x : query) qnorm += x * x;
    qnorm = std::sqrt(qnorm);
  }

  using Node = std::pair<float, const Row*>;
  auto worse = [](const Node& a, const Node& b) { return a.first > b.first; };
  std::priority_queue<Node, std::vector<Node>, decltype(worse)> heap(worse);

  memtable.ForEach([&](const Row& row) {
    if (row.tombstone || row.vector.empty()) return;
    if (!tags.empty() && !HasAllTags(row, tags)) return;
    float score;
    if (metric == Metric::kCosine) {
      float n2 = 0.0f;
      for (float x : row.vector) n2 += x * x;
      score = CosineSimilarityPreNorm(query, qnorm, row.vector, std::sqrt(n2));
    } else {
      score = Score(metric, query, row.vector);
    }
    if (heap.size() < top_k) {
      heap.emplace(score, &row);
    } else if (score > heap.top().first) {
      heap.pop();
      heap.emplace(score, &row);
    }
  });

  std::vector<SearchHit> hits(heap.size());
  for (size_t i = hits.size(); i > 0; --i) {
    const auto [score, row] = heap.top();
    heap.pop();
    hits[i - 1] = {row->id, score};
  }
  return hits;
}

// Share of rows that have all of `tags`. Counts replaced versions and, in
// segments, tombstones, so it is an estimate.
double EstimateFilterSelectivity(
    const Memtable& memtable,
    const std::vector<std::shared_ptr<const Segment>>& segments,
    const std::set<std::string>& tags) {
  if (tags.empty()) return 1.0;
  uint64_t match = 0;
  uint64_t total = 0;
  for (const auto& segment : segments) {
    total += segment->row_count();
    match += segment->tag_index().MatchCount(tags);
  }
  memtable.ForEach([&](const Row& row) {
    if (row.tombstone) return;
    ++total;
    if (HasAllTags(row, tags)) ++match;
  });
  if (total == 0) return 1.0;
  return static_cast<double>(match) / static_cast<double>(total);
}

}  // namespace

Db::Db(Options options) : options_(std::move(options)) {}

Status Db::Upsert(Row row) {
  if (options_.dimension == 0) {
    return Status::InvalidArgument("dimension must be > 0");
  }
  if (!row.tombstone && row.vector.size() != options_.dimension) {
    return Status::InvalidArgument("vector dimension mismatch");
  }
  if (!row.fields.empty() || row.expires_at != 0) {
    return Status::InvalidArgument("columns and expiry are not supported");
  }
  if (!HasStorableNames(row)) {
    return Status::InvalidArgument("id or tag too long");
  }
  memtable_.Apply(std::move(row));
  if (memtable_.row_count() >= options_.memtable_flush_rows) {
    return Flush();
  }
  return Status::Ok();
}

Status Db::Delete(const RowId& id, Timestamp timestamp) {
  Row row;
  row.id = id;
  row.timestamp = timestamp;
  row.tombstone = true;
  return Upsert(std::move(row));
}

Row Db::Reconcile(const RowId& id) const {
  bool found = false;
  Row newest;
  if (auto m = memtable_.Get(id)) {
    newest = *m;
    found = true;
  }
  for (const auto& segment : segments_) {
    if (auto row = segment->Get(id)) {
      if (!found || NewerThan(*row, newest)) {
        newest = *row;
        found = true;
      }
    }
  }
  if (!found) {
    Row missing;
    missing.id = id;
    missing.tombstone = true;
    return missing;
  }
  return newest;
}

std::optional<Row> Db::Get(const RowId& id) const {
  Row row = Reconcile(id);
  if (row.tombstone) return std::nullopt;
  return row;
}

std::vector<SearchHit> Db::Search(const SearchRequest& request) const {
  const double sigma =
      EstimateFilterSelectivity(memtable_, segments_, request.tags);
  uint32_t fetch_k =
      request.tags.empty()
          ? BaseFetchK(request.top_k)
          : AdaptiveFetchK(request.top_k, request.ef_search, sigma);
  size_t rows = memtable_.row_count();
  for (const auto& segment : segments_) rows += segment->row_count();
  for (;;) {
    std::vector<std::vector<SearchHit>> candidates;
    candidates.reserve(1 + segments_.size());
    candidates.push_back(MemtableTopK(memtable_, options_.metric,
                                      request.vector, fetch_k, request.tags));
    for (const auto& segment : segments_) {
      candidates.push_back(segment->Search(request.vector, fetch_k,
                                           request.ef_search, request.tags));
    }
    // A hit may be an old version, whose score says nothing about the row: look
    // up the newest version of all of them and score that.
    std::vector<SearchHit> results;
    for (const SearchHit& hit : MergeTopK(candidates, UINT32_MAX)) {
      const Row row = Reconcile(hit.id);
      if (row.tombstone || row.vector.empty()) continue;
      if (!request.tags.empty() && !HasAllTags(row, request.tags)) continue;
      results.push_back(
          {hit.id, Score(options_.metric, request.vector, row.vector)});
    }
    std::sort(results.begin(), results.end(),
              [](const SearchHit& a, const SearchHit& b) {
                return a.score > b.score;
              });
    // Old versions may have filled the candidates of a source. A row that it
    // left out is at most as good as its last candidate, so the result stands
    // if it is as good. Otherwise ask for more.
    float left_out = -std::numeric_limits<float>::infinity();
    for (const auto& hits : candidates) {
      if (hits.size() >= fetch_k) {
        left_out = std::max(left_out, hits.back().score);
      }
    }
    const bool enough =
        results.size() >= request.top_k &&
        (request.top_k == 0 || results[request.top_k - 1].score >= left_out);
    if (results.size() > request.top_k) results.resize(request.top_k);
    if (enough || fetch_k >= rows || std::isinf(left_out)) return results;
    fetch_k = fetch_k > UINT32_MAX / 2 ? UINT32_MAX : fetch_k * 2;
  }
}

Status Db::Flush() {
  if (memtable_.empty()) return Status::Ok();
  const uint64_t id = next_segment_id_++;
  auto rows = std::make_shared<std::vector<Row>>(memtable_.Take());
  auto segment = Segment::Build(id, options_.metric, std::move(rows));
  if (segment == nullptr) return Status::Internal("flush failed");
  segments_.push_back(std::move(segment));
  return MaybeCompact();
}

Status Db::MaybeCompact() {
  if (options_.max_segments_before_compact == 0) return Status::Ok();
  if (segments_.size() < options_.max_segments_before_compact) {
    return Status::Ok();
  }
  return Compact();
}

Status Db::Compact() {
  if (segments_.size() < 2) return Status::Ok();
  const uint64_t id = next_segment_id_++;
  auto compacted = CompactSegments(id, options_.metric, segments_,
                                   /*drop_tombstones=*/memtable_.empty());
  if (compacted == nullptr) return Status::Internal("compaction failed");
  segments_.clear();
  segments_.push_back(std::move(compacted));
  return Status::Ok();
}

}  // namespace embedded
}  // namespace aster
