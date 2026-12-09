#pragma once
// Price-time priority matching engine for one symbol. Single-threaded; several engines can
// share one OrderStore, which is how multiple symbols share a pool and an id map.
//
// Rules
//  * Trades print at the resting order's price.
//  * Market and IOC orders cancel whatever is left after matching. A Market order ignores Day.
//  * FOK is checked against available quantity before the book is touched.
//  * modify() takes the new open quantity. Same price and no larger: priority is kept.
//    Anything else goes to the back of the queue and may trade.
//  * Stops become market orders when the last trade price reaches the trigger. They are
//    evaluated after the incoming order has completed, over the whole price range it printed,
//    and run one at a time: buy stops (lowest trigger first), then sell stops (highest first),
//    first-in-first-out at each trigger. Stops set off by those trades queue behind them.
#include <algorithm>

#include "ob/events.hpp"
#include "ob/id_map.hpp"
#include "ob/ladder.hpp"
#include "ob/order_pool.hpp"

namespace ob {

// Engines that share a store must be given ids that are unique across all of them, as ITCH
// order references are. Each engine detects duplicates of its own orders only.
struct OrderStore {
  explicit OrderStore(std::uint32_t max_orders, std::uint32_t hot_sets = IdMap::kDefaultHotSets)
      : pool(max_orders), ids(pool, max_orders, hot_sets) {}
  OrderStore(const OrderStore&) = delete;  // ids points at pool
  OrderStore& operator=(const OrderStore&) = delete;
  void prefault() noexcept {
    pool.prefault();
    ids.prefault();
  }
  OrderPool pool;
  IdMap ids;
};

struct EngineConfig {
  LadderConfig book{};
  LadderConfig stops{100, 65536};
  Px reference = 1'000'000;  // centre of the price window, e.g. yesterday's close
  std::uint16_t symbol = 0;
  bool enforce_tick = true;  // reject prices that are not a multiple of the tick
  bool trusted_ids = false;  // ids are guaranteed unique upstream: skip duplicate detection
};

template <class Sink>
class MatchingEngine {
 public:
  MatchingEngine(OrderStore& store, Sink& sink, const EngineConfig& cfg = {})
      : store_(&store),
        sink_(&sink),
        tick_inverse_(~std::uint64_t{0} / static_cast<std::uint32_t>(cfg.enforce_tick ? cfg.book.tick : 1) + 1),
        symbol_(cfg.symbol),
        trusted_ids_(cfg.trusted_ids),
        ladder_{BidLadder(store.pool, cfg.book, cfg.reference), AskLadder(store.pool, cfg.book, cfg.reference),
                AskLadder(store.pool, cfg.stops, cfg.reference), BidLadder(store.pool, cfg.stops, cfg.reference)} {}

  MatchingEngine(const MatchingEngine&) = delete;
  MatchingEngine& operator=(const MatchingEngine&) = delete;

  OB_INLINE void limit(OrderId id, Side side, Px px, Qty qty, Tif tif = Tif::Day, std::uint32_t owner = 0) noexcept {
    if (OB_UNLIKELY(!valid_px(px))) return reject(id, side, px, qty, Reason::BadPrice);
    if (!admit(id, side, px, qty)) return;
    enter(id, side, px, qty, tif, owner);
  }

  OB_INLINE void market(OrderId id, Side side, Qty qty, Tif tif = Tif::Ioc, std::uint32_t owner = 0) noexcept {
    if (!admit(id, side, 0, qty)) return;
    if (tif == Tif::Day) tif = Tif::Ioc;
    enter(id, side, worst_px(side), qty, tif, owner);
  }

  OB_INLINE void stop(OrderId id, Side side, Px trigger, Qty qty, std::uint32_t owner = 0) noexcept {
    if (OB_UNLIKELY(!valid_px(trigger))) return reject(id, side, trigger, qty, Reason::BadPrice);
    if (!admit(id, side, trigger, qty)) return;
    emit(EventType::Accept, id, 0, side, trigger, qty);
    const Slot s = store_->pool.alloc();
    store_->pool[s] = Order{id, qty, trigger, kNil, kNil, owner, symbol_, side, Kind::Stop};
    place_stop(s);
  }

  OB_INLINE void cancel(OrderId id) noexcept {
    const Slot s = lookup(id);
    if (OB_UNLIKELY(s == kNil)) return reject(id, Side::Buy, 0, 0, Reason::UnknownId);
    const Order& o = store_->pool[s];
    emit(EventType::Cancel, id, 0, o.side, o.px, o.qty, Reason::User);
    unlink(s);
    store_->ids.erase(id, s);
    store_->pool.free(s);
  }

  OB_INLINE void modify(OrderId id, Px px, Qty qty) noexcept {
    const Slot s = lookup(id);
    if (OB_UNLIKELY(s == kNil)) return reject(id, Side::Buy, px, qty, Reason::UnknownId);
    Order& o = store_->pool[s];
    if (OB_UNLIKELY(!valid_px(px))) return reject(id, o.side, px, qty, Reason::BadPrice);
    if (OB_UNLIKELY(qty == 0 || qty > kMaxQty)) return reject(id, o.side, px, qty, Reason::BadQty);
    emit(EventType::Modify, id, 0, o.side, px, qty);

    if (px == o.px && qty <= o.qty) {
      if (qty < o.qty) reduce(s, o.qty - qty);
      return;
    }
    unlink(s);
    o.px = px;
    o.qty = qty;
    if (OB_UNLIKELY(o.kind == Kind::Stop)) return requeue_stop(s);
    requeue(s);
  }

  // Cancels `id` and enters `new_id` on the same side and of the same kind, as one operation.
  // Same events as a cancel followed by a new order, but the order keeps its pool slot. An
  // invalid request is rejected under new_id and leaves the original order alone.
  OB_INLINE void replace(OrderId id, OrderId new_id, Px px, Qty qty) noexcept {
    store_->ids.prefetch(new_id);
    ladder_[0].prefetch(px);  // the side is not known until the order has been read
    ladder_[1].prefetch(px);
    const Slot s = lookup(id);
    if (OB_UNLIKELY(s == kNil)) return reject(id, Side::Buy, px, qty, Reason::UnknownId);
    Order& o = store_->pool[s];
    if (OB_UNLIKELY(!valid_px(px))) return reject(new_id, o.side, px, qty, Reason::BadPrice);
    if (OB_UNLIKELY(qty == 0 || qty > kMaxQty)) return reject(new_id, o.side, px, qty, Reason::BadQty);
    if (OB_UNLIKELY(duplicate(new_id))) return reject(new_id, o.side, px, qty, Reason::DuplicateId);
    emit(EventType::Cancel, id, 0, o.side, o.px, o.qty, Reason::User);
    unlink(s);
    store_->ids.erase(id, s);
    emit(EventType::Accept, new_id, 0, o.side, px, qty);
    o.id = new_id;
    o.px = px;
    o.qty = qty;
    if (OB_UNLIKELY(o.kind == Kind::Stop)) return place_stop(s);
    reenter(s);
  }

  Px best_bid() const noexcept { return bids().best(); }
  Px best_ask() const noexcept { return asks().best(); }
  Px last_trade() const noexcept { return last_; }  // 0 before the first trade
  const Ladder& bids() const noexcept { return ladder_[0]; }
  const Ladder& asks() const noexcept { return ladder_[1]; }
  const Ladder& buy_stops() const noexcept { return ladder_[2]; }
  const Ladder& sell_stops() const noexcept { return ladder_[3]; }
  OrderStore& store() noexcept { return *store_; }

  bool check_invariants() const {
    for (const Ladder& l : ladder_)
      if (!l.check_invariants()) return false;
    return bids().empty() || asks().empty() || best_bid() < best_ask();
  }

  void prefault() noexcept {
    for (Ladder& l : ladder_) l.prefault();
  }

 private:
  OB_INLINE Ladder& own(Side s) noexcept { return ladder_[static_cast<unsigned>(s)]; }
  OB_INLINE Ladder& contra(Side s) noexcept { return ladder_[static_cast<unsigned>(s) ^ 1]; }
  OB_INLINE Ladder& home(const Order& o) noexcept {
    return ladder_[static_cast<unsigned>(o.side) | static_cast<unsigned>(o.kind) << 1];
  }
  // Limit price of a market order.
  static constexpr Px worst_px(Side s) noexcept { return s == Side::Buy ? kMaxPx : 0; }

  OB_INLINE bool valid_px(Px px) const noexcept {
    // px % tick == 0 as one multiply (Lemire, Kaser and Kurz), exact for every 32-bit price.
    return px > 0 && px <= kMaxPx && static_cast<std::uint32_t>(px) * tick_inverse_ <= tick_inverse_ - 1;
  }

  OB_INLINE void emit(EventType t, OrderId id, OrderId other, Side side, Px px, Qty qty,
                      Reason r = Reason::None) noexcept {
    (*sink_)(Event{id, other, px, qty, t, side, r, {}});
  }
  OB_NOINLINE void reject(OrderId id, Side side, Px px, Qty qty, Reason r) noexcept {
    emit(EventType::Reject, id, 0, side, px, qty, r);
  }

  // Checks shared by every new order.
  OB_INLINE bool admit(OrderId id, Side side, Px px, Qty qty) noexcept {
    if (OB_UNLIKELY(qty == 0 || qty > kMaxQty)) return reject(id, side, px, qty, Reason::BadQty), false;
    if (OB_UNLIKELY(duplicate(id))) return reject(id, side, px, qty, Reason::DuplicateId), false;
    if (OB_UNLIKELY(store_->pool.full())) return reject(id, side, px, qty, Reason::Capacity), false;
    return true;
  }
  OB_INLINE bool duplicate(OrderId id) const noexcept {
    // An id above every id this engine has ever rested cannot be one of its live orders, so the
    // usual case needs no lookup (which would be a guaranteed miss in every tier of the map).
    return OB_UNLIKELY(id <= max_id_) && (id == 0 || (!trusted_ids_ && store_->ids.find(id) != kNil));
  }

  OB_INLINE void remember(OrderId id, Slot s) noexcept {
    store_->ids.insert(id, s);
    max_id_ = std::max(max_id_, id);
  }

  OB_INLINE Slot lookup(OrderId id) const noexcept {
    if (OB_UNLIKELY(id == 0)) return kNil;  // zero marks empty map entries
    const Slot s = store_->ids.find(id);
    return OB_LIKELY(s != kNil && store_->pool[s].symbol == symbol_) ? s : kNil;
  }

  OB_INLINE void enter(OrderId id, Side side, Px px, Qty qty, Tif tif, std::uint32_t owner) noexcept {
    emit(EventType::Accept, id, 0, side, px, qty);
    if (OB_UNLIKELY(tif == Tif::Fok) && !contra(side).can_fill(px, qty))
      return emit(EventType::Cancel, id, 0, side, px, qty, Reason::FokUnfilled);

    const bool crossing = contra(side).reaches(px);
    if (crossing) qty = match(id, side, px, qty);
    if (qty != 0) {
      if (tif != Tif::Day) {
        emit(EventType::Cancel, id, 0, side, px, qty, Reason::Unfilled);
      } else {
        const Slot s = store_->pool.alloc();
        store_->pool[s] = Order{id, qty, px, kNil, kNil, owner, symbol_, side, Kind::Limit};
        if (OB_LIKELY(own(side).push(s))) {
          remember(id, s);
        } else {
          store_->pool.free(s);
          emit(EventType::Cancel, id, 0, side, px, qty, Reason::Capacity);
        }
      }
    }
    if (crossing) after_trades();
  }

  // Trades against the other side until done or no longer crossing. Returns what is left.
  Qty match(OrderId taker, Side side, Px limit, Qty qty) noexcept {
    Ladder& book = contra(side);
    OrderPool& pool = store_->pool;
    do {
      const Px px = book.best();
      last_ = px;
      lo_ = std::min(lo_, px);
      hi_ = std::max(hi_, px);
      const Slot s = book.best_level().head;
      Order& maker = pool[s];
      if (qty < maker.qty) {
        emit(EventType::Trade, taker, maker.id, side, px, qty);
        maker.qty -= qty;
        book.best_level().qty -= qty;
        return 0;
      }
      pool.prefetch(maker.next);
      emit(EventType::Trade, taker, maker.id, side, px, maker.qty);
      qty -= maker.qty;
      book.pop_best_front();
      store_->ids.erase(maker.id, s);
      pool.free(s);
    } while (qty != 0 && book.reaches(limit));
    return qty;
  }

  // A limit order whose price changed or size grew: re-enters as if new, keeping its slot.
  OB_INLINE void requeue(Slot s) noexcept {
    Order& o = store_->pool[s];
    const bool crossing = contra(o.side).reaches(o.px);
    if (crossing) o.qty = match(o.id, o.side, o.px, o.qty);
    if (o.qty == 0) {
      store_->ids.erase(o.id, s);
      store_->pool.free(s);
    } else if (OB_UNLIKELY(!own(o.side).push(s))) {
      drop(s);
    }
    if (crossing) after_trades();
  }

  // Second half of replace(): the order is in its slot but in neither a queue nor the id map.
  OB_INLINE void reenter(Slot s) noexcept {
    Order& o = store_->pool[s];
    const bool crossing = contra(o.side).reaches(o.px);
    if (crossing) o.qty = match(o.id, o.side, o.px, o.qty);
    if (OB_UNLIKELY(o.qty == 0)) {
      store_->pool.free(s);
    } else if (OB_LIKELY(own(o.side).push(s))) {
      remember(o.id, s);
    } else {
      store_->pool.free(s);
      emit(EventType::Cancel, o.id, 0, o.side, o.px, o.qty, Reason::Capacity);
    }
    if (crossing) after_trades();
  }

  // Rests or activates a stop that is in neither a queue nor the id map.
  OB_INLINE void place_stop(Slot s) noexcept {
    const Order& o = store_->pool[s];
    if (OB_UNLIKELY(triggered_by_last(o.side, o.px))) {
      activate(s);
      run_stops();
    } else if (OB_LIKELY(home(o).push(s))) {
      remember(o.id, s);
    } else {
      store_->pool.free(s);
      emit(EventType::Cancel, o.id, 0, o.side, o.px, o.qty, Reason::Capacity);
    }
  }

  OB_NOINLINE void requeue_stop(Slot s) noexcept {
    const Order& o = store_->pool[s];
    if (triggered_by_last(o.side, o.px)) {
      store_->ids.erase(o.id, s);
      activate(s);
      run_stops();
    } else if (!home(o).push(s)) {
      drop(s);
    }
  }

  OB_NOINLINE void drop(Slot s) noexcept {
    const Order& o = store_->pool[s];
    emit(EventType::Cancel, o.id, 0, o.side, o.px, o.qty, Reason::Capacity);
    store_->ids.erase(o.id, s);
    store_->pool.free(s);
  }

  OB_INLINE void unlink(Slot s) noexcept { home(store_->pool[s]).unlink(s); }
  OB_INLINE void reduce(Slot s, Qty by) noexcept { home(store_->pool[s]).reduce(s, by); }

  // ---- stops ----------------------------------------------------------------------------

  bool triggered_by_last(Side side, Px trigger) const noexcept {
    return last_ != 0 && (side == Side::Buy ? last_ >= trigger : last_ <= trigger);
  }

  OB_INLINE void after_trades() noexcept {
    if (OB_UNLIKELY(buy_stops().best() <= hi_ || sell_stops().best() >= lo_)) {
      collect_triggered();
      run_stops();
    }
    lo_ = kNoAsk;
    hi_ = kNoBid;
  }

  // Moves every stop reached by [lo_, hi_] to the activation queue, then resets the range.
  void collect_triggered() noexcept {
    while (buy_stops().best() <= hi_) take_front(ladder_[2]);
    while (sell_stops().best() >= lo_) take_front(ladder_[3]);
    lo_ = kNoAsk;
    hi_ = kNoBid;
  }

  void take_front(Ladder& stops) noexcept {
    const Slot s = stops.best_level().head;
    stops.pop_best_front();
    store_->ids.erase(store_->pool[s].id, s);
    activate(s);
  }

  // The activation queue is threaded through the pool nodes, so it never allocates.
  void activate(Slot s) noexcept {
    store_->pool[s].next = kNil;
    if (active_tail_ != kNil) store_->pool[active_tail_].next = s; else active_head_ = s;
    active_tail_ = s;
  }

  OB_NOINLINE void run_stops() noexcept {
    while (active_head_ != kNil) {
      const Slot s = active_head_;
      const Order o = store_->pool[s];
      active_head_ = o.next;
      if (active_head_ == kNil) active_tail_ = kNil;
      store_->pool.free(s);

      emit(EventType::Trigger, o.id, 0, o.side, o.px, o.qty);
      Qty left = o.qty;
      const Px limit = worst_px(o.side);
      if (!contra(o.side).empty()) left = match(o.id, o.side, limit, left);
      if (left != 0) emit(EventType::Cancel, o.id, 0, o.side, limit, left, Reason::Unfilled);
      collect_triggered();
    }
  }

  OrderStore* store_;
  Sink* sink_;
  Px last_ = 0;
  Px lo_ = kNoAsk;  // price range printed since stops were last evaluated
  Px hi_ = kNoBid;
  std::uint64_t tick_inverse_;
  std::uint16_t symbol_;
  bool trusted_ids_;
  Ladder ladder_[4];  // bids, asks, buy stops (lowest trigger first), sell stops (highest first)
  OrderId max_id_ = 0;  // highest id that ever rested here
  Slot active_head_ = kNil;
  Slot active_tail_ = kNil;
};

}  // namespace ob
