#pragma once

// The file that says which segments of a durable Db exist. Written and read by
// aster/db/db_files.cc; docs/sstable-format.md section 10 explains its part in
// crash recovery.

#include <cstdint>
#include <string>
#include <vector>

#include "aster/core/status.h"

namespace aster {

// One live SSTable referenced by a published manifest generation.
struct ManifestEntry {
  uint64_t segment_id = 0;
  std::string path;  // relative or absolute .ast path
  // Relative path of the index file, .hnsw or .ivf, once the index is READY;
  // else empty. With several vector fields, that of the first one.
  std::string hnsw_path;
};

// Durable list of live segments. Publication is write-temp + rename
// (docs/sstable-format.md §10).
// When a segment's index reaches READY, a new generation lists hnsw_path so
// Open can skip rebuild (docs/indexing.md §4.3).
struct Manifest {
  uint64_t generation = 0;
  std::vector<ManifestEntry> segments;
};

// With `sync`, the new generation is on stable storage when this returns.
Status WriteManifest(const std::string& path, const Manifest& manifest,
                     bool sync = false);
// kIoError when the file cannot be read, kCorruption when anything in it is not
// understood: a segment left out silently would be lost.
Result<Manifest> ReadManifest(const std::string& path);

}  // namespace aster
