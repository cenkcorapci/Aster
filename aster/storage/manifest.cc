// A text file of one line per segment, replaced as a whole with AtomicFile.

#include "aster/storage/manifest.h"

#include <charconv>
#include <fstream>
#include <optional>
#include <sstream>
#include <string_view>
#include <system_error>

#include "aster/storage/atomic_file.h"

namespace aster {
namespace {

// Simple line-oriented format (not JSON) to avoid dependencies:
//   ASTMANIFEST1
//   generation=<u64>
//   segments=<number of the lines below; missing before 1.7.0>
//   segment=<id>\t<path>[\t<hnsw_path>]
//   ...
constexpr const char* kMagic = "ASTMANIFEST1";

bool ParseU64(std::string_view text, uint64_t* out) {
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), *out);
  return error == std::errc() && end == text.data() + text.size() &&
         !text.empty();
}

}  // namespace

Status WriteManifest(const std::string& path, const Manifest& manifest,
                     bool sync) {
  std::ostringstream out;
  out << kMagic << "\n";
  out << "generation=" << manifest.generation << "\n";
  out << "segments=" << manifest.segments.size() << "\n";
  for (const auto& e : manifest.segments) {
    out << "segment=" << e.segment_id << "\t" << e.path;
    if (!e.hnsw_path.empty()) {
      out << "\t" << e.hnsw_path;
    }
    out << "\n";
  }
  return WriteFileAtomic(path, out.str(), sync);
}

Result<Manifest> ReadManifest(const std::string& path) {
  std::ifstream in(path);
  if (!in) return Status::IoError("open failed: " + path);
  std::string line;
  if (!std::getline(in, line) || line != kMagic) {
    return Status::Corruption("bad manifest magic");
  }
  Manifest m;
  std::optional<uint64_t> expected;
  // Strict: files of a segment missed here would be removed as leftovers.
  while (std::getline(in, line)) {
    const std::string_view text = line;
    if (text.starts_with("generation=")) {
      if (!ParseU64(text.substr(11), &m.generation)) {
        return Status::Corruption("bad manifest generation");
      }
    } else if (text.starts_with("segments=")) {
      if (!ParseU64(text.substr(9), &expected.emplace())) {
        return Status::Corruption("bad manifest segment count");
      }
    } else if (text.starts_with("segment=")) {
      const auto tab = line.find('\t');
      if (tab == std::string::npos) {
        return Status::Corruption("bad manifest segment line");
      }
      ManifestEntry e;
      if (!ParseU64(text.substr(8, tab - 8), &e.segment_id)) {
        return Status::Corruption("bad manifest segment id");
      }
      const auto tab2 = line.find('\t', tab + 1);
      if (tab2 == std::string::npos) {
        e.path = line.substr(tab + 1);
      } else {
        e.path = line.substr(tab + 1, tab2 - tab - 1);
        e.hnsw_path = line.substr(tab2 + 1);
      }
      m.segments.push_back(std::move(e));
    } else {
      return Status::Corruption("bad manifest line");
    }
  }
  if (in.bad()) return Status::IoError("read failed: " + path);
  if (expected.has_value() && *expected != m.segments.size()) {
    return Status::Corruption("manifest is incomplete");
  }
  return m;
}

}  // namespace aster
