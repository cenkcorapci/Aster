#pragma once

// The configuration of the vectors of a collection: kind of index, metric and
// encoding of each. aster/db turns its options into these. See
// docs/indexing.md, sections 1.2 and 4.4.

#include <cstdint>
#include <string>

#include "aster/core/features.h"
#include "aster/core/types.h"
#include "aster/vector/vector_encoding.h"

#if ASTER_ENABLE_HNSW
#include "aster/index/hnsw_graph.h"
#endif

namespace aster {

// How a sealed segment finds near vectors without comparing them all.
enum class IndexKind : uint8_t {
  kHnsw,  // graph: fastest, about 8 * M bytes per vector
  kIvf,   // lists of near vectors: 4 bytes per vector, quick to build
  kFlat,  // none: always exact, reads every vector
};

struct IvfParams {
  uint32_t lists = 0;   // per segment; 0 = square root of its vectors
  uint32_t probes = 0;  // lists read per search; 0 = a tenth, at least 8
};

// One of the named vectors rows may have, or their only, unnamed one.
struct VectorField {
  std::string name;
  uint32_t dimension = 0;
  Metric metric = Metric::kCosine;
  // Bit metrics always use kBits, and only they do.
  VectorEncoding encoding = VectorEncoding::kFloat32;
  IndexKind index = IndexKind::kHnsw;
#if ASTER_ENABLE_HNSW
  HnswParams hnsw{};
#endif
  IvfParams ivf{};
};

}  // namespace aster
