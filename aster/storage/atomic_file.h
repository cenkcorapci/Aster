#pragma once

// Files that appear complete or not at all. Used for SSTables, manifests, index
// files and the catalogs of the server and the cluster. The order of steps that
// crash safety needs is in docs/sstable-format.md section 10.

#include <string>
#include <string_view>

#include "aster/core/status.h"

namespace aster {

// Writes `<path>.tmp` and renames it to `path` on Commit(), so a reader or a
// crash of the process sees either the previous file or the complete new one.
// For a power failure to do the same, commit with `sync`. Destroying an
// uncommitted file removes the temporary. One writer per path at a time, as
// they would share the temporary.
class AtomicFile {
 public:
  static Result<AtomicFile> Create(const std::string& path, int mode = 0644);
  ~AtomicFile();

  AtomicFile(AtomicFile&& other) noexcept;
  AtomicFile& operator=(AtomicFile&&) = delete;
  AtomicFile(const AtomicFile&) = delete;
  AtomicFile& operator=(const AtomicFile&) = delete;

  // Buffered. Errors are sticky and reported again by Commit().
  Status Append(std::string_view data);

  // With `sync`, the contents and the new directory entry are on stable
  // storage when this returns. After an error the previous file is still in
  // place, unless only the last step failed, syncing the directory. Call once.
  Status Commit(bool sync);

 private:
  AtomicFile(std::string path, int fd);
  Status FlushBuffer();

  std::string path_;
  int fd_ = -1;
  std::string buffer_;
  Status status_ = Status::Ok();
};

// Writes `data` to `path` in one go. `mode` is the permission bits of the
// temporary file, and of the file that replaces `path`.
Status WriteFileAtomic(const std::string& path, std::string_view data,
                       bool sync, int mode = 0644);

// Makes renames and deletions in the directory containing `path` durable.
Status SyncParentDirectory(const std::string& path);

// write(2) until everything is written, retrying on EINTR.
bool WriteFully(int fd, const void* data, size_t size);

}  // namespace aster
