#pragma once

#include <cstddef>
#include <cstdint>

namespace aster {

// SIMD kernels over packed vector codes (docs/vector-encoding.md), picked once
// per process from what the CPU supports. The *Scalar versions define the
// result; the integer kernels match them bit for bit on every backend.

struct Int8DotResult {
  int64_t dot = 0;    // sum a[i] * b[i]
  int64_t norm2 = 0;  // sum b[i] * b[i]
};

// int8_sq codes are in [-127, 127]; that range keeps every backend free of
// intermediate overflow.
Int8DotResult Int8DotNorm(const int8_t* a, const int8_t* b, size_t n);
int64_t Int8Dot(const int8_t* a, const int8_t* b, size_t n);
Int8DotResult Int8DotNormScalar(const int8_t* a, const int8_t* b, size_t n);

// Float query against int8 codes: sum (query[i] - scale * codes[i])^2 and
// sum query[i] * codes[i]. Slower than Int8DotNorm but without rounding the
// query; used to rescore the best candidates.
float Int8L2Squared(const float* query, float scale, const int8_t* codes,
                    size_t n);
float Int8FloatDot(const float* query, const int8_t* codes, size_t n);

// int10 codes to float32: out[i] = scale / 4 * (4 * codes[i] + e - 2), where e
// are the 2 bits in extras, 4 dimensions per byte, lowest bits first.
void Int10Decode(float scale, const int8_t* codes, const uint8_t* extras,
                 size_t n, float* out);
void Int10DecodeScalar(float scale, const int8_t* codes, const uint8_t* extras,
                       size_t n, float* out);

// Query in float32 against little-endian IEEE binary16 codes (any alignment).
float Float16L2Squared(const float* query, const uint8_t* codes, size_t n);
float Float16Dot(const float* query, const uint8_t* codes, size_t n);
// The same results, bit for bit, for four vectors at a time. Faster than four
// calls.
void Float16L2Squared4(const float* query, const uint8_t* const* codes,
                       size_t n, float* out);
void Float16Dot4(const float* query, const uint8_t* const* codes, size_t n,
                 float* out);
void Float16Decode(const uint8_t* codes, size_t n, float* out);

// Number of differing bits.
uint32_t HammingDistance(const uint8_t* a, const uint8_t* b, size_t bytes);
// Number of bits set in both.
uint32_t CommonBits(const uint8_t* a, const uint8_t* b, size_t bytes);

// Name of the int8 backend in use: "scalar", "neon", "neon-dotprod", "avx2" or
// "avx512-vnni". For logs, benchmarks and tests.
const char* Int8KernelName();

}  // namespace aster
