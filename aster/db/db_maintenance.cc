// Background work of aster::Db: flush, compaction, HNSW builds.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <unordered_map>
#include <utility>

#include "aster/core/features.h"
#include "aster/core/hash.h"
#include "aster/core/memory.h"
#include "aster/core/thread_pool.h"
#include "aster/db/db_impl.h"
#include "aster/storage/compaction.h"
#include "aster/storage/sstable.h"

#if ASTER_ENABLE_HNSW
#include "aster/index/hnsw_build.h"
#include "aster/index/hnsw_graph.h"
#include "aster/storage/atomic_file.h"
#endif

namespace aster {
namespace {

// About what a row occupies in an SSTable besides its vector.
constexpr uint64_t kRowOverhead = 64;

uint64_t SegmentBytes(const Segment& segment) {
  return segment.VectorBytesUsed() + segment.row_count() * kRowOverhead;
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
  if (idle_merge_pending()) RequestCompaction();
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
      return manifest_stale_.load() ? PublishManifest() : Status::Ok();
    }
    const Status st = FlushStage(view->frozen.front());
    freed = view->frozen.front()->rows.approximate_bytes();
    {
      std::lock_guard lock(write_mu_);
      flush_error_ = st;
    }
    room_cv_.notify_all();
    if (!st.ok()) return st;
  }
}

Status Db::Impl::FlushStage(const std::shared_ptr<Stage>& stage) {
  const ConcurrentMemtable& memtable = stage->rows;
  const std::vector<uint32_t> entries = memtable.SortedEntries();

  uint32_t dimension = 0;
  bool uniform = true;
  for (uint32_t entry : entries) {
    if (memtable.row(entry).tombstone) continue;
    const auto size = static_cast<uint32_t>(memtable.vector(entry).size());
    if (dimension == 0) dimension = size;
    uniform = uniform && size == dimension;
  }
  // Readers keep using the memtable, so rows are copied out of it.
  RowTableBuilder builder;
  builder.Reserve(entries.size());
  for (uint32_t entry : entries) {
    const Row& row = memtable.row(entry);
    builder.Add(row.id, StampOf(row), row.tombstone, row.metadata);
    for (const std::string& tag : row.tags) builder.AddTag(tag);
    if (!uniform) {
      const VectorView v = memtable.vector(entry);
      builder.SetVector({v.begin(), v.end()});
    }
  }
  auto rows = std::move(builder).Finish();
  if (!rows.ok()) return rows.status();

  const uint64_t id = next_segment_id_.fetch_add(1);
  Result<std::shared_ptr<const Segment>> made = Status::Internal();
  if (uniform) {
    const VectorEncoding encoding = options_.vector_encoding;
    made = MakeSegment(
        id, std::move(rows).value(), dimension,
        [&](size_t row, std::string* out) -> Status {
          const size_t begin = out->size();
          const size_t bytes =
              static_cast<size_t>(BytesPerVector(encoding, dimension));
          out->resize(begin + bytes);
          auto encoded = EncodeVector(
              encoding, memtable.vector(entries[row]),
              {reinterpret_cast<uint8_t*>(out->data()) + begin, bytes});
          return encoded.ok() ? Status::Ok() : encoded.status();
        });
  } else if (!durable() &&
             options_.vector_encoding == VectorEncoding::kFloat32) {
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
  RequestIndexBuild();
  if (!durable()) return Status::Ok();
  DeleteAfterPublish(stage->wal_files);
  return PublishManifest();
}

Result<std::shared_ptr<const Segment>> Db::Impl::MakeSegment(
    uint64_t id, std::shared_ptr<const RowTable> rows, uint32_t dimension,
    const std::function<Status(size_t, std::string*)>& append_codes) {
  if (durable()) {
    // Written, then reopened through mmap: sealed vectors are not kept on the
    // heap, and whatever cannot be read back is noticed now.
    const std::string name = SegmentName(id);
    SstableWriteOptions write_options;
    write_options.vector_encoding = options_.vector_encoding;
    write_options.sync = sync_files();
    Status st = WriteSstable(PathTo(name), id, options_.metric, *rows,
                             {dimension, append_codes}, write_options);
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

  if (dimension == 0) {  // nothing but tombstones and rows without a vector
    return Segment::Build(id, options_.metric, std::move(rows));
  }
  std::vector<uint32_t> slots(rows->size(), RowTable::kNoSlot);
  std::vector<uint8_t> payload;
  payload.reserve(static_cast<size_t>(
      PackedPayloadBytes(options_.vector_encoding, dimension, rows->live_size())));
  std::string codes;
  uint32_t live = 0;
  for (uint32_t i = 0; i < rows->size(); ++i) {
    if (rows->tombstone(i)) continue;
    codes.clear();
    if (auto st = append_codes(i, &codes); !st.ok()) return st;
    payload.insert(payload.end(), codes.begin(), codes.end());
    slots[i] = live++;
  }
  auto store = CompactVectorStore::FromPayload(
      options_.vector_encoding, dimension, live, std::move(payload));
  if (!store.ok()) return store.status();
  return Segment::BuildFromPacked(
      id, options_.metric, std::move(rows),
      std::make_shared<const CompactVectorStore>(std::move(store).value()),
      std::make_shared<const std::vector<uint32_t>>(std::move(slots)),
      options_.vector_encoding);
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
  std::unique_lock lock(background_mu_);
  for (;;) {
    const auto wake = [&] { return stopping_ || flush_requested_; };
    if (max_age.count() > 0) {
      flush_cv_.wait_for(lock, max_age, wake);
    } else {
      flush_cv_.wait(lock, wake);
    }
    const bool stopping = stopping_;
    flush_requested_ = false;
    lock.unlock();

    bool flushed = false;
    {
      std::lock_guard flush_lock(flush_mu_);
      for (Status st = Status::Ok(); st.ok();) {
        if (!stopping) {
          std::lock_guard write_lock(write_mu_);
          const auto age = std::chrono::steady_clock::now().time_since_epoch() -
                           std::chrono::steady_clock::duration(
                               active_->first_write.load());
          if (active_->rows.approximate_bytes() >= memtable_limit() ||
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
  // A single segment is only worth rewriting to purge tombstones.
  if (segments.empty() ||
      (segments.size() == 1 && segments[0].segment->live_row_count() ==
                                   segments[0].segment->row_count())) {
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
  // Cascades: a merged segment may fill the next tier.
  constexpr int kMaxRounds = 64;
  for (int round = 0; round < kMaxRounds; ++round) {
    const std::shared_ptr<const View> view = CurrentView();
    const std::vector<size_t> inputs = PickCompaction(*view);
    if (inputs.empty()) break;
    if (auto st = CompactInputs(*view, inputs, cancel_builds_,
                                 options_.hnsw_compaction_insert_into_largest);
        !st.ok()) return st;
  }
  return Status::Ok();
}

uint64_t Db::Impl::max_segment_bytes() const {
  // Leave room below the format limit for ids, metadata and tags, which are
  // only estimated.
  constexpr uint64_t kLimit = kMaxSstableFileBytes / 8 * 7;
  return options_.max_segment_bytes == 0
             ? kLimit
             : std::min(options_.max_segment_bytes, kLimit);
}

std::vector<size_t> Db::Impl::PickCompaction(const View& view) const {
  // Segments that cannot double any more are left alone: merging them again
  // would only rewrite them.
  std::vector<size_t> eligible;
  std::vector<size_t> sizes;
  for (size_t i = 0; i < view.segments.size(); ++i) {
    const Segment& segment = *view.segments[i].segment;
    if (SegmentBytes(segment) > max_segment_bytes() / 2) continue;
    eligible.push_back(i);
    sizes.push_back(segment.row_count());
  }
  if (eligible.size() < 2) return {};

  if (options_.compaction_tier_threshold > 0) {
    auto pick = SelectSizeTieredCompaction(sizes,
                                           options_.compaction_tier_threshold,
                                           options_.compaction_bucket_ratio);
    if (pick.has_value() && pick->input_indices.size() >= 2) {
      std::vector<size_t> inputs;
      for (size_t i : pick->input_indices) inputs.push_back(eligible[i]);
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
  // After a real failure, such as a full disk, wait for the next flush.
  return !st.ok() && cancel_idle_merge_;
}

Status Db::Impl::CompactInputs(const View& view,
                               const std::vector<size_t>& inputs,
                               const std::atomic<bool>& cancel,
                               bool extend_graph) {
  SegmentMerge::Inputs segments;
  std::vector<const RowMask*> hidden;
  std::vector<std::string> input_files;
  {
    std::lock_guard lock(background_mu_);
    for (size_t i : inputs) compacting_.push_back(view.segments[i].segment->id());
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
    input_files.push_back(PathTo(HnswName(s.segment->id())));
  }

  // Tombstones may only go when every segment takes part (tla
  // StartCompactFull, NoResurrection). Memtables usually hold newer rows only,
  // but one written late may still need the tombstone to stay deleted.
  const bool full = inputs.size() == view.segments.size();
  std::vector<const ConcurrentMemtable*> memtables;
  for (const auto& stage : view.frozen) memtables.push_back(&stage->rows);
  memtables.push_back(&view.active->rows);
  const SegmentMerge merge(
      std::move(segments), std::move(hidden),
      [&](std::string_view id, const RowStamp& stamp) {
        if (!full) return false;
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
      });

  std::vector<LiveSegment> outputs;
  const auto add_output = [&](SegmentMerge::Range range) -> Status {
    const uint64_t id = next_segment_id_.fetch_add(1);
    auto rows = merge.Rows(range, /*with_vectors=*/!merge.uniform_dimension());
    if (!rows.ok()) return rows.status();
    Result<std::shared_ptr<const Segment>> made = Status::Internal();
    if (merge.uniform_dimension()) {
      made = MakeSegment(id, std::move(rows).value(), merge.dimension(),
                         [&](size_t row, std::string* out) {
                           return merge.AppendCodes(range.begin + row,
                                                    options_.vector_encoding,
                                                    out);
                         });
    } else {
      made = Segment::Build(id, options_.metric, std::move(rows).value());
    }
    if (!made.ok()) return made.status();
    LiveSegment output;
    output.segment = std::move(made).value();
    output.live_rows = output.segment->live_row_count();
    outputs.push_back(output);
#if ASTER_ENABLE_HNSW
    // The inputs stay in service until the output's graph is ready.
    if (output.segment->packed_vectors() != nullptr &&
        output.segment->TryBeginIndexBuild()) {
      HnswBuilder builder = NewBuilder(cancel);
      return InstallIndex(
          *output.segment,
          merge.BuildGraph(
              range, *output.segment, builder,
              extend_graph
                  ? options_.hnsw_compaction_staleness_debt_threshold
                  : -1.0));
    }
#endif
    return Status::Ok();
  };

  std::vector<SegmentMerge::Range> ranges;
  if (merge.uniform_dimension()) {
    ranges = merge.Split(max_segment_bytes(), options_.vector_encoding);
  } else {
    ranges.push_back({0, merge.row_count()});
  }
  for (const SegmentMerge::Range& range : ranges) {
    const Status st = cancel ? Status::Unavailable("compaction cancelled")
                             : add_output(range);
    if (!st.ok()) {
      if (durable()) {
        for (const LiveSegment& output : outputs) {
          std::remove(PathTo(SegmentName(output.segment->id())).c_str());
          std::remove(PathTo(HnswName(output.segment->id())).c_str());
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
  const size_t trigger = std::max(options_.compaction_tier_threshold,
                                  options_.max_segments_before_compact);
  if (trigger == 0 ||
      segment_count() < 4 * std::max<size_t>(trigger, 4)) {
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
  bool watch = false;  // something to merge once writes have paused
  std::unique_lock lock(background_mu_);
  for (;;) {
    const auto wake = [&] { return stopping_ || compaction_requested_; };
    bool requested = true;
    if (watch) {
      requested = compaction_cv_.wait_for(lock, idle, wake);
    } else {
      compaction_cv_.wait(lock, wake);
    }
    if (stopping_) return;
    compaction_requested_ = false;
    lock.unlock();
    if (requested) {
      {
        // A failure leaves the inputs in place; the next flush tries again.
        std::lock_guard compaction_lock(compaction_mu_);
        (void)RunCompactions();
      }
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

HnswBuilder Db::Impl::NewBuilder(
    const std::atomic<bool>& cancel) const {
  unsigned threads = options_.index_build_threads;
#if !defined(ASTER_PROFILE_SERVER)
  if (threads == 0) threads = 1;
#endif
  HnswBuilder builder(options_.metric, options_.hnsw_params,
                      options_.hnsw_rng_seed, threads);
  builder.set_cancel(&cancel);
  return builder;
}

Status Db::Impl::InstallIndex(const Segment& segment, Result<HnswGraph> graph) {
  Status st = graph.ok() ? Status::Ok() : graph.status();
  const std::string name = HnswName(segment.id());
  if (st.ok()) {
    graph.value().set_segment_id(segment.id());
    if (durable()) {
      // Not synced: a graph lost in a power failure is simply built again.
      auto file = AtomicFile::Create(PathTo(name));
      st = file.ok() ? graph.value().Write([&](std::string_view piece) {
        return file.value().Append(piece);
      })
                     : file.status();
      if (st.ok()) st = file.value().Commit(/*sync=*/false);
      // From here on the graph is read from its file.
      graph = Status::Internal();
      if (st.ok()) {
        graph = LoadGraph(segment.id());
        if (!graph.ok()) st = graph.status();
      }
      if (st.ok()) st = MirrorObject(name);
      if (st.ok()) st = PinHnswUpperLayers(segment.id());
    }
  }
  std::unique_ptr<VectorIndex> index;
  if (st.ok()) {
    index = LoadHnswIndexFromGraph(
        options_.metric, std::move(graph).value(), segment.ShareRows(),
        segment.SharePackedVectors(), segment.ShareLiveSlots());
    // What the build needed for its lists.
    NoteFreedMemory(segment.live_row_count() *
                    (HnswLayer0MaxDegree(options_.hnsw_params) + 1) *
                    sizeof(uint32_t));
    if (index == nullptr) st = Status::Internal("hnsw graph does not fit rows");
  }
  if (st.ok()) {
    segment.CompleteIndexBuild(std::move(index));
  } else {
    if (durable()) std::remove(PathTo(name).c_str());
    segment.AbortIndexBuild();
  }
  index_done_cv_.notify_all();
  return st;
}

Status Db::Impl::BuildIndex(const std::shared_ptr<const Segment>& segment) {
  HnswBuilder builder = NewBuilder(cancel_builds_);
  std::vector<uint32_t> ordinals;
  Result<HnswGraph> graph = Status::Internal();
  if (const CompactVectorStore* packed = segment->packed_vectors()) {
    ordinals.resize(packed->size());
    const std::vector<uint32_t>& slots = *segment->ShareLiveSlots();
    for (uint32_t row = 0; row < slots.size(); ++row) {
      if (slots[row] < ordinals.size()) ordinals[slots[row]] = row;
    }
    graph = builder.Build(*packed, std::move(ordinals));
  } else {
    std::vector<std::vector<float>> vectors;
    for (uint32_t row = 0; row < segment->row_count(); ++row) {
      const VectorView v = segment->rows().vector(row);
      if (v.empty()) continue;
      vectors.emplace_back(v.begin(), v.end());
      ordinals.push_back(row);
    }
    graph = builder.Build(vectors, ordinals);
  }
  if (auto st = InstallIndex(*segment, std::move(graph)); !st.ok()) return st;
  if (!durable()) return Status::Ok();

  const std::vector<std::shared_ptr<const Segment>> live = segments();
  if (std::find(live.begin(), live.end(), segment) == live.end()) {
    // Compacted away meanwhile, possibly before the file was there to delete.
    std::remove(PathTo(HnswName(segment->id())).c_str());
    return Status::Ok();
  }
  return PublishManifest();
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
      for (const auto& segment : segments()) {
        const auto listed = [&](const std::vector<uint64_t>& ids) {
          return std::find(ids.begin(), ids.end(), segment->id()) != ids.end();
        };
        if (segment->index_state() != SegState::kPending ||
            listed(compacting_) || listed(failed) ||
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

Status Db::Impl::BuildPendingIndexes() {
  constexpr int kMaxAttempts = 3;
  std::unordered_map<uint64_t, int> attempts;
  Status error;
  for (;;) {
    std::shared_ptr<const Segment> target;
    bool building = false;
    bool gave_up = false;
    for (const auto& segment : segments()) {
      const SegState state = segment->index_state();
      if (state == SegState::kReady) continue;
      if (state == SegState::kPending &&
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
        error = Status::IoError("index build failed for segment " +
                                std::to_string(target->id()) + ": " +
                                st.message());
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
  flush_thread_ = std::thread([this] { FlushLoop(); });
  if (segment_count() > 0) {
    RequestIndexBuild();
    RequestCompaction();
  }
  if (wal_.has_value() && options_.wal_sync == SyncPolicy::kEveryMs) {
    wal_->DeferPeriodicSync();
    sync_thread_ = std::thread([this] { SyncLoop(); });
  }
}

Db::Impl::~Impl() {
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
