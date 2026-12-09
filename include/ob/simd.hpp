#pragma once
// Quantity sums over a contiguous run of price levels. Scalar, AVX2 and AVX-512 versions are
// always available side by side so tests can compare them and benchmarks can pick a winner.
#include "ob/id_map.hpp"  // SimdLevel
#include "ob/types.hpp"

namespace ob {

// One price level: a FIFO queue of orders. All-zero is a valid empty level.
struct alignas(16) Level {
  Slot head;
  Slot tail;
  Qty qty;
  std::uint32_t count;
};
static_assert(sizeof(Level) == 16);

namespace simd {

OB_INLINE std::uint64_t sum_qty_scalar(const Level* lv, std::size_t n) noexcept {
  std::uint64_t s = 0;
#if defined(__clang__)
#pragma clang loop vectorize(disable) interleave(disable)
#endif
  for (std::size_t i = 0; i < n; ++i) s += lv[i].qty;
  return s;
}

#if defined(__AVX2__)
OB_INLINE std::uint64_t sum_qty_avx2(const Level* lv, std::size_t n) noexcept {
  // qty is the low half of each level's upper 64 bits.
  // Levels are 16-byte aligned and runs may start on any level, so these loads are unaligned.
  const __m256i keep = _mm256_set_epi64x(0xFFFFFFFFll, 0, 0xFFFFFFFFll, 0);
  __m256i a = _mm256_setzero_si256(), b = a;
  std::size_t i = 0;
  for (; i + 4 <= n; i += 4) {
    a = _mm256_add_epi64(a, _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(lv + i)), keep));
    b = _mm256_add_epi64(b, _mm256_and_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(lv + i + 2)), keep));
  }
  a = _mm256_add_epi64(a, b);
  const __m128i h = _mm_add_epi64(_mm256_castsi256_si128(a), _mm256_extracti128_si256(a, 1));
  std::uint64_t s = static_cast<std::uint64_t>(_mm_extract_epi64(h, 1));
  for (; i < n; ++i) s += lv[i].qty;
  return s;
}
#endif

#if defined(__AVX512F__)
OB_INLINE std::uint64_t sum_qty_avx512(const Level* lv, std::size_t n) noexcept {
  const __mmask16 keep = 0x4444;  // dword 2 of every 16-byte level
  __m512i a = _mm512_setzero_si512(), b = a;
  std::size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    a = _mm512_add_epi64(a, _mm512_maskz_loadu_epi32(keep, lv + i));
    b = _mm512_add_epi64(b, _mm512_maskz_loadu_epi32(keep, lv + i + 4));
  }
  if (const std::size_t left = n - i; left != 0) {
    const std::uint32_t lanes = (1u << (4 * (left < 4 ? left : 4))) - 1;
    a = _mm512_add_epi64(a, _mm512_maskz_loadu_epi32(static_cast<__mmask16>(keep & lanes), lv + i));
    if (left > 4) {
      const std::uint32_t rest = (1u << (4 * (left - 4))) - 1;
      b = _mm512_add_epi64(b, _mm512_maskz_loadu_epi32(static_cast<__mmask16>(keep & rest), lv + i + 4));
    }
  }
  return static_cast<std::uint64_t>(_mm512_reduce_add_epi64(_mm512_add_epi64(a, b)));
}
#endif

template <SimdLevel kSimd = kSumSimd>
OB_INLINE std::uint64_t sum_qty(const Level* lv, std::size_t n) noexcept {
#if defined(__AVX512F__)
  if constexpr (kSimd == SimdLevel::Avx512) return sum_qty_avx512(lv, n);
#endif
#if defined(__AVX2__)
  if constexpr (kSimd == SimdLevel::Avx2) return sum_qty_avx2(lv, n);
#endif
  return sum_qty_scalar(lv, n);
}

}  // namespace simd
}  // namespace ob
