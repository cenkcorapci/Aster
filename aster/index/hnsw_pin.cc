// ComputeLayout() walks over the file once to find where each list begins,
// since lists have different lengths and the file has no table of them.

#include "aster/index/hnsw_pin.h"

#if ASTER_ENABLE_HNSW

#include <algorithm>
#include <utility>
#include <vector>

#include "aster/index/hnsw_search_layer.h"

namespace aster {
namespace {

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
    return Status::Corruption("hnsw pin: truncated file");
  }
  return Status::Ok();
}

uint32_t ReadDegree(std::string_view b, const HnswGraphLayout& layout,
                    size_t& off) {
  return layout.degree_bytes == 2 ? ReadU16(b, off) : ReadU32(b, off);
}

uint32_t MaxDegreeForLayer(const HnswParams& p, uint16_t layer) {
  return layer == 0 ? HnswLayer0MaxDegree(p) : p.m;
}

}  // namespace

Result<HnswGraphLayout> HnswUpperLayerPin::ComputeLayout(
    std::string_view bytes) {
  if (bytes.size() <
      static_cast<size_t>(HnswGraph::kHeaderBytes) + HnswGraph::kFooterBytes) {
    return Status::Corruption("hnsw pin: file too small");
  }

  size_t off = 0;
  const uint32_t magic = ReadU32(bytes, off);
  if (magic != HnswGraph::kMagic) {
    return Status::Corruption("hnsw pin: bad magic");
  }
  const uint16_t version = ReadU16(bytes, off);
  if (version < HnswGraph::kOldestFormatVersion ||
      version > HnswGraph::kFormatVersion) {
    return Status::Corruption("hnsw pin: unsupported version");
  }
  const uint16_t header_bytes = ReadU16(bytes, off);
  if (header_bytes != HnswGraph::kHeaderBytes) {
    return Status::Corruption("hnsw pin: bad header_bytes");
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
  ReadU64(bytes, off);  // segment_id
  const uint32_t payload_bytes = ReadU32(bytes, off);
  ReadU32(bytes, off);  // reserved1
  ReadU32(bytes, off);  // header_crc

  if (params.m == 0 || m0 != HnswLayer0MaxDegree(params)) {
    return Status::Corruption("hnsw pin: invalid m/m0");
  }
  if (params.max_layers == 0 || params.max_layers > 255) {
    return Status::Corruption("hnsw pin: invalid max_layers");
  }
  if (node_count > HnswGraph::kMaxNodes) {
    return Status::Corruption("hnsw pin: node_count too large");
  }
  if (max_level >= params.max_layers) {
    return Status::Corruption("hnsw pin: max_level exceeds max_layers");
  }

  const size_t expect_total = static_cast<size_t>(HnswGraph::kHeaderBytes) +
                              payload_bytes + HnswGraph::kFooterBytes;
  if (bytes.size() != expect_total) {
    return Status::Corruption("hnsw pin: length check failed");
  }

  HnswGraphLayout layout;
  layout.file_size = bytes.size();
  layout.degree_bytes = version == 1 ? 2 : 4;
  layout.node_table_begin = HnswGraph::kHeaderBytes;
  layout.node_table_end =
      HnswGraph::kHeaderBytes + static_cast<size_t>(node_count) * 8u;
  layout.footer_begin =
      static_cast<size_t>(HnswGraph::kHeaderBytes) + payload_bytes;
  layout.layer0_offsets.assign(node_count, 0);

  if (layout.node_table_end > layout.footer_begin) {
    return Status::Corruption("hnsw pin: node table overruns body");
  }

  // Read levels so we know which nodes appear on each layer.
  std::vector<uint8_t> levels(node_count);
  size_t bo = layout.node_table_begin;
  for (uint32_t i = 0; i < node_count; ++i) {
    if (auto st = Need(bytes, bo, 8); !st.ok()) return st;
    ReadU32(bytes, bo);  // row_ordinal
    levels[i] = ReadU8(bytes, bo);
    ReadU8(bytes, bo);
    ReadU8(bytes, bo);
    ReadU8(bytes, bo);
    if (levels[i] > max_level) {
      return Status::Corruption("hnsw pin: node level > max_level");
    }
  }

  layout.layer0_begin = bo;
  const uint16_t walk_max = node_count == 0 ? 0 : max_level;
  for (uint16_t layer = 0; layer <= walk_max; ++layer) {
    if (layer == 1) layout.upper_begin = bo;
    for (uint32_t node = 0; node < node_count; ++node) {
      if (levels[node] < layer) continue;
      if (layer == 0) layout.layer0_offsets[node] = bo;
      if (auto st = Need(bytes, bo, layout.degree_bytes); !st.ok()) return st;
      const uint32_t degree = ReadDegree(bytes, layout, bo);
      if (degree > MaxDegreeForLayer(params, layer)) {
        return Status::Corruption("hnsw pin: degree exceeds max");
      }
      const size_t nb_bytes = static_cast<size_t>(degree) * 4u;
      if (auto st = Need(bytes, bo, nb_bytes); !st.ok()) return st;
      bo += nb_bytes;
    }
    if (layer == 0) layout.layer0_end = bo;
  }

  if (node_count == 0 || max_level == 0) {
    // Flat or empty: no upper adjacency region.
    layout.upper_begin = layout.layer0_end;
    layout.upper_end = layout.layer0_end;
  } else {
    layout.upper_end = bo;
  }

  if (bo != layout.footer_begin) {
    return Status::Corruption("hnsw pin: body length mismatch");
  }
  if (node_count > 0 && entry >= node_count) {
    return Status::Corruption("hnsw pin: entry out of range");
  }
  (void)entry;
  return layout;
}

Result<HnswUpperLayerPin> HnswUpperLayerPin::FromSerialized(
    std::string_view bytes) {
  auto layout_r = ComputeLayout(bytes);
  if (!layout_r.ok()) return layout_r.status();

  auto loaded = HnswGraph::Load(bytes);
  if (!loaded.ok()) return loaded.status();

  HnswUpperLayerPin pin;
  pin.layout_ = std::move(layout_r).value();
  pin.upper_ = std::move(loaded).value();
  pin.upper_.ReleaseLayer0();
  return pin;
}

NeighborList HnswUpperLayerPin::Neighbors(uint32_t node, uint16_t layer) const {
  if (layer == 0 || node >= node_count() || layer > NodeLevel(node)) return {};
  return upper_.Neighbors(node, layer);
}

std::vector<HnswPinRange> HnswUpperLayerPin::PinRanges() const {
  std::vector<HnswPinRange> ranges;
  // Header + node table (entry point, levels, row ordinals).
  ranges.push_back(HnswPinRange{0, layout_.node_table_end});
  if (layout_.upper_end > layout_.upper_begin) {
    ranges.push_back(HnswPinRange{layout_.upper_begin, layout_.upper_end});
  }
  return ranges;
}

size_t HnswUpperLayerPin::pinned_bytes() const {
  size_t bytes = 0;
  for (uint32_t node = 0; node < node_count(); ++node) {
    bytes += sizeof(uint8_t) + sizeof(uint32_t);  // level, row ordinal
    for (uint16_t layer = 1; layer <= NodeLevel(node); ++layer) {
      bytes += layout_.degree_bytes +
               Neighbors(node, layer).size() * sizeof(uint32_t);
    }
  }
  return bytes;
}

Result<std::vector<uint32_t>> HnswReadLayer0Neighbors(
    std::string_view file_bytes, const HnswGraphLayout& layout, uint32_t node) {
  if (node >= layout.layer0_offsets.size()) {
    return Status::InvalidArgument("hnsw pin: layer0 node out of range");
  }
  size_t off = layout.layer0_offsets[node];
  if (auto st = Need(file_bytes, off, layout.degree_bytes); !st.ok()) return st;
  const uint32_t degree = ReadDegree(file_bytes, layout, off);
  if (auto st = Need(file_bytes, off, static_cast<size_t>(degree) * 4);
      !st.ok()) {
    return st;
  }
  std::vector<uint32_t> nbs(degree);
  for (uint32_t i = 0; i < degree; ++i) nbs[i] = ReadU32(file_bytes, off);
  return nbs;
}

std::vector<std::pair<uint32_t, float>> HnswSearchPinned(
    Metric metric, const HnswUpperLayerPin& pin, HnswLayer0NeighborFn layer0,
    const std::vector<std::vector<float>>& vectors, VectorView query,
    uint32_t top_k, uint32_t ef_search,
    const std::vector<float>* precomputed_norms) {
  if (pin.node_count() == 0 || top_k == 0 || query.empty()) return {};
  if (vectors.size() != pin.node_count()) return {};
  if (pin.entry_point() == HnswGraph::kNoEntry) return {};
  if (!layer0) return {};

  std::vector<float> owned_norms;
  if (precomputed_norms == nullptr ||
      precomputed_norms->size() != vectors.size()) {
    owned_norms = hnsw_internal::BuildNormCache(metric, vectors);
    precomputed_norms = &owned_norms;
  }
  const hnsw_internal::RowVectorScorer scorer{
      metric, vectors, *precomputed_norms, query,
      hnsw_internal::QueryNorm(metric, query)};
  const auto neighbors = [&](uint32_t node,
                             uint16_t layer) -> std::vector<uint32_t> {
    if (layer > 0) return pin.Neighbors(node, layer);
    auto got = layer0(node);
    if (!got.ok()) return {};
    // The lists come from outside, such as a damaged object in S3.
    std::vector<uint32_t> ids = std::move(got).value();
    std::erase_if(ids, [&](uint32_t id) { return id >= pin.node_count(); });
    return ids;
  };

  top_k = std::min(top_k, pin.node_count());
  const uint32_t ef = std::min(
      std::max(ef_search == 0 ? pin.params().ef_search_default : ef_search,
               top_k),
      pin.node_count());
  hnsw_internal::SearchScratch& scratch = hnsw_internal::ThreadScratch();
  hnsw_internal::SearchLayers(scorer, neighbors, pin.node_count(),
                              pin.entry_point(), pin.max_level(), ef, scratch);

  std::vector<std::pair<uint32_t, float>> out;
  for (size_t i = 0; i < scratch.pool.size() && i < top_k; ++i) {
    out.emplace_back(scratch.pool[i].id, scratch.pool[i].score);
  }
  return out;
}

}  // namespace aster

#else  // !ASTER_ENABLE_HNSW

namespace aster {
namespace {
[[maybe_unused]] constexpr int kHnswPinDisabledStub = 0;
}  // namespace
}  // namespace aster

#endif  // ASTER_ENABLE_HNSW
