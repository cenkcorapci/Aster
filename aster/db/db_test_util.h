#pragma once

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "aster/db/db.h"

namespace aster {

// A fresh directory that is removed with everything in it.
class ScopedDir {
 public:
  ScopedDir() {
    path_ = ::testing::TempDir() + "/aster_db_XXXXXX";
    if (::mkdtemp(path_.data()) == nullptr) path_.clear();
  }
  ~ScopedDir() {
    std::error_code ignored;
    if (!path_.empty()) std::filesystem::remove_all(path_, ignored);
  }
  ScopedDir(const ScopedDir&) = delete;
  ScopedDir& operator=(const ScopedDir&) = delete;

  const std::string& path() const { return path_; }
  std::string file(const std::string& name) const { return path_ + "/" + name; }
  bool has(const std::string& name) const {
    return std::filesystem::exists(file(name));
  }

 private:
  std::string path_;
};

inline Row TestRow(std::string id, std::vector<float> vector, Timestamp ts,
                   std::set<std::string> tags = {}) {
  Row row;
  row.id = std::move(id);
  row.vector = std::move(vector);
  row.timestamp = ts;
  row.tags = std::move(tags);
  return row;
}

}  // namespace aster
