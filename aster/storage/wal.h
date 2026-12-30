#pragma once

// The write-ahead log of a durable Db. aster/db/db_write.cc appends to it and
// syncs it, aster/db/db_files.cc replays it after a restart. Why a crash loses
// no acknowledged write: docs/consistency.md, "Why a crash loses nothing".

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
// Record framing (little-endian; the CRC covers the payload):
//   [u32 magic][u32 crc32][u32 length][payload bytes]
// Replay stops at the first torn or corrupt record, which is the correct
// crash-recovery behavior for an append-only log.

enum class SyncPolicy {
  kAlways,   // fsync before every acknowledgement (one per batch)
  kEveryMs,  // group commit (server default), see DeferPeriodicSync()
  kNever,    // rely on OS flush (embedded profiles)
};

// Records encoded for one append. Reuse it to avoid allocations.
class WalBatch {
 public:
  // Starts a record; append its payload to the returned buffer, then call
  // FinishRecord(). What the buffer already holds must stay as it is.
  std::string& BeginRecord();
  // Fills in the header. A payload above 64 MiB is refused and removed again;
  // earlier records of the batch stay.
  Status FinishRecord();

  void Clear() { bytes_.clear(); }
  bool empty() const { return bytes_.empty(); }
  std::string_view bytes() const { return bytes_; }

 private:
  std::string bytes_;
  size_t record_start_ = 0;
};

// Append() and Truncate() need external synchronization. Sync() and
// has_unsynced_data() may run concurrently with them, size() may not.
class WalWriter {
 public:
  // Longest time that data may stay unsynced under kEveryMs.
  static constexpr uint64_t kGroupCommitMs = 5;

  ~WalWriter();

  // Creates the file or continues at its end. Cut off a torn last record first,
  // or replay will never reach what is written behind it.
  static Result<WalWriter> Open(const std::string& path,
                                SyncPolicy policy = SyncPolicy::kAlways);

  WalWriter(WalWriter&& other) noexcept;
  WalWriter& operator=(WalWriter&& other) noexcept;
  WalWriter(const WalWriter&) = delete;
  WalWriter& operator=(const WalWriter&) = delete;

  // One record; otherwise as below.
  Status Append(const std::string& payload);

  // Appends the records of all batches, in order, with at most one fsync. On
  // failure none of them stays in the log. If they cannot be removed, every
  // later Append() fails until Truncate() succeeds.
  Status Append(std::span<const WalBatch* const> batches);

  // Under kEveryMs, leaves the periodic fsync to a caller that invokes Sync()
  // within kGroupCommitMs while has_unsynced_data() is true. Without this, only
  // Append() syncs, when the last time is long enough ago: what the last calls
  // wrote then waits for the next one or for the destructor.
  void DeferPeriodicSync() { deferred_sync_ = true; }
  bool has_unsynced_data() const {
    return unsynced_.load(std::memory_order_acquire);
  }

  // Makes everything appended so far durable.
  Status Sync();

  // Truncates the WAL file to zero length (call after a successful flush
  // that has persisted all prior records into a segment).
  Status Truncate();

  // Length of the file in bytes, without failed appends.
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

// Replays every intact record in order, up to the first torn or corrupt one.
// The rest is dropped without an error. After a crash that is only what was
// never acknowledged or, unless the policy is kAlways, not synced yet.
Result<std::vector<std::string>> ReplayWal(const std::string& path);

// Same, calling `fn` per record (a view valid during the call) and stopping
// at its first error, which it returns. Otherwise returns the length of the
// intact prefix, for TruncateWalFile().
Result<uint64_t> ReplayWal(const std::string& path,
                           const std::function<Status(std::string_view)>& fn);

// Cuts a WAL file to `size` bytes and syncs it. Creates it if missing.
Status TruncateWalFile(const std::string& path, uint64_t size = 0);

}  // namespace aster
