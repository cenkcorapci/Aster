// Commit() goes: write, fsync, close, rename, fsync of the directory. The data
// has to be on disk before the rename is, or a power failure could leave the
// new name on an incomplete file.

#include "aster/storage/atomic_file.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <utility>

namespace aster {
namespace {

constexpr size_t kBufferBytes = size_t{1} << 20;

std::string TemporaryPath(const std::string& path) { return path + ".tmp"; }

}  // namespace

bool WriteFully(int fd, const void* data, size_t size) {
  const char* p = static_cast<const char*>(data);
  while (size > 0) {
    const ssize_t n = ::write(fd, p, size);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    size -= static_cast<size_t>(n);
  }
  return true;
}

Status SyncParentDirectory(const std::string& path) {
  const size_t slash = path.rfind('/');
  const std::string dir =
      slash == std::string::npos ? "." : path.substr(0, slash + 1);
  const int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return Status::IoError("open directory failed: " + dir);
  const int rc = ::fsync(fd);
  const int err = errno;
  ::close(fd);
  // Some filesystems cannot fsync a directory; there is nothing more to do.
  if (rc != 0 && err != EINVAL && err != ENOTSUP) {
    return Status::IoError("fsync directory failed: " + dir);
  }
  return Status::Ok();
}

AtomicFile::AtomicFile(std::string path, int fd)
    : path_(std::move(path)), fd_(fd) {}

AtomicFile::AtomicFile(AtomicFile&& other) noexcept
    : path_(std::move(other.path_)),
      fd_(std::exchange(other.fd_, -1)),
      buffer_(std::move(other.buffer_)),
      status_(std::move(other.status_)) {}

AtomicFile::~AtomicFile() {
  if (fd_ < 0) return;
  ::close(fd_);
  ::remove(TemporaryPath(path_).c_str());
}

Result<AtomicFile> AtomicFile::Create(const std::string& path, int mode) {
  const std::string tmp = TemporaryPath(path);
  const int fd =
      ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
  if (fd < 0) return Status::IoError("open failed: " + tmp);
  // open() applies the umask. A secret file has to keep the mode it asked for.
  if (mode != 0644 && ::fchmod(fd, static_cast<mode_t>(mode)) != 0) {
    ::close(fd);
    ::remove(tmp.c_str());
    return Status::IoError("chmod failed: " + tmp);
  }
  return AtomicFile(path, fd);
}

Status AtomicFile::FlushBuffer() {
  if (status_.ok() && !WriteFully(fd_, buffer_.data(), buffer_.size())) {
    status_ = Status::IoError("write failed: " + TemporaryPath(path_));
  }
  buffer_.clear();
  return status_;
}

Status AtomicFile::Append(std::string_view data) {
  if (!status_.ok()) return status_;
  if (data.size() >= kBufferBytes) {
    if (auto st = FlushBuffer(); !st.ok()) return st;
    if (!WriteFully(fd_, data.data(), data.size())) {
      status_ = Status::IoError("write failed: " + TemporaryPath(path_));
    }
    return status_;
  }
  buffer_.append(data);
  return buffer_.size() >= kBufferBytes ? FlushBuffer() : status_;
}

Status AtomicFile::Commit(bool sync) {
  const std::string tmp = TemporaryPath(path_);
  Status st = FlushBuffer();
  if (st.ok() && sync && ::fsync(fd_) != 0) {
    st = Status::IoError("fsync failed: " + tmp);
  }
  if (::close(std::exchange(fd_, -1)) != 0 && st.ok()) {
    st = Status::IoError("close failed: " + tmp);
  }
  if (st.ok() && std::rename(tmp.c_str(), path_.c_str()) != 0) {
    st = Status::IoError("rename failed: " + path_);
  }
  if (!st.ok()) {
    ::remove(tmp.c_str());
    return st;
  }
  return sync ? SyncParentDirectory(path_) : st;
}

Status WriteFileAtomic(const std::string& path, std::string_view data,
                       bool sync, int mode) {
  auto file = AtomicFile::Create(path, mode);
  if (!file.ok()) return file.status();
  if (auto st = file.value().Append(data); !st.ok()) return st;
  return file.value().Commit(sync);
}

}  // namespace aster
