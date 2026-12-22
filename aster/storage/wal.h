#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "aster/core/crc32.h"  // record checksum
#include "aster/core/status.h"
#include "aster/core/types.h"

namespace aster {

// Append-only write-ahead log. A write is acknowledged to the client only
// after its WAL record is durable (policy-dependent, see SyncPolicy).
//
// Record framing (little-endian), per docs/code-structure.md:
//   [u32 magic][u32 crc32][u32 length][payload bytes]
// Replay stops at the first torn or corrupt record, which is the correct
// crash-recovery behavior for an append-only log.

enum class SyncPolicy {
  kAlways,   // fsync before every acknowledgement (one per batch)
  kEveryMs,  // group commit (server default): fsync at most kGroupCommitMs late
  kNever,    // rely on OS flush (embedded profiles)
};

// Records encoded for one append. Reuse it to avoid allocations.
class WalBatch {
 public:
  // Starts a record; append its payload to the returned buffer, then call
  // FinishRecord().
  std::string& BeginRecord();
  Status FinishRecord();

  void Clear() { bytes_.clear(); }
  bool empty() const { return bytes_.empty(); }
  std::string_view bytes() const { return bytes_; }

 private:
  std::string bytes_;
  size_t record_start_ = 0;
};

// Append() and Truncate() need external synchronization. Sync() and the
// const accessors may run concurrently with them.
class WalWriter {
 public:
  static constexpr uint64_t kGroupCommitMs = 5;

  ~WalWriter();

  static Result<WalWriter> Open(const std::string& path,
                                SyncPolicy policy = SyncPolicy::kAlways);

  WalWriter(WalWriter&& other) noexcept;
  WalWriter& operator=(WalWriter&& other) noexcept;
  WalWriter(const WalWriter&) = delete;
  WalWriter& operator=(const WalWriter&) = delete;

  Status Append(const std::string& payload);

  // Appends the records of all batches, in order, with at most one fsync. On
  // failure none of them stays in the log.
  Status Append(std::span<const WalBatch* const> batches);

  // Under kEveryMs, leaves the periodic fsync to a caller that invokes Sync()
  // within kGroupCommitMs while has_unsynced_data() is true.
  void DeferPeriodicSync() { deferred_sync_ = true; }
  bool has_unsynced_data() const {
    return unsynced_.load(std::memory_order_acquire);
  }

  // Makes everything appended so far durable.
  Status Sync();

  // Truncates the WAL file to zero length (call after a successful flush
  // that has persisted all prior records into a segment).
  Status Truncate();

  uint64_t size() const { return size_; }

 private:
  WalWriter(int fd, SyncPolicy policy, uint64_t size)
      : fd_(fd), policy_(policy), size_(size) {}
  void Close();

  int fd_ = -1;
  SyncPolicy policy_;
  bool deferred_sync_ = false;
  // A failed append could not be undone: later records would be unreachable.
  bool broken_ = false;
  uint64_t size_ = 0;
  uint64_t last_sync_ms_ = 0;
  std::atomic<bool> unsynced_{false};
};

// Replays every intact record in order. Corrupt/torn tail records are
// silently dropped (they were never acknowledged).
Result<std::vector<std::string>> ReplayWal(const std::string& path);

// Same, calling `fn` per record (a view valid during the call) and stopping
// at its first error. Returns the length of the intact prefix.
Result<uint64_t> ReplayWal(const std::string& path,
                           const std::function<Status(std::string_view)>& fn);

// Cuts an existing WAL file to `size` bytes.
Status TruncateWalFile(const std::string& path, uint64_t size = 0);

}  // namespace aster
