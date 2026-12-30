// Write path of aster::Db: WAL, active memtable, rotation, quotas.
//
// A write is checked and encoded without a lock, appended to the log and then
// applied to the active memtable under write_mu_. That order means that
// whatever a reader can see is in the log. Under SyncPolicy::kAlways, writes
// that wait at the same time are committed together with one fsync. See
// docs/consistency.md, "Why a crash loses nothing".

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <utility>

#include "aster/core/hash.h"
#include "aster/core/memory.h"
#include "aster/core/resources.h"
#include "aster/db/db_impl.h"
#include "aster/db/row_codec.h"
#include "aster/storage/atomic_file.h"

namespace aster {
namespace {

// Memtables waiting for the flush thread before writers have to wait too.
constexpr size_t kMaxFrozen = 2;
// A memtable becomes one SSTable, which cannot exceed 4 GiB.
constexpr size_t kMaxMemtableBytes = size_t{3} << 30;
// Stop adding writes to a commit group beyond this many WAL bytes.
constexpr size_t kMaxGroupBytes = size_t{4} << 20;
// Larger batches are committed in parts, or one could outgrow a memtable.
constexpr size_t kMaxCommitBytes = size_t{64} << 20;

int64_t NowTicks() {
  return std::chrono::steady_clock::now().time_since_epoch().count();
}

}  // namespace

// A write waiting to be committed. `log` is encoded before any lock is taken.
struct Db::Impl::PendingWrite {
  explicit PendingWrite(std::span<Row> rows) : rows(rows) {}

  Status Encode() {
    for (const Row& row : rows) {
      EncodeRow(row, &log.BeginRecord());
      if (auto st = log.FinishRecord(); !st.ok()) return st;
    }
    return Status::Ok();
  }

  std::span<Row> rows;
  WalBatch log;
  Status status;
  // Grouped commits only, guarded by queue_mu_.
  bool done = false;
  bool lead = false;
  std::condition_variable cv;
};

bool Db::Impl::AdoptDimension(size_t size) {
  if (schema_.none()) return size == 0;
  // In memory, rows may have vectors of several sizes. Segment files cannot.
  if (!durable()) return true;
  uint32_t expected =
      schema_.LayoutFor(schema_.fields()[0].dimension).dimension();
  // No dimension was configured: the first vector decides, and of several at
  // once exactly one. A failed exchange loads the winner into `expected`.
  if (expected == 0 && adopted_dimension_.compare_exchange_strong(
                           expected, static_cast<uint32_t>(size))) {
    return size > 0;
  }
  return size == expected;
}

Status Db::Impl::Write(std::span<Row> rows, bool limited) {
  if (!setup_.ok()) return setup_;
  for (Row& row : rows) {
    if (row.tombstone) {  // has nothing else
      row.fields.clear();
      row.expires_at = 0;
    } else {
      if (auto st = schema_.Check(row.vector); !st.ok()) return st;
      if (!AdoptDimension(row.vector.size())) {
        return Status::InvalidArgument("vector dimension mismatch");
      }
      if (auto st = columns_.Check(row.fields); !st.ok()) return st;
    }
    if (!HasStorableNames(row)) {
      return Status::InvalidArgument("id or tag too long");
    }
  }
  if (rows.empty()) return Status::Ok();
  // Texts are cut into words here, before any lock is taken.
  if (columns_.has_searchable()) {
    for (Row& row : rows) {
      row.terms = row.tombstone ? std::string() : search_terms_->Of(row.fields);
    }
  }

  // With limits each row is admitted on its own, as the one before may have
  // used up what was left.
  if (limited && limits_writes_.load(std::memory_order_acquire)) {
    for (Row& row : rows) {
      PendingWrite write({&row, 1});
      if (durable()) {
        if (auto st = write.Encode(); !st.ok()) return st;
      }
      if (auto st = WriteWithLimits(write); !st.ok()) return st;
    }
    return Status::Ok();
  }

  while (!rows.empty()) {
    size_t count = 0;
    for (size_t bytes = 0; count < rows.size() && bytes < kMaxCommitBytes;) {
      bytes += EstimateRowBytes(rows[count++]);
    }
    PendingWrite write(rows.first(count));
    rows = rows.subspan(count);
    if (durable()) {
      if (auto st = write.Encode(); !st.ok()) return st;
    }
    if (durable() && options_.wal_sync == SyncPolicy::kAlways) {
      CommitGrouped(write);
    } else {
      PendingWrite* const group[] = {&write};
      Commit(group);
    }
    if (!write.status.ok()) return write.status;
  }
  return Status::Ok();
}

// The first writer to arrive leads: it commits what is queued, its own write
// included, wakes the others, and passes the lead to whoever is first in the
// queue by then. While it waits for the fsync, the next group gathers.
void Db::Impl::CommitGrouped(PendingWrite& write) {
  std::vector<PendingWrite*> group;
  {
    std::unique_lock lock(queue_mu_);
    write_queue_.push_back(&write);
    if (has_leader_) {
      write.cv.wait(lock, [&] { return write.done || write.lead; });
      if (write.done) return;
    }
    has_leader_ = true;
    // The leader is at the front of the queue.
    size_t bytes = 0;
    size_t count = 0;
    while (count < write_queue_.size() && bytes <= kMaxGroupBytes) {
      bytes += write_queue_[count++]->log.bytes().size();
    }
    group.assign(write_queue_.begin(), write_queue_.begin() + count);
    write_queue_.erase(write_queue_.begin(), write_queue_.begin() + count);
  }
  Commit(group);
  std::lock_guard lock(queue_mu_);
  for (PendingWrite* member : group) {
    if (member == &write) continue;
    member->done = true;
    // Under the lock: the member may be gone right after it is released.
    member->cv.notify_one();
  }
  if (write_queue_.empty()) {
    has_leader_ = false;
  } else {
    write_queue_.front()->lead = true;
    write_queue_.front()->cv.notify_one();
  }
}

void Db::Impl::Commit(std::span<PendingWrite* const> group) {
  std::unique_lock lock(write_mu_);
  Status st = WaitForRoomLocked(lock);
  if (st.ok()) st = AppendLocked(group);
  for (PendingWrite* write : group) {
    write->status = st;
    if (st.ok()) ApplyLocked(*write);
  }
  // These rows were not counted: quotas did not apply to them, or were
  // switched on after they were let through.
  live_rows_.reset();
  RotateIfFullLocked();
}

Status Db::Impl::AppendLocked(std::span<PendingWrite* const> group) {
  // In memory only.
  if (!wal_.has_value()) return Status::Ok();
  if (wal_sync_failed_.load(std::memory_order_acquire)) {
    // Go on with a new log, and flush the rows that the old one may lack.
    // When no more memtables may be frozen, writes fail until one is
    // flushed.
    Status st = Status::IoError("wal fsync failed");
    if (active_->rows.empty()) {
      st = RotateWalLocked();
    } else if (CurrentView()->frozen.size() < kMaxFrozen) {
      st = RotateLocked();
    }
    RequestFlush();
    if (!st.ok()) return st;
  }
  std::vector<const WalBatch*> batches;
  batches.reserve(group.size());
  for (const PendingWrite* write : group) batches.push_back(&write->log);
  if (auto st = wal_->Append(batches); !st.ok()) return st;
  if (options_.wal_sync == SyncPolicy::kEveryMs) {
    // Pairs with the fence in SyncLoop(): either this load sees the thread
    // idle, or the thread sees the unsynced data.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (wal_sync_idle_.load(std::memory_order_relaxed)) {
      // Taking the lock once makes sure that the thread is waiting, and
      // not between its check and its wait, where it would miss the
      // signal.
      {
        std::lock_guard sync_lock(wal_sync_mu_);
      }
      wal_sync_cv_.notify_one();
    }
  }
  return Status::Ok();
}

void Db::Impl::ApplyLocked(PendingWrite& write) {
  if (active_->first_write.load(std::memory_order_relaxed) == 0) {
    active_->first_write.store(NowTicks(), std::memory_order_relaxed);
  }
  const bool was_large = active_->rows.snapshot() >= kIdleFlushRows;
  for (Row& row : write.rows) active_->rows.Apply(std::move(row));
  ++writes_;
  // The flush thread sleeps until there is something to watch.
  if (!was_large && active_->rows.snapshot() >= kIdleFlushRows &&
      flushes_when_idle()) {
    RequestFlush();
  }
}

size_t Db::Impl::memtable_limit() const {
  size_t bytes = std::min(options_.memtable_flush_bytes, kMaxMemtableBytes);
  // One is filled while up to kMaxFrozen are written out. In a small container
  // they must leave room for the rest.
  if (const uint64_t memory = UsableMemory(); durable() && memory > 0) {
    bytes = static_cast<size_t>(std::min<uint64_t>(bytes, memory / 16));
  }
  return bytes;
}

void Db::Impl::RotateIfFullLocked() {
  if (active_->rows.empty() ||
      active_->rows.approximate_bytes() < memtable_limit()) {
    return;
  }
  // On failure the memtable stays active and the next write reports it.
  if (CurrentView()->frozen.size() < kMaxFrozen) (void)RotateLocked();
  RequestFlush();
}

Status Db::Impl::WaitForRoomLocked(std::unique_lock<std::mutex>& write_lock) {
  while (!active_->rows.empty() &&
         active_->rows.approximate_bytes() >= memtable_limit()) {
    if (CurrentView()->frozen.size() < kMaxFrozen) return RotateLocked();
    // Wait for the outcome of a new attempt, not for that of an earlier one.
    flush_error_ = Status::Ok();
    RequestFlush();
    room_cv_.wait(write_lock, [&] {
      return !flush_error_.ok() || CurrentView()->frozen.size() < kMaxFrozen;
    });
    if (!flush_error_.ok()) return flush_error_;
  }
  return Status::Ok();
}

Status Db::Impl::RotateLocked() {
  if (active_->rows.empty()) return Status::Ok();
  if (wal_.has_value()) {
    if (auto st = RotateWalLocked(); !st.ok()) return st;
  }
  auto fresh = std::make_shared<Stage>(schema_);
  active_ = fresh;
  UpdateView([&](View& view) {
    view.frozen.push_back(std::move(view.active));
    view.active = std::move(fresh);
  });
  return Status::Ok();
}

Status Db::Impl::RotateWalLocked() {
  // Nobody syncs the old log once it is replaced, and the writes in it were
  // promised an fsync.
  if (options_.wal_sync == SyncPolicy::kEveryMs) {
    if (auto st = wal_->Sync(); !st.ok()) return st;
  }
  // Recovery replays WAL.<n> by ascending number and WAL last, which is the
  // order of the writes.
  const std::string sealed =
      WalPath() + "." + std::to_string(wal_sequence_ + 1);
  if (std::rename(WalPath().c_str(), sealed.c_str()) != 0) {
    return Status::IoError("wal rename failed: " + sealed);
  }
  auto next = WalWriter::Open(WalPath(), options_.wal_sync);
  Status st = next.ok() ? Status::Ok() : next.status();
  // Without its directory entry the new log would vanish in a power failure,
  // and acknowledged writes with it.
  if (st.ok() && sync_files()) st = SyncParentDirectory(WalPath());
  if (!st.ok()) {
    std::remove(WalPath().c_str());
    std::rename(sealed.c_str(), WalPath().c_str());
    return st;
  }
  if (options_.wal_sync == SyncPolicy::kEveryMs) {
    next.value().DeferPeriodicSync();
  }
  // SyncLoop() uses wal_ under this lock alone.
  {
    std::lock_guard sync_lock(wal_sync_mu_);
    wal_ = std::move(next).value();
    wal_sync_failed_.store(false, std::memory_order_release);
  }
  ++wal_sequence_;
  active_->wal_files.push_back(sealed);
  return Status::Ok();
}

// Sleeps while nothing is unsynced, so that an idle Db causes no wake-ups.
// Writers signal it only when it says that it is idle, which saves them the
// lock under load.
void Db::Impl::SyncLoop() {
  std::unique_lock lock(wal_sync_mu_);
  while (!stop_sync_) {
    wal_sync_idle_.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    wal_sync_cv_.wait(lock,
                      [&] { return stop_sync_ || wal_->has_unsynced_data(); });
    wal_sync_idle_.store(false, std::memory_order_relaxed);
    // Let more writes gather, but no longer than the promised bound.
    wal_sync_cv_.wait_for(lock,
                          std::chrono::milliseconds(WalWriter::kGroupCommitMs),
                          [&] { return stop_sync_; });
    if (wal_->has_unsynced_data() && !wal_->Sync().ok()) {
      wal_sync_failed_.store(true, std::memory_order_release);
    }
  }
}

// Admits the row, or flushes to free memory and tries again. The flush happens
// without write_mu_, as flush_mu_ comes before it in the lock order, so
// everything has to be checked anew afterwards.
Status Db::Impl::WriteWithLimits(PendingWrite& write) {
  const Row& row = write.rows[0];
  const size_t bytes = EstimateRowBytes(row);
  for (;;) {
    {
      std::unique_lock lock(write_mu_);
      if (auto st = WaitForRoomLocked(lock); !st.ok()) return st;
      int live_change = 0;
      if (auto st = CheckQuotaLocked(row, &live_change); !st.ok()) return st;
      const size_t budget = limits_.memory_budget_bytes;
      if (budget > 0 && bytes > budget) {
        return Status::ResourceExhausted("memory budget exceeded");
      }
      if (budget == 0 || approximate_write_memory_bytes() + bytes <= budget) {
        PendingWrite* const group[] = {&write};
        if (auto st = AppendLocked(group); !st.ok()) return st;
        ApplyLocked(write);
        if (live_rows_.has_value()) *live_rows_ += live_change;
        RotateIfFullLocked();
        return Status::Ok();
      }
    }
    // Write the memtables out to make room.
    {
      std::lock_guard flush_lock(flush_mu_);
      if (auto st = RotateAndFlush(); !st.ok()) return st;
    }
    CompactLater();
  }
}

Status Db::Impl::CheckQuotaLocked(const Row& row, int* live_change) {
  if (limits_.max_vectors == 0 && limits_.storage_quota_bytes == 0) {
    return Status::Ok();
  }
  if (!live_rows_.has_value()) live_rows_ = CountLiveRowsLocked();
  Status st = CheckCountLocked(row, live_change);
  if (!st.ok() && std::chrono::steady_clock::now() >= recount_after_) {
    // Rows that have expired since the last count make room.
    live_rows_ = CountLiveRowsLocked();
    st = CheckCountLocked(row, live_change);
  }
  return st;
}

Status Db::Impl::CheckCountLocked(const Row& row, int* live_change) const {
  Reading reading = Read();     // owns `existing`
  reading.now = live_rows_at_;  // to agree with the count
  const Located existing = FindNewest(reading, row.id);
  const bool was_live = existing.live();
  const bool wins =
      !existing.found() || NewerThan(StampOf(row), existing.stamp);
  const bool is_live = wins ? !row.tombstone : was_live;
  *live_change = int{is_live} - int{was_live};

  // Only a row that adds to the live set needs quota.
  if (row.tombstone || was_live) return Status::Ok();
  if (limits_.max_vectors > 0 && *live_rows_ >= limits_.max_vectors) {
    return Status::ResourceExhausted("max vectors exceeded");
  }
  if (limits_.storage_quota_bytes > 0) {
    // An estimate: all rows are taken to have vectors of this size, as
    // float32.
    const uint64_t vector_bytes = uint64_t{row.vector.size()} * sizeof(float);
    const uint64_t used = uint64_t{*live_rows_} * vector_bytes + column_bytes();
    if (used + vector_bytes + row.fields.size() > limits_.storage_quota_bytes) {
      return Status::ResourceExhausted("storage quota exceeded");
    }
  }
  return Status::Ok();
}

size_t Db::Impl::CountLiveRowsLocked() {
  const auto start = std::chrono::steady_clock::now();
  const Reading reading = Read();
  live_rows_at_ = reading.now;
  const View& view = *reading.view;
  size_t live = 0;
  for (const LiveSegment& s : view.segments) {
    live += s.live_rows;
    const RowTable& rows = s.segment->rows();
    if (!rows.has_expiry()) continue;
    for (uint32_t i = 0; i < rows.size(); ++i) {
      const Timestamp at = rows.expires_at(i);
      if (at != 0 && at <= reading.now && !rows.tombstone(i) &&
          (s.hidden == nullptr || !s.hidden->Contains(i))) {
        --live;
      }
    }
  }

  // A row in a memtable changes the count if it differs from the segments'.
  std::vector<const Stage*> stages;
  for (const auto& stage : view.frozen) stages.push_back(stage.get());
  stages.push_back(view.active.get());
  for (const Stage* stage : stages) {
    for (uint32_t entry : stage->rows.SortedEntries()) {
      const Row& row = stage->rows.row(entry);
      const Located newest = FindNewest(reading, row.id);
      // Count each row once, where its newest version is.
      if (newest.memtable != &stage->rows || newest.position != entry) continue;
      if (FindInSegments(view, row.id, Hash64(row.id), reading.now).live()) {
        --live;
      }
      if (!row.dead(reading.now)) ++live;
    }
  }
  // At the limit, writers must not spend their time on counting.
  const auto end = std::chrono::steady_clock::now();
  recount_after_ = end + std::max<std::chrono::steady_clock::duration>(
                             std::chrono::seconds(1), 20 * (end - start));
  return live;
}

ResourceLimits Db::Impl::resource_limits() const {
  std::lock_guard lock(write_mu_);
  return limits_;
}

Status Db::Impl::SetResourceLimits(const ResourceLimits& limits) {
  {
    std::lock_guard lock(write_mu_);
    limits_ = limits;
    live_rows_.reset();
    limits_writes_.store(limits.memory_budget_bytes > 0 ||
                             limits.max_vectors > 0 ||
                             limits.storage_quota_bytes > 0,
                         std::memory_order_release);
  }
  // Restart the QPS window so a changed cap takes effect cleanly.
  std::lock_guard lock(qps_mu_);
  max_qps_.store(limits.max_qps, std::memory_order_release);
  qps_window_start_ = std::chrono::steady_clock::now();
  qps_window_count_ = 0;
  return Status::Ok();
}

}  // namespace aster
