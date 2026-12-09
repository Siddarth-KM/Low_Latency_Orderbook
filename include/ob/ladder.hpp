#pragma once
// One side of a book: a flat array of price levels covering a window of ticks, plus a cold
// std::map for anything outside the window or off the tick grid (stub quotes, sub-penny junk).
//
// Internally a ladder works on keys, where a lower key is always a better price: the price
// itself for asks and buy stops, the negated price for bids and sell stops. Both sides of the
// book therefore run the same instructions, and the side of an order, which is close to a coin
// flip, never has to be predicted by a branch.
#include <algorithm>
#include <cassert>
#include <map>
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

class alignas(64) Ladder {
 public:
  // high_first: the best price is the highest (bids, sell stops) rather than the lowest.
  Ladder(OrderPool& pool, const LadderConfig& cfg, Px reference, bool high_first)
      : order_(&pool[0]),
        inv_(((1ull << 40) + static_cast<std::uint32_t>(cfg.tick) - 1) / static_cast<std::uint32_t>(cfg.tick)),
        mirror_(high_first ? -1 : 0),
        tick_(static_cast<std::uint32_t>(cfg.tick)),
        span_(cfg.levels * static_cast<std::uint32_t>(cfg.tick)),
        n_(cfg.levels),
        bits_(cfg.levels),
        buffer_(cfg.levels) {
    levels_ = buffer_.data();
    assert(cfg.tick > 0 && std::has_single_bit(cfg.levels));
    assert(std::uint64_t{cfg.levels} * tick_ < (1ull << 26));
    set_base(key_of(reference));
  }

  Px best() const noexcept { return key_of(best_); }  // kNoBid or kNoAsk when empty
  bool empty() const noexcept { return best_ == kNone; }
  // True if the best price here is at least as good as `limit` for an order trading against it.
  OB_INLINE bool reaches(Px limit) const noexcept { return key_of(limit) >= best_; }
  Level& best_level() noexcept { return *best_level_; }
  const Level& best_level() const noexcept { return *best_level_; }
  std::uint64_t recentres() const noexcept { return recentres_; }
  std::size_t far_levels() const noexcept { return far_.size(); }
  void prefault() noexcept { buffer_.prefault(); }

  // Starts loading the level at px, for callers that know the price before they know the order.
  OB_INLINE void prefetch(Px px) const noexcept {
    std::uint32_t i;
    if (OB_LIKELY(index_of(key_of(px), i))) __builtin_prefetch(&levels_[i], 1, 3);
  }

  // Appends an order to the back of its price level. False if the level would overflow.
  OB_INLINE bool push(Slot s) noexcept {
    Order& o = order_[s];
    const Px key = key_of(o.px);
    std::uint32_t i;
    Level* lv;
    if (OB_LIKELY(index_of(key, i))) {
      lv = &levels_[i];
      bits_.set(i);
    } else {
      lv = far_level(key);
    }
    if (OB_UNLIKELY(__builtin_add_overflow(lv->qty, o.qty, &lv->qty))) {
      lv->qty -= o.qty;  // unsigned wrap restores the old value; the level was not empty
      return false;
    }
    const Slot tail = lv->tail;
    o.prev = tail;
    o.next = kNil;
    order_[tail].next = s;  // an empty level links through the unused slot 0
    lv->head = pick(tail == kNil, s, lv->head);
    lv->tail = s;
    ++lv->count;
    const bool better = key < best_;
    best_ = pick(better, key, best_);
    best_level_ = pick(better, lv, best_level_);
    return true;
  }

  // Unlinks an order from anywhere in its queue. The pool slot stays allocated.
  OB_INLINE void unlink(Slot s) noexcept {
    const Order& o = order_[s];
    const Px key = key_of(o.px);
    const Slot prev = o.prev, next = o.next;
    std::uint32_t i = 0;
    const bool inside = OB_LIKELY(index_of(key, i));
    Level& lv = inside ? levels_[i] : far_.find(key)->second;
    lv.qty -= o.qty;
    order_[prev].next = next;
    order_[next].prev = prev;
    lv.head = pick(prev == kNil, next, lv.head);
    lv.tail = pick(next == kNil, prev, lv.tail);
    const bool emptied = --lv.count == 0;
    if (OB_LIKELY(inside)) {
      if (emptied) bits_.clear(i);
      if (emptied & (key == best_)) next_best(i);
    } else if (emptied) {
      drop_far(key);
    }
  }

  // Reduces open quantity in place, keeping queue priority. Precondition: by < open qty.
  OB_INLINE void reduce(Slot s, Qty by) noexcept {
    Order& o = order_[s];
    o.qty -= by;
    level_at(key_of(o.px)).qty -= by;
  }

  // Removes the front order of the best level. Cheaper than unlink(): no lookup needed.
  OB_INLINE void pop_best_front() noexcept {
    Level& lv = *best_level_;
    const Order& o = order_[lv.head];
    const Slot next = o.next;
    lv.qty -= o.qty;
    lv.head = next;
    lv.tail = pick(next == kNil, kNil, lv.tail);
    order_[next].prev = kNil;
    if (--lv.count == 0) drop_level(best_);
  }

  // True if at least `want` shares rest at prices equal to or better than `limit`.
  template <SimdLevel kSimd = kSumSimd>
  bool can_fill(Px limit, Qty want) const noexcept {
    if (!reaches(limit)) return false;
    std::uint64_t have = best_level_->qty;
    if (OB_LIKELY(have >= want)) return true;
    if (OB_UNLIKELY(!far_.empty())) return can_fill_cold(limit, want);

    // Dense walk away from the best price, in blocks, stopping once enough is found.
    std::uint32_t lo;
    index_of(best_, lo);
    ++lo;
    const std::uint32_t hi = limit_index(key_of(limit)) + 1;
    constexpr std::uint32_t kBlock = 16;
    while (have < want && lo < hi) {
      const std::uint32_t n = std::min(kBlock, hi - lo);
      have += simd::sum_qty<kSimd>(&levels_[lo], n);
      lo += n;
    }
    return have >= want;
  }

  // Same answer as can_fill, hopping between occupied levels with the bitmap instead of
  // summing the dense array. Kept for the SIMD-versus-scalar benchmark.
  bool can_fill_bitmap(Px limit, Qty want) const noexcept {
    if (!reaches(limit)) return false;
    std::uint64_t have = best_level_->qty;
    if (have >= want) return true;
    if (!far_.empty()) return can_fill_cold(limit, want);
    std::uint32_t i;
    index_of(best_, i);
    for (;;) {
      const std::int32_t nx = bits_.next_above(i);
      if (nx < 0) return false;
      i = static_cast<std::uint32_t>(nx);
      if (key_at(i) > key_of(limit)) return false;
      have += levels_[i].qty;
      if (have >= want) return true;
    }
  }

  // Shares resting within `ticks` ticks of the best price (inclusive of the best level).
  // Window levels only; far-away orders are never near the best price in practice.
  template <SimdLevel kSimd = kSumSimd>
  std::uint64_t depth(std::uint32_t ticks) const noexcept {
    std::uint32_t i;
    if (empty() || !index_of(best_, i)) return 0;
    return simd::sum_qty<kSimd>(&levels_[i], std::min(i + ticks, n_ - 1) - i + 1);
  }

  const Level* find(Px px) const noexcept { return find_key(key_of(px)); }

  // Visits levels from best to worst until f(px, level) returns false. Not for the hot path.
  template <class F>
  void for_each(F&& f) const {
    auto cold = far_.begin();
    std::int32_t i = bits_.lowest();
    while (i >= 0 || cold != far_.end()) {
      const bool dense = i >= 0 && (cold == far_.end() || key_at(i) < cold->first);
      if (dense) {
        if (!f(key_of(key_at(i)), levels_[i])) return;
        i = bits_.next_above(i);
      } else {
        if (!f(key_of(cold->first), cold->second)) return;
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
      if (first == kNone) first = key_of(px);
      std::uint64_t q = 0;
      std::uint32_t c = 0;
      Slot prev = kNil;
      for (Slot s = lv.head; s != kNil; s = order_[s].next) {
        const Order& o = order_[s];
        ok &= o.px == px && o.prev == prev && o.qty != 0;
        q += o.qty;
        ++c;
        prev = s;
      }
      ok &= prev == lv.tail && q == lv.qty && c == lv.count && c != 0;
      return ok;
    });
    return ok && first == best_ && (empty() || find_key(best_) == best_level_);
  }

 private:
  static constexpr Px kNone = kNoAsk;  // key of "no best price"; kNoBid mirrors to it

  // Negates on mirrored ladders. Its own inverse, so it also turns keys back into prices.
  OB_INLINE Px key_of(Px px) const noexcept { return (px ^ mirror_) - mirror_; }

  // A select the compiler should turn into a conditional move, not a branch.
  template <class T>
  OB_INLINE static T pick(bool c, T a, T b) noexcept {
    return __builtin_unpredictable(c) ? a : b;
  }

  Px key_at(std::uint32_t i) const noexcept { return base_ + static_cast<Px>(i * tick_); }

  // Index of a key if it is inside the window and on the tick grid. The division by the tick is
  // a multiply by a 2^40-scaled reciprocal, exact for every offset below 2^26.
  OB_INLINE bool index_of(Px key, std::uint32_t& i) const noexcept {
    const std::uint32_t d = static_cast<std::uint32_t>(key) - static_cast<std::uint32_t>(base_);
    if (OB_UNLIKELY(d >= span_)) return false;
    i = static_cast<std::uint32_t>((d * inv_) >> 40);
    return OB_LIKELY(i * tick_ == d);
  }

  // Window index of the last level still acceptable at `limit`, which is never better than best.
  std::uint32_t limit_index(Px limit) const noexcept {
    const std::int64_t d = std::int64_t{limit} - base_;
    return d >= span_ ? n_ - 1 : static_cast<std::uint32_t>(d) / tick_;
  }

  const Level* find_key(Px key) const noexcept {
    std::uint32_t i;
    if (index_of(key, i)) return levels_[i].count ? &levels_[i] : nullptr;
    const auto it = far_.find(key);
    return it == far_.end() ? nullptr : &it->second;
  }

  OB_INLINE Level& level_at(Px key) noexcept {
    std::uint32_t i;
    if (OB_LIKELY(index_of(key, i))) return levels_[i];
    return far_.find(key)->second;
  }

  OB_INLINE void drop_level(Px key) noexcept {
    std::uint32_t i;
    if (OB_LIKELY(index_of(key, i))) {
      bits_.clear(i);
      if (key == best_) next_best(i);
    } else {
      drop_far(key);
    }
  }

  // The best level was at index i and has just emptied.
  OB_INLINE void next_best(std::uint32_t i) noexcept {
    const std::int32_t nx = bits_.next_above(i);
    best_ = nx >= 0 ? key_at(static_cast<std::uint32_t>(nx)) : kNone;
    best_level_ = nx >= 0 ? &levels_[static_cast<std::uint32_t>(nx)] : nullptr;
    if (OB_UNLIKELY(far_best_ < best_)) use_far_best();
  }

  OB_NOINLINE void use_far_best() noexcept {
    best_ = far_best_;
    best_level_ = &far_.begin()->second;
  }

  OB_NOINLINE void drop_far(Px key) noexcept {
    far_.erase(key);
    far_best_ = far_.empty() ? kNone : far_.begin()->first;
    if (key == best_) reset_best();
  }

  void reset_best() noexcept {
    const std::int32_t i = bits_.lowest();
    best_ = i >= 0 ? key_at(static_cast<std::uint32_t>(i)) : kNone;
    best_level_ = i >= 0 ? &levels_[static_cast<std::uint32_t>(i)] : nullptr;
    if (far_best_ < best_) use_far_best();
  }

  // Cold path for prices outside the window. If the price would become the new best and is on
  // the tick grid, the window moves to it; otherwise the level lives in the map.
  OB_NOINLINE Level* far_level(Px key) {
    if (key < best_ && key % static_cast<Px>(tick_) == 0) {
      recentre(key);
      std::uint32_t i;
      index_of(key, i);
      bits_.set(i);
      return &levels_[i];
    }
    Level& lv = far_[key];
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
      moved.emplace_back(key_at(static_cast<std::uint32_t>(i)), levels_[i]);
    for (const auto& [key, lv] : moved) {
      std::uint32_t i;
      index_of(key, i);
      levels_[i] = Level{};
      bits_.clear(i);
    }
    moved.insert(moved.end(), far_.begin(), far_.end());
    far_.clear();
    set_base(centre);
    for (const auto& [key, lv] : moved) {
      std::uint32_t i;
      if (index_of(key, i)) {
        levels_[i] = lv;
        bits_.set(i);
      } else {
        far_.emplace(key, lv);
      }
    }
    far_best_ = far_.empty() ? kNone : far_.begin()->first;
    reset_best();
  }

  OB_NOINLINE bool can_fill_cold(Px limit, Qty want) const noexcept {
    std::uint64_t have = 0;
    for_each([&](Px px, const Level& lv) {
      if (key_of(px) > key_of(limit)) return false;
      have += lv.qty;
      return have < want;
    });
    return have >= want;
  }

  // Hot members first, so that one operation touches as few lines as possible.
  Order* order_;  // the pool's nodes
  Level* levels_;
  Level* best_level_ = nullptr;
  std::uint64_t inv_;
  Px best_ = kNone;  // a key, like base_ and far_best_
  Px mirror_;        // 0, or -1 to negate
  Px base_ = 0;
  Px far_best_ = kNone;
  std::uint32_t tick_;
  std::uint32_t span_;
  std::uint32_t n_;
  Bitmap bits_;
  PageBuffer<Level> buffer_;
  std::map<Px, Level> far_;
  std::uint64_t recentres_ = 0;
};

struct BidLadder : Ladder {
  BidLadder(OrderPool& pool, const LadderConfig& cfg, Px reference) : Ladder(pool, cfg, reference, true) {}
};
struct AskLadder : Ladder {
  AskLadder(OrderPool& pool, const LadderConfig& cfg, Px reference) : Ladder(pool, cfg, reference, false) {}
};

}  // namespace ob
