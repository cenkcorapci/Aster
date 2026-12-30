#pragma once

// Distances and scores of float32 vectors, and the definition of a score for
// each metric. Encoded vectors are scored in packed_scorer.h.

#include <cstddef>

#include "aster/core/types.h"

namespace aster {

// Distance kernels with runtime SIMD dispatch. Preference order:
//   AVX-512 > AVX2 > NEON > scalar
// Scalar remains the portable fallback and the correctness reference.

enum class DistanceBackend {
  kScalar,
  kNeon,
  kAvx2,
  kAvx512,
};

// CPU feature probes used by dispatch and tests.
bool CpuSupportsAvx512();
bool CpuSupportsAvx2();
bool CpuSupportsNeon();
DistanceBackend ActiveDistanceBackend();

// The dispatched float32 kernels themselves, for loops that score many vectors
// and do not want to resolve the backend on every call.
using FloatKernel = float (*)(const float* a, const float* b, size_t n);
FloatKernel L2SquaredKernel();
FloatKernel DotKernel();
FloatKernel L1Kernel();
// The kernel behind a float metric. Hamming distance is squared L2 distance and
// Jaccard similarity follows from dot products, given vectors of 0 and 1.
inline FloatKernel KernelFor(Metric metric) {
  switch (metric) {
    case Metric::kL2:
    case Metric::kHamming:
      return L2SquaredKernel();
    case Metric::kL1:
      return L1Kernel();
    default:
      return DotKernel();
  }
}

// One query against four vectors at once: gives exactly the scores of four
// calls of the single kernel, faster, because their arithmetic and their cache
// misses overlap.
using FloatKernel4 = void (*)(const float* query, const float* const* vectors,
                              size_t n, float* out);
FloatKernel4 KernelFor4(Metric metric);

// Dispatched public API. Both vectors must have the same size. The cosine of a
// zero vector is 0.
float L2Squared(VectorView a, VectorView b);
float Dot(VectorView a, VectorView b);
float L1(VectorView a, VectorView b);
float CosineSimilarity(VectorView a, VectorView b);
// Fast path when both L2 norms are already known: those of stored vectors are
// kept by the indexes, that of the query is computed once per search.
float CosineSimilarityPreNorm(VectorView a, float norm_a, VectorView b,
                              float norm_b);

// Explicit scalar reference implementations (always available; used by tests
// and as the dispatch fallback).
float L2SquaredScalar(VectorView a, VectorView b);
float DotScalar(VectorView a, VectorView b);
float L1Scalar(VectorView a, VectorView b);

// Uniform "higher is better" score for a metric, so that top-k merging
// across segments and replicas never has to branch on metric direction.
//   kL2     -> -L2Squared
//   kDot    -> Dot
//   kCosine -> CosineSimilarity
//   kL1     -> -L1
//   kHamming, kJaccard -> -differing positions; shared / all set positions,
//                         where a position is set when its value is above 0
float Score(Metric metric, VectorView a, VectorView b);

// Jaccard similarity from bit counts; 1 for two vectors without set bits.
inline float JaccardOf(float common, float set_a, float set_b) {
  const float all = set_a + set_b - common;
  return all > 0.0f ? common / all : 1.0f;
}

// Maps a score to 0..1, keeping the order, so that scores of different metrics
// can be added up: cosine (1 + s) / 2, dot 1/2 + atan(s) / pi, hamming the
// share of equal positions, jaccard unchanged, l1 and l2 1 / (1 + distance)
// with the plain, not squared, L2 distance.
float NormalizedScore(Metric metric, float score, uint32_t dimension);

}  // namespace aster
