// First the portable versions, then those for NEON, then AVX2, AVX-512 and
// F16C. SelectKernels() at the end picks one of each kind. Functions with a
// target attribute may only run after the CPU was asked for that feature. The
// portable int10 decoder is public and among the functions after it.

#include "aster/vector/code_kernels.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "aster/vector/vector_encoding.h"

#if defined(__x86_64__) || defined(_M_X64)
#define ASTER_CODES_X86 1
#include <immintrin.h>
#elif defined(__aarch64__) && defined(__BYTE_ORDER__) && \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define ASTER_CODES_NEON 1
#include <arm_neon.h>
// SDOT is optional before Armv8.4 (Cortex-A72 in a Raspberry Pi 4 lacks it),
// so it is compiled per function and selected at run time.
#if defined(__ARM_FEATURE_DOTPROD)
#define ASTER_DOTPROD_FN
#elif defined(__clang__)
#define ASTER_DOTPROD_FN __attribute__((target("dotprod")))
#else
#define ASTER_DOTPROD_FN __attribute__((target("arch=armv8.2-a+dotprod")))
#endif
#if !defined(__ARM_FEATURE_DOTPROD) && defined(__linux__)
#include <sys/auxv.h>
#ifndef HWCAP_ASIMDDP
#define HWCAP_ASIMDDP (1 << 20)
#endif
#endif
#endif

namespace aster {
namespace {

// 127^2 * 2^16 fits an int32 lane with room to spare; longer vectors are summed
// block by block in 64 bits.
constexpr size_t kInt8Block = size_t{1} << 16;

struct Dot32 {
  int32_t dot;
  int32_t norm2;
};

Dot32 DotNormScalar32(const int8_t* a, const int8_t* b, size_t n) {
  Dot32 r{0, 0};
  for (size_t i = 0; i < n; ++i) {
    const int32_t y = b[i];
    r.dot += static_cast<int32_t>(a[i]) * y;
    r.norm2 += y * y;
  }
  return r;
}

int32_t DotScalar32(const int8_t* a, const int8_t* b, size_t n) {
  int32_t sum = 0;
  for (size_t i = 0; i < n; ++i) sum += static_cast<int32_t>(a[i]) * b[i];
  return sum;
}

[[maybe_unused]] float I8L2Scalar(const float* q, float scale, const int8_t* c,
                                  size_t n) {
  float sum = 0.0f;
  for (size_t i = 0; i < n; ++i) {
    const float d = q[i] - scale * static_cast<float>(c[i]);
    sum += d * d;
  }
  return sum;
}

[[maybe_unused]] float I8FloatDotScalar(const float* q, const int8_t* c,
                                        size_t n) {
  float sum = 0.0f;
  for (size_t i = 0; i < n; ++i) sum += q[i] * static_cast<float>(c[i]);
  return sum;
}

uint32_t HammingPortable(const uint8_t* a, const uint8_t* b, size_t bytes) {
  uint32_t sum = 0;
  size_t i = 0;
  for (; i + 8 <= bytes; i += 8) {
    uint64_t x, y;
    std::memcpy(&x, a + i, 8);
    std::memcpy(&y, b + i, 8);
    sum += static_cast<uint32_t>(__builtin_popcountll(x ^ y));
  }
  for (; i < bytes; ++i) {
    sum += static_cast<uint32_t>(
        __builtin_popcount(static_cast<unsigned>(a[i] ^ b[i])));
  }
  return sum;
}

uint32_t CommonBitsPortable(const uint8_t* a, const uint8_t* b, size_t bytes) {
  uint32_t sum = 0;
  size_t i = 0;
  for (; i + 8 <= bytes; i += 8) {
    uint64_t x, y;
    std::memcpy(&x, a + i, 8);
    std::memcpy(&y, b + i, 8);
    sum += static_cast<uint32_t>(__builtin_popcountll(x & y));
  }
  for (; i < bytes; ++i) {
    sum += static_cast<uint32_t>(
        __builtin_popcount(static_cast<unsigned>(a[i] & b[i])));
  }
  return sum;
}

inline float LoadF16(const uint8_t* codes, size_t i) {
  return Float16BitsToFloat32(static_cast<uint16_t>(
      codes[2 * i] | (static_cast<uint16_t>(codes[2 * i + 1]) << 8)));
}

[[maybe_unused]] float F16L2Scalar(const float* q, const uint8_t* c, size_t n) {
  float sum = 0.0f;
  for (size_t i = 0; i < n; ++i) {
    const float d = q[i] - LoadF16(c, i);
    sum += d * d;
  }
  return sum;
}

[[maybe_unused]] float F16DotScalar(const float* q, const uint8_t* c,
                                    size_t n) {
  float sum = 0.0f;
  for (size_t i = 0; i < n; ++i) sum += q[i] * LoadF16(c, i);
  return sum;
}

// The last n % 16 values, filled up with zeros, which add nothing to a dot
// product or a distance.
struct F16Tail {
  float q[16] = {};
  uint8_t c[4][32] = {};
  F16Tail(const float* query, const uint8_t* const* codes, size_t count,
          size_t begin, size_t n) {
    std::memcpy(q, query + begin, (n - begin) * sizeof(float));
    for (size_t j = 0; j < count; ++j) {
      std::memcpy(c[j], codes[j] + 2 * begin, (n - begin) * 2);
    }
  }
};

template <float (*kOne)(const float*, const uint8_t*, size_t), size_t kCount>
[[maybe_unused]] void F16Singles(const float* q, const uint8_t* const* c,
                                 size_t n, float* out) {
  for (size_t j = 0; j < kCount; ++j) out[j] = kOne(q, c[j], n);
}

[[maybe_unused]] void F16DecodeScalar(const uint8_t* c, size_t n, float* out) {
  for (size_t i = 0; i < n; ++i) out[i] = LoadF16(c, i);
}

// The dimensions of int10 codes from `i` on, one at a time.
[[maybe_unused]] void Int10DecodeRest(float step, const int8_t* codes,
                                      const uint8_t* extras, size_t i, size_t n,
                                      float* out) {
  for (; i < n; ++i) {
    const int extra = extras[i / 4] >> (2 * (i % 4)) & 3;
    out[i] = step * static_cast<float>(4 * codes[i] + extra - 2);
  }
}

#if defined(ASTER_CODES_NEON)

void Int10DecodeNeon(float scale, const int8_t* codes, const uint8_t* extras,
                     size_t n, float* out) {
  // Each of 4 bytes of extras four times over, then each copy shifted down to
  // its 2 bits.
  static constexpr uint8_t kRepeat[16] = {0, 0, 0, 0, 1, 1, 1, 1,
                                          2, 2, 2, 2, 3, 3, 3, 3};
  static constexpr int8_t kShift[16] = {0, -2, -4, -6, 0, -2, -4, -6,
                                        0, -2, -4, -6, 0, -2, -4, -6};
  const uint8x16_t repeat = vld1q_u8(kRepeat);
  const int8x16_t shift = vld1q_s8(kShift);
  const float step = scale / 4.0f;
  const auto put = [step](int16x8_t u, float* to) {
    vst1q_f32(to, vmulq_n_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(u))), step));
    vst1q_f32(to + 4, vmulq_n_f32(vcvtq_f32_s32(vmovl_high_s16(u)), step));
  };
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    uint32_t bits;
    std::memcpy(&bits, extras + i / 4, 4);
    const uint8x16_t bytes =
        vqtbl1q_u8(vreinterpretq_u8_u32(vdupq_n_u32(bits)), repeat);
    const int8x16_t extra =
        vreinterpretq_s8_u8(vandq_u8(vshlq_u8(bytes, shift), vdupq_n_u8(3)));
    const int8x16_t rest = vsubq_s8(extra, vdupq_n_s8(2));
    const int8x16_t c = vld1q_s8(codes + i);
    put(vaddw_s8(vshll_n_s8(vget_low_s8(c), 2), vget_low_s8(rest)), out + i);
    put(vaddw_high_s8(vshll_high_n_s8(c, 2), rest), out + i + 8);
  }
  Int10DecodeRest(step, codes, extras, i, n, out);
}

Dot32 DotNormNeon(const int8_t* a, const int8_t* b, size_t n) {
  int32x4_t dot = vdupq_n_s32(0), norm = vdupq_n_s32(0);
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    const int8x16_t x = vld1q_s8(a + i);
    const int8x16_t y = vld1q_s8(b + i);
    // Two products of codes in [-127, 127] fit an int16 lane.
    int16x8_t d = vmull_s8(vget_low_s8(x), vget_low_s8(y));
    d = vmlal_high_s8(d, x, y);
    int16x8_t m = vmull_s8(vget_low_s8(y), vget_low_s8(y));
    m = vmlal_high_s8(m, y, y);
    dot = vpadalq_s16(dot, d);
    norm = vpadalq_s16(norm, m);
  }
  Dot32 r = DotNormScalar32(a + i, b + i, n - i);
  r.dot += vaddvq_s32(dot);
  r.norm2 += vaddvq_s32(norm);
  return r;
}

int32_t DotNeon(const int8_t* a, const int8_t* b, size_t n) {
  int32x4_t dot = vdupq_n_s32(0);
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    const int8x16_t x = vld1q_s8(a + i);
    const int8x16_t y = vld1q_s8(b + i);
    int16x8_t d = vmull_s8(vget_low_s8(x), vget_low_s8(y));
    d = vmlal_high_s8(d, x, y);
    dot = vpadalq_s16(dot, d);
  }
  return vaddvq_s32(dot) + DotScalar32(a + i, b + i, n - i);
}

ASTER_DOTPROD_FN Dot32 DotNormDotprod(const int8_t* a, const int8_t* b,
                                      size_t n) {
  int32x4_t d0 = vdupq_n_s32(0), d1 = d0, d2 = d0, d3 = d0;
  int32x4_t m0 = d0, m1 = d0, m2 = d0, m3 = d0;
  size_t i = 0;
  for (; i + 64 <= n; i += 64) {
    const int8x16_t y0 = vld1q_s8(b + i);
    const int8x16_t y1 = vld1q_s8(b + i + 16);
    const int8x16_t y2 = vld1q_s8(b + i + 32);
    const int8x16_t y3 = vld1q_s8(b + i + 48);
    d0 = vdotq_s32(d0, vld1q_s8(a + i), y0);
    d1 = vdotq_s32(d1, vld1q_s8(a + i + 16), y1);
    d2 = vdotq_s32(d2, vld1q_s8(a + i + 32), y2);
    d3 = vdotq_s32(d3, vld1q_s8(a + i + 48), y3);
    m0 = vdotq_s32(m0, y0, y0);
    m1 = vdotq_s32(m1, y1, y1);
    m2 = vdotq_s32(m2, y2, y2);
    m3 = vdotq_s32(m3, y3, y3);
  }
  for (; i + 16 <= n; i += 16) {
    const int8x16_t y = vld1q_s8(b + i);
    d0 = vdotq_s32(d0, vld1q_s8(a + i), y);
    m0 = vdotq_s32(m0, y, y);
  }
  Dot32 r = DotNormScalar32(a + i, b + i, n - i);
  r.dot += vaddvq_s32(vaddq_s32(vaddq_s32(d0, d1), vaddq_s32(d2, d3)));
  r.norm2 += vaddvq_s32(vaddq_s32(vaddq_s32(m0, m1), vaddq_s32(m2, m3)));
  return r;
}

ASTER_DOTPROD_FN int32_t DotDotprod(const int8_t* a, const int8_t* b,
                                    size_t n) {
  int32x4_t d0 = vdupq_n_s32(0), d1 = d0, d2 = d0, d3 = d0;
  size_t i = 0;
  for (; i + 64 <= n; i += 64) {
    d0 = vdotq_s32(d0, vld1q_s8(a + i), vld1q_s8(b + i));
    d1 = vdotq_s32(d1, vld1q_s8(a + i + 16), vld1q_s8(b + i + 16));
    d2 = vdotq_s32(d2, vld1q_s8(a + i + 32), vld1q_s8(b + i + 32));
    d3 = vdotq_s32(d3, vld1q_s8(a + i + 48), vld1q_s8(b + i + 48));
  }
  for (; i + 16 <= n; i += 16) {
    d0 = vdotq_s32(d0, vld1q_s8(a + i), vld1q_s8(b + i));
  }
  return vaddvq_s32(vaddq_s32(vaddq_s32(d0, d1), vaddq_s32(d2, d3))) +
         DotScalar32(a + i, b + i, n - i);
}

inline float32x4x4_t LoadI8x16(const int8_t* p) {
  const int8x16_t c = vld1q_s8(p);
  const int16x8_t lo = vmovl_s8(vget_low_s8(c));
  const int16x8_t hi = vmovl_high_s8(c);
  return {{vcvtq_f32_s32(vmovl_s16(vget_low_s16(lo))),
           vcvtq_f32_s32(vmovl_high_s16(lo)),
           vcvtq_f32_s32(vmovl_s16(vget_low_s16(hi))),
           vcvtq_f32_s32(vmovl_high_s16(hi))}};
}

float I8L2Neon(const float* q, float scale, const int8_t* c, size_t n) {
  float32x4_t s0 = vdupq_n_f32(0), s1 = s0, s2 = s0, s3 = s0;
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    const float32x4x4_t v = LoadI8x16(c + i);
    const float32x4_t d0 = vfmsq_n_f32(vld1q_f32(q + i), v.val[0], scale);
    const float32x4_t d1 = vfmsq_n_f32(vld1q_f32(q + i + 4), v.val[1], scale);
    const float32x4_t d2 = vfmsq_n_f32(vld1q_f32(q + i + 8), v.val[2], scale);
    const float32x4_t d3 = vfmsq_n_f32(vld1q_f32(q + i + 12), v.val[3], scale);
    s0 = vfmaq_f32(s0, d0, d0);
    s1 = vfmaq_f32(s1, d1, d1);
    s2 = vfmaq_f32(s2, d2, d2);
    s3 = vfmaq_f32(s3, d3, d3);
  }
  return vaddvq_f32(vaddq_f32(vaddq_f32(s0, s1), vaddq_f32(s2, s3))) +
         I8L2Scalar(q + i, scale, c + i, n - i);
}

float I8FloatDotNeon(const float* q, const int8_t* c, size_t n) {
  float32x4_t s0 = vdupq_n_f32(0), s1 = s0, s2 = s0, s3 = s0;
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    const float32x4x4_t v = LoadI8x16(c + i);
    s0 = vfmaq_f32(s0, vld1q_f32(q + i), v.val[0]);
    s1 = vfmaq_f32(s1, vld1q_f32(q + i + 4), v.val[1]);
    s2 = vfmaq_f32(s2, vld1q_f32(q + i + 8), v.val[2]);
    s3 = vfmaq_f32(s3, vld1q_f32(q + i + 12), v.val[3]);
  }
  return vaddvq_f32(vaddq_f32(vaddq_f32(s0, s1), vaddq_f32(s2, s3))) +
         I8FloatDotScalar(q + i, c + i, n - i);
}

inline void LoadF16x8(const uint8_t* p, float32x4_t* lo, float32x4_t* hi) {
  const float16x8_t h = vreinterpretq_f16_u8(vld1q_u8(p));
  *lo = vcvt_f32_f16(vget_low_f16(h));
  *hi = vcvt_high_f32_f16(h);
}

// kCount vectors at a time. Every count gives the same results.
template <bool kL2, size_t kCount>
void F16Neon(const float* q, const uint8_t* const* c, size_t n, float* out) {
  float32x4_t acc[kCount][4];
  for (auto& vector : acc) {
    for (float32x4_t& a : vector) a = vdupq_n_f32(0);
  }
  const auto step = [&acc](const float* x, const auto& row, size_t at) {
#pragma GCC unroll 2
    for (size_t half = 0; half < 2; ++half) {
      const float32x4_t q0 = vld1q_f32(x + 8 * half);
      const float32x4_t q1 = vld1q_f32(x + 8 * half + 4);
#pragma GCC unroll 4
      for (size_t j = 0; j < kCount; ++j) {
        float32x4_t& a0 = acc[j][2 * half];
        float32x4_t& a1 = acc[j][2 * half + 1];
        float32x4_t v0, v1;
        LoadF16x8(row(j) + at + 16 * half, &v0, &v1);
        if constexpr (kL2) {
          v0 = vsubq_f32(q0, v0);
          v1 = vsubq_f32(q1, v1);
          a0 = vfmaq_f32(a0, v0, v0);
          a1 = vfmaq_f32(a1, v1, v1);
        } else {
          a0 = vfmaq_f32(a0, q0, v0);
          a1 = vfmaq_f32(a1, q1, v1);
        }
      }
    }
  };
  size_t i = 0;
  for (; i + 16 <= n; i += 16)
    step(q + i, [c](size_t j) { return c[j]; }, 2 * i);
  if (i < n) {
    const F16Tail tail(q, c, kCount, i, n);
    step(tail.q, [&tail](size_t j) { return tail.c[j]; }, 0);
  }
  for (size_t j = 0; j < kCount; ++j) {
    out[j] = vaddvq_f32(vaddq_f32(vaddq_f32(acc[j][0], acc[j][1]),
                                  vaddq_f32(acc[j][2], acc[j][3])));
  }
}

void F16DecodeNeon(const uint8_t* c, size_t n, float* out) {
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    float32x4_t lo, hi;
    LoadF16x8(c + 2 * i, &lo, &hi);
    vst1q_f32(out + i, lo);
    vst1q_f32(out + i + 4, hi);
  }
  F16DecodeScalar(c + 2 * i, n - i, out + i);
}

bool CpuHasDotprod() {
#if defined(__ARM_FEATURE_DOTPROD)
  return true;
#elif defined(__linux__)
  return (getauxval(AT_HWCAP) & HWCAP_ASIMDDP) != 0;
#else
  return false;
#endif
}

#endif  // ASTER_CODES_NEON

#if defined(ASTER_CODES_X86)

__attribute__((target("avx2"))) inline int32_t HSum256i(__m256i v) {
  __m128i s =
      _mm_add_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1));
  s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(1, 0, 3, 2)));
  s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(2, 3, 0, 1)));
  return _mm_cvtsi128_si32(s);
}

// PMADDUBSW wants unsigned * signed: use |a| * (b * sign(a)). With codes in
// [-127, 127] the pairwise int16 sums stay below 32767.
__attribute__((target("avx2"))) Dot32 DotNormAvx2(const int8_t* a,
                                                  const int8_t* b, size_t n) {
  const __m256i ones = _mm256_set1_epi16(1);
  __m256i dot = _mm256_setzero_si256();
  __m256i norm = _mm256_setzero_si256();
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    const __m256i x =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i));
    const __m256i y =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i));
    const __m256i d =
        _mm256_maddubs_epi16(_mm256_abs_epi8(x), _mm256_sign_epi8(y, x));
    const __m256i ay = _mm256_abs_epi8(y);
    const __m256i m = _mm256_maddubs_epi16(ay, ay);
    dot = _mm256_add_epi32(dot, _mm256_madd_epi16(d, ones));
    norm = _mm256_add_epi32(norm, _mm256_madd_epi16(m, ones));
  }
  Dot32 r = DotNormScalar32(a + i, b + i, n - i);
  r.dot += HSum256i(dot);
  r.norm2 += HSum256i(norm);
  _mm256_zeroupper();
  return r;
}

__attribute__((target("avx2"))) int32_t DotAvx2(const int8_t* a,
                                                const int8_t* b, size_t n) {
  const __m256i ones = _mm256_set1_epi16(1);
  __m256i dot = _mm256_setzero_si256();
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    const __m256i x =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i));
    const __m256i y =
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i));
    const __m256i d =
        _mm256_maddubs_epi16(_mm256_abs_epi8(x), _mm256_sign_epi8(y, x));
    dot = _mm256_add_epi32(dot, _mm256_madd_epi16(d, ones));
  }
  const int32_t sum = HSum256i(dot) + DotScalar32(a + i, b + i, n - i);
  _mm256_zeroupper();
  return sum;
}

// The same trick for VPDPBUSD, which adds four products per 32-bit lane without
// a 16-bit step in between. A mask takes the last n % 64 codes, so there is no
// scalar rest.
#define ASTER_VNNI_FN \
  __attribute__((target("avx512f,avx512bw,avx512vl,avx512vnni")))

ASTER_VNNI_FN Dot32 DotNormVnni(const int8_t* a, const int8_t* b, size_t n) {
  const __m512i zero = _mm512_setzero_si512();
  __m512i dot = zero, norm = zero;
  for (size_t i = 0; i < n; i += 64) {
    const size_t left = n - i;
    const __mmask64 lanes = left >= 64 ? ~0ull : (1ull << left) - 1;
    const __m512i x = _mm512_maskz_loadu_epi8(lanes, a + i);
    const __m512i y = _mm512_maskz_loadu_epi8(lanes, b + i);
    const __m512i signed_y =
        _mm512_mask_sub_epi8(y, _mm512_movepi8_mask(x), zero, y);
    const __m512i ay = _mm512_abs_epi8(y);
    dot = _mm512_dpbusd_epi32(dot, _mm512_abs_epi8(x), signed_y);
    norm = _mm512_dpbusd_epi32(norm, ay, ay);
  }
  const Dot32 r{_mm512_reduce_add_epi32(dot), _mm512_reduce_add_epi32(norm)};
  _mm256_zeroupper();
  return r;
}

ASTER_VNNI_FN int32_t DotVnni(const int8_t* a, const int8_t* b, size_t n) {
  const __m512i zero = _mm512_setzero_si512();
  __m512i dot = zero;
  for (size_t i = 0; i < n; i += 64) {
    const size_t left = n - i;
    const __mmask64 lanes = left >= 64 ? ~0ull : (1ull << left) - 1;
    const __m512i x = _mm512_maskz_loadu_epi8(lanes, a + i);
    const __m512i y = _mm512_maskz_loadu_epi8(lanes, b + i);
    const __m512i signed_y =
        _mm512_mask_sub_epi8(y, _mm512_movepi8_mask(x), zero, y);
    dot = _mm512_dpbusd_epi32(dot, _mm512_abs_epi8(x), signed_y);
  }
  const int32_t sum = _mm512_reduce_add_epi32(dot);
  _mm256_zeroupper();
  return sum;
}

#define ASTER_F16C_FN __attribute__((target("avx2,fma,f16c")))

ASTER_F16C_FN inline float HSum256f(__m256 v) {
  __m128 s = _mm_add_ps(_mm256_castps256_ps128(v), _mm256_extractf128_ps(v, 1));
  s = _mm_add_ps(s, _mm_movehl_ps(s, s));
  s = _mm_add_ss(s, _mm_movehdup_ps(s));
  return _mm_cvtss_f32(s);
}

ASTER_F16C_FN inline __m256 LoadF16x8(const uint8_t* p) {
  return _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)));
}

template <bool kL2>
ASTER_F16C_FN inline void StepF16c(const float* q, const uint8_t* c,
                                   __m256* acc) {
  for (size_t half = 0; half < 2; ++half) {
    const __m256 x = _mm256_loadu_ps(q + 8 * half);
    const __m256 v = LoadF16x8(c + 16 * half);
    if constexpr (kL2) {
      const __m256 d = _mm256_sub_ps(x, v);
      acc[half] = _mm256_fmadd_ps(d, d, acc[half]);
    } else {
      acc[half] = _mm256_fmadd_ps(x, v, acc[half]);
    }
  }
}

// kCount vectors at a time. Every count gives the same results.
template <bool kL2, size_t kCount>
ASTER_F16C_FN void F16F16c(const float* q, const uint8_t* const* c, size_t n,
                           float* out) {
  __m256 acc[kCount][2];
  for (auto& a : acc) a[0] = a[1] = _mm256_setzero_ps();
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
#pragma GCC unroll 4
    for (size_t j = 0; j < kCount; ++j) {
      StepF16c<kL2>(q + i, c[j] + 2 * i, acc[j]);
    }
  }
  if (i < n) {
    const F16Tail tail(q, c, kCount, i, n);
    for (size_t j = 0; j < kCount; ++j) {
      StepF16c<kL2>(tail.q, tail.c[j], acc[j]);
    }
  }
  for (size_t j = 0; j < kCount; ++j) {
    out[j] = HSum256f(_mm256_add_ps(acc[j][0], acc[j][1]));
  }
  _mm256_zeroupper();
}

ASTER_F16C_FN void F16DecodeF16c(const uint8_t* c, size_t n, float* out) {
  size_t i = 0;
  for (; i + 8 <= n; i += 8) _mm256_storeu_ps(out + i, LoadF16x8(c + 2 * i));
  _mm256_zeroupper();
  F16DecodeScalar(c + 2 * i, n - i, out + i);
}

ASTER_F16C_FN inline __m256 LoadI8x8(const int8_t* p) {
  return _mm256_cvtepi32_ps(_mm256_cvtepi8_epi32(
      _mm_loadl_epi64(reinterpret_cast<const __m128i*>(p))));
}

ASTER_F16C_FN float I8L2Avx2(const float* q, float scale, const int8_t* c,
                             size_t n) {
  const __m256 k = _mm256_set1_ps(scale);
  __m256 s0 = _mm256_setzero_ps(), s1 = s0;
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    const __m256 d0 =
        _mm256_fnmadd_ps(k, LoadI8x8(c + i), _mm256_loadu_ps(q + i));
    const __m256 d1 =
        _mm256_fnmadd_ps(k, LoadI8x8(c + i + 8), _mm256_loadu_ps(q + i + 8));
    s0 = _mm256_fmadd_ps(d0, d0, s0);
    s1 = _mm256_fmadd_ps(d1, d1, s1);
  }
  const float sum = HSum256f(_mm256_add_ps(s0, s1));
  _mm256_zeroupper();
  return sum + I8L2Scalar(q + i, scale, c + i, n - i);
}

ASTER_F16C_FN float I8FloatDotAvx2(const float* q, const int8_t* c, size_t n) {
  __m256 s0 = _mm256_setzero_ps(), s1 = s0;
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    s0 = _mm256_fmadd_ps(_mm256_loadu_ps(q + i), LoadI8x8(c + i), s0);
    s1 = _mm256_fmadd_ps(_mm256_loadu_ps(q + i + 8), LoadI8x8(c + i + 8), s1);
  }
  const float sum = HSum256f(_mm256_add_ps(s0, s1));
  _mm256_zeroupper();
  return sum + I8FloatDotScalar(q + i, c + i, n - i);
}

// 8 dimensions at a time: their 16 bits of extras go to every lane, and each
// lane shifts out its own two.
__attribute__((target("avx2"))) void Int10DecodeAvx2(float scale,
                                                     const int8_t* codes,
                                                     const uint8_t* extras,
                                                     size_t n, float* out) {
  const float step = scale / 4.0f;
  const __m256 k = _mm256_set1_ps(step);
  const __m256i shift = _mm256_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14);
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint16_t bits;
    std::memcpy(&bits, extras + i / 4, 2);
    const __m256i extra =
        _mm256_and_si256(_mm256_srlv_epi32(_mm256_set1_epi32(bits), shift),
                         _mm256_set1_epi32(3));
    const __m256i c = _mm256_cvtepi8_epi32(
        _mm_loadl_epi64(reinterpret_cast<const __m128i*>(codes + i)));
    const __m256i u = _mm256_add_epi32(
        _mm256_slli_epi32(c, 2), _mm256_sub_epi32(extra, _mm256_set1_epi32(2)));
    _mm256_storeu_ps(out + i, _mm256_mul_ps(k, _mm256_cvtepi32_ps(u)));
  }
  _mm256_zeroupper();
  Int10DecodeRest(step, codes, extras, i, n, out);
}

// The same, 16 dimensions and 32 bits of extras at a time.
__attribute__((target("avx512f"))) void Int10DecodeAvx512(float scale,
                                                          const int8_t* codes,
                                                          const uint8_t* extras,
                                                          size_t n,
                                                          float* out) {
  const float step = scale / 4.0f;
  const __m512 k = _mm512_set1_ps(step);
  const __m512i shift = _mm512_setr_epi32(0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20,
                                          22, 24, 26, 28, 30);
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    uint32_t bits;
    std::memcpy(&bits, extras + i / 4, 4);
    const __m512i extra = _mm512_and_si512(
        _mm512_srlv_epi32(_mm512_set1_epi32(static_cast<int>(bits)), shift),
        _mm512_set1_epi32(3));
    const __m512i c = _mm512_cvtepi8_epi32(
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(codes + i)));
    const __m512i u = _mm512_add_epi32(
        _mm512_slli_epi32(c, 2), _mm512_sub_epi32(extra, _mm512_set1_epi32(2)));
    _mm512_storeu_ps(out + i, _mm512_mul_ps(k, _mm512_cvtepi32_ps(u)));
  }
  _mm256_zeroupper();
  Int10DecodeRest(step, codes, extras, i, n, out);
}

// The portable loops again, compiled with the POPCNT instruction.
__attribute__((target("popcnt"))) uint32_t HammingPopcnt(const uint8_t* a,
                                                         const uint8_t* b,
                                                         size_t bytes) {
  uint32_t sum = 0;
  size_t i = 0;
  for (; i + 8 <= bytes; i += 8) {
    uint64_t x, y;
    std::memcpy(&x, a + i, 8);
    std::memcpy(&y, b + i, 8);
    sum += static_cast<uint32_t>(__builtin_popcountll(x ^ y));
  }
  for (; i < bytes; ++i) {
    sum += static_cast<uint32_t>(
        __builtin_popcount(static_cast<unsigned>(a[i] ^ b[i])));
  }
  return sum;
}

__attribute__((target("popcnt"))) uint32_t CommonBitsPopcnt(const uint8_t* a,
                                                            const uint8_t* b,
                                                            size_t bytes) {
  uint32_t sum = 0;
  size_t i = 0;
  for (; i + 8 <= bytes; i += 8) {
    uint64_t x, y;
    std::memcpy(&x, a + i, 8);
    std::memcpy(&y, b + i, 8);
    sum += static_cast<uint32_t>(__builtin_popcountll(x & y));
  }
  for (; i < bytes; ++i) {
    sum += static_cast<uint32_t>(
        __builtin_popcount(static_cast<unsigned>(a[i] & b[i])));
  }
  return sum;
}

#endif  // ASTER_CODES_X86

// One function of each kind. The defaults run on any CPU.
struct Kernels {
  Dot32 (*dot_norm)(const int8_t*, const int8_t*, size_t) = &DotNormScalar32;
  int32_t (*dot)(const int8_t*, const int8_t*, size_t) = &DotScalar32;
  const char* int8_name = "scalar";
  float (*i8_l2)(const float*, float, const int8_t*, size_t) = &I8L2Scalar;
  float (*i8_float_dot)(const float*, const int8_t*,
                        size_t) = &I8FloatDotScalar;
  using F16Kernel = void (*)(const float*, const uint8_t* const*, size_t,
                             float*);
  F16Kernel f16_l2 = &F16Singles<&F16L2Scalar, 1>;
  F16Kernel f16_dot = &F16Singles<&F16DotScalar, 1>;
  F16Kernel f16_l2_4 = &F16Singles<&F16L2Scalar, 4>;
  F16Kernel f16_dot_4 = &F16Singles<&F16DotScalar, 4>;
  void (*f16_decode)(const uint8_t*, size_t, float*) = &F16DecodeScalar;
  void (*i10_decode)(float, const int8_t*, const uint8_t*, size_t,
                     float*) = &Int10DecodeScalar;
  uint32_t (*hamming)(const uint8_t*, const uint8_t*,
                      size_t) = &HammingPortable;
  uint32_t (*common)(const uint8_t*, const uint8_t*,
                     size_t) = &CommonBitsPortable;
};

Kernels SelectKernels() {
  Kernels k;
#if defined(ASTER_CODES_NEON)
  k.i8_l2 = &I8L2Neon;
  k.i8_float_dot = &I8FloatDotNeon;
  k.f16_l2 = &F16Neon<true, 1>;
  k.f16_dot = &F16Neon<false, 1>;
  k.f16_l2_4 = &F16Neon<true, 4>;
  k.f16_dot_4 = &F16Neon<false, 4>;
  k.f16_decode = &F16DecodeNeon;
  k.i10_decode = &Int10DecodeNeon;
  if (CpuHasDotprod()) {
    k.dot_norm = &DotNormDotprod;
    k.dot = &DotDotprod;
    k.int8_name = "neon-dotprod";
  } else {
    k.dot_norm = &DotNormNeon;
    k.dot = &DotNeon;
    k.int8_name = "neon";
  }
#elif defined(ASTER_CODES_X86)
  __builtin_cpu_init();
  if (__builtin_cpu_supports("popcnt")) {
    k.hamming = &HammingPopcnt;
    k.common = &CommonBitsPopcnt;
  }
  if (__builtin_cpu_supports("avx2")) {
    k.dot_norm = &DotNormAvx2;
    k.dot = &DotAvx2;
    k.int8_name = "avx2";
    k.i10_decode = &Int10DecodeAvx2;
    // Every AVX2 CPU also has F16C; FMA is checked because VIA parts lack it.
    if (__builtin_cpu_supports("fma")) {
      k.i8_l2 = &I8L2Avx2;
      k.i8_float_dot = &I8FloatDotAvx2;
      k.f16_l2 = &F16F16c<true, 1>;
      k.f16_dot = &F16F16c<false, 1>;
      k.f16_l2_4 = &F16F16c<true, 4>;
      k.f16_dot_4 = &F16F16c<false, 4>;
      k.f16_decode = &F16DecodeF16c;
    }
  }
  if (__builtin_cpu_supports("avx512f")) k.i10_decode = &Int10DecodeAvx512;
  if (__builtin_cpu_supports("avx512bw") &&
      __builtin_cpu_supports("avx512vl") &&
      __builtin_cpu_supports("avx512vnni")) {
    k.dot_norm = &DotNormVnni;
    k.dot = &DotVnni;
    k.int8_name = "avx512-vnni";
  }
#endif
  return k;
}

const Kernels& Active() {
  static const Kernels kernels = SelectKernels();
  return kernels;
}

}  // namespace

Int8DotResult Int8DotNormScalar(const int8_t* a, const int8_t* b, size_t n) {
  Int8DotResult out;
  for (size_t i = 0; i < n; ++i) {
    const int64_t y = b[i];
    out.dot += static_cast<int64_t>(a[i]) * y;
    out.norm2 += y * y;
  }
  return out;
}

Int8DotResult Int8DotNorm(const int8_t* a, const int8_t* b, size_t n) {
  const auto fn = Active().dot_norm;
  if (n <= kInt8Block) {
    const Dot32 r = fn(a, b, n);
    return {r.dot, r.norm2};
  }
  Int8DotResult out;
  for (size_t i = 0; i < n; i += kInt8Block) {
    const Dot32 r = fn(a + i, b + i, std::min(kInt8Block, n - i));
    out.dot += r.dot;
    out.norm2 += r.norm2;
  }
  return out;
}

int64_t Int8Dot(const int8_t* a, const int8_t* b, size_t n) {
  const auto fn = Active().dot;
  if (n <= kInt8Block) return fn(a, b, n);
  int64_t sum = 0;
  for (size_t i = 0; i < n; i += kInt8Block) {
    sum += fn(a + i, b + i, std::min(kInt8Block, n - i));
  }
  return sum;
}

float Int8L2Squared(const float* query, float scale, const int8_t* codes,
                    size_t n) {
  return Active().i8_l2(query, scale, codes, n);
}

float Int8FloatDot(const float* query, const int8_t* codes, size_t n) {
  return Active().i8_float_dot(query, codes, n);
}

float Float16L2Squared(const float* query, const uint8_t* codes, size_t n) {
  float out;
  Active().f16_l2(query, &codes, n, &out);
  return out;
}

float Float16Dot(const float* query, const uint8_t* codes, size_t n) {
  float out;
  Active().f16_dot(query, &codes, n, &out);
  return out;
}

void Float16L2Squared4(const float* query, const uint8_t* const* codes,
                       size_t n, float* out) {
  Active().f16_l2_4(query, codes, n, out);
}

void Float16Dot4(const float* query, const uint8_t* const* codes, size_t n,
                 float* out) {
  Active().f16_dot_4(query, codes, n, out);
}

void Int10DecodeScalar(float scale, const int8_t* codes, const uint8_t* extras,
                       size_t n, float* out) {
  // The 4 extras of a byte, one per output byte.
  static const std::array<uint32_t, 256> kSpread = [] {
    std::array<uint32_t, 256> spread{};
    for (uint32_t b = 0; b < 256; ++b) {
      uint8_t e[4];
      for (uint32_t j = 0; j < 4; ++j) e[j] = b >> (2 * j) & 3;
      std::memcpy(&spread[b], e, sizeof(e));
    }
    return spread;
  }();
  const float step = scale / 4.0f;
  // Blocks that the compiler turns into SIMD code.
  constexpr size_t kBlock = 64;
  for (size_t at = 0; at < n; at += kBlock) {
    const size_t count = std::min(kBlock, n - at);
    int8_t extra[kBlock];
    for (size_t j = 0; j < (count + 3) / 4; ++j) {
      std::memcpy(extra + 4 * j, &kSpread[extras[at / 4 + j]], 4);
    }
    const int8_t* const code = codes + at;
    float* const to = out + at;
    for (size_t j = 0; j < count; ++j) {
      to[j] = step * static_cast<float>(4 * code[j] + extra[j] - 2);
    }
  }
}

void Int10Decode(float scale, const int8_t* codes, const uint8_t* extras,
                 size_t n, float* out) {
  Active().i10_decode(scale, codes, extras, n, out);
}

void Float16Decode(const uint8_t* codes, size_t n, float* out) {
  Active().f16_decode(codes, n, out);
}

uint32_t HammingDistance(const uint8_t* a, const uint8_t* b, size_t bytes) {
  return Active().hamming(a, b, bytes);
}

uint32_t CommonBits(const uint8_t* a, const uint8_t* b, size_t bytes) {
  return Active().common(a, b, bytes);
}

const char* Int8KernelName() { return Active().int8_name; }

}  // namespace aster
