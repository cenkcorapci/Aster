// Put() writes a temporary file and renames it, so nobody reads half an object.
// It does not sync: after a power failure the last objects can be missing or
// damaged.

#include "aster/platform/posix_storage.h"

#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace aster {
namespace {

// While Put() writes an object, its file has this at the end of the name.
constexpr std::string_view kTempSuffix = ".aster-tmp";

Status MkdirParents(const std::string& file_path) {
  const auto slash = file_path.find_last_of('/');
  if (slash == std::string::npos) return Status::Ok();
  std::string dir = file_path.substr(0, slash);
  std::string cur;
  for (size_t i = 0; i < dir.size(); ++i) {
    cur.push_back(dir[i]);
    if (dir[i] == '/' || i + 1 == dir.size()) {
      if (cur.empty() || cur == "/") continue;
      if (::mkdir(cur.c_str(), 0755) != 0 && errno != EEXIST) {
        return Status::IoError("mkdir failed: " + cur);
      }
    }
  }
  return Status::Ok();
}

// Whether the path stays below the root. Symbolic links are not looked at.
bool IsSafeRelativePath(const std::string& path) {
  if (path.empty()) return true;
  if (path[0] == '/' || path.find('\0') != std::string::npos) return false;
  if (path.ends_with(kTempSuffix)) return false;
  size_t i = 0;
  while (i < path.size()) {
    while (i < path.size() && path[i] == '/') ++i;
    if (i >= path.size()) break;
    size_t j = i;
    while (j < path.size() && path[j] != '/') ++j;
    const std::string_view part(path.data() + i, j - i);
    if (part == ".." || part == ".") return false;
    i = j;
  }
  return true;
}

}  // namespace

PosixStorage::PosixStorage(std::string root) : root_(std::move(root)) {
  if (!root_.empty() && root_.back() == '/') root_.pop_back();
}

std::string PosixStorage::Resolve(const std::string& path) const {
  // Unsafe paths yield an empty string.
  if (!IsSafeRelativePath(path)) return {};
  if (path.empty()) return root_;
  return root_ + "/" + path;
}

Status PosixStorage::Put(const std::string& path, const std::string& data) {
  if (!IsSafeRelativePath(path) || path.empty()) {
    return Status::InvalidArgument("path escapes storage root");
  }
  const std::string full = root_ + "/" + path;
  if (auto st = MkdirParents(full); !st.ok()) return st;
  const std::string tmp = full + std::string(kTempSuffix);
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return Status::IoError("open failed: " + tmp);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (!out) return Status::IoError("write failed: " + tmp);
  }
  if (std::rename(tmp.c_str(), full.c_str()) != 0) {
    return Status::IoError("rename failed: " + full);
  }
  return Status::Ok();
}

Result<std::string> PosixStorage::Read(const std::string& path) {
  if (!IsSafeRelativePath(path) || path.empty()) {
    return Status::InvalidArgument("path escapes storage root");
  }
  const std::string full = root_ + "/" + path;
  std::ifstream in(full, std::ios::binary);
  if (!in) return Status::NotFound(path);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

Status PosixStorage::Remove(const std::string& path) {
  if (!IsSafeRelativePath(path) || path.empty()) {
    return Status::InvalidArgument("path escapes storage root");
  }
  const std::string full = root_ + "/" + path;
  if (::unlink(full.c_str()) != 0) {
    if (errno == ENOENT) return Status::NotFound(path);
    return Status::IoError("unlink failed: " + full);
  }
  return Status::Ok();
}

Result<std::vector<std::string>> PosixStorage::List(const std::string& prefix) {
  if (!IsSafeRelativePath(prefix)) {
    return Status::InvalidArgument("path escapes storage root");
  }
  // Objects are files in the root and in the directories below it.
  namespace fs = std::filesystem;
  std::vector<std::string> out;
  std::error_code error;
  fs::recursive_directory_iterator it(root_, error);
  for (; !error && it != fs::recursive_directory_iterator();
       it.increment(error)) {
    std::error_code gone;  // an object may be removed meanwhile
    if (!it->is_regular_file(gone)) continue;
    std::string name = it->path().string().substr(root_.size() + 1);
    if (name.starts_with(prefix) && !name.ends_with(kTempSuffix)) {
      out.push_back(std::move(name));
    }
  }
  if (error) return Status::IoError("list failed: " + root_);
  std::sort(out.begin(), out.end());
  return out;
}

bool PosixStorage::Exists(const std::string& path) {
  if (!IsSafeRelativePath(path) || path.empty()) return false;
  const std::string full = root_ + "/" + path;
  struct stat st{};
  return ::stat(full.c_str(), &st) == 0;
}

}  // namespace aster
