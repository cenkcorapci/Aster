#pragma once

#include <string>
#include <string_view>

#include "aster/core/status.h"

namespace aster {

// Writes `<path>.tmp` and renames it to `path` on Commit(), so a reader or a
// crash sees either the previous file or the complete new one. Destroying an
// uncommitted file removes the temporary.
class AtomicFile {
 public:
  static Result<AtomicFile> Create(const std::string& path);
  ~AtomicFile();

  AtomicFile(AtomicFile&& other) noexcept;
  AtomicFile& operator=(AtomicFile&&) = delete;
  AtomicFile(const AtomicFile&) = delete;
  AtomicFile& operator=(const AtomicFile&) = delete;

  // Buffered. Errors are sticky and reported again by Commit().
  Status Append(std::string_view data);

  // With `sync`, the contents and the new directory entry are on stable
  // storage when this returns.
  Status Commit(bool sync);

 private:
  AtomicFile(std::string path, int fd);
  Status FlushBuffer();

  std::string path_;
  int fd_ = -1;
  std::string buffer_;
  Status status_ = Status::Ok();
};

// Writes `data` to `path` in one go.
Status WriteFileAtomic(const std::string& path, std::string_view data,
                       bool sync);

// Makes renames and deletions in the directory containing `path` durable.
Status SyncParentDirectory(const std::string& path);

// write(2) until everything is written, retrying on EINTR.
bool WriteFully(int fd, const void* data, size_t size);

}  // namespace aster
