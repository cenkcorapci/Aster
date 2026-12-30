#pragma once

#include <string>
#include <vector>

#include "aster/core/status.h"

namespace aster {

// Whole objects under names, wherever they are: MemoryStorage, PosixStorage and
// S3Storage (docs/code-structure.md, "Storage backends"). Made for objects that
// are written once, then only read or removed. The files of a database do not
// go through this interface: aster/storage and aster/db write them directly and
// copy them to an S3Storage where the storage mode asks for it.
class StorageBackend {
 public:
  virtual ~StorageBackend() = default;

  // Creates or replaces an object.
  virtual Status Put(const std::string& path, const std::string& data) = 0;
  // Read() and Remove() return kNotFound for an object that does not exist.
  virtual Result<std::string> Read(const std::string& path) = 0;
  virtual Status Remove(const std::string& path) = 0;
  // Names that begin with `prefix`, in no particular order.
  virtual Result<std::vector<std::string>> List(const std::string& prefix) = 0;
  // Also false when the backend cannot find out.
  virtual bool Exists(const std::string& path) = 0;
};

}  // namespace aster
