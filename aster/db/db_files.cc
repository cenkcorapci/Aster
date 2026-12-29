// Files of a durable aster::Db: recovery, manifest, object-store mirror.
//
//   MANIFEST               segments (and their graphs) that exist
//   seg_NNNNNN.ast         one segment
//   index/seg_NNNNNN.hnsw  its graph; derived data, rebuilt when missing
//   WAL                    log of the active memtable
//   WAL.<n>                log of a frozen memtable, deleted once its segment
//                          is in the manifest

#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <utility>

#include "aster/core/thread_pool.h"
#include "aster/db/db_impl.h"
#include "aster/db/row_codec.h"
#include "aster/platform/mapped_file.h"
#include "aster/platform/s3_storage.h"
#include "aster/storage/manifest.h"
#include "aster/storage/sstable.h"

#if ASTER_ENABLE_HNSW
#include "aster/index/hnsw_graph.h"
#include "aster/index/hnsw_pin.h"
#endif

namespace aster {
namespace {

constexpr char kObjectStoreRequired[] =
    "WARM/COLD storage modes require Options::object_store";

bool FileExists(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0;
}

Status EnsureDir(const std::string& dir) {
  if (::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) {
    return Status::IoError("mkdir failed: " + dir);
  }
  return Status::Ok();
}

std::vector<std::string> ListDir(const std::string& path) {
  std::vector<std::string> names;
  DIR* dir = ::opendir(path.c_str());
  if (dir == nullptr) return names;
  while (dirent* entry = ::readdir(dir)) names.emplace_back(entry->d_name);
  ::closedir(dir);
  return names;
}

bool EndsWith(std::string_view s, std::string_view suffix) {
  return s.size() >= suffix.size() &&
         s.substr(s.size() - suffix.size()) == suffix;
}

// Sequence number of a rotated log "WAL.<n>", or 0.
uint64_t WalSequence(std::string_view name) {
  constexpr std::string_view kPrefix = "WAL.";
  if (name.substr(0, kPrefix.size()) != kPrefix) return 0;
  uint64_t n = 0;
  for (char c : name.substr(kPrefix.size())) {
    if (c < '0' || c > '9' || n > 1'000'000'000'000'000ull) return 0;
    n = n * 10 + static_cast<uint64_t>(c - '0');
  }
  return n;
}

Result<std::string> ReadFileBytes(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return Status::IoError("open failed: " + path);
  std::string data((std::istreambuf_iterator<char>(in)),
                   std::istreambuf_iterator<char>());
  if (in.bad()) return Status::IoError("read failed: " + path);
  return data;
}

std::string Numbered(const char* format, uint64_t id) {
  char name[64];
  std::snprintf(name, sizeof(name), format, static_cast<unsigned long long>(id));
  return name;
}

}  // namespace

std::string Db::Impl::SegmentName(uint64_t id) {
  return Numbered("seg_%06llu.ast", id);
}

std::string Db::Impl::HnswName(uint64_t id) {
  return Numbered("index/seg_%06llu.hnsw", id);
}

std::string Db::Impl::PathTo(const std::string& name) const {
  const std::string& dir = options_.data_dir;
  return dir.empty() || dir.back() == '/' ? dir + name : dir + "/" + name;
}

// ---------------------------------------------------------------------------
// Recovery
// ---------------------------------------------------------------------------

Status Db::Impl::Recover() {
  if (storage_mode() != StorageMode::kHot && !options_.object_store) {
    return Status::InvalidArgument(kObjectStoreRequired);
  }
  if (auto st = EnsureDir(options_.data_dir); !st.ok()) return st;
  if (auto st = EnsureDir(PathTo("index")); !st.ok()) return st;
  if (auto st = RecoverSegments(); !st.ok()) return st;
  if (auto st = RecoverWal(); !st.ok()) return st;
  RemoveOrphans();
  return ApplyObjectStorePolicy();
}

Result<std::shared_ptr<const Segment>> Db::Impl::LoadSegment(
    uint64_t id, const std::string& path) const {
  auto reader = SstableReader::Open(path, options_.storage_policy);
  if (!reader.ok()) return reader.status();
  auto released = reader.value()->ReleaseForSegment();
  if (!released.ok()) return released.status();
  SstableReader::SegmentPayload payload = std::move(released).value();
  if (payload.packed == nullptr) {  // nothing but tombstones
    return Segment::Build(id, options_.metric, std::move(payload.rows));
  }
  return Segment::BuildFromPacked(id, options_.metric, std::move(payload.rows),
                                  std::move(payload.packed),
                                  std::move(payload.live_slots),
                                  payload.encoding);
}

#if ASTER_ENABLE_HNSW
Result<HnswGraph> Db::Impl::LoadGraph(uint64_t id) const {
  auto mapped = MappedFile::Open(PathTo(HnswName(id)));
  if (!mapped.ok()) return mapped.status();
  const std::shared_ptr<MappedFile> file = std::move(mapped).value();
  if (options_.storage_policy.graph_base == Residency::kPinned) {
    return HnswGraph::Load(file->view());
  }
  auto graph = HnswGraph::LoadView(file->view(), file);
  // Loading read the file front to back; searches jump around in it.
  if (graph.ok()) file->AdviseRandom(0, file->size());
  return graph;
}
#endif

Status Db::Impl::RecoverSegments() {
  if (!FileExists(PathTo("MANIFEST"))) return Status::Ok();
  auto manifest = ReadManifest(PathTo("MANIFEST"));
  if (!manifest.ok()) return manifest.status();
  manifest_generation_ = manifest.value().generation;
  const std::vector<ManifestEntry>& entries = manifest.value().segments;

  std::vector<std::shared_ptr<const Segment>> loaded(entries.size());
  std::mutex mu;
  Status error;
  const auto load = [&](const ManifestEntry& entry,
                        std::shared_ptr<const Segment>* out) -> Status {
    auto segment = LoadSegment(
        entry.segment_id, PathTo(entry.path.empty()
                                     ? SegmentName(entry.segment_id)
                                     : entry.path));
    if (!segment.ok()) return segment.status();
    *out = std::move(segment).value();
#if ASTER_ENABLE_HNSW
    // A graph that is missing or damaged is rebuilt: the segment stays PENDING
    // (tla CrashRecover).
    if (!entry.hnsw_path.empty() && (*out)->TryBeginIndexBuild()) {
      std::unique_ptr<VectorIndex> index;
      auto graph = LoadGraph(entry.segment_id);
      if (graph.ok()) {
        index = LoadHnswIndexFromGraph(
            options_.metric, std::move(graph).value(), (*out)->ShareRows(),
            (*out)->SharePackedVectors(), (*out)->ShareLiveSlots());
      }
      if (index != nullptr) {
        (*out)->CompleteIndexBuild(std::move(index));
      } else {
        (*out)->AbortIndexBuild();
      }
    }
#endif
    return Status::Ok();
  };
  ThreadPool::Shared().ParallelFor(
      entries.size(), 1, [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
          const Status st = load(entries[i], &loaded[i]);
          if (st.ok()) continue;
          std::lock_guard lock(mu);
          error = st;
        }
      });
  if (!error.ok()) return error;

  std::vector<LiveSegment> segments;
  for (size_t i = 0; i < entries.size(); ++i) {
    LiveSegment added;
    added.segment = std::move(loaded[i]);
    added.live_rows = added.segment->live_row_count();
    for (LiveSegment& other : segments) HideReplaced(other, added);
    segments.push_back(std::move(added));
    next_segment_id_ =
        std::max(next_segment_id_.load(), entries[i].segment_id + 1);
  }
  UpdateView([&](View& view) { view.segments = std::move(segments); });
  return Status::Ok();
}

Status Db::Impl::RecoverWal() {
  const auto apply = [&](std::string_view payload) -> Status {
    auto row = DecodeRow(payload);
    if (!row.ok()) return row.status();
    active_->rows.Apply(std::move(row).value());
    return Status::Ok();
  };

  std::vector<uint64_t> rotated;
  for (const std::string& name : ListDir(options_.data_dir)) {
    if (const uint64_t n = WalSequence(name); n > 0) rotated.push_back(n);
  }
  std::sort(rotated.begin(), rotated.end());
  for (uint64_t n : rotated) {
    const std::string path = WalPath() + "." + std::to_string(n);
    auto replayed = ReplayWal(path, apply);
    if (!replayed.ok()) return replayed.status();
    // They back the recovered memtable now and go when it is flushed.
    active_->wal_files.push_back(path);
    wal_sequence_ = n;
  }
  if (FileExists(WalPath())) {
    auto replayed = ReplayWal(WalPath(), apply);
    if (!replayed.ok()) return replayed.status();
    // Cut off a torn last record. New records written behind it would never
    // be reached by the next replay.
    struct stat st {};
    if (::stat(WalPath().c_str(), &st) == 0 &&
        static_cast<uint64_t>(st.st_size) > replayed.value()) {
      if (auto cut = TruncateWalFile(WalPath(), replayed.value()); !cut.ok()) {
        return cut;
      }
    }
  }
  if (!active_->rows.empty()) {
    active_->first_write.store(
        std::chrono::steady_clock::now().time_since_epoch().count());
  }

  auto wal = WalWriter::Open(WalPath(), options_.wal_sync);
  if (!wal.ok()) return wal.status();
  wal_ = std::move(wal).value();
  return Status::Ok();
}

void Db::Impl::RemoveOrphans() const {
  // Leftovers of a crash: temporaries, and segments or graphs that never made
  // it into a manifest or were already replaced.
  std::set<std::string> live;
  for (const auto& segment : segments()) {
    live.insert(SegmentName(segment->id()));
    if (segment->index_state() == SegState::kReady) {
      live.insert(HnswName(segment->id()));
    }
  }
  const auto clean = [&](const std::string& prefix) {
    for (const std::string& file : ListDir(PathTo(prefix))) {
      const std::string name = prefix + file;
      const bool ours =
          file == "MANIFEST.tmp" ||
          (file.rfind("seg_", 0) == 0 &&
           (file.find(".ast") != std::string::npos ||
            file.find(".hnsw") != std::string::npos));
      if (ours && (EndsWith(file, ".tmp") || live.count(name) == 0)) {
        std::remove(PathTo(name).c_str());
      }
    }
  };
  clean("");
  clean("index/");
}

// ---------------------------------------------------------------------------
// Manifest
// ---------------------------------------------------------------------------

void Db::Impl::DeleteAfterPublish(const std::vector<std::string>& paths) {
  std::lock_guard lock(obsolete_mu_);
  obsolete_files_.insert(obsolete_files_.end(), paths.begin(), paths.end());
}

Status Db::Impl::PublishManifest() {
  std::lock_guard lock(manifest_mu_);
  // Taken before the view, so that the manifest written below no longer needs
  // any of these files (tla Publish, then DropOldWal).
  std::vector<std::string> obsolete;
  {
    std::lock_guard obsolete_lock(obsolete_mu_);
    obsolete.swap(obsolete_files_);
  }
  Manifest manifest;
  manifest.generation = ++manifest_generation_;
  for (const auto& segment : segments()) {
    ManifestEntry entry;
    entry.segment_id = segment->id();
    entry.path = SegmentName(segment->id());
    if (segment->index_state() == SegState::kReady) {
      entry.hnsw_path = HnswName(segment->id());
    }
    manifest.segments.push_back(std::move(entry));
  }
  if (auto st = WriteManifest(PathTo("MANIFEST"), manifest, sync_files());
      !st.ok()) {
    DeleteAfterPublish(obsolete);
    manifest_stale_.store(true);
    return st;
  }
  manifest_stale_.store(false);
  std::vector<std::string> kept;
  for (const std::string& path : obsolete) {
    if (std::remove(path.c_str()) != 0 && errno != ENOENT) kept.push_back(path);
  }
  if (!kept.empty()) DeleteAfterPublish(kept);
  return Status::Ok();
}

// ---------------------------------------------------------------------------
// Object store (WARM / COLD)
// ---------------------------------------------------------------------------

Status Db::Impl::SetStorageMode(StorageMode mode) {
  if (mode == storage_mode()) return Status::Ok();
  if (mode != StorageMode::kHot && !options_.object_store) {
    return Status::InvalidArgument(kObjectStoreRequired);
  }
  storage_mode_.store(mode);
  return ApplyObjectStorePolicy();
}

Status Db::Impl::MirrorObject(const std::string& name) const {
  if (!MirrorsToObjectStore(storage_mode())) return Status::Ok();
  if (!options_.object_store) {
    return Status::InvalidArgument(kObjectStoreRequired);
  }
  auto bytes = ReadFileBytes(PathTo(name));
  if (!bytes.ok()) return bytes.status();
  return options_.object_store->Put(name, bytes.value());
}

Status Db::Impl::PinHnswUpperLayers(uint64_t segment_id) const {
#if ASTER_ENABLE_HNSW
  if (!PinsHnswUpperLayers(storage_mode())) return Status::Ok();
  if (!options_.object_store) {
    return Status::InvalidArgument(kObjectStoreRequired);
  }
  const std::string name = HnswName(segment_id);
  if (!FileExists(PathTo(name))) return Status::Ok();
  auto bytes = ReadFileBytes(PathTo(name));
  if (!bytes.ok()) return bytes.status();
  // Ensure the object exists remotely before pinning ranges against it.
  if (auto st = options_.object_store->Put(name, bytes.value()); !st.ok()) {
    return st;
  }
  auto pin = HnswUpperLayerPin::FromSerialized(bytes.value());
  if (!pin.ok()) return pin.status();
  for (const HnswPinRange& range : pin.value().PinRanges()) {
    if (range.end <= range.start) continue;
    if (auto st = options_.object_store->PinRange(
            name, range.start, range.end,
            bytes.value().substr(range.start, range.end - range.start));
        !st.ok()) {
      return st;
    }
  }
#else
  (void)segment_id;
#endif
  return Status::Ok();
}

Status Db::Impl::ApplyObjectStorePolicy() const {
  if (storage_mode() == StorageMode::kHot) return Status::Ok();
  if (!options_.object_store) {
    return Status::InvalidArgument(kObjectStoreRequired);
  }
  if (!durable()) return Status::Ok();
  for (const auto& segment : segments()) {
    const std::string name = SegmentName(segment->id());
    if (FileExists(PathTo(name))) {
      if (auto st = MirrorObject(name); !st.ok()) return st;
    }
    if (segment->index_state() == SegState::kReady) {
      if (auto st = PinHnswUpperLayers(segment->id()); !st.ok()) return st;
    }
  }
  return Status::Ok();
}

}  // namespace aster
