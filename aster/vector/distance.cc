// One block of kernels per instruction set, compiled with target attributes, so
// a single binary runs on every CPU. Loops keep four sums going at a time,
// because a fused multiply-add takes several cycles and each one would
// otherwise wait for the one before.

#include "aster/vector/distance.h"

#include <algorithm>
#include <cassert>
#include <cmath>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || \
    defined(_M_IX86)
#define ASTER_HAVE_X86 1
#include <immintrin.h>
#endif

#if defined(__aarch64__) || defined(__ARM_NEON)
#define ASTER_HAVE_NEON 1
#include <arm_neon.h>
#endif

namespace aster {
namespace {

#if defined(ASTER_HAVE_X86)

// --- AVX-512 (16-wide) -----------------------------------------------------

__attribute__((target("avx512f,fma"))) inline float HSum512(__m512 v) {
  return _mm512_reduce_add_ps(v);
}

__attribute__((target("avx512f,fma"))) float L2SquaredAvx512(const float* pa,
                                                             const float* pb,
                                                             size_t n) {
  __m512 acc = _mm512_setzero_ps();
  __m512 acc1 = _mm512_setzero_ps();
  __m512 acc2 = _mm512_setzero_ps();
  __m512 acc3 = _mm512_setzero_ps();
  size_t i = 0;
  for (; i + 64 <= n; i += 64) {
    const __m512 d0 =
        _mm512_sub_ps(_mm512_loadu_ps(pa + i), _mm512_loadu_ps(pb + i));
    const __m512 d1 = _mm512_sub_ps(_mm512_loadu_ps(pa + i + 16),
                                    _mm512_loadu_ps(pb + i + 16));
    const __m512 d2 = _mm512_sub_ps(_mm512_loadu_ps(pa + i + 32),
                                    _mm512_loadu_ps(pb + i + 32));
    const __m512 d3 = _mm512_sub_ps(_mm512_loadu_ps(pa + i + 48),
                                    _mm512_loadu_ps(pb + i + 48));
    acc = _mm512_fmadd_ps(d0, d0, acc);
    acc1 = _mm512_fmadd_ps(d1, d1, acc1);
    acc2 = _mm512_fmadd_ps(d2, d2, acc2);
    acc3 = _mm512_fmadd_ps(d3, d3, acc3);
  }
  acc = _mm512_add_ps(_mm512_add_ps(acc, acc1), _mm512_add_ps(acc2, acc3));
  for (; i + 16 <= n; i += 16) {
    const __m512 va = _mm512_loadu_ps(pa + i);
    const __m512 vb = _mm512_loadu_ps(pb + i);
    const __m512 diff = _mm512_sub_ps(va, vb);
    acc = _mm512_fmadd_ps(diff, diff, acc);
  }
  float sum = HSum512(acc);
  for (; i < n; ++i) {
    const float d = pa[i] - pb[i];
    sum += d * d;
  }
  _mm256_zeroupper();
  return sum;
}

__attribute__((target("avx512f,fma"))) float DotAvx512(const float* pa,
                                                       const float* pb,
                                                       size_t n) {
  __m512 acc = _mm512_setzero_ps();
  __m512 acc1 = _mm512_setzero_ps();
  __m512 acc2 = _mm512_setzero_ps();
  __m512 acc3 = _mm512_setzero_ps();
  size_t i = 0;
  for (; i + 64 <= n; i += 64) {
    acc =
        _mm512_fmadd_ps(_mm512_loadu_ps(pa + i), _mm512_loadu_ps(pb + i), acc);
    acc1 = _mm512_fmadd_ps(_mm512_loadu_ps(pa + i + 16),
                           _mm512_loadu_ps(pb + i + 16), acc1);
    acc2 = _mm512_fmadd_ps(_mm512_loadu_ps(pa + i + 32),
                           _mm512_loadu_ps(pb + i + 32), acc2);
    acc3 = _mm512_fmadd_ps(_mm512_loadu_ps(pa + i + 48),
                           _mm512_loadu_ps(pb + i + 48), acc3);
  }
  acc = _mm512_add_ps(_mm512_add_ps(acc, acc1), _mm512_add_ps(acc2, acc3));
  for (; i + 16 <= n; i += 16) {
    const __m512 va = _mm512_loadu_ps(pa + i);
    const __m512 vb = _mm512_loadu_ps(pb + i);
    acc = _mm512_fmadd_ps(va, vb, acc);
  }
  float sum = HSum512(acc);
  for (; i < n; ++i) sum += pa[i] * pb[i];
  _mm256_zeroupper();
  return sum;
}

// --- AVX2 (8-wide) ---------------------------------------------------------

// Horizontal sum of 8 floats in a YMM register. Must share the AVX2 target
// with callers so __m256 does not cross an ABI boundary.
__attribute__((target("avx2,fma"))) inline float HSum256(__m256 v) {
  const __m128 lo = _mm256_castps256_ps128(v);
  const __m128 hi = _mm256_extractf128_ps(v, 1);
  __m128 sum = _mm_add_ps(lo, hi);
  const __m128 shuf = _mm_movehdup_ps(sum);
  sum = _mm_add_ps(sum, shuf);
  const __m128 dup = _mm_movehl_ps(shuf, sum);
  sum = _mm_add_ss(sum, dup);
  return _mm_cvtss_f32(sum);
}

__attribute__((target("avx2,fma"))) float L2SquaredAvx2(const float* pa,
                                                        const float* pb,
                                                        size_t n) {
  __m256 acc = _mm256_setzero_ps();
  __m256 acc1 = _mm256_setzero_ps();
  __m256 acc2 = _mm256_setzero_ps();
  __m256 acc3 = _mm256_setzero_ps();
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    const __m256 d0 =
        _mm256_sub_ps(_mm256_loadu_ps(pa + i), _mm256_loadu_ps(pb + i));
    const __m256 d1 =
        _mm256_sub_ps(_mm256_loadu_ps(pa + i + 8), _mm256_loadu_ps(pb + i + 8));
    const __m256 d2 = _mm256_sub_ps(_mm256_loadu_ps(pa + i + 16),
                                    _mm256_loadu_ps(pb + i + 16));
    const __m256 d3 = _mm256_sub_ps(_mm256_loadu_ps(pa + i + 24),
                                    _mm256_loadu_ps(pb + i + 24));
    acc = _mm256_fmadd_ps(d0, d0, acc);
    acc1 = _mm256_fmadd_ps(d1, d1, acc1);
    acc2 = _mm256_fmadd_ps(d2, d2, acc2);
    acc3 = _mm256_fmadd_ps(d3, d3, acc3);
  }
  acc = _mm256_add_ps(_mm256_add_ps(acc, acc1), _mm256_add_ps(acc2, acc3));
  for (; i + 8 <= n; i += 8) {
    const __m256 va = _mm256_loadu_ps(pa + i);
    const __m256 vb = _mm256_loadu_ps(pb + i);
    const __m256 diff = _mm256_sub_ps(va, vb);
    acc = _mm256_fmadd_ps(diff, diff, acc);
  }
  float sum = HSum256(acc);
  for (; i < n; ++i) {
    const float d = pa[i] - pb[i];
    sum += d * d;
  }
  // Avoid leaking YMM dirty upper state into SSE-only code on older ABIs.
  _mm256_zeroupper();
  return sum;
}

__attribute__((target("avx2,fma"))) float DotAvx2(const float* pa,
                                                  const float* pb, size_t n) {
  __m256 acc = _mm256_setzero_ps();
  __m256 acc1 = _mm256_setzero_ps();
  __m256 acc2 = _mm256_setzero_ps();
  __m256 acc3 = _mm256_setzero_ps();
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    acc =
        _mm256_fmadd_ps(_mm256_loadu_ps(pa + i), _mm256_loadu_ps(pb + i), acc);
    acc1 = _mm256_fmadd_ps(_mm256_loadu_ps(pa + i + 8),
                           _mm256_loadu_ps(pb + i + 8), acc1);
    acc2 = _mm256_fmadd_ps(_mm256_loadu_ps(pa + i + 16),
                           _mm256_loadu_ps(pb + i + 16), acc2);
    acc3 = _mm256_fmadd_ps(_mm256_loadu_ps(pa + i + 24),
                           _mm256_loadu_ps(pb + i + 24), acc3);
  }
  acc = _mm256_add_ps(_mm256_add_ps(acc, acc1), _mm256_add_ps(acc2, acc3));
  for (; i + 8 <= n; i += 8) {
    const __m256 va = _mm256_loadu_ps(pa + i);
    const __m256 vb = _mm256_loadu_ps(pb + i);
    acc = _mm256_fmadd_ps(va, vb, acc);
  }
  float sum = HSum256(acc);
  for (; i < n; ++i) sum += pa[i] * pb[i];
  _mm256_zeroupper();
  return sum;
}

#endif  // ASTER_HAVE_X86

#if defined(ASTER_HAVE_NEON)

// --- ARM NEON (4-wide) -----------------------------------------------------

inline float HSum128(float32x4_t v) {
  const float32x2_t sum2 = vadd_f32(vget_low_f32(v), vget_high_f32(v));
  return vget_lane_f32(vpadd_f32(sum2, sum2), 0);
}

float L2SquaredNeon(const float* pa, const float* pb, size_t n) {
  float32x4_t acc = vdupq_n_f32(0.0f);
  float32x4_t acc1 = acc, acc2 = acc, acc3 = acc;
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    const float32x4_t d0 = vsubq_f32(vld1q_f32(pa + i), vld1q_f32(pb + i));
    const float32x4_t d1 =
        vsubq_f32(vld1q_f32(pa + i + 4), vld1q_f32(pb + i + 4));
    const float32x4_t d2 =
        vsubq_f32(vld1q_f32(pa + i + 8), vld1q_f32(pb + i + 8));
    const float32x4_t d3 =
        vsubq_f32(vld1q_f32(pa + i + 12), vld1q_f32(pb + i + 12));
    acc = vfmaq_f32(acc, d0, d0);
    acc1 = vfmaq_f32(acc1, d1, d1);
    acc2 = vfmaq_f32(acc2, d2, d2);
    acc3 = vfmaq_f32(acc3, d3, d3);
  }
  acc = vaddq_f32(vaddq_f32(acc, acc1), vaddq_f32(acc2, acc3));
  for (; i + 4 <= n; i += 4) {
    const float32x4_t va = vld1q_f32(pa + i);
    const float32x4_t vb = vld1q_f32(pb + i);
    const float32x4_t diff = vsubq_f32(va, vb);
    acc = vfmaq_f32(acc, diff, diff);
  }
  float sum = HSum128(acc);
  for (; i < n; ++i) {
    const float d = pa[i] - pb[i];
    sum += d * d;
  }
  return sum;
}

float DotNeon(const float* pa, const float* pb, size_t n) {
  float32x4_t acc = vdupq_n_f32(0.0f);
  float32x4_t acc1 = acc, acc2 = acc, acc3 = acc;
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    acc = vfmaq_f32(acc, vld1q_f32(pa + i), vld1q_f32(pb + i));
    acc1 = vfmaq_f32(acc1, vld1q_f32(pa + i + 4), vld1q_f32(pb + i + 4));
    acc2 = vfmaq_f32(acc2, vld1q_f32(pa + i + 8), vld1q_f32(pb + i + 8));
    acc3 = vfmaq_f32(acc3, vld1q_f32(pa + i + 12), vld1q_f32(pb + i + 12));
  }
  acc = vaddq_f32(vaddq_f32(acc, acc1), vaddq_f32(acc2, acc3));
  for (; i + 4 <= n; i += 4) {
    const float32x4_t va = vld1q_f32(pa + i);
    const float32x4_t vb = vld1q_f32(pb + i);
    acc = vfmaq_f32(acc, va, vb);
  }
  float sum = HSum128(acc);
  for (; i < n; ++i) sum += pa[i] * pb[i];
  return sum;
}

#endif  // ASTER_HAVE_NEON

float L1Portable(const float* a, const float* b, size_t n) {
  // Lanes the compiler can turn into SIMD without reordering additions.
  constexpr size_t kLanes = 16;
  float lanes[kLanes] = {};
  size_t i = 0;
  for (; i + kLanes <= n; i += kLanes) {
    for (size_t j = 0; j < kLanes; ++j) {
      lanes[j] += std::fabs(a[i + j] - b[i + j]);
    }
  }
  float sum = 0.0f;
  for (; i < n; ++i) sum += std::fabs(a[i] - b[i]);
  for (size_t width = kLanes / 2; width > 0; width /= 2) {
    for (size_t j = 0; j < width; ++j) lanes[j] += lanes[j + width];
  }
  return sum + lanes[0];
}

#if defined(ASTER_HAVE_X86)
__attribute__((target("avx2,fma"))) float L1Avx2(const float* pa,
                                                 const float* pb, size_t n) {
  // Clearing the sign bit gives the absolute value.
  const __m256 sign = _mm256_set1_ps(-0.0f);
  __m256 acc[4] = {_mm256_setzero_ps(), _mm256_setzero_ps(),
                   _mm256_setzero_ps(), _mm256_setzero_ps()};
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    for (size_t j = 0; j < 4; ++j) {
      const __m256 d = _mm256_sub_ps(_mm256_loadu_ps(pa + i + 8 * j),
                                     _mm256_loadu_ps(pb + i + 8 * j));
      acc[j] = _mm256_add_ps(acc[j], _mm256_andnot_ps(sign, d));
    }
  }
  float sum = HSum256(_mm256_add_ps(_mm256_add_ps(acc[0], acc[1]),
                                    _mm256_add_ps(acc[2], acc[3])));
  for (; i < n; ++i) sum += std::fabs(pa[i] - pb[i]);
  _mm256_zeroupper();
  return sum;
}
#endif

FloatKernel SelectL1() {
#if defined(ASTER_HAVE_X86)
  if (CpuSupportsAvx2()) return &L1Avx2;
#endif
  return &L1Portable;
}

float L2SquaredPortable(const float* a, const float* b, size_t n) {
  return L2SquaredScalar(VectorView(a, n), VectorView(b, n));
}

float DotPortable(const float* a, const float* b, size_t n) {
  return DotScalar(VectorView(a, n), VectorView(b, n));
}

FloatKernel SelectL2() {
#if defined(ASTER_HAVE_X86)
  if (CpuSupportsAvx512()) return &L2SquaredAvx512;
  if (CpuSupportsAvx2()) return &L2SquaredAvx2;
#endif
#if defined(ASTER_HAVE_NEON)
  if (CpuSupportsNeon()) return &L2SquaredNeon;
#endif
  return &L2SquaredPortable;
}

FloatKernel SelectDot() {
#if defined(ASTER_HAVE_X86)
  if (CpuSupportsAvx512()) return &DotAvx512;
  if (CpuSupportsAvx2()) return &DotAvx2;
#endif
#if defined(ASTER_HAVE_NEON)
  if (CpuSupportsNeon()) return &DotNeon;
#endif
  return &DotPortable;
}

// --- One query against four vectors ----------------------------------------
//
// Each vector goes through the same operations in the same order as in the
// single kernel, so the results are the same to the last bit.

template <FloatKernel (*kSelect)()>
void FourSingles(const float* q, const float* const* v, size_t n, float* out) {
  static const FloatKernel kernel = kSelect();
  for (size_t j = 0; j < 4; ++j) out[j] = kernel(q, v[j], n);
}

// Additions left over when n is not a multiple of the SIMD width.
template <bool kL2>
inline float Tail(const float* q, const float* v, size_t i, size_t n,
                  float sum) {
  for (; i < n; ++i) {
    const float d = q[i] - v[i];
    sum += kL2 ? d * d : q[i] * v[i];
  }
  return sum;
}

#if defined(ASTER_HAVE_X86)

template <bool kL2>
__attribute__((target("avx512f,fma"))) inline __m512 Step512(__m512 acc,
                                                             __m512 q,
                                                             const float* v) {
  const __m512 x = _mm512_loadu_ps(v);
  if constexpr (!kL2) return _mm512_fmadd_ps(q, x, acc);
  const __m512 d = _mm512_sub_ps(q, x);
  return _mm512_fmadd_ps(d, d, acc);
}

template <bool kL2>
__attribute__((target("avx512f,fma"))) void FourAvx512(const float* q,
                                                       const float* const* v,
                                                       size_t n, float* out) {
  __m512 acc[4][4];
  for (auto& vector : acc) {
    for (__m512& a : vector) a = _mm512_setzero_ps();
  }
  size_t i = 0;
  for (; i + 64 <= n; i += 64) {
#pragma GCC unroll 4
    for (size_t k = 0; k < 4; ++k) {
      const __m512 x = _mm512_loadu_ps(q + i + 16 * k);
#pragma GCC unroll 4
      for (size_t j = 0; j < 4; ++j) {
        acc[j][k] = Step512<kL2>(acc[j][k], x, v[j] + i + 16 * k);
      }
    }
  }
  for (auto& a : acc) {
    a[0] = _mm512_add_ps(_mm512_add_ps(a[0], a[1]), _mm512_add_ps(a[2], a[3]));
  }
  for (; i + 16 <= n; i += 16) {
    const __m512 x = _mm512_loadu_ps(q + i);
    for (size_t j = 0; j < 4; ++j) {
      acc[j][0] = Step512<kL2>(acc[j][0], x, v[j] + i);
    }
  }
  for (size_t j = 0; j < 4; ++j) {
    out[j] = Tail<kL2>(q, v[j], i, n, HSum512(acc[j][0]));
  }
  _mm256_zeroupper();
}

template <bool kL2>
__attribute__((target("avx2,fma"))) inline __m256 Step256(__m256 acc, __m256 q,
                                                          const float* v) {
  const __m256 x = _mm256_loadu_ps(v);
  if constexpr (!kL2) return _mm256_fmadd_ps(q, x, acc);
  const __m256 d = _mm256_sub_ps(q, x);
  return _mm256_fmadd_ps(d, d, acc);
}

// Two at a time: AVX2 has 16 registers, which four would exceed.
template <bool kL2>
__attribute__((target("avx2,fma"))) inline void TwoAvx2(const float* q,
                                                        const float* const* v,
                                                        size_t n, float* out) {
  __m256 acc[2][4];
  for (auto& vector : acc) {
    for (__m256& a : vector) a = _mm256_setzero_ps();
  }
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
#pragma GCC unroll 4
    for (size_t k = 0; k < 4; ++k) {
      const __m256 x = _mm256_loadu_ps(q + i + 8 * k);
      acc[0][k] = Step256<kL2>(acc[0][k], x, v[0] + i + 8 * k);
      acc[1][k] = Step256<kL2>(acc[1][k], x, v[1] + i + 8 * k);
    }
  }
  for (auto& a : acc) {
    a[0] = _mm256_add_ps(_mm256_add_ps(a[0], a[1]), _mm256_add_ps(a[2], a[3]));
  }
  for (; i + 8 <= n; i += 8) {
    const __m256 x = _mm256_loadu_ps(q + i);
    acc[0][0] = Step256<kL2>(acc[0][0], x, v[0] + i);
    acc[1][0] = Step256<kL2>(acc[1][0], x, v[1] + i);
  }
  out[0] = Tail<kL2>(q, v[0], i, n, HSum256(acc[0][0]));
  out[1] = Tail<kL2>(q, v[1], i, n, HSum256(acc[1][0]));
}

template <bool kL2>
__attribute__((target("avx2,fma"))) void FourAvx2(const float* q,
                                                  const float* const* v,
                                                  size_t n, float* out) {
  TwoAvx2<kL2>(q, v, n, out);
  TwoAvx2<kL2>(q, v + 2, n, out + 2);
  _mm256_zeroupper();
}

#endif  // ASTER_HAVE_X86

#if defined(ASTER_HAVE_NEON)

template <bool kL2>
inline float32x4_t StepNeon(float32x4_t acc, float32x4_t q, const float* v) {
  const float32x4_t x = vld1q_f32(v);
  if constexpr (!kL2) return vfmaq_f32(acc, q, x);
  const float32x4_t d = vsubq_f32(q, x);
  return vfmaq_f32(acc, d, d);
}

template <bool kL2>
void FourNeon(const float* q, const float* const* v, size_t n, float* out) {
  float32x4_t acc[4][4];
  for (auto& vector : acc) {
    for (float32x4_t& a : vector) a = vdupq_n_f32(0.0f);
  }
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
#pragma GCC unroll 4
    for (size_t k = 0; k < 4; ++k) {
      const float32x4_t x = vld1q_f32(q + i + 4 * k);
#pragma GCC unroll 4
      for (size_t j = 0; j < 4; ++j) {
        acc[j][k] = StepNeon<kL2>(acc[j][k], x, v[j] + i + 4 * k);
      }
    }
  }
  for (auto& a : acc) {
    a[0] = vaddq_f32(vaddq_f32(a[0], a[1]), vaddq_f32(a[2], a[3]));
  }
  for (; i + 4 <= n; i += 4) {
    const float32x4_t x = vld1q_f32(q + i);
    for (size_t j = 0; j < 4; ++j) {
      acc[j][0] = StepNeon<kL2>(acc[j][0], x, v[j] + i);
    }
  }
  for (size_t j = 0; j < 4; ++j) {
    out[j] = Tail<kL2>(q, v[j], i, n, HSum128(acc[j][0]));
  }
}

#endif  // ASTER_HAVE_NEON

template <bool kL2>
FloatKernel4 SelectFour() {
#if defined(ASTER_HAVE_X86)
  if (CpuSupportsAvx512()) return &FourAvx512<kL2>;
  if (CpuSupportsAvx2()) return &FourAvx2<kL2>;
#endif
#if defined(ASTER_HAVE_NEON)
  if (CpuSupportsNeon()) return &FourNeon<kL2>;
#endif
  return kL2 ? &FourSingles<SelectL2> : &FourSingles<SelectDot>;
}

}  // namespace

bool CpuSupportsAvx512() {
#if defined(ASTER_HAVE_X86) && (defined(__GNUC__) || defined(__clang__))
  __builtin_cpu_init();
  return __builtin_cpu_supports("avx512f");
#else
  return false;
#endif
}

bool CpuSupportsAvx2() {
#if defined(ASTER_HAVE_X86) && (defined(__GNUC__) || defined(__clang__))
  // GCC may require an explicit init; Clang treats this as a cheap no-op when
  // CPUID state is already populated.
  __builtin_cpu_init();
  return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma");
#else
  return false;
#endif
}

bool CpuSupportsNeon() {
#if defined(ASTER_HAVE_NEON)
  // aarch64 mandates NEON; 32-bit ARM only reaches here when __ARM_NEON is set.
  return true;
#else
  return false;
#endif
}

DistanceBackend ActiveDistanceBackend() {
  if (CpuSupportsAvx512()) return DistanceBackend::kAvx512;
  if (CpuSupportsAvx2()) return DistanceBackend::kAvx2;
  if (CpuSupportsNeon()) return DistanceBackend::kNeon;
  return DistanceBackend::kScalar;
}

float L2SquaredScalar(VectorView a, VectorView b) {
  assert(a.size() == b.size());
  float sum = 0.0f;
  for (size_t i = 0; i < a.size(); ++i) {
    const float d = a[i] - b[i];
    sum += d * d;
  }
  return sum;
}

float DotScalar(VectorView a, VectorView b) {
  assert(a.size() == b.size());
  float sum = 0.0f;
  for (size_t i = 0; i < a.size(); ++i) sum += a[i] * b[i];
  return sum;
}

FloatKernel L2SquaredKernel() {
  static const FloatKernel kernel = SelectL2();
  return kernel;
}

FloatKernel DotKernel() {
  static const FloatKernel kernel = SelectDot();
  return kernel;
}

FloatKernel L1Kernel() {
  static const FloatKernel kernel = SelectL1();
  return kernel;
}

FloatKernel4 KernelFor4(Metric metric) {
  static const FloatKernel4 l2 = SelectFour<true>();
  static const FloatKernel4 dot = SelectFour<false>();
  switch (metric) {
    case Metric::kL2:
    case Metric::kHamming:
      return l2;
    case Metric::kL1:
      return &FourSingles<SelectL1>;
    default:
      return dot;
  }
}

float L1Scalar(VectorView a, VectorView b) {
  assert(a.size() == b.size());
  float sum = 0.0f;
  for (size_t i = 0; i < a.size(); ++i) sum += std::fabs(a[i] - b[i]);
  return sum;
}

float L1(VectorView a, VectorView b) {
  assert(a.size() == b.size());
  return L1Kernel()(a.data(), b.data(), a.size());
}

float L2Squared(VectorView a, VectorView b) {
  assert(a.size() == b.size());
  return L2SquaredKernel()(a.data(), b.data(), a.size());
}

float Dot(VectorView a, VectorView b) {
  assert(a.size() == b.size());
  return DotKernel()(a.data(), b.data(), a.size());
}

float CosineSimilarity(VectorView a, VectorView b) {
  // Cosine = Dot / (|a| |b|); reuse dispatched Dot (+ norms via Dot(x,x)).
  assert(a.size() == b.size());
  const float denom = std::sqrt(Dot(a, a)) * std::sqrt(Dot(b, b));
  if (denom == 0.0f) return 0.0f;
  return Dot(a, b) / denom;
}

float CosineSimilarityPreNorm(VectorView a, float norm_a, VectorView b,
                              float norm_b) {
  assert(a.size() == b.size());
  if (norm_a == 0.0f || norm_b == 0.0f) return 0.0f;
  return Dot(a, b) / (norm_a * norm_b);
}

float Score(Metric metric, VectorView a, VectorView b) {
  switch (metric) {
    case Metric::kL2:
      return -L2Squared(a, b);
    case Metric::kDot:
      return Dot(a, b);
    case Metric::kCosine:
      return CosineSimilarity(a, b);
    case Metric::kL1:
      return -L1(a, b);
    case Metric::kHamming: {
      size_t differing = 0;
      for (size_t i = 0; i < a.size(); ++i) {
        differing += (a[i] > 0.0f) != (b[i] > 0.0f);
      }
      return -static_cast<float>(differing);
    }
    case Metric::kJaccard: {
      size_t set_a = 0, set_b = 0, common = 0;
      for (size_t i = 0; i < a.size(); ++i) {
        set_a += a[i] > 0.0f;
        set_b += b[i] > 0.0f;
        common += a[i] > 0.0f && b[i] > 0.0f;
      }
      return JaccardOf(static_cast<float>(common), static_cast<float>(set_a),
                       static_cast<float>(set_b));
    }
  }
  return 0.0f;
}

float NormalizedScore(Metric metric, float score, uint32_t dimension) {
  constexpr float kPi = 3.14159265358979f;
  switch (metric) {
    case Metric::kL2:
      return 1.0f / (1.0f + std::sqrt(std::max(0.0f, -score)));
    case Metric::kL1:
      return 1.0f / (1.0f - std::min(0.0f, score));
    case Metric::kDot:
      return 0.5f + std::atan(score) / kPi;
    case Metric::kCosine:
      return std::clamp(0.5f + 0.5f * score, 0.0f, 1.0f);
    case Metric::kHamming:
      return dimension == 0 ? 1.0f
                            : 1.0f + score / static_cast<float>(dimension);
    case Metric::kJaccard:
      return score;
  }
  return 0.0f;
}

}  // namespace aster
