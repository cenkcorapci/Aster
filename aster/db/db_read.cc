// Read path of aster::Db. Everything here works on one immutable View.
//
// A search asks every memtable and segment for its best rows and merges the
// lists (SearchTarget). A search in several fields or columns does that for
// each, then scores all candidates everywhere and fuses the scores
// (SearchTargets). See docs/indexing.md §4.2, §4.4 and §4.5.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>

#include "aster/core/features.h"
#include "aster/core/hash.h"
#include "aster/core/stop.h"
#include "aster/core/thread_pool.h"
#include "aster/db/db_impl.h"
#include "aster/index/tags.h"
#include "aster/platform/s3_storage.h"
#include "aster/query/fusion.h"
#include "aster/vector/distance.h"
#include "aster/vector/packed_scorer.h"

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

Timestamp Db::Impl::Now() const {
  if (options_.clock) return options_.clock();
  return static_cast<Timestamp>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

Db::Impl::Reading Db::Impl::Read() const {
  Reading reading;
  // The view first, then the memtables: a write acknowledged before this is
  // either in a segment of the view or within the snapshots.
  reading.view = CurrentView();
  for (const auto& stage : reading.view->frozen) {
    reading.memtables.push_back({&stage->rows, stage->rows.snapshot()});
  }
  const ConcurrentMemtable& active = reading.view->active->rows;
  reading.memtables.push_back({&active, active.snapshot()});
  reading.now = Now();
  return reading;
}

Db::Impl::Located Db::Impl::FindInSegments(const View& view,
                                           std::string_view id, uint64_t hash,
                                           Timestamp now) {
  // At most one segment has a visible version, so the first one found is it.
  for (const LiveSegment& s : view.segments) {
    const uint32_t row = s.segment->Find(id, hash);
    if (row == Segment::kNoRow) continue;
    if (s.hidden != nullptr && s.hidden->Contains(row)) continue;
    const RowTable& rows = s.segment->rows();
    const Timestamp expires = rows.expires_at(row);
    return {nullptr, s.segment.get(), row, rows.stamp(row),
            rows.tombstone(row) || (expires != 0 && expires <= now)};
  }
  return {};
}

Db::Impl::Located Db::Impl::FindNewest(const Reading& reading,
                                       std::string_view id) {
  const uint64_t hash = Hash64(id);
  Located newest = FindInSegments(*reading.view, id, hash, reading.now);
  // Oldest memtable first: on equal versions the earlier write wins.
  for (const Reading::Memtable& memtable : reading.memtables) {
    const uint32_t entry = memtable.rows->Find(id, hash, memtable.snapshot);
    if (entry == ConcurrentMemtable::kNone) continue;
    const Row& row = memtable.rows->row(entry);
    if (!newest.found() || NewerThan(StampOf(row), newest.stamp)) {
      newest = {memtable.rows, nullptr, entry, StampOf(row),
                row.dead(reading.now)};
    }
  }
  return newest;
}

Row Db::Impl::GetRaw(const RowId& id) const {
  const Reading reading = Read();
  const Located newest = FindNewest(reading, id);
  if (newest.live()) {
    Row row = newest.memtable != nullptr
                  ? newest.memtable->Materialize(newest.position)
                  : newest.segment->MaterializeRow(newest.position);
    row.terms.clear();
    return row;
  }
  Row dead;
  dead.tombstone = true;
  if (newest.found()) {
    dead.id = id;
    dead.timestamp = newest.stamp.timestamp;
    dead.version = newest.stamp.version;
  }
  return dead;
}

std::vector<Db::RowState> Db::Impl::States(std::span<const RowId> ids) const {
  const Reading reading = Read();
  std::vector<RowState> out;
  out.reserve(ids.size());
  for (const RowId& id : ids) {
    const Located row = FindNewest(reading, id);
    out.push_back({row.stamp, row.found(), row.tombstone});
  }
  return out;
}

void Db::Impl::ForEachRow(const RowVisitor& visit) const {
  const Reading reading = Read();
  const auto& tables = reading.memtables;

  // Segments first. They hide each other's old rows already, so only the
  // memtables can have something newer. On equal versions the earlier write
  // wins.
  for (const LiveSegment& s : reading.view->segments) {
    const RowTable& rows = s.segment->rows();
    for (uint32_t i = 0; i < rows.size(); ++i) {
      if (s.hidden != nullptr && s.hidden->Contains(i)) continue;
      const std::string_view id = rows.id(i);
      const RowStamp stamp = rows.stamp(i);
      const uint64_t hash = Hash64(id);
      const bool replaced = std::any_of(
          tables.begin(), tables.end(), [&](const Reading::Memtable& table) {
            const uint32_t entry = table.rows->Find(id, hash, table.snapshot);
            return entry != ConcurrentMemtable::kNone &&
                   NewerThan(StampOf(table.rows->row(entry)), stamp);
          });
      if (replaced) continue;
      const Timestamp expires = rows.expires_at(i);
      visit(id, stamp,
            rows.tombstone(i) || (expires != 0 && expires <= reading.now));
    }
  }
  // Then each memtable, against the segments and the other memtables. The
  // first check skips entries replaced within the same memtable.
  for (size_t t = 0; t < tables.size(); ++t) {
    for (uint32_t entry = 0; entry < tables[t].snapshot; ++entry) {
      const Row& row = tables[t].rows->row(entry);
      const uint64_t hash = Hash64(row.id);
      if (tables[t].rows->Find(row.id, hash, tables[t].snapshot) != entry) {
        continue;
      }
      const RowStamp stamp = StampOf(row);
      const Located sealed =
          FindInSegments(*reading.view, row.id, hash, reading.now);
      bool replaced = sealed.found() && !NewerThan(stamp, sealed.stamp);
      for (size_t other = 0; other < tables.size() && !replaced; ++other) {
        if (other == t) continue;
        const uint32_t found =
            tables[other].rows->Find(row.id, hash, tables[other].snapshot);
        if (found == ConcurrentMemtable::kNone) continue;
        const RowStamp theirs = StampOf(tables[other].rows->row(found));
        replaced =
            other < t ? !NewerThan(stamp, theirs) : NewerThan(theirs, stamp);
      }
      if (!replaced) visit(row.id, stamp, row.dead(reading.now));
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
  const Reading reading = Read();
  auto resolved = ResolveTargets(reading, request);
  if (!resolved.ok()) return resolved.status();
  const std::vector<Target>& targets = resolved.value();
  if (targets.empty()) return std::vector<SearchHit>{};

  // `like` and `exclude` are removed from the hits below; ask for one more
  // each, so that the result is still full.
  const auto want = static_cast<uint32_t>(std::min<uint64_t>(
      uint64_t{request.top_k} + request.offset +
          (request.like.empty() ? 0 : 1) + (request.exclude.empty() ? 0 : 1),
      0x7FFFFFFFu));
  std::vector<SearchHit> hits =
      targets.size() == 1
          ? SearchTarget(reading, targets[0], want, request, true)
          : SearchTargets(reading, targets, want, request);
  if (request.cancel != nullptr && *request.cancel) {
    return Status::Cancelled("query stopped");
  }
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
  if (auto st = AddColumns(reading, request, &hits); !st.ok()) return st;
  return hits;
}

Result<std::vector<Db::Impl::Target>> Db::Impl::ResolveTargets(
    const Reading& reading, const SearchRequest& request) const {
  if (!setup_.ok()) return setup_;
  const bool like = !request.like.empty();
  if (int{like} + int{!request.vector.empty()} > 1) {
    return Status::InvalidArgument("search by vector or like, not both");
  }
  std::vector<Target> targets;
  // Written this way round, NaN is refused too.
  if (!(request.weight >= 0.0f) || !std::isfinite(request.weight)) {
    return Status::InvalidArgument("weights must not be negative");
  }
  for (const MatchQuery& query : request.match) {
    auto target = ResolveMatch(reading, query, request);
    if (!target.ok()) return target.status();
    for (const Target& other : targets) {
      if (other.match->column == target.value().match->column) {
        return Status::InvalidArgument("column given twice: " + query.column);
      }
    }
    targets.push_back(std::move(target).value());
  }
  if (schema_.none()) {
    if (like || !request.vector.empty() || !request.fields.empty()) {
      return Status::InvalidArgument("this collection has no vectors");
    }
    return targets;
  }
  // A single vector without a name: the one given, or that of the row
  // `like`.
  if (!schema_.named()) {
    if (!request.fields.empty()) {
      return Status::InvalidArgument(
          "vectors of this collection have no names");
    }
    if (!like && request.vector.empty()) return targets;
    Target target;
    target.vector = request.vector;
    target.weight = request.weight;
    if (like) {
      Located row = FindNewest(reading, request.like);
      if (!row.live()) return Status::NotFound("document not found");
      target.vector = row.memtable != nullptr
                          ? row.memtable->Materialize(row.position).vector
                          : row.segment->MaterializeRow(row.position).vector;
    } else if (IsBitMetric(schema_.metrics()[0])) {
      if (auto st = schema_.CheckField(0, target.vector); !st.ok()) return st;
    } else if (const uint32_t size = schema_.fields()[0].dimension;
               size != 0 && target.vector.size() != size) {
      return Status::InvalidArgument("vector dimension mismatch");
    }
    targets.push_back(std::move(target));
    return targets;
  }

  // Named vectors: those of the request, or of the row `like`, of which
  // `fields` may choose some.
  if (!request.vector.empty()) {
    return Status::InvalidArgument("name the vector to search");
  }
  std::vector<float> joined;
  if (like) {
    const Located row = FindNewest(reading, request.like);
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
    for (size_t i = 0; i < schema_.fields().size(); ++i) {
      add_part(i, request.weight);
    }
    return targets;
  }
  if (request.fields.empty()) {
    if (!targets.empty()) return targets;  // of request.match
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
      if (other.match == nullptr && other.field == field) {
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

Result<Db::Impl::Target> Db::Impl::ResolveMatch(
    const Reading& reading, const MatchQuery& query,
    const SearchRequest& request) const {
  if (!(query.weight >= 0.0f) || !std::isfinite(query.weight)) {
    return Status::InvalidArgument("weights must not be negative");
  }
  const size_t column = columns_.IndexOf(query.column);
  if (column == ColumnSchema::kNone) {
    return Status::InvalidArgument("unknown column: " + query.column);
  }
  const ColumnInfo& info = columns_.columns()[column];
  if (!info.searchable()) {
    return Status::InvalidArgument("column is not searchable: " + query.column);
  }
  Target target;
  target.weight = query.weight;
  target.match = std::make_shared<Match>();
  Match& match = *target.match;
  match.column = column;
  match.request.all = query.all;
  if (request.cancel != nullptr) {
    match.request.stopped = [cancel = request.cancel] {
      return cancel->load();
    };
  }
  std::vector<QueryTerm>& terms = match.request.terms;
  match.in_memtables.resize(reading.memtables.size());

  if (info.type == ColumnType::kSparse) {
    if (!query.text.empty() || query.indices.empty()) {
      return Status::InvalidArgument(query.column +
                                     " is searched by a sparse vector");
    }
    // Checks it, and sorts it.
    auto value = SparseValue({query.indices, query.values});
    if (!value.ok()) return value.status();
    auto sparse = SparseOf(value.value());
    if (!sparse.ok()) return sparse.status();
    for (size_t i = 0; i < sparse.value().indices.size(); ++i) {
      terms.push_back({sparse.value().indices[i], sparse.value().values[i]});
    }
  } else {
    if (query.text.empty() || !query.indices.empty()) {
      return Status::InvalidArgument(query.column + " is searched by text");
    }
    for (const TermCount& term :
         search_terms_->analyzer(column)->AnalyzeQuery(query.text)) {
      terms.push_back({term.term, static_cast<float>(term.count)});
    }
  }
  if (terms.empty()) return target;

  // Memtables have no inverted index: go through their rows once, for the
  // statistics that scores need and for the rows that match. Statistics
  // count every entry, also replaced ones, as the indexes of segments do.
  const bool text = info.type != ColumnType::kSparse;
  std::vector<double> rows_with(terms.size());
  double rows = 0;
  double words = 0;
  std::vector<std::vector<uint32_t>> found(reading.memtables.size());
  for (size_t m = 0; m < reading.memtables.size(); ++m) {
    const Reading::Memtable& memtable = reading.memtables[m];
    for (uint32_t entry = 0; entry < memtable.snapshot; ++entry) {
      if (request.cancel != nullptr && entry % 1024 == 0 && *request.cancel) {
        return Status::Cancelled("query stopped");
      }
      const Row& row = memtable.rows->row(entry);
      bool any = false;
      if (text) {
        RowTerms of_row;
        if (!RowTerms::Find(row.terms, column, &of_row)) continue;
        ++rows;
        words += LengthOfCode(LengthCode(of_row.length()));  // as in indexes
        for (size_t t = 0; t < terms.size(); ++t) {
          if (of_row.CountOf(terms[t].key) == 0) continue;
          ++rows_with[t];
          any = true;
        }
      } else {
        any = FindField(row.fields, column).has_value();
      }
      // From here on only rows that may be returned.
      if (!any || row.dead(reading.now)) continue;
      if (!std::includes(row.tags.begin(), row.tags.end(), request.tags.begin(),
                         request.tags.end())) {
        continue;
      }
      if (memtable.rows->Find(row.id, Hash64(row.id), memtable.snapshot) ==
          entry) {
        found[m].push_back(entry);
      }
    }
  }
  if (text) {
    // One set of statistics for all segments and memtables, so that their
    // scores can be compared.
    match.request.bm25.k1 = info.text.k1;
    match.request.bm25.b = info.text.b;
    for (const LiveSegment& s : reading.view->segments) {
      const PostingIndex* index = s.segment->rows().postings(column);
      if (index == nullptr) continue;
      rows += index->rows_with_value();
      words += static_cast<double>(index->total_length());
      for (size_t t = 0; t < terms.size(); ++t) {
        rows_with[t] += index->RowsWith(terms[t].key);
      }
    }
    match.request.bm25.rows = rows;
    match.request.bm25.average_length =
        rows > 0 ? std::max(words / rows, 1.0) : 1.0;
    for (size_t t = 0; t < terms.size(); ++t) {
      terms[t].weight *= Bm25::Idf(rows, rows_with[t]);
    }
  }
  for (size_t m = 0; m < found.size(); ++m) {
    std::vector<RowHit>& hits = match.in_memtables[m];
    for (uint32_t entry : found[m]) {
      const float score =
          MatchScore(match, reading.memtables[m].rows->row(entry));
      if (!std::isnan(score)) hits.push_back({entry, score});
    }
    std::sort(hits.begin(), hits.end(), [](const RowHit& a, const RowHit& b) {
      return a.score != b.score ? a.score > b.score : a.ordinal < b.ordinal;
    });
  }
  return target;
}

float Db::Impl::MatchScore(const Match& match, const Row& row) const {
  constexpr float kNoMatch = std::numeric_limits<float>::quiet_NaN();
  const PostingIndex::Request& request = match.request;
  float score = 0.0f;
  uint32_t matched = 0;
  if (columns_.columns()[match.column].type == ColumnType::kSparse) {
    const auto value = FindField(row.fields, match.column);
    if (!value) return kNoMatch;
    score = SparseScore(request.terms, *value, &matched);
  } else {
    RowTerms words;
    if (!RowTerms::Find(row.terms, match.column, &words)) return kNoMatch;
    // The length as an index has it, so that a score stays when rows move
    // into a segment.
    const float norm =
        request.bm25.Norm(LengthOfCode(LengthCode(words.length())));
    for (const QueryTerm& term : request.terms) {
      const uint32_t count = words.CountOf(term.key);
      if (count == 0) continue;
      ++matched;
      score += request.bm25.Score(term.weight, static_cast<float>(count), norm);
    }
  }
  return matched < (request.all ? request.terms.size() : 1) ? kNoMatch : score;
}

Status Db::Impl::AddColumns(const Reading& reading,
                            const SearchRequest& request,
                            std::vector<SearchHit>* hits) const {
  std::vector<size_t> wanted;
  for (const std::string& name : request.columns) {
    const size_t column = columns_.IndexOf(name);
    if (column == ColumnSchema::kNone) {
      return Status::InvalidArgument("unknown column: " + name);
    }
    wanted.push_back(column);
  }
  if (wanted.empty()) return Status::Ok();
  std::sort(wanted.begin(), wanted.end());
  wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
  // Segment by segment and in the order of the rows, so that no part of a
  // column is unpacked twice. Rows in memtables have a null segment.
  std::vector<std::pair<Located, SearchHit*>> rows;
  rows.reserve(hits->size());
  for (SearchHit& hit : *hits) {
    rows.push_back({FindNewest(reading, hit.id), &hit});
  }
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
    return a.first.segment != b.first.segment
               ? std::less<>()(a.first.segment, b.first.segment)
               : a.first.position < b.first.position;
  });
  const Segment* open = nullptr;
  std::optional<ColumnStore::Reader> reader;
  std::string value;
  uint64_t bytes = 0;
  for (const auto& [row, hit] : rows) {
    if (bytes > request.max_column_bytes) {
      return Status::InvalidArgument(
          "the columns of these documents are too large to read at once: ask "
          "for "
          "fewer candidates, hits or columns");
    }
    if (request.cancel != nullptr && *request.cancel) {
      return Status::Cancelled("query stopped");
    }
    if (row.segment != nullptr && row.segment != open) {
      reader.emplace(row.segment->rows().columns());
      open = row.segment;
    }
    for (size_t column : wanted) {
      if (row.memtable != nullptr) {
        const auto field =
            FindField(row.memtable->row(row.position).fields, column);
        if (field) AppendField(column, *field, &hit->fields);
      } else if (row.segment != nullptr &&
                 reader->Get(column, row.position, &value)) {
        AppendField(column, value, &hit->fields);
      }
    }
    bytes += hit->fields.size();
  }
  return Status::Ok();
}

std::vector<SearchHit> Db::Impl::SearchTargets(
    const Reading& reading, const std::vector<Target>& targets, uint32_t top_k,
    const SearchRequest& request) const {
  // Deep enough that a row which is good in every field, but best in none, is
  // among the candidates.
  constexpr uint32_t kMinDepth = 100;
  const uint32_t depth = static_cast<uint32_t>(std::min<uint64_t>(
      std::max<uint64_t>(uint64_t{top_k} * 2, kMinDepth), 0x7FFFFFFFu));
  const size_t n = targets.size();
  constexpr float kMissing = std::numeric_limits<float>::quiet_NaN();

  // Collect the candidates of all targets, each row once.
  std::unordered_map<RowId, size_t> position;
  std::vector<SearchHit> rows;
  for (const Target& target : targets) {
    if (target.weight == 0.0f) continue;
    for (SearchHit& hit :
         SearchTarget(reading, target, depth, request, false)) {
      const auto [it, added] = position.try_emplace(hit.id, rows.size());
      if (added) rows.push_back({std::move(hit.id), 0.0f});
    }
  }

  // Score every candidate in every field: they all store their vectors
  // together, so this costs one lookup each. `scores` has n values per
  // candidate, NaN where the row has nothing to compare.
  struct InSegment {
    std::vector<std::unique_ptr<PackedQuery>> queries;  // n
    std::vector<std::pair<uint32_t, size_t>> rows;      // position, candidate
  };
  std::unordered_map<const Segment*, InSegment> segments;
  std::vector<float> scores(rows.size() * n, kMissing);
  for (size_t i = 0; i < rows.size(); ++i) {
    const Located row = FindNewest(reading, rows[i].id);
    rows[i].stamp = row.stamp;
    if (!row.live()) continue;
    InSegment* in = nullptr;
    if (row.segment != nullptr) {
      in = &segments[row.segment];
      in->queries.resize(n);
      in->rows.push_back({row.position, i});
    }
    for (size_t t = 0; t < n; ++t) {
      const Target& target = targets[t];
      float& score = scores[i * n + t];
      if (target.match != nullptr) {
        if (row.memtable != nullptr) {
          score = MatchScore(*target.match, row.memtable->row(row.position));
        }
        continue;  // segments: below
      }
      if (row.memtable != nullptr) {
        const VectorView v =
            schema_.PartOf(row.memtable->vector(row.position), target.field);
        if (!v.empty() && v.size() == target.vector.size()) {
          score = Score(schema_.metrics()[target.field], target.vector, v);
        }
        continue;
      }
      if (target.field >= row.segment->field_count()) continue;
      const auto slots = row.segment->FieldSlots(target.field);
      const auto vectors = row.segment->FieldVectors(target.field);
      if (slots == nullptr || vectors == nullptr) {  // of several sizes
        const VectorView v = row.segment->rows().vector(row.position);
        if (v.size() == target.vector.size()) {
          score = Score(schema_.metrics()[target.field], target.vector, v);
        }
        continue;
      }
      const uint32_t slot = (*slots)[row.position];
      // The row does not have this vector.
      if (slot >= vectors->size()) continue;
      if (in->queries[t] == nullptr) {
        // The segment keeps the vectors, and the view the segment.
        in->queries[t] = std::make_unique<PackedQuery>(
            schema_.metrics()[target.field], *vectors, target.vector);
      }
      if (in->queries[t]->ok()) score = in->queries[t]->Precise(slot);
    }
  }
  // Words and sparse vectors of rows in segments: the inverted lists are
  // read once for all candidates, which ScoreRows() takes in ascending
  // order.
  for (auto& [segment, in] : segments) {
    std::sort(in.rows.begin(), in.rows.end());
    std::vector<uint32_t> positions;
    for (const auto& [row, candidate] : in.rows) positions.push_back(row);
    for (size_t t = 0; t < n; ++t) {
      if (targets[t].match == nullptr) continue;
      const PostingIndex* index =
          segment->rows().postings(targets[t].match->column);
      if (index == nullptr) continue;
      const std::vector<float> found =
          index->ScoreRows(targets[t].match->request, positions);
      for (size_t i = 0; i < found.size(); ++i) {
        scores[in.rows[i].second * n + t] = found[i];
      }
    }
  }

  // Hand the scores over by name, and rank.
  std::vector<FusionField> fields;
  for (const Target& target : targets) {
    if (target.match != nullptr) {
      fields.push_back({columns_.columns()[target.match->column].name,
                        target.weight,
                        {},
                        0});
      continue;
    }
    const VectorField& field = schema_.fields()[target.field];
    fields.push_back({schema_.named() ? field.name : "vector", target.weight,
                      field.metric,
                      static_cast<uint32_t>(target.vector.size())});
  }
  for (size_t i = 0; i < rows.size(); ++i) {
    for (size_t t = 0; t < n; ++t) {
      const float s = scores[i * n + t];
      if (!std::isnan(s)) rows[i].field_scores.push_back({fields[t].name, s});
    }
  }
  FuseHits(request.fusion, fields, top_k, &rows);
  return rows;
}

std::vector<bool> Db::Impl::FarSegments(const View& view,
                                        VectorView query) const {
  // SPANN query-aware pruning: a segment is far when
  // dist(q, centroid) > (1 + eps) * min dist(q, centroid).
  const size_t n = view.segments.size();
  std::vector<bool> far(n, false);
  if (!(options_.segment_prune_epsilon > 0.0) || n < 2 || schema_.named() ||
      (options_.metric != Metric::kL2 && options_.metric != Metric::kCosine)) {
    return far;
  }
  // -1 where there is nothing to compare: such a segment is never far.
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
  std::shared_ptr<const RowMask> hidden;
  const std::vector<RowHit>* matches = nullptr;  // of a memtable, best first
  const PostingIndex* index = nullptr;           // of the segment's column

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
  // Whether the row has expired; segments leave out only most of those.
  bool Expired(const RowHit& hit, Timestamp now) const {
    if (memtable != nullptr) return memtable->row(hit.ordinal).dead(now);
    const Timestamp at = segment->rows().expires_at(hit.ordinal);
    return at != 0 && at <= now;
  }
  size_t row_count() const {
    return memtable != nullptr ? snapshot : segment->row_count();
  }
  // Whether all hits are merged and there may be more. A list shorter than
  // asked for is complete.
  bool RanDry() const { return next >= hits.size() && hits.size() >= want; }
};

}  // namespace

std::vector<SearchHit> Db::Impl::SearchTarget(const Reading& reading,
                                              const Target& target,
                                              uint32_t top_k,
                                              const SearchRequest& request,
                                              bool alone) const {
  const View& view = *reading.view;
  const Match* const match = target.match.get();
  if (match != nullptr && match->request.terms.empty()) return {};
  const VectorView query = target.vector;
  const VectorField& field = schema_.fields()[target.field];
  // The request's setting, or else the default of the field.
  uint32_t effort = request.ef_search;
  if (field.index == IndexKind::kIvf) {
    effort = request.probes > 0 ? request.probes : probes_[target.field].load();
  } else if (effort == 0) {
    effort = ef_search_[target.field].load();
  }
  constexpr uint64_t kMaxHits = 0xFFFFFFFEu;

  // Oldest first: on equal versions the lower index wins.
  std::vector<Source> sources;
  sources.reserve(view.segments.size() + view.frozen.size() + 1);
  // Searches by tags are promised to be exact, and centroids say nothing
  // about words.
  const std::vector<bool> far =
      request.tags.empty() && match == nullptr
          ? FarSegments(view, query)
          : std::vector<bool>(view.segments.size(), false);
  for (size_t i = 0; i < view.segments.size(); ++i) {
    const LiveSegment& s = view.segments[i];
    if (far[i] || s.live_rows == 0) continue;
    Source source;
    source.segment = s.segment.get();
    if (match != nullptr) {
      source.index = s.segment->rows().postings(match->column);
      if (source.index == nullptr) continue;
    }
    source.hidden = s.segment->HiddenAt(reading.now, s.hidden);
    sources.push_back(std::move(source));
  }
  const size_t first_memtable = sources.size();
  for (size_t i = 0; i < reading.memtables.size(); ++i) {
    if (reading.memtables[i].snapshot == 0) continue;
    Source source;
    source.memtable = reading.memtables[i].rows;
    source.snapshot = reading.memtables[i].snapshot;
    if (match != nullptr) source.matches = &match->in_memtables[i];
    sources.push_back(std::move(source));
  }
  const bool has_memtable = sources.size() > first_memtable;

  // Segments never return rows replaced within other segments, so only
  // memtables can invalidate a hit.
  const auto replaced = [&](size_t from, const RowHit& hit,
                            std::string_view id) {
    if (sources[from].Expired(hit, reading.now)) return true;
    if (!has_memtable) return false;
    const RowStamp stamp = sources[from].StampOfHit(hit);
    const uint64_t hash = Hash64(id);
    for (size_t i = first_memtable; i < sources.size(); ++i) {
      if (i == from) continue;
      const uint32_t entry =
          sources[i].memtable->Find(id, hash, sources[i].snapshot);
      if (entry == ConcurrentMemtable::kNone) continue;
      const RowStamp other = StampOf(sources[i].memtable->row(entry));
      // The same rule as in FindNewest(): sources are in order of age,
      // and on equal versions the older one wins.
      if (i < from ? !NewerThan(stamp, other) : NewerThan(other, stamp)) {
        return true;
      }
    }
    if (from < first_memtable) return false;
    const Located sealed = FindInSegments(view, id, hash, reading.now);
    return sealed.found() && !NewerThan(stamp, sealed.stamp);
  };

  // What the scans of the sources share. All that a scan keeps counts for the
  // result, so `top_k` rows of any source rule out what is worse in the others.
  // Such a source is never asked twice.
  const bool joint_scans = options_.joint_scans && match == nullptr && alone;
  SharedCut cut;

  // Fills s.hits with the best s.want rows of a source, or with fewer if those
  // are all that can matter.
  const auto fetch = [&](Source& s) {
    const ScopedStop stop(request.cancel);
    const auto want = static_cast<uint32_t>(s.want);
    if (request.cancel != nullptr && *request.cancel) {
      s.hits.clear();
      return;
    }
    if (s.matches != nullptr) {
      s.hits.assign(
          s.matches->begin(),
          s.matches->begin() + static_cast<ptrdiff_t>(
                                   std::min<size_t>(want, s.matches->size())));
      return;
    }
    if (s.index != nullptr) {
      PostingIndex::Request in_segment = match->request;
      in_segment.top_k = want;
      in_segment.hidden = s.hidden.get();
      std::optional<RowMask> allowed;
      if (!request.tags.empty()) {
        allowed.emplace(s.segment->row_count());
        const TagBitmap tagged = s.segment->tag_index().Matching(request.tags);
        for (uint32_t row : tagged.ordinals()) allowed->Insert(row);
        in_segment.allowed = &*allowed;
      }
      s.hits = s.index->Search(in_segment);
      return;
    }
    std::optional<JointScan> joint;
    if (joint_scans) {
      joint.emplace(JointScan{top_k, {}, &cut});
      if (has_memtable || s.segment->rows().has_expiry()) {
        joint->counts =
            [&, from = static_cast<size_t>(&s - sources.data())](uint32_t row) {
              const RowHit hit{row, 0.0f};
              return !replaced(from, hit, s.IdOf(hit));
            };
      }
    }
    const JointScan* const shared = joint.has_value() ? &*joint : nullptr;
    s.hits = s.memtable != nullptr
                 ? s.memtable->Search(query, want, request.tags, s.snapshot,
                                      target.field, shared)
                 : s.segment->SearchRows(query, want, effort, request.tags,
                                         s.hidden.get(), target.field,
                                         request.fast_tags, shared);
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

  // Merge the lists: take the best of their heads until there are enough
  // hits that are not replaced.
  std::vector<SearchHit> results;
  while (results.size() < top_k) {
    size_t best = sources.size();
    bool refetched = false;
    for (size_t i = 0; i < sources.size(); ++i) {
      Source& s = sources[i];
      if (s.RanDry()) {
        // Replaced or expired rows used up the list, and what follows it is
        // unknown. Ask for more and merge again from the start.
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

size_t Db::Impl::segment_count() const {
  return CurrentView()->segments.size();
}

size_t Db::Impl::column_bytes() const {
  const auto view = CurrentView();  // must outlive the loop
  size_t bytes = 0;
  for (const auto& entry : view->segments) {
    bytes += entry.segment->rows().columns().payload().size();
  }
  return bytes;
}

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
