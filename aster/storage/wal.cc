// Appending keeps one invariant: the file consists of intact records up to
// size_. Whatever fails to get there is cut off again. Replay needs no other
// metadata.

#include "aster/storage/wal.h"

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>

#include "aster/storage/atomic_file.h"

namespace aster {

namespace {

constexpr uint32_t kRecordMagic = 0x41535452;  // "ASTR"
constexpr size_t kRecordHeaderBytes = 12;
constexpr uint32_t kMaxWalRecordBytes = 64u << 20;  // 64 MiB

uint64_t NowMs() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
          .count());
}

}  // namespace

std::string& WalBatch::BeginRecord() {
  record_start_ = bytes_.size();
  bytes_.append(kRecordHeaderBytes, '\0');  // filled in by FinishRecord()
  return bytes_;
}

Status WalBatch::FinishRecord() {
  const size_t length = bytes_.size() - record_start_ - kRecordHeaderBytes;
  if (length > kMaxWalRecordBytes) {
    bytes_.resize(record_start_);
    return Status::InvalidArgument("wal record too large");
  }
  char* header = bytes_.data() + record_start_;
  const uint32_t crc = Crc32(header + kRecordHeaderBytes, length);
  const uint32_t length32 = static_cast<uint32_t>(length);
  std::memcpy(header, &kRecordMagic, 4);
  std::memcpy(header + 4, &crc, 4);
  std::memcpy(header + 8, &length32, 4);
  return Status::Ok();
}

WalWriter::~WalWriter() { Close(); }

void WalWriter::Close() {
  if (fd_ < 0) return;
  if (policy_ == SyncPolicy::kEveryMs && has_unsynced_data()) ::fsync(fd_);
  ::close(fd_);
  fd_ = -1;
}

WalWriter::WalWriter(WalWriter&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)),
      policy_(other.policy_),
      deferred_sync_(other.deferred_sync_),
      broken_(other.broken_),
      size_(other.size_),
      last_sync_ms_(other.last_sync_ms_),
      unsynced_(other.unsynced_.load(std::memory_order_relaxed)) {}

WalWriter& WalWriter::operator=(WalWriter&& other) noexcept {
  if (this != &other) {
    Close();
    fd_ = std::exchange(other.fd_, -1);
    policy_ = other.policy_;
    deferred_sync_ = other.deferred_sync_;
    broken_ = other.broken_;
    size_ = other.size_;
    last_sync_ms_ = other.last_sync_ms_;
    unsynced_.store(other.unsynced_.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
  }
  return *this;
}

Result<WalWriter> WalWriter::Open(const std::string& path, SyncPolicy policy) {
  const int fd =
      ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd < 0) return Status::IoError("open failed: " + path);
  const off_t size = ::lseek(fd, 0, SEEK_END);
  if (size < 0) {
    ::close(fd);
    return Status::IoError("wal seek failed: " + path);
  }
  WalWriter writer(fd, policy, static_cast<uint64_t>(size));
  writer.last_sync_ms_ = NowMs();
  return writer;
}

Status WalWriter::Sync() {
  if (fd_ < 0) return Status::IoError("wal closed");
  // Clear first: data appended while fsync runs needs another one.
  unsynced_.store(false, std::memory_order_release);
  if (::fsync(fd_) != 0) {
    unsynced_.store(true, std::memory_order_release);
    return Status::IoError("wal fsync failed");
  }
  return Status::Ok();
}

Status WalWriter::Truncate() {
  if (fd_ < 0) return Status::IoError("wal closed");
  if (::ftruncate(fd_, 0) != 0) return Status::IoError("wal truncate failed");
  size_ = 0;
  broken_ = false;
  last_sync_ms_ = NowMs();
  return Sync();
}

Status WalWriter::Append(const std::string& payload) {
  WalBatch batch;
  batch.BeginRecord().append(payload);
  if (auto st = batch.FinishRecord(); !st.ok()) return st;
  const WalBatch* const batches[] = {&batch};
  return Append(batches);
}

Status WalWriter::Append(std::span<const WalBatch* const> batches) {
  if (fd_ < 0 || broken_) return Status::IoError("wal is not writable");

  Status st = Status::Ok();
  uint64_t appended = 0;
  for (const WalBatch* batch : batches) {
    const std::string_view bytes = batch->bytes();
    if (st.ok() && !WriteFully(fd_, bytes.data(), bytes.size())) {
      st = Status::IoError("wal append failed");
    }
    appended += bytes.size();
  }
  if (appended == 0) return st;
  if (st.ok() && policy_ != SyncPolicy::kNever) {
    // Set after the write: a Sync() that runs right now has either seen the
    // data or leaves the flag set for another one.
    unsynced_.store(true, std::memory_order_release);
    if (policy_ == SyncPolicy::kAlways) {
      st = Sync();
    } else if (!deferred_sync_ && NowMs() - last_sync_ms_ >= kGroupCommitMs) {
      st = Sync();
      last_sync_ms_ = NowMs();
    }
  }
  if (!st.ok()) {
    // The caller reports these records as failed, so they must not come back
    // on replay, and a torn one would hide everything written after it.
    if (::ftruncate(fd_, static_cast<off_t>(size_)) != 0) broken_ = true;
    return st;
  }
  size_ += appended;
  return Status::Ok();
}

Status TruncateWalFile(const std::string& path, uint64_t size) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) return Status::IoError("open failed: " + path);
  const int rc = ::ftruncate(fd, static_cast<off_t>(size));
  if (rc == 0) ::fsync(fd);
  ::close(fd);
  if (rc != 0) return Status::IoError("truncate failed: " + path);
  return Status::Ok();
}

Result<uint64_t> ReplayWal(const std::string& path,
                           const std::function<Status(std::string_view)>& fn) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return Status::IoError("open failed: " + path);

  // Bytes read from the file; those from `off` on are not parsed yet and begin
  // at file offset `intact`.
  std::string buffer;
  uint64_t intact = 0;
  size_t off = 0;
  bool eof = false;
  Status st = Status::Ok();
  // Makes `need` bytes available at buffer[off]; false at the end of the file.
  // May move the buffer and change `off`.
  const auto fill = [&](size_t need) {
    if (buffer.size() - off >= need) return true;
    buffer.erase(0, off);
    off = 0;
    constexpr size_t kReadBytes = size_t{1} << 20;
    while (!eof && buffer.size() < need) {
      const size_t have = buffer.size();
      buffer.resize(have + std::max(kReadBytes, need - have));
      ssize_t n;
      do {
        n = ::read(fd, buffer.data() + have, buffer.size() - have);
      } while (n < 0 && errno == EINTR);
      buffer.resize(have + (n > 0 ? static_cast<size_t>(n) : 0));
      if (n < 0) st = Status::IoError("read failed: " + path);
      if (n <= 0) eof = true;
    }
    return buffer.size() >= need;
  };

  while (st.ok() && fill(kRecordHeaderBytes)) {
    uint32_t magic, crc, length;
    std::memcpy(&magic, buffer.data() + off, 4);
    std::memcpy(&crc, buffer.data() + off + 4, 4);
    std::memcpy(&length, buffer.data() + off + 8, 4);
    if (magic != kRecordMagic) break;               // corrupt header
    if (length > kMaxWalRecordBytes) break;         // hostile / corrupt
    if (!fill(kRecordHeaderBytes + length)) break;  // torn record
    const char* payload = buffer.data() + off + kRecordHeaderBytes;
    if (Crc32(payload, length) != crc) break;  // corrupt payload
    st = fn(std::string_view(payload, length));
    if (!st.ok()) break;
    off += kRecordHeaderBytes + length;
    intact += kRecordHeaderBytes + length;
  }
  ::close(fd);
  if (!st.ok()) return st;
  return intact;
}

Result<std::vector<std::string>> ReplayWal(const std::string& path) {
  std::vector<std::string> records;
  auto replayed = ReplayWal(path, [&](std::string_view payload) {
    records.emplace_back(payload);
    return Status::Ok();
  });
  if (!replayed.ok()) return replayed.status();
  return records;
}

}  // namespace aster
