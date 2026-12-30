// Background work of aster::Db: flush, compaction, index builds, and the
// threads that do them.
//
// All three make something new from immutable data without holding up readers
// or writers, and then swap it into the view. On disk the order is: write the
// files, change the view, publish the manifest, delete what it no longer
// names. See docs/indexing.md §4.3 and §6, and tla/AsterLsmIndex.tla.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <optional>
#include <unordered_map>
#include <utility>

#include "aster/core/disk_reads.h"
#include "aster/core/features.h"
#include "aster/core/hash.h"
#include "aster/core/memory.h"
#include "aster/core/resources.h"
#include "aster/core/thread_pool.h"
#include "aster/db/db_impl.h"
#include "aster/platform/mapped_file.h"
#include "aster/storage/compaction.h"
#include "aster/storage/sstable.h"

#if ASTER_ENABLE_HNSW
#include "aster/index/hnsw_build.h"
#include "aster/index/hnsw_graph.h"
#include "aster/index/ivf.h"
#include "aster/storage/atomic_file.h"
#endif

namespace aster {
namespace {

// About what a row occupies in an SSTable besides its vector.
constexpr uint64_t kRowOverhead = 64;

uint64_t SegmentBytes(const Segment& segment) {
  return segment.VectorBytesUsed() + segment.row_count() * kRowOverhead +
         segment.rows().columns().payload().size();
}

}  // namespace

// ---------------------------------------------------------------------------
// Flush
// ---------------------------------------------------------------------------

Status Db::Impl::Flush() {
  {
    std::lock_guard lock(flush_mu_);
    if (auto st = RotateAndFlush(); !st.ok()) return st;
  }
  // Without anything to merge, do not disturb an idle merge.
  if (!PickCompaction(*CurrentView()).empty()) {
    const auto lock = LockCompaction();
    if (auto st = RunCompactions(); !st.ok()) return st;
  }
  if (idle_merge_pending() || expiry_pending()) RequestCompaction();
  return Status::Ok();
}

Status Db::Impl::RotateAndFlush() {
  {
    std::lock_guard lock(write_mu_);
    if (auto st = RotateLocked(); !st.ok()) return st;
  }
  return FlushFrozen();
}

Status Db::Impl::FlushFrozen() {
  size_t freed = 0;  // by the previous round, whose view is gone by now
  for (;;) {
    NoteFreedMemory(freed);
    const std::shared_ptr<const View> view = CurrentView();
    if (view->frozen.empty()) {
      // The last segments may be in the view but not in the manifest,
      // because writing it failed.
      return manifest_stale_.load() ? PublishManifest() : Status::Ok();
    }
    const Status st = FlushStage(view->frozen.front());
    freed = view->frozen.front()->rows.approximate_bytes();
    {
      std::lock_guard lock(write_mu_);
      // Writers that wait for room fail with this error instead of
      // waiting on.
      flush_error_ = st;
    }
    room_cv_.notify_all();
    if (!st.ok()) return st;
  }
}

Status Db::Impl::FlushStage(const std::shared_ptr<Stage>& stage) {
  const ConcurrentMemtable& memtable = stage->rows;
  const std::vector<uint32_t> entries = memtable.SortedEntries();

  // A segment file needs vectors of one size. In memory they may differ, and
  // then stay on their rows.
  std::optional<uint32_t> seen;
  bool uniform = true;
  for (uint32_t entry : entries) {
    if (memtable.row(entry).tombstone) continue;
    const auto size = static_cast<uint32_t>(memtable.vector(entry).size());
    uniform = uniform && size == seen.value_or(size);
    seen = size;
  }
  const uint32_t dimension = seen.value_or(0);
  // Readers keep using the memtable, so rows are copied out of it.
  RowTableBuilder builder;
  builder.Reserve(entries.size());
  SegmentColumns columns(columns_, static_cast<uint32_t>(entries.size()));
  const Timestamp now = Now();
  for (uint32_t entry : entries) {
    const Row& row = memtable.row(entry);
    // Expired: what remains is a tombstone, which still hides older
    // versions.
    if (!row.tombstone && row.dead(now)) {
      builder.Add(row.id, StampOf(row), true, {});
      columns.Add({}, {}, 0);
      continue;
    }
    builder.Add(row.id, StampOf(row), row.tombstone, row.metadata);
    if (row.tombstone) {
      columns.Add({}, {}, 0);
    } else {
      columns.Add(row.fields, row.terms, row.expires_at);
    }
    for (const std::string& tag : row.tags) builder.AddTag(tag);
    if (!uniform) {
      const VectorView v = memtable.vector(entry);
      builder.SetVector({v.begin(), v.end()});
    }
  }
  builder.SetColumns(std::move(columns).Finish());
  auto rows = std::move(builder).Finish();
  if (!rows.ok()) return rows.status();

  const uint64_t id = next_segment_id_.fetch_add(1);
  Result<std::shared_ptr<const Segment>> made = Status::Internal();
  if (uniform) {
    const VectorLayout layout = schema_.LayoutFor(dimension);
    made = MakeSegment(id, std::move(rows).value(), layout,
                       [&](size_t row, std::string* out) -> Status {
                         const size_t begin = out->size();
                         out->resize(begin + layout.stride());
                         return layout.Encode(
                             memtable.vector(entries[row]),
                             reinterpret_cast<uint8_t*>(out->data()) + begin);
                       });
  } else if (!durable() &&
             schema_.fields()[0].encoding == VectorEncoding::kFloat32) {
    // Vectors of several sizes stay on their rows.
    made = Segment::Build(id, options_.metric, std::move(rows).value());
  } else {
    made = Status::InvalidArgument("inconsistent vector dimension");
  }
  if (!made.ok()) return made.status();

  {
    // One view change removes the memtable and adds the segment, so that no
    // search sees neither or both (tla InstallFlush).
    std::lock_guard lock(install_mu_);
    std::vector<LiveSegment> segments = CurrentView()->segments;
    LiveSegment added;
    added.segment = std::move(made).value();
    added.live_rows = added.segment->live_row_count();
    for (LiveSegment& other : segments) HideReplaced(other, added);
    segments.push_back(std::move(added));
    UpdateView([&](View& view) {
      view.frozen.erase(view.frozen.begin());
      view.segments = std::move(segments);
    });
  }
  // First, so that no graph is built for a segment that is merged at once.
  if (!PickCompaction(*CurrentView()).empty()) RequestCompaction();
  RequestIndexBuild();
  if (!durable()) return Status::Ok();
  DeleteAfterPublish(stage->wal_files);
  return PublishManifest();
}

Result<std::shared_ptr<const Segment>> Db::Impl::MakeSegment(
    uint64_t id, std::shared_ptr<const RowTable> rows,
    const VectorLayout& layout,
    const std::function<Status(size_t, std::string*)>& append_codes) {
  if (durable()) {
    // Written, then reopened through mmap: sealed vectors are not kept on the
    // heap, and whatever cannot be read back is noticed now.
    const std::string name = SegmentName(id);
    SstableWriteOptions write_options;
    write_options.vector_encoding = schema_.fields()[0].encoding;
    write_options.sync = sync_files();
    Status st = WriteSstable(PathTo(name), id, schema_.metrics()[0], *rows,
                             {layout.dimension(), append_codes,
                              layout.named() ? layout : VectorLayout()},
                             write_options);
    if (st.ok()) st = MirrorObject(name);
    if (st.ok()) {
      rows.reset();
      auto loaded = LoadSegment(id, PathTo(name));
      if (loaded.ok()) return loaded;
      st = loaded.status();
    }
    std::remove(PathTo(name).c_str());
    return st;
  }

  if (layout.dimension() == 0 || rows->live_size() == 0) {
    // Nothing but tombstones and rows without a vector.
    return Segment::Build(id, options_.metric, std::move(rows));
  }
  // In memory: pack the vectors of live rows one after the other. slots[row]
  // is where that of a row went.
  std::vector<uint32_t> slots(rows->size(), RowTable::kNoSlot);
  std::vector<uint8_t> payload;
  payload.reserve(layout.stride() * rows->live_size());
  std::string codes;
  uint32_t live = 0;
  for (uint32_t i = 0; i < rows->size(); ++i) {
    if (rows->tombstone(i)) continue;
    codes.clear();
    if (auto st = append_codes(i, &codes); !st.ok()) return st;
    payload.insert(payload.end(), codes.begin(), codes.end());
    slots[i] = live++;
  }
  auto store =
      CompactVectorStore::FromPayload(layout, live, std::move(payload));
  if (!store.ok()) return store.status();
  return Segment::BuildFromPacked(
      id, schema_.metrics(), std::move(rows),
      std::make_shared<const CompactVectorStore>(std::move(store).value()),
      std::make_shared<const std::vector<uint32_t>>(std::move(slots)));
}

void Db::Impl::HideReplaced(LiveSegment& older, LiveSegment& newer) {
  const auto hidden = [](const LiveSegment& s, uint32_t row) {
    return s.hidden != nullptr && s.hidden->Contains(row);
  };
  // Look the rows of the smaller segment up in the larger one.
  const bool probe_newer =
      newer.segment->row_count() <= older.segment->row_count();
  const LiveSegment& probe = probe_newer ? newer : older;
  const LiveSegment& target = probe_newer ? older : newer;
  const RowTable& rows = probe.segment->rows();
  // Collected first and hidden at the end: the masks must not change while
  // they are asked.
  std::vector<uint32_t> lost_older, lost_newer;
  for (uint32_t i = 0; i < rows.size(); ++i) {
    if (hidden(probe, i)) continue;
    const uint32_t j = target.segment->Find(rows.id(i));
    if (j == Segment::kNoRow || hidden(target, j)) continue;
    const uint32_t in_older = probe_newer ? j : i;
    const uint32_t in_newer = probe_newer ? i : j;
    if (NewerThan(newer.segment->rows().stamp(in_newer),
                  older.segment->rows().stamp(in_older))) {
      lost_older.push_back(in_older);
    } else {
      lost_newer.push_back(in_newer);
    }
  }
  const auto hide = [](LiveSegment& s, const std::vector<uint32_t>& lost) {
    if (lost.empty()) return;
    // Searches on earlier views may be reading the current mask.
    auto mask = s.hidden != nullptr
                    ? std::make_shared<RowMask>(*s.hidden)
                    : std::make_shared<RowMask>(s.segment->row_count());
    for (uint32_t row : lost) {
      if (mask->Insert(row) && !s.segment->rows().tombstone(row)) {
        --s.live_rows;
      }
    }
    s.hidden = std::move(mask);
  };
  hide(older, lost_older);
  hide(newer, lost_newer);
}

void Db::Impl::FlushLoop() {
  constexpr uint64_t kDayMs = 24ull * 3600 * 1000;  // keeps the clock in range
  const auto max_age =
      std::chrono::milliseconds(std::min(options_.memtable_flush_ms, kDayMs));
  const auto idle =
      std::chrono::milliseconds(std::min(options_.idle_compaction_ms, kDayMs));
  uint64_t seen = writes_.load();
  auto seen_at = std::chrono::steady_clock::now();
  std::unique_lock lock(background_mu_);
  for (;;) {
    const auto wake = [&] { return stopping_ || flush_requested_; };
    // Without a time limit, and with too few rows for an idle flush, there
    // is nothing to wake up for but a request.
    const bool watch = idle_flush_pending();
    if (watch || max_age.count() > 0) {
      const auto nap = !watch                 ? max_age
                       : max_age.count() == 0 ? idle
                                              : std::min(idle, max_age);
      flush_cv_.wait_for(lock, nap, wake);
    } else {
      flush_cv_.wait(lock, wake);
    }
    const auto now = std::chrono::steady_clock::now();
    if (const uint64_t writes = writes_.load(); writes != seen) {
      seen = writes;
      seen_at = now;
    }
    const bool paused = watch && now - seen_at >= idle;
    const bool stopping = stopping_;
    flush_requested_ = false;
    lock.unlock();

    bool flushed = false;
    {
      std::lock_guard flush_lock(flush_mu_);
      // Again until nothing is due: writes may have filled the next
      // memtable meanwhile.
      for (Status st = Status::Ok(); st.ok();) {
        if (!stopping) {
          std::lock_guard write_lock(write_mu_);
          const auto age =
              std::chrono::steady_clock::now().time_since_epoch() -
              std::chrono::steady_clock::duration(active_->first_write.load());
          if (active_->rows.approximate_bytes() >= memtable_limit() ||
              (paused && active_->rows.snapshot() >= kIdleFlushRows) ||
              (max_age.count() > 0 && age >= max_age)) {
            (void)RotateLocked();  // no-op when empty
          }
        }
        // In-memory data dies with the Db; do not bother writing it out.
        if (CurrentView()->frozen.empty() || (stopping && !durable())) break;
        st = FlushFrozen();
        flushed = flushed || st.ok();
      }
    }
    if (stopping) return;
    if (flushed) CompactLater();
    lock.lock();
  }
}

void Db::Impl::RequestFlush() {
  {
    std::lock_guard lock(background_mu_);
    flush_requested_ = true;
  }
  flush_cv_.notify_one();
}

// ---------------------------------------------------------------------------
// Compaction
// ---------------------------------------------------------------------------

Status Db::Impl::Compact() {
  const auto lock = LockCompaction();
  const std::shared_ptr<const View> view = CurrentView();
  const std::vector<LiveSegment>& segments = view->segments;
  // A single segment is only worth rewriting to purge tombstones and expired
  // rows.
  if (segments.empty() || (segments.size() == 1 &&
                           segments[0].segment->live_row_count() ==
                               segments[0].segment->row_count() &&
                           segments[0].segment->expired_count(Now()) == 0)) {
    return Status::Ok();
  }
  std::vector<size_t> all(segments.size());
  for (size_t i = 0; i < all.size(); ++i) all[i] = i;
  return CompactInputs(*view, all, cancel_builds_,
                       options_.hnsw_compaction_insert_into_largest);
}

std::unique_lock<std::mutex> Db::Impl::LockCompaction() {
  // MergeWhenIdle() clears the flag before it looks at the counter, so one of
  // the two stops it.
  ++compaction_waiters_;
  cancel_idle_merge_ = true;
  std::unique_lock lock(compaction_mu_);
  --compaction_waiters_;
  return lock;
}

Status Db::Impl::RunCompactions() {
  {
    std::lock_guard lock(background_mu_);
    ++compactions_running_;
  }
  struct Finish {
    Impl* impl;
    ~Finish() {
      {
        std::lock_guard lock(impl->background_mu_);
        --impl->compactions_running_;
      }
      // For what was left to a merge that did not happen.
      impl->RequestIndexBuild();
    }
  } finish{this};
  // Cascades: a merged segment may fill the next tier.
  constexpr int kMaxRounds = 64;
  for (int round = 0; round < kMaxRounds; ++round) {
    const std::shared_ptr<const View> view = CurrentView();
    const std::vector<size_t> inputs = PickCompaction(*view);
    if (inputs.empty()) break;
    if (auto st = CompactInputs(*view, inputs, cancel_builds_,
                                options_.hnsw_compaction_insert_into_largest);
        !st.ok())
      return st;
  }
  return Status::Ok();
}

namespace {

// What building a graph takes per vector.
uint64_t GraphBuildBytes(const HnswParams& params) {
  return (HnswLayer0MaxDegree(params) + 5) * sizeof(uint32_t);
}

}  // namespace

uint64_t Db::Impl::max_segment_bytes() const {
  // Leave room below the format limit for ids, metadata and tags, which are
  // only estimated.
  uint64_t limit = kMaxSstableFileBytes / 8 * 7;
  if (options_.max_segment_bytes > 0) {
    limit = std::min(limit, options_.max_segment_bytes);
  }
  // A graph is built in memory, all of it. Two segments take longer to search
  // than one, but a process that runs out of memory answers nobody.
  if (const uint64_t memory = UsableMemory(); memory > 0) {
    uint64_t per_row = 0;
    for (const VectorField& field : schema_.fields()) {
      if (field.index == IndexKind::kHnsw) {
        per_row = std::max(per_row, GraphBuildBytes(field.hnsw));
      }
    }
    const uint64_t row_bytes = schema_.LayoutFor(options_.dimension).stride();
    if (per_row > 0 && row_bytes > 0) {
      limit = std::min(limit, memory / 3 / per_row * row_bytes);
    }
  }
  return limit;
}

std::vector<size_t> Db::Impl::PickCompaction(
    const View& view, const std::vector<uint64_t>& busy) const {
  // Expired rows take up room until a merge drops them.
  if (expiry_pending()) {
    const Timestamp now = Now();
    for (size_t i = 0; i < view.segments.size(); ++i) {
      const Segment& segment = *view.segments[i].segment;
      if (segment.expired_count(now) * 4 >= segment.row_count() &&
          segment.expired_count(now) > 0) {
        return {i};
      }
    }
  }
  // Segments that cannot double any more are left alone: merging them again
  // would only rewrite them.
  std::vector<size_t> eligible;
  std::vector<size_t> sizes;
  for (size_t i = 0; i < view.segments.size(); ++i) {
    const Segment& segment = *view.segments[i].segment;
    if (SegmentBytes(segment) > max_segment_bytes() / 2) continue;
    if (std::find(busy.begin(), busy.end(), segment.id()) != busy.end()) {
      continue;
    }
    eligible.push_back(i);
    sizes.push_back(segment.row_count());
  }
  if (eligible.size() < 2) return {};

  if (options_.compaction_tier_threshold > 0) {
    auto pick =
        SelectSizeTieredCompaction(sizes, options_.compaction_tier_threshold,
                                   options_.compaction_bucket_ratio);
    if (pick.has_value() && pick->input_indices.size() >= 2) {
      std::vector<size_t> inputs;
      size_t rows = 0;
      for (size_t i : pick->input_indices) {
        inputs.push_back(eligible[i]);
        rows += sizes[i];
      }
      // A segment with a graph that is not larger than all of these together
      // joins them. The merge then adds the rows to that graph, instead of
      // building one that the next merge would replace.
      std::vector<size_t> others;
      for (size_t i = 0; i < eligible.size(); ++i) {
        const VectorIndex* index =
            view.segments[eligible[i]].segment->hnsw_index();
        if (index != nullptr && index->graph() != nullptr &&
            std::find(inputs.begin(), inputs.end(), eligible[i]) ==
                inputs.end()) {
          others.push_back(i);
        }
      }
      std::sort(others.begin(), others.end(),
                [&](size_t a, size_t b) { return sizes[a] < sizes[b]; });
      for (size_t i : others) {
        if (sizes[i] > rows) break;
        inputs.push_back(eligible[i]);
        rows += sizes[i];
      }
      std::sort(inputs.begin(), inputs.end());
      return inputs;
    }
  }
  if (options_.max_segments_before_compact > 0 &&
      eligible.size() >= options_.max_segments_before_compact) {
    return eligible;
  }
  return {};
}

std::vector<size_t> Db::Impl::PickIdleMerge(const View& view) const {
  if (!ASTER_ENABLE_HNSW || !options_.background_index_build ||
      options_.idle_compaction_ms == 0 ||
      options_.segment_prune_epsilon > 0.0 ||  // relies on separate segments
      (options_.compaction_tier_threshold == 0 &&
       options_.max_segments_before_compact == 0)) {
    return {};
  }
  std::vector<std::pair<uint64_t, size_t>> by_size;
  for (size_t i = 0; i < view.segments.size(); ++i) {
    const uint64_t bytes = SegmentBytes(*view.segments[i].segment);
    if (bytes <= max_segment_bytes() / 2) by_size.emplace_back(bytes, i);
  }
  std::sort(by_size.begin(), by_size.end());
  // From the smallest up, find the last segment that is not much larger than
  // all smaller ones together, and take it with those.
  const uint64_t ratio = std::max<size_t>(options_.compaction_bucket_ratio, 2);
  uint64_t smaller = 0;
  size_t count = 0;
  for (size_t i = 0; i < by_size.size(); ++i) {
    if (i > 0 && by_size[i].first <= smaller * ratio) count = i + 1;
    smaller += by_size[i].first;
  }
  std::vector<size_t> inputs;
  for (size_t i = 0; i < count; ++i) inputs.push_back(by_size[i].second);
  std::sort(inputs.begin(), inputs.end());
  return inputs;
}

bool Db::Impl::expiry_pending() const {
  const auto view = CurrentView();
  return std::any_of(
      view->segments.begin(), view->segments.end(),
      [](const LiveSegment& s) { return s.segment->rows().has_expiry(); });
}

bool Db::Impl::flushes_when_idle() const {
  return ASTER_ENABLE_HNSW && options_.background_index_build &&
         options_.idle_compaction_ms > 0 &&
         (options_.compaction_tier_threshold > 0 ||
          options_.max_segments_before_compact > 0);
}

bool Db::Impl::idle_flush_pending() const {
  return flushes_when_idle() &&
         CurrentView()->active->rows.snapshot() >= kIdleFlushRows;
}

bool Db::Impl::idle_merge_pending() const {
  return !PickIdleMerge(*CurrentView()).empty();
}

bool Db::Impl::MergeWhenIdle(uint64_t* seen) {
  if (const uint64_t now = writes_.load(); now != *seen) {
    *seen = now;
    return true;
  }
  // One at a time in the process: a server that just started may have work of
  // this kind in every collection.
  static std::mutex one_merge;
  const std::unique_lock turn(one_merge, std::try_to_lock);
  if (!turn.owns_lock()) return true;
  const std::unique_lock lock(compaction_mu_, std::try_to_lock);
  if (!lock.owns_lock()) return true;
  cancel_idle_merge_ = false;
  if (compaction_waiters_ > 0 || cancel_builds_) return true;

  const std::shared_ptr<const View> view = CurrentView();
  const std::vector<size_t> inputs = PickIdleMerge(*view);
  if (inputs.empty()) return false;
  // Searches gain more from missing graphs than from a merge.
  for (size_t i : inputs) {
    if (view->segments[i].segment->index_state() != SegState::kReady) {
      return true;
    }
  }
  const Status st = CompactInputs(*view, inputs, cancel_idle_merge_,
                                  /*extend_graph=*/true);
  // Cancelled merges are tried again. After a real failure, such as a full
  // disk, wait for the next flush.
  return !st.ok() && cancel_idle_merge_;
}

Status Db::Impl::CompactInputs(const View& view,
                               const std::vector<size_t>& inputs,
                               const std::atomic<bool>& cancel,
                               bool extend_graph) {
  SegmentMerge::Inputs segments;
  std::vector<const RowMask*> hidden;
  std::vector<std::string> input_files;
  // Keep the index thread from building graphs for the inputs, until
  // `release` goes out of scope.
  {
    std::lock_guard lock(background_mu_);
    for (size_t i : inputs)
      compacting_.push_back(view.segments[i].segment->id());
  }
  struct Release {
    Impl* impl;
    ~Release() {
      {
        std::lock_guard lock(impl->background_mu_);
        impl->compacting_.clear();
      }
      impl->RequestIndexBuild();
    }
  } release{this};
  for (size_t i : inputs) {
    const LiveSegment& s = view.segments[i];
    segments.push_back(s.segment);
    hidden.push_back(s.hidden.get());
    input_files.push_back(PathTo(SegmentName(s.segment->id())));
    for (const std::string& name : IndexNames(s.segment->id())) {
      input_files.push_back(PathTo(name));
    }
  }

  // Tombstones may only go when every segment takes part (tla
  // StartCompactFull, NoResurrection). Memtables usually hold newer rows only,
  // but one written late may still need the tombstone to stay deleted.
  const bool full = inputs.size() == view.segments.size();
  std::vector<const ConcurrentMemtable*> memtables;
  for (const auto& stage : view.frozen) memtables.push_back(&stage->rows);
  memtables.push_back(&view.active->rows);
  const Timestamp purge_before = options_.purge_tombstones_before
                                     ? options_.purge_tombstones_before()
                                     : std::numeric_limits<Timestamp>::max();
  const SegmentMerge merge(
      std::move(segments), std::move(hidden),
      [&](std::string_view id, const RowStamp& stamp) {
        if (!full) return false;
        if (options_.purge_tombstones_before &&
            stamp.timestamp >= purge_before) {
          return false;
        }
        const uint64_t hash = Hash64(id);
        for (const ConcurrentMemtable* memtable : memtables) {
          const uint32_t entry =
              memtable->Find(id, hash, ConcurrentMemtable::kNone);
          if (entry != ConcurrentMemtable::kNone &&
              !NewerThan(StampOf(memtable->row(entry)), stamp)) {
            return false;
          }
        }
        return true;
      },
      Now());

  // Makes one output segment, with its indexes, from a range of the merged
  // rows.
  const VectorLayout layout = schema_.LayoutFor(merge.dimension());
  std::vector<LiveSegment> outputs;
  const auto add_output = [&](SegmentMerge::Range range) -> Status {
    const uint64_t id = next_segment_id_.fetch_add(1);
    auto rows = merge.Rows(range, /*with_vectors=*/!merge.uniform_dimension(),
                           columns_);
    if (!rows.ok()) return rows.status();
    Result<std::shared_ptr<const Segment>> made = Status::Internal();
    if (merge.uniform_dimension()) {
      made = MakeSegment(id, std::move(rows).value(), layout,
                         [&](size_t row, std::string* out) {
                           return merge.AppendCodes(range.begin + row, layout,
                                                    out);
                         });
    } else if (!durable()) {
      made = Segment::Build(id, options_.metric, std::move(rows).value());
    } else {  // there is no file format for it
      made = Status::Internal("segments have vectors of different sizes");
    }
    if (!made.ok()) return made.status();
    LiveSegment output;
    output.segment = std::move(made).value();
    output.live_rows = output.segment->live_row_count();
    outputs.push_back(output);
#if ASTER_ENABLE_HNSW
    // The inputs stay in service until the output's indexes are ready.
    if (output.segment->packed_vectors() != nullptr &&
        output.segment->TryBeginIndexBuild()) {
      return InstallIndexes(
          *output.segment,
          [&](size_t field, HnswBuilder& builder) {
            return merge.BuildGraph(
                range, *output.segment, builder,
                extend_graph ? options_.hnsw_compaction_staleness_debt_threshold
                             : -1.0,
                field);
          },
          cancel);
    }
#endif
    return Status::Ok();
  };

  // Usually a single range; more when the output would be too large.
  std::vector<SegmentMerge::Range> ranges;
  if (merge.uniform_dimension()) {
    ranges = merge.Split(max_segment_bytes(), layout.stride());
  } else {
    ranges.push_back({0, merge.row_count()});
  }
  for (const SegmentMerge::Range& range : ranges) {
    const Status st = cancel ? Status::Unavailable("compaction cancelled")
                             : add_output(range);
    if (!st.ok()) {
      // Nothing has been published: remove the outputs and leave the
      // inputs.
      if (durable()) {
        for (const LiveSegment& output : outputs) {
          std::remove(PathTo(SegmentName(output.segment->id())).c_str());
          for (const std::string& name : IndexNames(output.segment->id())) {
            std::remove(PathTo(name).c_str());
          }
        }
      }
      return st;
    }
  }

  {
    std::lock_guard lock(install_mu_);
    // Flushes may have appended segments meanwhile; the inputs have not moved.
    const std::vector<LiveSegment> current = CurrentView()->segments;
    std::vector<LiveSegment> next;
    size_t input = 0;
    for (size_t i = 0; i < current.size(); ++i) {
      // The outputs take the place of the first input. `inputs` is
      // ascending.
      if (input < inputs.size() && inputs[input] == i) {
        if (input++ == 0) {
          next.insert(next.end(), outputs.begin(), outputs.end());
        }
        continue;
      }
      next.push_back(current[i]);
    }
    const size_t added = current.size() - view.segments.size();
    for (size_t i = next.size() - added; i < next.size(); ++i) {
      // Start over: what hid a row may be a tombstone that is gone now, and
      // the state must be the one a restart would compute.
      next[i].hidden = nullptr;
      next[i].live_rows = next[i].segment->live_row_count();
      for (size_t older = 0; older < i; ++older) {
        HideReplaced(next[older], next[i]);
      }
    }
    UpdateView([&](View& v) { v.segments = std::move(next); });
  }
  if (!durable()) return Status::Ok();
  DeleteAfterPublish(input_files);
  return PublishManifest();
}

void Db::Impl::CompactLater() {
  RequestCompaction();
  // Far behind: four times as many segments as trigger a merge, and at least
  // 16.
  const size_t trigger = std::max(options_.compaction_tier_threshold,
                                  options_.max_segments_before_compact);
  if (trigger == 0 || segment_count() < 4 * std::max<size_t>(trigger, 4)) {
    return;
  }
  const auto lock = LockCompaction();
  (void)RunCompactions();
}

void Db::Impl::CompactionLoop() {
  ThreadPool::EnterBackground();
  constexpr uint64_t kDayMs = 24ull * 3600 * 1000;  // keeps the clock in range
  const auto idle =
      std::chrono::milliseconds(std::min(options_.idle_compaction_ms, kDayMs));
  uint64_t seen = 0;
  const auto expiry_check = std::chrono::milliseconds(
      std::clamp<uint64_t>(options_.expiry_check_ms, 1, kDayMs));
  bool watch = false;  // something to merge once writes have paused
  std::unique_lock lock(background_mu_);
  for (;;) {
    const auto wake = [&] { return stopping_ || compaction_requested_; };
    // Always wait for a request; with something to merge when idle also
    // until `idle` has passed, else with rows that expire until the next
    // check. `requested` is false only when `idle` has passed.
    bool requested = true;
    if (watch) {
      requested = compaction_cv_.wait_for(lock, idle, wake);
    } else if (expiry_pending()) {
      (void)compaction_cv_.wait_for(lock, expiry_check, wake);
    } else {
      compaction_cv_.wait(lock, wake);
    }
    if (stopping_) return;
    compaction_requested_ = false;
    if (requested) ++compactions_running_;  // without a gap after the request
    lock.unlock();
    if (requested) {
      {
        // A failure leaves the inputs in place; the next flush tries again.
        std::lock_guard compaction_lock(compaction_mu_);
        (void)RunCompactions();
      }
      {
        std::lock_guard count_lock(background_mu_);
        --compactions_running_;
      }
      RequestIndexBuild();
      seen = writes_.load();
      watch = idle_merge_pending();
    } else {
      watch = MergeWhenIdle(&seen);
    }
    lock.lock();
  }
}

void Db::Impl::RequestCompaction() {
  if (options_.compaction_tier_threshold == 0 &&
      options_.max_segments_before_compact == 0) {
    return;
  }
  {
    std::lock_guard lock(background_mu_);
    compaction_requested_ = true;
    StartOnce(compaction_thread_, &Impl::CompactionLoop);
  }
  compaction_cv_.notify_one();
}

// ---------------------------------------------------------------------------
// Index builds
// ---------------------------------------------------------------------------

void Db::Impl::RequestIndexBuild() {
  if (!options_.background_index_build || !ASTER_ENABLE_HNSW) return;
  {
    std::lock_guard lock(background_mu_);
    index_requested_ = true;
    StartOnce(index_thread_, &Impl::IndexLoop);
  }
  index_cv_.notify_one();
}

#if ASTER_ENABLE_HNSW

HnswBuilder Db::Impl::NewBuilder(const VectorField& field,
                                 const std::atomic<bool>& cancel) const {
  unsigned threads = options_.index_build_threads;
#if !defined(ASTER_PROFILE_SERVER)
  if (threads == 0) threads = 1;
#endif
  HnswBuilder builder(field.metric, field.hnsw, options_.hnsw_rng_seed,
                      threads);
  builder.set_cancel(&cancel);
  return builder;
}

Status Db::Impl::StoreIndex(
    const std::string& name,
    const std::function<Status(
        const std::function<Status(std::string_view)>& sink)>& write) const {
  // Not synced: an index lost in a power failure is simply built again.
  auto file = AtomicFile::Create(PathTo(name));
  if (!file.ok()) return file.status();
  if (auto st = write(
          [&](std::string_view piece) { return file.value().Append(piece); });
      !st.ok()) {
    return st;
  }
  if (auto st = file.value().Commit(/*sync=*/false); !st.ok()) return st;
  return MirrorObject(name);
}

Result<std::shared_ptr<const CompactVectorStore>> Db::Impl::CopyForBuild(
    const CompactVectorStore& vectors, Metric metric, uint64_t lists,
    const std::string& name) const {
  const std::shared_ptr<const CompactVectorStore> none;
  const VectorEncoding encoding = vectors.encoding();
  const uint64_t memory = UsableMemory();
  if (!vectors.is_file_backed() || memory == 0 ||
      vectors.BytesUsed() + lists <= memory / 2 ||
      (encoding != VectorEncoding::kFloat32 &&
       encoding != VectorEncoding::kFloat16) ||
      (metric != Metric::kL2 && metric != Metric::kDot &&
       metric != Metric::kCosine)) {
    return none;
  }
  const VectorLayout layout(VectorEncoding::kInt8Sq, vectors.dimension());
  if (layout.stride() * 3 / 2 > vectors.stride()) return none;

  const std::string path = PathTo(name + ".codes");
  auto file = AtomicFile::Create(path);
  if (!file.ok()) return file.status();
  std::vector<float> row(vectors.dimension());
  std::string codes(layout.stride(), '\0');
  PassAhead ahead(vectors.data(), vectors.BytesUsed());
  for (size_t i = 0; i < vectors.size(); ++i) {
    ahead.At(i * vectors.stride());
    if (auto st = vectors.Decode(i, row); !st.ok()) return st;
    if (auto st = layout.Encode(row, reinterpret_cast<uint8_t*>(codes.data()));
        !st.ok()) {
      return st;
    }
    if (auto st = file.value().Append(codes); !st.ok()) return st;
  }
  if (auto st = file.value().Commit(/*sync=*/false); !st.ok()) return st;
  auto mapped = MappedFile::Open(path);
  std::remove(path.c_str());  // the mapping stays
  if (!mapped.ok()) return mapped.status();
  const std::shared_ptr<MappedFile> bytes = std::move(mapped).value();
  // Not AdviseRandom(): Linux does not notice then which pages are in use, and
  // gives up those as readily as any other.
  DropPages(vectors.data(), vectors.BytesUsed());
  auto store = CompactVectorStore::FromMappedPayload(layout, vectors.size(),
                                                     bytes->bytes(), bytes);
  if (!store.ok()) return store.status();
  return std::make_shared<const CompactVectorStore>(std::move(store).value());
}

Result<std::unique_ptr<VectorIndex>> Db::Impl::MakeIndex(
    const Segment& segment, size_t index, const BuildGraph& build_graph,
    const std::atomic<bool>& cancel) const {
  const VectorField& field = schema_.fields()[index];
  if (field.index == IndexKind::kFlat) return std::unique_ptr<VectorIndex>();
  const std::string name = IndexName(segment.id(), index);
  const auto vectors = segment.FieldVectors(index);
  const auto slots = segment.FieldSlots(index);
  std::unique_ptr<VectorIndex> built;

  // Working memory: the lists, and next to codes that cannot be compared as
  // they are, a decoded copy.
  const uint64_t rows_to_index = segment.live_row_count();
  uint64_t bytes = rows_to_index * 16;
  if (field.index == IndexKind::kHnsw) {
    bytes = rows_to_index * GraphBuildBytes(field.hnsw);
    if (field.metric == Metric::kL1 &&
        field.encoding != VectorEncoding::kFloat32) {
      bytes += rows_to_index * field.dimension * sizeof(float);
    }
  }
  const BuildPermit permit(bytes, cancel);
  if (!permit.granted()) return Status::Unavailable("index build cancelled");

  if (field.index == IndexKind::kIvf) {
    if (vectors == nullptr) return built;  // vectors of several sizes
    std::vector<uint32_t> rows, row_slots;
    for (uint32_t row = 0; row < slots->size(); ++row) {
      if ((*slots)[row] >= vectors->size()) continue;
      rows.push_back(row);
      row_slots.push_back((*slots)[row]);
    }
    unsigned threads = options_.index_build_threads;
#if !defined(ASTER_PROFILE_SERVER)
    if (threads == 0) threads = 1;
#endif
    auto lists =
        IvfLists::Build(field.metric, field.ivf, *vectors, rows, row_slots,
                        options_.hnsw_rng_seed, threads, &cancel);
    if (!lists.ok()) return lists.status();
    lists.value().set_segment_id(segment.id());
    if (durable()) {
      if (auto st = StoreIndex(
              name,
              [&](const auto& sink) { return lists.value().Write(sink); });
          !st.ok()) {
        return st;
      }
    } else {
      built = MakeIvfIndex(field.metric, std::move(lists).value(),
                           segment.ShareRows(), vectors, slots);
    }
  } else {
    HnswBuilder builder = NewBuilder(field, cancel);
    std::shared_ptr<const CompactVectorStore> copy;
    std::optional<RepeatedReads> reads;
    if (vectors != nullptr) {
      if (vectors->is_file_backed() &&
          options_.storage_policy.vectors == Residency::kCold) {
        reads.emplace(vectors->data(), vectors->BytesUsed());
      }
      auto made = CopyForBuild(*vectors, field.metric, bytes, name);
      if (!made.ok()) return made.status();
      copy = std::move(made).value();
      builder.set_compared(copy.get());
    }
    auto graph = build_graph(index, builder);
    if (!graph.ok()) return graph.status();
    graph.value().set_segment_id(segment.id());
    if (durable()) {
      Status st = StoreIndex(
          name, [&](const auto& sink) { return graph.value().Write(sink); });
      if (st.ok()) st = PinHnswUpperLayers(name);
      if (!st.ok()) return st;
    } else {
      built = LoadHnswIndexFromGraph(field.metric, std::move(graph).value(),
                                     segment.ShareRows(), vectors, slots);
    }
    // What the build needed for its lists.
    NoteFreedMemory(segment.live_row_count() *
                    (HnswLayer0MaxDegree(field.hnsw) + 1) * sizeof(uint32_t));
  }
  // From here on a durable index is read from its file.
  if (durable()) return LoadIndex(segment, index);
  if (built == nullptr) return Status::Internal("index does not fit rows");
  return built;
}

Status Db::Impl::InstallIndexes(const Segment& segment,
                                const BuildGraph& build_graph,
                                const std::atomic<bool>& cancel) {
  std::vector<std::unique_ptr<VectorIndex>> indexes;
  Status st = Status::Ok();
  for (size_t i = 0; st.ok() && i < segment.field_count(); ++i) {
    auto index = MakeIndex(segment, i, build_graph, cancel);
    if (index.ok()) {
      indexes.push_back(std::move(index).value());
    } else {
      st = index.status();
    }
  }
  // All fields or none: a READY segment has every index, and one name in the
  // manifest stands for all their files.
  if (st.ok()) {
    segment.CompleteIndexBuild(std::move(indexes));
  } else {
    if (durable()) {
      for (const std::string& name : IndexNames(segment.id())) {
        std::remove(PathTo(name).c_str());
      }
    }
    segment.AbortIndexBuild();
  }
  // Sent without background_mu_, so a waiter can miss it;
  // BuildPendingIndexes() waits with a time limit.
  index_done_cv_.notify_all();
  return st;
}

Status Db::Impl::BuildIndex(const std::shared_ptr<const Segment>& segment) {
  const auto build_graph = [&](size_t field,
                               HnswBuilder& builder) -> Result<HnswGraph> {
    std::vector<uint32_t> ordinals;
    if (const auto packed = segment->FieldVectors(field)) {
      const std::vector<uint32_t>& slots = *segment->FieldSlots(field);
      std::vector<uint32_t> node_slots;
      bool identity = true;
      for (uint32_t row = 0; row < slots.size(); ++row) {
        if (slots[row] >= packed->size()) continue;
        identity = identity && slots[row] == ordinals.size();
        ordinals.push_back(row);
        node_slots.push_back(slots[row]);
      }
      // Without slots the builder takes every vector of the store as a node.
      identity = identity && ordinals.size() == packed->size();
      if (identity) FreeStorage(node_slots);
      return builder.Build(*packed, std::move(ordinals), node_slots);
    }
    // Vectors of several sizes are not packed: copy them from the rows.
    std::vector<std::vector<float>> vectors;
    for (uint32_t row = 0; row < segment->row_count(); ++row) {
      const VectorView v = segment->rows().vector(row);
      if (v.empty()) continue;
      vectors.emplace_back(v.begin(), v.end());
      ordinals.push_back(row);
    }
    return builder.Build(vectors, ordinals);
  };
  if (auto st = InstallIndexes(*segment, build_graph, cancel_builds_);
      !st.ok()) {
    return st;
  }
  if (!durable()) return Status::Ok();

  const std::vector<std::shared_ptr<const Segment>> live = segments();
  if (std::find(live.begin(), live.end(), segment) == live.end()) {
    // Compacted away meanwhile, possibly before the files were there to delete.
    for (const std::string& name : IndexNames(segment->id())) {
      std::remove(PathTo(name).c_str());
    }
    return Status::Ok();
  }
  return PublishManifest();
}

std::vector<uint64_t> Db::Impl::SoonMerged() const {
  if (!compaction_requested_ && compactions_running_ == 0) return {};
  const std::shared_ptr<const View> view = CurrentView();
  uint64_t rows = 0;
  std::vector<uint64_t> ids;
  for (size_t i : PickCompaction(*view, compacting_)) {
    ids.push_back(view->segments[i].segment->id());
    rows += view->segments[i].segment->row_count();
  }
  uint64_t before = 0;  // rows of the merge they have to wait for
  for (const LiveSegment& s : view->segments) {
    if (std::find(compacting_.begin(), compacting_.end(), s.segment->id()) !=
        compacting_.end()) {
      before += s.segment->row_count();
    }
  }
  // Searches scan them meanwhile, so that must not take much longer than their
  // graphs would.
  if (before > 2 * rows) return {};
  return ids;
}

void Db::Impl::IndexLoop() {
  ThreadPool::EnterBackground();
  std::unique_lock lock(background_mu_);
  for (;;) {
    index_cv_.wait(lock, [&] { return stopping_ || index_requested_; });
    if (stopping_) return;
    index_requested_ = false;
    std::vector<uint64_t> failed;  // not tried again until the next request
    for (;;) {
      std::shared_ptr<const Segment> next;
      const std::vector<uint64_t> soon = SoonMerged();
      for (const auto& segment : segments()) {
        const auto listed = [&](const std::vector<uint64_t>& ids) {
          return std::find(ids.begin(), ids.end(), segment->id()) != ids.end();
        };
        if (segment->index_state() != SegState::kPending ||
            listed(compacting_) || listed(soon) || listed(failed) ||
            !segment->TryBeginIndexBuild()) {
          continue;
        }
        next = segment;
        break;
      }
      if (next == nullptr) break;
      lock.unlock();
      if (!BuildIndex(next).ok()) failed.push_back(next->id());
      lock.lock();
      if (stopping_) return;
    }
  }
}

// Builds what is PENDING, waits for what others are building, and starts over
// until neither is left. The list of segments may change in between.
Status Db::Impl::BuildPendingIndexes() {
  constexpr int kMaxAttempts = 3;
  std::unordered_map<uint64_t, int> attempts;
  Status error;
  for (;;) {
    std::shared_ptr<const Segment> target;
    bool building = false;
    bool gave_up = false;
    std::vector<uint64_t> merged;
    {
      std::lock_guard lock(background_mu_);
      merged = SoonMerged();
      merged.insert(merged.end(), compacting_.begin(), compacting_.end());
    }
    for (const auto& segment : segments()) {
      const SegState state = segment->index_state();
      if (state == SegState::kReady) continue;
      if (std::find(merged.begin(), merged.end(), segment->id()) !=
          merged.end()) {
        building = true;  // as part of a larger one
      } else if (state == SegState::kPending &&
                 attempts[segment->id()] >= kMaxAttempts) {
        gave_up = true;
      } else if (segment->TryBeginIndexBuild()) {
        target = segment;
        break;
      } else {
        building = true;  // by the index thread
      }
    }
    if (target != nullptr) {
      ++attempts[target->id()];
      if (auto st = BuildIndex(target); !st.ok()) {
        error =
            Status::IoError("index build failed for segment " +
                            std::to_string(target->id()) + ": " + st.message());
      }
    } else if (building) {
      std::unique_lock lock(background_mu_);
      index_done_cv_.wait_for(lock, std::chrono::milliseconds(5));
    } else {
      return gave_up ? error : Status::Ok();
    }
  }
}

#else  // !ASTER_ENABLE_HNSW

void Db::Impl::IndexLoop() {}
Status Db::Impl::BuildIndex(const std::shared_ptr<const Segment>&) {
  return Status::Ok();
}
Status Db::Impl::BuildPendingIndexes() { return Status::Ok(); }

#endif  // ASTER_ENABLE_HNSW

// ---------------------------------------------------------------------------
// Threads
// ---------------------------------------------------------------------------

void Db::Impl::StartOnce(std::thread& thread, void (Impl::*loop)()) {
  if (stopping_ || thread.joinable()) return;
  thread = std::thread([this, loop] { (this->*loop)(); });
}

void Db::Impl::StartThreads() {
  // The flush thread always runs; the others start when there is work for
  // them.
  flush_thread_ = std::thread([this] { FlushLoop(); });
  if (segment_count() > 0) {
    RequestCompaction();
    RequestIndexBuild();
  }
  if (wal_.has_value() && options_.wal_sync == SyncPolicy::kEveryMs) {
    wal_->DeferPeriodicSync();
    sync_thread_ = std::thread([this] { SyncLoop(); });
  }
}

Db::Impl::~Impl() {
  // Long work looks at these flags; what sleeps is woken up by the signals
  // below. The thread that syncs the log ends last.
  cancel_builds_.store(true);
  cancel_idle_merge_.store(true);
  {
    std::lock_guard lock(background_mu_);
    stopping_ = true;
  }
  flush_cv_.notify_all();
  compaction_cv_.notify_all();
  index_cv_.notify_all();
  for (std::thread* thread :
       {&index_thread_, &compaction_thread_, &flush_thread_}) {
    if (thread->joinable()) thread->join();
  }
  {
    std::lock_guard lock(wal_sync_mu_);
    stop_sync_ = true;
  }
  wal_sync_cv_.notify_all();
  if (sync_thread_.joinable()) sync_thread_.join();
}

}  // namespace aster
