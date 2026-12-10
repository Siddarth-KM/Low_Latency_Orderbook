#pragma once
// Order id -> pool slot, in as little cache as possible.
//
// A table entry is a 16-bit tag and a 32-bit slot, ten to a cache line. The full id is not
// stored: a matching tag is confirmed against the order itself, which the caller is about to
// read anyway. Half a million orders need about 5 MB instead of 17 MB.
#include <bit>
#include <cassert>

#include "ob/memory.hpp"
#include "ob/order_pool.hpp"
#include "ob/types.hpp"

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace ob {

enum class SimdLevel { Scalar, Avx2, Avx512 };

// Defaults follow bench_simd on Zen 5 (see docs/BENCHMARKS.md). Tag matching ties across all three
// versions; the vector compare is used because it replaces a ten-step loop with one instruction.
#if defined(__AVX512BW__) && defined(__AVX512VL__)
inline constexpr SimdLevel kMapSimd = SimdLevel::Avx512;
#elif defined(__AVX2__)
inline constexpr SimdLevel kMapSimd = SimdLevel::Avx2;
#else
inline constexpr SimdLevel kMapSimd = SimdLevel::Scalar;
#endif
// Level quantity sums: AVX2 beats scalar by up to 1.5x. AVX-512 is no faster, and slower on deep FOK
// checks, probably because 64-byte loads that start on an arbitrary 16-byte level usually straddle
// two cache lines.
#if defined(__AVX2__)
inline constexpr SimdLevel kSumSimd = SimdLevel::Avx2;
#else
inline constexpr SimdLevel kSumSimd = SimdLevel::Scalar;
#endif

struct alignas(64) TagLine {
  static constexpr unsigned kWays = 10;
  static constexpr unsigned kAll = (1u << kWays) - 1;
  std::uint16_t tag[kWays];  // 0 marks an empty way
  Slot val[kWays];
  std::uint32_t aux;  // hot tier: next way to evict. Cold tier: live entries that probed past this line.

  // Bitmask of the ways whose tag equals t.
  template <SimdLevel kSimd>
  OB_INLINE unsigned match(std::uint16_t t) const noexcept {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
    if constexpr (kSimd == SimdLevel::Avx512) {
      const __m256i v = _mm256_load_si256(reinterpret_cast<const __m256i*>(this));
      return _mm256_cmpeq_epi16_mask(v, _mm256_set1_epi16(static_cast<short>(t))) & kAll;
    }
#endif
#if defined(__AVX2__)
    if constexpr (kSimd == SimdLevel::Avx2) {
      const __m128i q = _mm_set1_epi16(static_cast<short>(t));
      const auto* p = reinterpret_cast<const __m128i*>(this);
      const __m128i lo = _mm_cmpeq_epi16(_mm_load_si128(p), q);
      const __m128i hi = _mm_cmpeq_epi16(_mm_load_si128(p + 1), q);
      return static_cast<unsigned>(_mm_movemask_epi8(_mm_packs_epi16(lo, hi))) & kAll;
    }
#endif
    unsigned m = 0;
    for (unsigned i = 0; i < kWays; ++i) m |= static_cast<unsigned>(tag[i] == t) << i;
    return m;
  }
};
static_assert(sizeof(TagLine) == 64);

// Two tiers. Order flow is extremely local: on real Nasdaq data more than half of all operations
// touch an order among the last 1,000 inserted, yet hundreds of thousands of old orders stay
// live. New orders go into a small set-associative tier that fits in L2. When a set is full its
// oldest entry is demoted to a large open-addressing table. The demotion is queued behind a
// prefetch, so its cache miss overlaps later work instead of stalling this one.
//
// Everything is derived from a fingerprint, the top bits of the scrambled id. It is wide enough
// to place an entry in either tier, so a demotion never has to read the order it moves.
template <SimdLevel kSimd = kMapSimd>
class TieredIdMap {
  static constexpr unsigned kWays = TagLine::kWays;
  static constexpr unsigned kQueue = 8;

 public:
  static constexpr std::uint32_t kDefaultHotSets = 4096;  // 256 KB, 40,960 orders

  // The map reads ids from `pool`: an order must be in its slot before insert(), and must stay
  // there until it has been erased.
  TieredIdMap(const OrderPool& pool, std::uint32_t max_entries, std::uint32_t hot_sets = kDefaultHotSets)
      : pool_(&pool),
        hot_(std::bit_ceil(std::size_t{hot_sets})),
        cold_(std::size_t{max_entries} * 2 / 17 + 2),  // at most 85% full
        bits_(std::countr_zero(hot_.size()) + 16) {
    assert(hot_.size() >= 2 && bits_ <= 32);
  }

  OB_INLINE void prefetch(OrderId id) const noexcept { __builtin_prefetch(&hot_[fingerprint(id) >> 16], 1, 3); }

  OB_INLINE Slot find(OrderId id) const noexcept {
    const std::uint64_t f = fingerprint(id);
    const TagLine& h = hot_[f >> 16];
    for (unsigned m = h.match<kSimd>(hot_tag(f)); OB_LIKELY(m != 0); m &= m - 1) {
      const Slot s = h.val[std::countr_zero(m)];
      if (OB_LIKELY((*pool_)[s].id == id)) return s;
    }
    return find_cold(f, id);
  }

  // Precondition: id != 0 and id is not present.
  OB_INLINE void insert(OrderId id, Slot s) noexcept {
    const std::uint64_t f = fingerprint(id);
    TagLine& h = hot_[f >> 16];
    const unsigned m = h.match<kSimd>(0);
    unsigned w;
    if (OB_LIKELY(m != 0)) {
      w = static_cast<unsigned>(std::countr_zero(m));
    } else {
      w = h.aux;
      h.aux = w + 1 == kWays ? 0 : w + 1;
      demote((f & ~std::uint64_t{0xFFFF}) | h.tag[w], h.val[w]);
    }
    h.tag[w] = hot_tag(f);
    h.val[w] = s;
  }

  // Removes the entry for `id`, which the caller knows is in slot s.
  OB_INLINE void erase(OrderId id, Slot s) noexcept {
    const std::uint64_t f = fingerprint(id);
    TagLine& h = hot_[f >> 16];
    for (unsigned m = h.match<kSimd>(hot_tag(f)); OB_LIKELY(m != 0); m &= m - 1) {
      const int w = std::countr_zero(m);
      if (OB_LIKELY(h.val[w] == s)) {
        h.tag[w] = 0;
        return;
      }
    }
    erase_cold(f, s);
  }

  // Returns the slot that was mapped, or kNil if the id is absent (map unchanged).
  OB_INLINE Slot erase(OrderId id) noexcept {
    const Slot s = find(id);
    if (OB_LIKELY(s != kNil)) erase(id, s);
    return s;
  }

  std::uint64_t demotions() const noexcept { return demotions_; }
  std::size_t bytes() const noexcept { return (hot_.size() + cold_.size()) * sizeof(TagLine); }
  void prefault() noexcept {
    hot_.prefault();
    cold_.prefault();
  }

 private:
  // Hot set in the bits above 16, hot tag in the low 16. A zero tag would read as empty, so it
  // becomes 1; doing that here keeps both tiers consistent.
  OB_INLINE std::uint64_t fingerprint(OrderId id) const noexcept {
    const std::uint64_t f = (id * 0x9E3779B97F4A7C15ull) >> (64 - bits_);
    return f | static_cast<std::uint64_t>((f & 0xFFFF) == 0);
  }
  OB_INLINE static std::uint16_t hot_tag(std::uint64_t f) noexcept { return static_cast<std::uint16_t>(f); }

  // The cold line comes from the high bits, so the tag keeps the low ones. The top bit marks the
  // way as occupied.
  OB_INLINE std::size_t cold_home(std::uint64_t f) const noexcept { return static_cast<std::size_t>((f * cold_.size()) >> bits_); }
  OB_INLINE static std::uint16_t cold_tag(std::uint64_t f) noexcept { return static_cast<std::uint16_t>(f | 0x8000); }
  OB_INLINE std::size_t after(std::size_t b) const noexcept { return b + 1 == cold_.size() ? 0 : b + 1; }

  OB_INLINE void demote(std::uint64_t f, Slot s) noexcept {
    const unsigned i = demotions_++ % kQueue;
    if (OB_LIKELY(queued_slot_[i] != kNil)) insert_cold(queued_f_[i], queued_slot_[i]);
    queued_f_[i] = f;
    queued_slot_[i] = s;
    __builtin_prefetch(&cold_[cold_home(f)], 1, 3);
  }
  OB_INLINE void insert_cold(std::uint64_t f, Slot s) noexcept {
    for (std::size_t b = cold_home(f);; b = after(b)) {
      TagLine& c = cold_[b];
      if (const unsigned m = c.match<kSimd>(0); OB_LIKELY(m != 0)) {
        const int w = std::countr_zero(m);
        c.tag[w] = cold_tag(f);
        c.val[w] = s;
        return;
      }
      ++c.aux;
    }
  }
  OB_NOINLINE Slot find_cold(std::uint64_t f, OrderId id) const noexcept {
    for (unsigned i = 0; i < kQueue; ++i)
      if (queued_f_[i] == f && queued_slot_[i] != kNil && (*pool_)[queued_slot_[i]].id == id) return queued_slot_[i];
    for (std::size_t b = cold_home(f);; b = after(b)) {
      const TagLine& c = cold_[b];
      for (unsigned m = c.match<kSimd>(cold_tag(f)); m != 0; m &= m - 1) {
        const Slot s = c.val[std::countr_zero(m)];
        if (OB_LIKELY((*pool_)[s].id == id)) return s;
      }
      if (OB_LIKELY(c.aux == 0)) return kNil;
    }
  }
  OB_NOINLINE void erase_cold(std::uint64_t f, Slot s) noexcept {
    for (unsigned i = 0; i < kQueue; ++i)
      if (queued_slot_[i] == s) {
        queued_slot_[i] = kNil;
        return;
      }
    for (std::size_t b = cold_home(f);; b = after(b)) {
      TagLine& c = cold_[b];
      for (unsigned m = c.match<kSimd>(cold_tag(f)); m != 0; m &= m - 1) {
        const int w = std::countr_zero(m);
        if (OB_LIKELY(c.val[w] == s)) {
          c.tag[w] = 0;
          return;
        }
      }
      --c.aux;  // the entry exists, so it must have probed past this line
    }
  }

  const OrderPool* pool_;
  PageBuffer<TagLine> hot_;
  PageBuffer<TagLine> cold_;
  int bits_;  // width of the fingerprint
  std::uint64_t demotions_ = 0;
  alignas(64) std::uint64_t queued_f_[kQueue] = {};
  Slot queued_slot_[kQueue] = {};
};

using IdMap = TieredIdMap<>;

}  // namespace ob
