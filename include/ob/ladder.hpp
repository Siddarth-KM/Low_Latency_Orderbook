#pragma once
// One side of a book: a flat array of price levels covering a window of ticks, plus a cold
// std::map for anything outside the window or off the tick grid (stub quotes, sub-penny junk).
//
// kHighFirst = true : best is the highest price (bids, sell stops)
// kHighFirst = false: best is the lowest price  (asks, buy stops)
#include <algorithm>
#include <cassert>
#include <functional>
#include <map>
#include <type_traits>
#include <utility>
#include <vector>

#include "ob/bitmap.hpp"
#include "ob/order_pool.hpp"
#include "ob/simd.hpp"

namespace ob {

struct LadderConfig {
  Px tick = 100;                 // $0.01
  std::uint32_t levels = 65536;  // power of two, 64 .. 262144
};

template <bool kHighFirst>
class Ladder {
 public:
  static constexpr Px kNone = kHighFirst ? kNoBid : kNoAsk;

  static constexpr bool better(Px a, Px b) noexcept { return kHighFirst ? a > b : a < b; }

  Ladder(OrderPool& pool, const LadderConfig& cfg, Px reference)
      : pool_(&pool),
        levels_(cfg.levels),
        bits_(cfg.levels),
        n_(cfg.levels),
        tick_(static_cast<std::uint32_t>(cfg.tick)),
        span_(cfg.levels * static_cast<std::uint32_t>(cfg.tick)),
        inv_(((1ull << 40) + tick_ - 1) / tick_) {
    assert(cfg.tick > 0 && std::has_single_bit(cfg.levels));
    assert(std::uint64_t{cfg.levels} * tick_ < (1ull << 26));
    set_base(reference);
  }

  Px best() const noexcept { return best_; }
  bool empty() const noexcept { return best_ == kNone; }
  Level& best_level() noexcept { return *best_level_; }
  const Level& best_level() const noexcept { return *best_level_; }
  std::uint64_t recentres() const noexcept { return recentres_; }
  std::size_t far_levels() const noexcept { return far_.size(); }
  void prefault() noexcept { levels_.prefault(); }

  // Appends an order to the back of its price level. False if the level would overflow.
  OB_INLINE bool push(Slot s) noexcept {
    Order& o = (*pool_)[s];
    std::uint32_t i;
    Level* lv;
    if (OB_LIKELY(index_of(o.px, i))) {
      lv = &levels_[i];
      if (lv->count == 0) bits_.set(i);
    } else {
      lv = far_level(o.px);
    }
    if (OB_UNLIKELY(__builtin_add_overflow(lv->qty, o.qty, &lv->qty))) {
      lv->qty -= o.qty;  // unsigned wrap restores the old value; the level was not empty
      return false;
    }
    o.prev = lv->tail;
    o.next = kNil;
    if (lv->tail != kNil) (*pool_)[lv->tail].next = s; else lv->head = s;
    lv->tail = s;
    ++lv->count;
    if (better(o.px, best_)) {
      best_ = o.px;
      best_level_ = lv;
    }
    return true;
  }

  // Unlinks an order from anywhere in its queue. The pool slot stays allocated.
  OB_INLINE void unlink(Slot s) noexcept {
    const Order& o = (*pool_)[s];
    Level& lv = level_at(o.px);
    if (o.prev != kNil) (*pool_)[o.prev].next = o.next; else lv.head = o.next;
    if (o.next != kNil) (*pool_)[o.next].prev = o.prev; else lv.tail = o.prev;
    lv.qty -= o.qty;
    if (--lv.count == 0) drop_level(o.px);
  }

  // Reduces open quantity in place, keeping queue priority. Precondition: by < open qty.
  OB_INLINE void reduce(Slot s, Qty by) noexcept {
    Order& o = (*pool_)[s];
    o.qty -= by;
    level_at(o.px).qty -= by;
  }

  // Removes the front order of the best level. Cheaper than unlink(): no lookup needed.
  OB_INLINE void pop_best_front() noexcept {
    Level& lv = *best_level_;
    const Order& o = (*pool_)[lv.head];
    lv.qty -= o.qty;
    lv.head = o.next;
    if (--lv.count == 0) {
      lv.tail = kNil;
      drop_level(best_);
    } else {
      (*pool_)[lv.head].prev = kNil;
    }
  }

  // True if at least `want` shares rest at prices equal to or better than `limit`.
  template <SimdLevel kSimd = kBestSimd>
  bool can_fill(Px limit, Qty want) const noexcept {
    if (empty() || better(limit, best_)) return false;
    std::uint64_t have = best_level_->qty;
    if (OB_LIKELY(have >= want)) return true;
    if (OB_UNLIKELY(!far_.empty())) return can_fill_cold(limit, want);

    // Dense walk away from the best price, in blocks, stopping once enough is found.
    std::uint32_t bi;
    index_of(best_, bi);
    constexpr std::uint32_t kBlock = 16;
    if constexpr (kHighFirst) {
      std::uint32_t lo = limit_index(limit);  // lowest acceptable index
      std::uint32_t hi = bi;                  // exclusive
      while (have < want && hi > lo) {
        const std::uint32_t n = std::min(kBlock, hi - lo);
        hi -= n;
        have += simd::sum_qty<kSimd>(&levels_[hi], n);
      }
    } else {
      std::uint32_t lo = bi + 1;
      const std::uint32_t hi = limit_index(limit) + 1;
      while (have < want && lo < hi) {
        const std::uint32_t n = std::min(kBlock, hi - lo);
        have += simd::sum_qty<kSimd>(&levels_[lo], n);
        lo += n;
      }
    }
    return have >= want;
  }

  // Same answer as can_fill, hopping between occupied levels with the bitmap instead of
  // summing the dense array. Kept for the SIMD-versus-scalar benchmark.
  bool can_fill_bitmap(Px limit, Qty want) const noexcept {
    if (empty() || better(limit, best_)) return false;
    std::uint64_t have = best_level_->qty;
    if (have >= want) return true;
    if (!far_.empty()) return can_fill_cold(limit, want);
    std::uint32_t i;
    index_of(best_, i);
    for (;;) {
      const std::int32_t nx = kHighFirst ? bits_.next_below(i) : bits_.next_above(i);
      if (nx < 0) return false;
      i = static_cast<std::uint32_t>(nx);
      if (better(limit, price_of(i))) return false;
      have += levels_[i].qty;
      if (have >= want) return true;
    }
  }

  // Shares resting within `ticks` ticks of the best price (inclusive of the best level).
  // Window levels only; far-away orders are never near the best price in practice.
  template <SimdLevel kSimd = kBestSimd>
  std::uint64_t depth(std::uint32_t ticks) const noexcept {
    std::uint32_t i;
    if (empty() || !index_of(best_, i)) return 0;
    if constexpr (kHighFirst) {
      const std::uint32_t lo = i >= ticks ? i - ticks : 0;
      return simd::sum_qty<kSimd>(&levels_[lo], i - lo + 1);
    } else {
      const std::uint32_t hi = std::min(i + ticks, n_ - 1);
      return simd::sum_qty<kSimd>(&levels_[i], hi - i + 1);
    }
  }

  const Level* find(Px px) const noexcept {
    std::uint32_t i;
    if (index_of(px, i)) return levels_[i].count ? &levels_[i] : nullptr;
    const auto it = far_.find(px);
    return it == far_.end() ? nullptr : &it->second;
  }

  // Visits levels from best to worst until f(px, level) returns false. Not for the hot path.
  template <class F>
  void for_each(F&& f) const {
    auto cold = far_.begin();
    std::int32_t i = kHighFirst ? bits_.highest() : bits_.lowest();
    while (i >= 0 || cold != far_.end()) {
      const bool dense = i >= 0 && (cold == far_.end() || better(price_of(i), cold->first));
      if (dense) {
        if (!f(price_of(i), levels_[i])) return;
        i = kHighFirst ? bits_.next_below(i) : bits_.next_above(i);
      } else {
        if (!f(cold->first, cold->second)) return;
        ++cold;
      }
    }
  }

  // Full structural check for tests: links, totals, bitmap and cached best all agree.
  bool check_invariants() const {
    Px first = kNone;
    bool ok = true;
    for (std::uint32_t i = 0; i < n_; ++i)
      if (bits_.test(i) != (levels_[i].count != 0)) return false;
    for_each([&](Px px, const Level& lv) {
      if (first == kNone) first = px;
      std::uint64_t q = 0;
      std::uint32_t c = 0;
      Slot prev = kNil;
      for (Slot s = lv.head; s != kNil; s = (*pool_)[s].next) {
        const Order& o = (*pool_)[s];
        ok &= o.px == px && o.prev == prev && o.qty != 0;
        q += o.qty;
        ++c;
        prev = s;
      }
      ok &= prev == lv.tail && q == lv.qty && c == lv.count && c != 0;
      return ok;
    });
    return ok && first == best_ && (empty() || find(best_) == best_level_);
  }

 private:
  using FarMap = std::map<Px, Level, std::conditional_t<kHighFirst, std::greater<Px>, std::less<Px>>>;

  Px price_of(std::uint32_t i) const noexcept { return base_ + static_cast<Px>(i * tick_); }

  // Index of px if it is inside the window and on the tick grid. The division by the tick is
  // a multiply by a 2^40-scaled reciprocal, exact for every offset below 2^26.
  OB_INLINE bool index_of(Px px, std::uint32_t& i) const noexcept {
    const std::uint32_t d = static_cast<std::uint32_t>(px) - static_cast<std::uint32_t>(base_);
    if (OB_UNLIKELY(d >= span_)) return false;
    i = static_cast<std::uint32_t>((d * inv_) >> 40);
    return OB_LIKELY(i * tick_ == d);
  }

  // Window index of the last level that is still acceptable at `limit`, clamped to the window.
  std::uint32_t limit_index(Px limit) const noexcept {
    const std::int64_t d = std::int64_t{limit} - base_;
    if (d < 0) return 0;  // only reachable for bids: limit is never better than best here
    if (d >= span_) return n_ - 1;
    const std::uint32_t q = static_cast<std::uint32_t>(d) / tick_;
    return kHighFirst && q * tick_ != static_cast<std::uint32_t>(d) ? q + 1 : q;
  }

  OB_INLINE Level& level_at(Px px) noexcept {
    std::uint32_t i;
    if (OB_LIKELY(index_of(px, i))) return levels_[i];
    return far_.find(px)->second;
  }

  OB_INLINE void drop_level(Px px) noexcept {
    std::uint32_t i;
    if (OB_LIKELY(index_of(px, i))) {
      bits_.clear(i);
      if (px != best_) return;
      const std::int32_t nx = kHighFirst ? bits_.next_below(i) : bits_.next_above(i);
      best_ = nx >= 0 ? price_of(static_cast<std::uint32_t>(nx)) : kNone;
      best_level_ = nx >= 0 ? &levels_[static_cast<std::uint32_t>(nx)] : nullptr;
      if (OB_UNLIKELY(better(far_best_, best_))) use_far_best();
    } else {
      drop_far(px);
    }
  }

  OB_NOINLINE void use_far_best() noexcept {
    best_ = far_best_;
    best_level_ = &far_.begin()->second;
  }

  OB_NOINLINE void drop_far(Px px) noexcept {
    far_.erase(px);
    far_best_ = far_.empty() ? kNone : far_.begin()->first;
    if (px == best_) reset_best();
  }

  void reset_best() noexcept {
    const std::int32_t i = kHighFirst ? bits_.highest() : bits_.lowest();
    best_ = i >= 0 ? price_of(static_cast<std::uint32_t>(i)) : kNone;
    best_level_ = i >= 0 ? &levels_[static_cast<std::uint32_t>(i)] : nullptr;
    if (better(far_best_, best_)) use_far_best();
  }

  // Cold path for prices outside the window. If the price would become the new best and is on
  // the tick grid, the window moves to it; otherwise the level lives in the map.
  OB_NOINLINE Level* far_level(Px px) {
    if (better(px, best_) && px % static_cast<Px>(tick_) == 0) {
      recentre(px);
      std::uint32_t i;
      index_of(px, i);
      if (levels_[i].count == 0) bits_.set(i);
      return &levels_[i];
    }
    Level& lv = far_[px];
    far_best_ = far_.begin()->first;
    return &lv;
  }

  void set_base(Px centre) noexcept {
    const Px t = static_cast<Px>(tick_);
    const Px snapped = centre - ((centre % t) + t) % t;
    base_ = snapped - static_cast<Px>((n_ / 2) * tick_);
  }

  void recentre(Px centre) {
    ++recentres_;
    std::vector<std::pair<Px, Level>> moved;
    for (std::int32_t i = bits_.lowest(); i >= 0; i = bits_.next_above(static_cast<std::uint32_t>(i)))
      moved.emplace_back(price_of(static_cast<std::uint32_t>(i)), levels_[i]);
    for (const auto& [px, lv] : moved) {
      std::uint32_t i;
      index_of(px, i);
      levels_[i] = Level{};
      bits_.clear(i);
    }
    moved.insert(moved.end(), far_.begin(), far_.end());
    far_.clear();
    set_base(centre);
    for (const auto& [px, lv] : moved) {
      std::uint32_t i;
      if (index_of(px, i)) {
        levels_[i] = lv;
        bits_.set(i);
      } else {
        far_.emplace(px, lv);
      }
    }
    far_best_ = far_.empty() ? kNone : far_.begin()->first;
    reset_best();
  }

  OB_NOINLINE bool can_fill_cold(Px limit, Qty want) const noexcept {
    std::uint64_t have = 0;
    for_each([&](Px px, const Level& lv) {
      if (better(limit, px)) return false;
      have += lv.qty;
      return have < want;
    });
    return have >= want;
  }

  OrderPool* pool_;
  PageBuffer<Level> levels_;
  Px best_ = kNone;
  Level* best_level_ = nullptr;
  Bitmap bits_;
  std::uint32_t n_;
  std::uint32_t tick_;
  std::uint32_t span_;
  std::uint64_t inv_;
  Px base_ = 0;
  Px far_best_ = kNone;
  FarMap far_;
  std::uint64_t recentres_ = 0;
};

using BidLadder = Ladder<true>;
using AskLadder = Ladder<false>;

}  // namespace ob
