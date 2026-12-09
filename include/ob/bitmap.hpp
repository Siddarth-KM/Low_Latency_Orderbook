#pragma once
// Three-level occupancy bitmap over up to 64^3 = 262,144 price levels. Finding the next
// occupied level costs at most three count-zeros instructions, however wide the gap is.
#include <bit>
#include <cassert>

#include "ob/memory.hpp"
#include "ob/types.hpp"

namespace ob {

class Bitmap {
 public:
  static constexpr std::uint32_t kMaxBits = 64u * 64u * 64u;

  Bitmap() = default;
  explicit Bitmap(std::uint32_t bits) : l0_((bits + 63) / 64) { assert(bits >= 64 && bits <= kMaxBits); }

  OB_INLINE void set(std::uint32_t i) noexcept {
    l0_[i >> 6] |= bit(i);
    l1_[i >> 12] |= bit(i >> 6);
    l2_ |= bit(i >> 12);
  }

  OB_INLINE void clear(std::uint32_t i) noexcept {
    if ((l0_[i >> 6] &= ~bit(i)) == 0)
      if ((l1_[i >> 12] &= ~bit(i >> 6)) == 0) l2_ &= ~bit(i >> 12);
  }

  // clear(i) if c, with no branch on c.
  OB_INLINE void clear_if(std::uint32_t i, bool c) noexcept {
    const std::uint64_t a = l0_[i >> 6] & ~(std::uint64_t{c} << (i & 63));
    l0_[i >> 6] = a;
    const std::uint64_t b = l1_[i >> 12] & ~(std::uint64_t{a == 0} << (i >> 6 & 63));
    l1_[i >> 12] = b;
    l2_ &= ~(std::uint64_t{b == 0} << (i >> 12));
  }

  bool test(std::uint32_t i) const noexcept { return (l0_[i >> 6] & bit(i)) != 0; }
  bool empty() const noexcept { return l2_ == 0; }

  // Lowest set index > i, or -1.
  OB_INLINE std::int32_t next_above(std::uint32_t i) const noexcept {
    std::uint32_t w = i >> 6;
    if (std::uint64_t m = l0_[w] & above(i)) return join(w, std::countr_zero(m));
    std::uint32_t v = w >> 6;
    if (std::uint64_t m = l1_[v] & above(w)) {
      w = join(v, std::countr_zero(m));
      return join(w, std::countr_zero(l0_[w]));
    }
    if (std::uint64_t m = l2_ & above(v)) return descend_low(std::countr_zero(m));
    return -1;
  }

  // Highest set index < i, or -1.
  OB_INLINE std::int32_t next_below(std::uint32_t i) const noexcept {
    std::uint32_t w = i >> 6;
    if (std::uint64_t m = l0_[w] & below(i)) return join(w, top(m));
    std::uint32_t v = w >> 6;
    if (std::uint64_t m = l1_[v] & below(w)) {
      w = join(v, top(m));
      return join(w, top(l0_[w]));
    }
    if (std::uint64_t m = l2_ & below(v)) return descend_high(top(m));
    return -1;
  }

  std::int32_t lowest() const noexcept { return l2_ ? descend_low(std::countr_zero(l2_)) : -1; }
  std::int32_t highest() const noexcept { return l2_ ? descend_high(top(l2_)) : -1; }

 private:
  static constexpr std::uint64_t bit(std::uint32_t i) noexcept { return 1ull << (i & 63); }
  static constexpr std::uint64_t below(std::uint32_t i) noexcept { return bit(i) - 1; }
  static constexpr std::uint64_t above(std::uint32_t i) noexcept { return ~(below(i) | bit(i)); }
  static constexpr int top(std::uint64_t m) noexcept { return 63 - std::countl_zero(m); }
  static constexpr std::int32_t join(std::uint32_t hi, int lo) noexcept {
    return static_cast<std::int32_t>((hi << 6) | static_cast<std::uint32_t>(lo));
  }
  std::int32_t descend_low(int v) const noexcept {
    const std::uint32_t w = join(v, std::countr_zero(l1_[v]));
    return join(w, std::countr_zero(l0_[w]));
  }
  std::int32_t descend_high(int v) const noexcept {
    const std::uint32_t w = join(v, top(l1_[v]));
    return join(w, top(l0_[w]));
  }

  std::uint64_t l2_ = 0;
  PageBuffer<std::uint64_t> l0_;
  std::uint64_t l1_[64] = {};
};

}  // namespace ob
