#pragma once
// Order id -> pool slot. Each bucket is exactly one cache line holding five entries, so a
// lookup normally costs one cache miss and one SIMD compare. Buckets count the entries that
// probed past them (the F14 idea), which lets erase work without tombstones.
#include <bit>
#include <cassert>

#include "ob/memory.hpp"
#include "ob/types.hpp"

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace ob {

enum class SimdLevel { Scalar, Avx2, Avx512 };

#if defined(OB_FORCE_SCALAR)
inline constexpr SimdLevel kBestSimd = SimdLevel::Scalar;
#elif defined(__AVX512F__) && defined(__AVX512VL__) && defined(__AVX512BW__) && defined(__AVX512DQ__)
inline constexpr SimdLevel kBestSimd = SimdLevel::Avx512;
#elif defined(__AVX2__)
inline constexpr SimdLevel kBestSimd = SimdLevel::Avx2;
#else
inline constexpr SimdLevel kBestSimd = SimdLevel::Scalar;
#endif

template <SimdLevel kSimd = kBestSimd>
class BasicIdMap {
  static constexpr unsigned kWays = 5;

  struct alignas(64) Bucket {
    OrderId key[kWays];
    Slot val[kWays];
    std::uint32_t overflow;  // live entries whose probe sequence passed through this bucket
  };
  static_assert(sizeof(Bucket) == 64);

 public:
  // Sized for a load factor of at most ~50% at max_entries.
  explicit BasicIdMap(std::uint32_t max_entries)
      : buckets_(std::bit_ceil(std::size_t{max_entries} * 2 / kWays + 1)),
        mask_(buckets_.size() - 1),
        shift_(64 - std::countr_zero(buckets_.size())) {
    assert(buckets_.size() >= 2);
  }

  OB_INLINE void prefetch(OrderId id) const noexcept { __builtin_prefetch(&buckets_[home(id)], 1, 3); }

  OB_INLINE Slot find(OrderId id) const noexcept {
    for (std::size_t b = home(id);; b = (b + 1) & mask_) {
      const Bucket& k = buckets_[b];
      if (const unsigned m = match(k, id)) return k.val[std::countr_zero(m)];
      if (OB_LIKELY(k.overflow == 0)) return kNil;
    }
  }

  // Precondition: id != 0 and id is not present.
  OB_INLINE void insert(OrderId id, Slot s) noexcept {
    for (std::size_t b = home(id);; b = (b + 1) & mask_) {
      Bucket& k = buckets_[b];
      if (const unsigned m = match(k, 0); OB_LIKELY(m != 0)) {
        const int w = std::countr_zero(m);
        k.key[w] = id;
        k.val[w] = s;
        return;
      }
      ++k.overflow;
    }
  }

  // Returns the slot that was mapped, or kNil if the id is absent (map unchanged).
  OB_INLINE Slot erase(OrderId id) noexcept {
    const std::size_t h = home(id);
    for (std::size_t b = h;; b = (b + 1) & mask_) {
      Bucket& k = buckets_[b];
      if (const unsigned m = match(k, id)) {
        const int w = std::countr_zero(m);
        k.key[w] = 0;
        for (std::size_t p = h; OB_UNLIKELY(p != b); p = (p + 1) & mask_) --buckets_[p].overflow;
        return k.val[w];
      }
      if (OB_LIKELY(k.overflow == 0)) return kNil;
    }
  }

  std::size_t bytes() const noexcept { return buckets_.size() * sizeof(Bucket); }
  void prefault() noexcept { buckets_.prefault(); }

 private:
  OB_INLINE std::size_t home(OrderId id) const noexcept {
    return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> shift_);
  }

  OB_INLINE static unsigned match(const Bucket& k, OrderId id) noexcept {
#if defined(__AVX512F__)
    if constexpr (kSimd == SimdLevel::Avx512) {
      const __m512i line = _mm512_load_si512(&k);
      return _mm512_cmpeq_epi64_mask(line, _mm512_set1_epi64(static_cast<long long>(id))) & 0x1Fu;
    }
#endif
#if defined(__AVX2__)
    if constexpr (kSimd == SimdLevel::Avx2) {
      const __m256i q = _mm256_set1_epi64x(static_cast<long long>(id));
      const __m256i eq = _mm256_cmpeq_epi64(_mm256_load_si256(reinterpret_cast<const __m256i*>(&k)), q);
      return static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(eq))) |
             (static_cast<unsigned>(k.key[4] == id) << 4);
    }
#endif
    unsigned m = 0;
    for (unsigned i = 0; i < kWays; ++i) m |= static_cast<unsigned>(k.key[i] == id) << i;
    return m;
  }

  PageBuffer<Bucket> buckets_;
  std::size_t mask_;
  int shift_;
};

using IdMap = BasicIdMap<>;

}  // namespace ob
