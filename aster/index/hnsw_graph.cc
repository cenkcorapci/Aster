// Two layouts of layer 0 exist in memory: compact, with the records back to
// back as in the file, and spread out, with room for the maximum degree.
// Records of the upper layers always have that room.

#include "aster/index/hnsw_graph.h"

#if ASTER_ENABLE_HNSW

#include <algorithm>
#include <bit>
#include <cstring>
#include <fstream>
#include <limits>
#include <utility>

#include "aster/core/crc32.h"

namespace aster {
namespace {

void AppendU8(std::string& b, uint8_t v) { b.push_back(static_cast<char>(v)); }
void AppendU16(std::string& b, uint16_t v) {
  AppendU8(b, static_cast<uint8_t>(v));
  AppendU8(b, static_cast<uint8_t>(v >> 8));
}
void AppendU32(std::string& b, uint32_t v) {
  for (int i = 0; i < 4; ++i) AppendU8(b, static_cast<uint8_t>(v >> (8 * i)));
}
void AppendU64(std::string& b, uint64_t v) {
  for (int i = 0; i < 8; ++i) AppendU8(b, static_cast<uint8_t>(v >> (8 * i)));
}

uint8_t ReadU8(std::string_view b, size_t& off) {
  return static_cast<uint8_t>(b[off++]);
}
uint16_t ReadU16(std::string_view b, size_t& off) {
  const uint16_t lo = ReadU8(b, off);
  const uint16_t hi = ReadU8(b, off);
  return static_cast<uint16_t>(lo | (hi << 8));
}
uint32_t ReadU32(std::string_view b, size_t& off) {
  uint32_t v = 0;
  for (int i = 0; i < 4; ++i) {
    v |= static_cast<uint32_t>(ReadU8(b, off)) << (8 * i);
  }
  return v;
}
uint64_t ReadU64(std::string_view b, size_t& off) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) {
    v |= static_cast<uint64_t>(ReadU8(b, off)) << (8 * i);
  }
  return v;
}

Status Need(std::string_view b, size_t off, size_t n) {
  if (off > b.size() || n > b.size() - off) {
    return Status::Corruption("hnsw: truncated file");
  }
  return Status::Ok();
}

}  // namespace

HnswGraph::HnswGraph(HnswParams params) : params_(params) {}

uint32_t HnswGraph::MaxDegreeForLayer(uint16_t layer) const {
  return layer == 0 ? HnswLayer0MaxDegree(params_) : params_.m;
}

uint8_t HnswGraph::NodeLevel(uint32_t node) const { return levels_[node]; }

uint32_t HnswGraph::RowOrdinal(uint32_t node) const {
  return row_ordinals_[node];
}

size_t HnswGraph::MemoryUsage() const {
  return levels_.capacity() +
         (row_ordinals_.capacity() + links_.capacity() + layer0_.capacity() +
          upper_links_.capacity() + upper_.capacity()) *
             sizeof(uint32_t);
}

void HnswGraph::ShrinkToFit() {
  links_.shrink_to_fit();
  upper_links_.shrink_to_fit();
}

HnswGraph HnswGraph::FromRecords(HnswParams params, std::vector<uint8_t> levels,
                                 std::vector<uint32_t> row_ordinals,
                                 uint32_t entry_point,
                                 std::vector<uint32_t> base,
                                 std::vector<uint32_t> upper,
                                 std::vector<uint32_t> upper_at) {
  // Squeezes the spare slots out of layer 0 in place: a second copy of it would
  // double the memory at the end of a build.
  HnswGraph g(params);
  const size_t n = levels.size();
  const size_t stride = static_cast<size_t>(HnswLayer0MaxDegree(params)) + 1;
  g.layer0_.resize(n);
  size_t end = 0;
  for (size_t i = 0; i < n; ++i) {
    // Records only ever move towards the front.
    const uint32_t* record = base.data() + i * stride;
    const size_t size = size_t{record[0]} + 1;
    g.layer0_[i] = static_cast<uint32_t>(end);
    std::copy(record, record + size, base.data() + end);
    end += size;
    g.max_level_ = std::max<uint16_t>(g.max_level_, levels[i]);
  }
  base.resize(end);
  for (uint32_t& at : upper_at) at *= params.m + 1;  // record -> offset
  g.compact_ = true;
  g.entry_point_ = n == 0 ? kNoEntry : entry_point;
  g.levels_ = std::move(levels);
  g.row_ordinals_ = std::move(row_ordinals);
  g.links_ = std::move(base);
  g.upper_links_ = std::move(upper);
  g.upper_ = std::move(upper_at);
  return g;
}

void HnswGraph::MakeMutable() {
  if (!compact_) return;
  const size_t stride = static_cast<size_t>(HnswLayer0MaxDegree(params_)) + 1;
  std::vector<uint32_t> spread(static_cast<size_t>(node_count()) * stride);
  for (uint32_t i = 0; i < node_count(); ++i) {
    const NeighborList list = Neighbors(i, 0);
    uint32_t* record = spread.data() + i * stride;
    record[0] = static_cast<uint32_t>(list.size());
    std::copy(list.begin(), list.end(), record + 1);
  }
  for (uint32_t i = 0; i < node_count(); ++i) {
    layer0_[i] = static_cast<uint32_t>(i * stride);
  }
  links_ = std::move(spread);
  view_ = nullptr;
  keep_alive_ = nullptr;
  compact_ = false;
}

Result<uint32_t> HnswGraph::AddNode(uint32_t row_ordinal, uint8_t level) {
  if (params_.m == 0) {
    return Status::InvalidArgument("hnsw: m must be > 0");
  }
  if (params_.max_layers == 0 || params_.max_layers > 255) {
    return Status::InvalidArgument("hnsw: max_layers out of range");
  }
  if (level >= params_.max_layers) {
    return Status::InvalidArgument("hnsw: node level exceeds max_layers");
  }
  if (node_count() >= kMaxNodes) {
    return Status(StatusCode::kResourceExhausted, "hnsw: node count limit");
  }

  const size_t stride = static_cast<size_t>(HnswLayer0MaxDegree(params_)) + 1;
  // Record offsets are 32-bit.
  if ((static_cast<size_t>(node_count()) + 1) * stride >
      std::numeric_limits<uint32_t>::max()) {
    return Status(StatusCode::kResourceExhausted, "hnsw: adjacency too large");
  }
  MakeMutable();

  const uint32_t id = node_count();
  levels_.push_back(level);
  row_ordinals_.push_back(row_ordinal);
  max_level_ = std::max<uint16_t>(max_level_, level);
  BeginNode(level);
  layer0_.push_back(static_cast<uint32_t>(links_.size()));
  links_.resize(links_.size() + stride);

  if (entry_point_ == kNoEntry || level > NodeLevel(entry_point_)) {
    entry_point_ = id;
  }
  return id;
}

Status HnswGraph::SetNeighbors(uint32_t node, uint16_t layer,
                               std::vector<uint32_t> neighbors) {
  if (node >= node_count()) {
    return Status::InvalidArgument("hnsw: node out of range");
  }
  if (layer > NodeLevel(node)) {
    return Status::InvalidArgument("hnsw: layer above node level");
  }
  if (neighbors.size() > MaxDegreeForLayer(layer)) {
    return Status::InvalidArgument("hnsw: degree exceeds layer max");
  }
  for (uint32_t nb : neighbors) {
    if (nb >= node_count()) {
      return Status::InvalidArgument("hnsw: neighbor out of range");
    }
    if (nb == node) {
      return Status::InvalidArgument("hnsw: self-loop forbidden");
    }
    if (layer > NodeLevel(nb)) {
      return Status::InvalidArgument("hnsw: neighbor missing on layer");
    }
  }
  MakeMutable();
  uint32_t* record =
      layer == 0 ? links_.data() + layer0_[node] : UpperRecord(node, layer);
  record[0] = static_cast<uint32_t>(neighbors.size());
  std::copy(neighbors.begin(), neighbors.end(), record + 1);
  return Status::Ok();
}

Status HnswGraph::set_entry_point(uint32_t node) {
  if (node_count() == 0) {
    if (node != kNoEntry) {
      return Status::InvalidArgument("hnsw: empty graph has no entry");
    }
    entry_point_ = kNoEntry;
    return Status::Ok();
  }
  if (node >= node_count()) {
    return Status::InvalidArgument("hnsw: entry point out of range");
  }
  entry_point_ = node;
  return Status::Ok();
}

bool HnswGraph::operator==(const HnswGraph& other) const {
  if (!(params_.m == other.params_.m &&
        params_.ef_construction == other.params_.ef_construction &&
        params_.ef_search_default == other.params_.ef_search_default &&
        params_.max_layers == other.params_.max_layers &&
        segment_id_ == other.segment_id_ &&
        entry_point_ == other.entry_point_ && max_level_ == other.max_level_ &&
        levels_ == other.levels_ && row_ordinals_ == other.row_ordinals_)) {
    return false;
  }
  // Compare lists, not storage: one graph may be compact and the other not.
  for (uint32_t i = 0; i < node_count(); ++i) {
    for (uint16_t layer = 0; layer <= levels_[i]; ++layer) {
      if (!(Neighbors(i, layer) == other.Neighbors(i, layer))) return false;
    }
  }
  return true;
}

std::string HnswGraph::Serialize() const {
  std::string out;
  (void)Write([&](std::string_view piece) {
    out.append(piece);
    return Status::Ok();
  });
  return out;
}

Status HnswGraph::Write(
    const std::function<Status(std::string_view)>& sink) const {
  // The header has the size of the body, so that is computed first.
  uint64_t body_bytes = uint64_t{node_count()} * 8;
  for (uint32_t node = 0; node < node_count(); ++node) {
    for (uint16_t layer = 0; layer <= levels_[node]; ++layer) {
      body_bytes += (uint64_t{Neighbors(node, layer).size()} + 1) * 4;
    }
  }
  if (body_bytes > std::numeric_limits<uint32_t>::max()) {
    return Status(StatusCode::kResourceExhausted, "hnsw: graph too large");
  }

  std::string header;
  AppendU32(header, kMagic);
  AppendU16(header, kFormatVersion);
  AppendU16(header, kHeaderBytes);
  AppendU32(header, 0);  // flags
  AppendU32(header, params_.m);
  AppendU32(header, HnswLayer0MaxDegree(params_));
  AppendU32(header, params_.ef_construction);
  AppendU32(header, params_.ef_search_default);
  AppendU32(header, params_.max_layers);
  AppendU32(header, entry_point_);
  AppendU32(header, node_count());
  AppendU16(header, max_level_);
  AppendU16(header, 0);  // reserved0
  AppendU64(header, segment_id_);
  AppendU32(header, static_cast<uint32_t>(body_bytes));
  AppendU32(header, 0);  // reserved1
  AppendU32(header, Crc32(header.data(), header.size()));
  if (auto st = sink(header); !st.ok()) return st;

  constexpr size_t kPieceBytes = size_t{64} << 10;
  std::string piece;
  uint32_t crc = 0;
  const auto flush = [&]() -> Status {
    crc = Crc32Extend(crc, piece.data(), piece.size());
    const Status st = sink(piece);
    piece.clear();
    return st;
  };
  for (uint32_t i = 0; i < node_count(); ++i) {
    AppendU32(piece, row_ordinals_[i]);
    AppendU32(piece, levels_[i]);  // u8 level, three zero bytes
    if (piece.size() >= kPieceBytes) {
      if (auto st = flush(); !st.ok()) return st;
    }
  }
  for (uint16_t layer = 0; layer <= max_level_; ++layer) {
    for (uint32_t node = 0; node < node_count(); ++node) {
      if (levels_[node] < layer) continue;
      const NeighborList nbs = Neighbors(node, layer);
      AppendU32(piece, static_cast<uint32_t>(nbs.size()));
      for (uint32_t nb : nbs) AppendU32(piece, nb);
      if (piece.size() >= kPieceBytes) {
        if (auto st = flush(); !st.ok()) return st;
      }
    }
  }
  if (!piece.empty()) {
    if (auto st = flush(); !st.ok()) return st;
  }

  std::string footer;
  AppendU32(footer, crc);
  AppendU32(footer, kFooterMagic);
  AppendU16(footer, kFormatVersion);
  AppendU16(footer, 0);  // reserved
  AppendU32(footer, 0);  // pad to kFooterBytes (16)
  return sink(footer);
}

Status HnswGraph::WriteToFile(const std::string& path) const {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return Status::IoError("hnsw: open for write failed");
  const Status st = Write([&](std::string_view piece) {
    out.write(piece.data(), static_cast<std::streamsize>(piece.size()));
    return out ? Status::Ok() : Status::IoError("hnsw: write failed");
  });
  if (!st.ok()) return st;
  out.flush();
  return out ? Status::Ok() : Status::IoError("hnsw: write failed");
}

Result<HnswGraph> HnswGraph::Load(std::string_view bytes) {
  return Parse(bytes, nullptr);
}

Result<HnswGraph> HnswGraph::LoadView(std::string_view bytes,
                                      std::shared_ptr<const void> keep_alive) {
  return Parse(bytes, std::move(keep_alive));
}

Result<HnswGraph> HnswGraph::Parse(std::string_view bytes,
                                   std::shared_ptr<const void> keep_alive) {
  if (bytes.size() < static_cast<size_t>(kHeaderBytes) + kFooterBytes) {
    return Status::Corruption("hnsw: file too small");
  }

  size_t off = 0;
  const uint32_t magic = ReadU32(bytes, off);
  if (magic != kMagic) return Status::Corruption("hnsw: bad magic");
  const uint16_t version = ReadU16(bytes, off);
  if (version < kOldestFormatVersion || version > kFormatVersion) {
    return Status::Corruption("hnsw: unsupported version");
  }
  const uint16_t header_bytes = ReadU16(bytes, off);
  if (header_bytes != kHeaderBytes) {
    return Status::Corruption("hnsw: bad header_bytes");
  }
  ReadU32(bytes, off);  // flags
  HnswParams params;
  params.m = ReadU32(bytes, off);
  const uint32_t m0 = ReadU32(bytes, off);
  params.ef_construction = ReadU32(bytes, off);
  params.ef_search_default = ReadU32(bytes, off);
  params.max_layers = ReadU32(bytes, off);
  const uint32_t entry = ReadU32(bytes, off);
  const uint32_t node_count = ReadU32(bytes, off);
  const uint16_t max_level = ReadU16(bytes, off);
  ReadU16(bytes, off);  // reserved0
  const uint64_t segment_id = ReadU64(bytes, off);
  const uint32_t payload_bytes = ReadU32(bytes, off);
  ReadU32(bytes, off);  // reserved1
  const uint32_t header_crc = ReadU32(bytes, off);

  if (off != kHeaderBytes) {
    return Status::Corruption("hnsw: header size mismatch");
  }
  if (Crc32(bytes.data(), 60) != header_crc) {
    return Status::Corruption("hnsw: header crc mismatch");
  }
  if (params.m == 0 || m0 != HnswLayer0MaxDegree(params)) {
    return Status::Corruption("hnsw: invalid m/m0");
  }
  if (params.max_layers == 0 || params.max_layers > 255) {
    return Status::Corruption("hnsw: invalid max_layers");
  }
  if (node_count > kMaxNodes) {
    return Status::Corruption("hnsw: node_count too large");
  }
  if (max_level >= params.max_layers) {
    return Status::Corruption("hnsw: max_level exceeds max_layers");
  }
  if (node_count == 0) {
    if (entry != kNoEntry || max_level != 0) {
      return Status::Corruption("hnsw: empty graph invariants");
    }
  } else if (entry >= node_count) {
    return Status::Corruption("hnsw: entry point out of range");
  }

  const size_t expect_total =
      static_cast<size_t>(kHeaderBytes) + payload_bytes + kFooterBytes;
  if (bytes.size() != expect_total) {
    return Status::Corruption("hnsw: length check failed");
  }

  const std::string_view body = bytes.substr(kHeaderBytes, payload_bytes);
  size_t foff = kHeaderBytes + payload_bytes;
  const uint32_t body_crc = ReadU32(bytes, foff);
  const uint32_t footer_magic = ReadU32(bytes, foff);
  const uint16_t footer_ver = ReadU16(bytes, foff);
  ReadU16(bytes, foff);  // reserved
  ReadU32(bytes, foff);  // pad
  if (footer_magic != kFooterMagic || footer_ver != version) {
    return Status::Corruption("hnsw: bad footer");
  }
  if (Crc32(body.data(), body.size()) != body_crc) {
    return Status::Corruption("hnsw: body crc mismatch");
  }

  HnswGraph g(params);
  g.segment_id_ = segment_id;
  g.entry_point_ = entry;
  g.max_level_ = node_count == 0 ? 0 : max_level;
  // Every node takes at least 8 body bytes; check before sizing arrays by an
  // untrusted count.
  if (static_cast<size_t>(node_count) * 8 > body.size()) {
    return Status::Corruption("hnsw: truncated file");
  }
  g.compact_ = true;
  g.levels_.resize(node_count);
  g.row_ordinals_.resize(node_count);
  g.layer0_.resize(node_count);
  g.upper_.reserve(node_count);

  // The node table, then the lists: all of layer 0, then layer 1 and so on.
  size_t bo = 0;
  for (uint32_t i = 0; i < node_count; ++i) {
    if (auto st = Need(body, bo, 8); !st.ok()) return st;
    g.row_ordinals_[i] = ReadU32(body, bo);
    g.levels_[i] = ReadU8(body, bo);
    ReadU8(body, bo);
    ReadU8(body, bo);
    ReadU8(body, bo);
    if (g.levels_[i] > g.max_level_) {
      return Status::Corruption("hnsw: node level > max_level");
    }
  }

  // Records of the upper layers are laid out by node, not by layer as in the
  // file.
  for (uint32_t node = 0; node < node_count; ++node) {
    g.BeginNode(g.levels_[node]);
  }
  // Version 1 has 16-bit degrees, which leave the ids unaligned.
  const size_t degree_bytes = version == 1 ? 2 : 4;
  const size_t layer0_begin = bo;
  const bool view =
      keep_alive != nullptr && version >= 2 &&
      std::endian::native == std::endian::little &&
      reinterpret_cast<uintptr_t>(body.data()) % alignof(uint32_t) == 0;
  if (!view) g.links_.reserve((body.size() - bo) / 4 + node_count);

  for (uint16_t layer = 0; layer <= g.max_level_; ++layer) {
    for (uint32_t node = 0; node < node_count; ++node) {
      if (g.levels_[node] < layer) continue;
      if (auto st = Need(body, bo, degree_bytes); !st.ok()) return st;
      const size_t record_begin = bo;
      const uint32_t degree =
          version == 1 ? ReadU16(body, bo) : ReadU32(body, bo);
      if (degree > g.MaxDegreeForLayer(layer)) {
        return Status::Corruption("hnsw: degree exceeds max");
      }
      if (auto st = Need(body, bo, static_cast<size_t>(degree) * 4); !st.ok()) {
        return st;
      }
      uint32_t* record = nullptr;  // where to copy the list, if anywhere
      if (layer > 0) {
        record = g.UpperRecord(node, layer);
      } else if (view) {
        g.layer0_[node] =
            static_cast<uint32_t>((record_begin - layer0_begin) / 4);
      } else {
        g.layer0_[node] = static_cast<uint32_t>(g.links_.size());
        g.links_.resize(g.links_.size() + degree + 1);
        record = g.links_.data() + g.layer0_[node];
      }
      if (record != nullptr) record[0] = degree;
      for (uint32_t d = 0; d < degree; ++d) {
        const uint32_t nb = ReadU32(body, bo);
        if (nb >= node_count || nb == node) {
          return Status::Corruption("hnsw: bad neighbor");
        }
        if (g.levels_[nb] < layer) {
          return Status::Corruption("hnsw: neighbor missing on layer");
        }
        if (record != nullptr) record[d + 1] = nb;
      }
    }
  }

  if (bo != body.size()) {
    return Status::Corruption("hnsw: trailing body bytes");
  }
  if (view) {
    g.view_ = reinterpret_cast<const uint32_t*>(body.data() + layer0_begin);
    g.keep_alive_ = std::move(keep_alive);
  } else {
    g.links_.shrink_to_fit();
  }

  // Entry should sit on the top layer when the graph is non-empty.
  if (node_count > 0 && g.NodeLevel(entry) != g.max_level_) {
    return Status::Corruption("hnsw: entry not on max_level");
  }

  return g;
}

Result<HnswGraph> HnswGraph::LoadFromFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return Status::IoError("hnsw: open for read failed");
  std::string bytes((std::istreambuf_iterator<char>(in)),
                    std::istreambuf_iterator<char>());
  if (!in && !in.eof()) return Status::IoError("hnsw: read failed");
  return Load(bytes);
}

}  // namespace aster

#else  // !ASTER_ENABLE_HNSW

namespace aster {
namespace {
// Non-empty TU under Tiny so the object file still links cleanly.
[[maybe_unused]] constexpr int kHnswDisabledStub = 0;
}  // namespace
}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
