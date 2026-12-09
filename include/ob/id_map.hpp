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

// Defaults follow bench_simd on Zen 5 (see docs/BENCHMARKS.md), not the widest vector on offer.
// Five-way id matching: the compiler's scalar code ties with both vector versions.
inline constexpr SimdLevel kMapSimd = SimdLevel::Scalar;
// Level quantity sums: AVX2 beats scalar by up to 1.7x. AVX-512 is slower than AVX2 because
// 64-byte loads that start on an arbitrary 16-byte level usually straddle two cache lines.
#if defined(__AVX2__)
inline constexpr SimdLevel kSumSimd = SimdLevel::Avx2;
#else
inline constexpr SimdLevel kSumSimd = SimdLevel::Scalar;
#endif

// Bitmask of which of the five ids at the start of a 64-byte-aligned line equal `id`.
template <SimdLevel kSimd, unsigned kWays>
OB_INLINE unsigned match_ids(const OrderId (&key)[kWays], OrderId id) noexcept {
  static_assert(kWays == 5);
#if defined(__AVX512F__)
  if constexpr (kSimd == SimdLevel::Avx512) {
    // Reads the whole line; callers guarantee the keys start a 64-byte structure.
    const __m512i line = _mm512_load_si512(static_cast<const void*>(key));
    return _mm512_cmpeq_epi64_mask(line, _mm512_set1_epi64(static_cast<long long>(id))) & 0x1Fu;
  }
#endif
#if defined(__AVX2__)
  if constexpr (kSimd == SimdLevel::Avx2) {
    const __m256i q = _mm256_set1_epi64x(static_cast<long long>(id));
    const __m256i eq = _mm256_cmpeq_epi64(_mm256_load_si256(reinterpret_cast<const __m256i*>(key)), q);
    return static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(eq))) |
           (static_cast<unsigned>(key[4] == id) << 4);
  }
#endif
  unsigned m = 0;
  for (unsigned i = 0; i < kWays; ++i) m |= static_cast<unsigned>(key[i] == id) << i;
  return m;
}

template <SimdLevel kSimd = kMapSimd>
class BasicIdMap {
  static constexpr unsigned kWays = 5;

  struct alignas(64) Bucket {
    OrderId key[kWays];
    Slot val[kWays];
    std::uint32_t overflow;  // live entries whose probe sequence passed through this bucket
  };
  static_assert(sizeof(Bucket) == 64);

 public:
  // Sized for a load factor of at most 80% at max_entries.
  explicit BasicIdMap(std::uint32_t max_entries)
      : buckets_(std::bit_ceil(std::size_t{max_entries} / 4 + 2)),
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

  OB_INLINE static unsigned match(const Bucket& k, OrderId id) noexcept { return match_ids<kSimd, kWays>(k.key, id); }

  PageBuffer<Bucket> buckets_;
  std::size_t mask_;
  int shift_;
};

// Two-tier map. Order flow is extremely local: on real Nasdaq data more than half of all
// operations touch an order among the last 1,000 inserted, yet hundreds of thousands of old
// orders stay live. One big table spreads the busy few over tens of megabytes, so nearly every
// insert misses cache. Here new orders go into a small set-associative tier that fits in L2.
// When a set is full its lowest (oldest) id is demoted to the big table. The demotion is
// queued behind a prefetch, so its cache miss overlaps later work instead of stalling this one.
template <SimdLevel kSimd = kMapSimd>
class TieredIdMap {
  static constexpr unsigned kWays = 5;
  static constexpr unsigned kQueue = 8;

  struct alignas(64) Set {
    OrderId key[kWays];
    Slot val[kWays];
    std::uint32_t pad;
  };
  static_assert(sizeof(Set) == 64);

 public:
  static constexpr std::uint32_t kDefaultHotSets = 8192;  // 512 KB, 40,960 orders

  explicit TieredIdMap(std::uint32_t max_entries, std::uint32_t hot_sets = kDefaultHotSets)
      : hot_(std::bit_ceil(std::size_t{hot_sets})), shift_(64 - std::countr_zero(hot_.size())), cold_(max_entries) {
    assert(hot_.size() >= 2);
  }

  OB_INLINE void prefetch(OrderId id) const noexcept { __builtin_prefetch(&hot_[home(id)], 1, 3); }

  OB_INLINE Slot find(OrderId id) const noexcept {
    const Set& h = hot_[home(id)];
    if (const unsigned m = match(h.key, id); OB_LIKELY(m != 0)) return h.val[std::countr_zero(m)];
    return find_cold(id);
  }

  // Precondition: id != 0 and id is not present.
  OB_INLINE void insert(OrderId id, Slot s) noexcept {
    Set& h = hot_[home(id)];
    const unsigned m = match(h.key, 0);
    unsigned w;
    if (OB_LIKELY(m != 0)) {
      w = static_cast<unsigned>(std::countr_zero(m));
    } else {
      w = 0;
      for (unsigned i = 1; i < kWays; ++i) w = h.key[i] < h.key[w] ? i : w;
      demote(h.key[w], h.val[w]);
    }
    h.key[w] = id;
    h.val[w] = s;
  }

  OB_INLINE Slot erase(OrderId id) noexcept {
    Set& h = hot_[home(id)];
    if (const unsigned m = match(h.key, id); OB_LIKELY(m != 0)) {
      const int w = std::countr_zero(m);
      h.key[w] = 0;
      return h.val[w];
    }
    return erase_cold(id);
  }

  std::uint64_t demotions() const noexcept { return demotions_; }
  std::size_t bytes() const noexcept { return hot_.size() * sizeof(Set) + cold_.bytes(); }
  void prefault() noexcept {
    hot_.prefault();
    cold_.prefault();
  }

 private:
  OB_INLINE std::size_t home(OrderId id) const noexcept {
    return static_cast<std::size_t>((id * 0x9E3779B97F4A7C15ull) >> shift_);
  }
  OB_INLINE static unsigned match(const OrderId (&key)[kWays], OrderId id) noexcept {
    return match_ids<kSimd, kWays>(key, id);
  }

  void demote(OrderId id, Slot s) noexcept {
    ++demotions_;
    const unsigned i = next_++ % kQueue;
    if (queued_id_[i] != 0) cold_.insert(queued_id_[i], queued_slot_[i]);
    queued_id_[i] = id;
    queued_slot_[i] = s;
    cold_.prefetch(id);
  }
  OB_NOINLINE Slot find_cold(OrderId id) const noexcept {
    for (unsigned i = 0; i < kQueue; ++i)
      if (queued_id_[i] == id) return queued_slot_[i];
    return cold_.find(id);
  }
  OB_NOINLINE Slot erase_cold(OrderId id) noexcept {
    for (unsigned i = 0; i < kQueue; ++i)
      if (queued_id_[i] == id) {
        queued_id_[i] = 0;
        return queued_slot_[i];
      }
    return cold_.erase(id);
  }

  PageBuffer<Set> hot_;
  int shift_;
  unsigned next_ = 0;
  alignas(64) OrderId queued_id_[kQueue] = {};
  Slot queued_slot_[kQueue] = {};
  BasicIdMap<kSimd> cold_;
  std::uint64_t demotions_ = 0;
};

using IdMap = TieredIdMap<>;

}  // namespace ob
