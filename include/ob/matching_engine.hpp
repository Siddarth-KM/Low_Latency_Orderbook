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
        tick_(cfg.enforce_tick ? cfg.book.tick : 1),
        symbol_(cfg.symbol),
        trusted_ids_(cfg.trusted_ids),
        bids_(store.pool, cfg.book, cfg.reference),
        asks_(store.pool, cfg.book, cfg.reference),
        buy_stops_(store.pool, cfg.stops, cfg.reference),
        sell_stops_(store.pool, cfg.stops, cfg.reference) {}

  MatchingEngine(const MatchingEngine&) = delete;
  MatchingEngine& operator=(const MatchingEngine&) = delete;

  OB_INLINE void limit(OrderId id, Side side, Px px, Qty qty, Tif tif = Tif::Day, std::uint32_t owner = 0) noexcept {
    if (OB_UNLIKELY(!valid_px(px))) return reject(id, side, px, qty, Reason::BadPrice);
    if (!admit(id, side, px, qty)) return;
    if (side == Side::Buy) enter<Side::Buy>(id, px, qty, tif, owner);
    else enter<Side::Sell>(id, px, qty, tif, owner);
  }

  OB_INLINE void market(OrderId id, Side side, Qty qty, Tif tif = Tif::Ioc, std::uint32_t owner = 0) noexcept {
    if (!admit(id, side, 0, qty)) return;
    if (tif == Tif::Day) tif = Tif::Ioc;
    if (side == Side::Buy) enter<Side::Buy>(id, kMaxPx, qty, tif, owner);
    else enter<Side::Sell>(id, 0, qty, tif, owner);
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
    if (o.side == Side::Buy) requeue<Side::Buy>(s);
    else requeue<Side::Sell>(s);
  }

  // Cancels `id` and enters `new_id` on the same side and of the same kind, as one operation.
  // Same events as a cancel followed by a new order, but the order keeps its pool slot. An
  // invalid request is rejected under new_id and leaves the original order alone.
  OB_INLINE void replace(OrderId id, OrderId new_id, Px px, Qty qty) noexcept {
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
    if (o.side == Side::Buy) reenter<Side::Buy>(s);
    else reenter<Side::Sell>(s);
  }

  Px best_bid() const noexcept { return bids_.best(); }
  Px best_ask() const noexcept { return asks_.best(); }
  Px last_trade() const noexcept { return last_; }  // 0 before the first trade
  const BidLadder& bids() const noexcept { return bids_; }
  const AskLadder& asks() const noexcept { return asks_; }
  const AskLadder& buy_stops() const noexcept { return buy_stops_; }
  const BidLadder& sell_stops() const noexcept { return sell_stops_; }
  OrderStore& store() noexcept { return *store_; }

  bool check_invariants() const {
    return bids_.check_invariants() && asks_.check_invariants() && buy_stops_.check_invariants() &&
           sell_stops_.check_invariants() && (bids_.empty() || asks_.empty() || bids_.best() < asks_.best());
  }

  void prefault() noexcept {
    bids_.prefault();
    asks_.prefault();
    buy_stops_.prefault();
    sell_stops_.prefault();
  }

 private:
  template <Side S>
  auto& own() noexcept {
    if constexpr (S == Side::Buy) return bids_; else return asks_;
  }
  template <Side S>
  auto& contra() noexcept {
    if constexpr (S == Side::Buy) return asks_; else return bids_;
  }
  template <Side S>
  static constexpr bool crosses(Px limit, Px best) noexcept {
    // An empty side's sentinel best never crosses, because valid limits stay inside [0, kMaxPx].
    return S == Side::Buy ? limit >= best : limit <= best;
  }

  OB_INLINE bool valid_px(Px px) const noexcept {
    return px > 0 && px <= kMaxPx && static_cast<std::uint32_t>(px) % static_cast<std::uint32_t>(tick_) == 0;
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

  template <Side S>
  OB_INLINE void enter(OrderId id, Px px, Qty qty, Tif tif, std::uint32_t owner) noexcept {
    emit(EventType::Accept, id, 0, S, px, qty);
    if (OB_UNLIKELY(tif == Tif::Fok) && !contra<S>().can_fill(px, qty))
      return emit(EventType::Cancel, id, 0, S, px, qty, Reason::FokUnfilled);

    const bool crossing = crosses<S>(px, contra<S>().best());
    if (crossing) qty = match<S>(id, px, qty);
    if (qty != 0) {
      if (tif != Tif::Day) {
        emit(EventType::Cancel, id, 0, S, px, qty, Reason::Unfilled);
      } else {
        const Slot s = store_->pool.alloc();
        store_->pool[s] = Order{id, qty, px, kNil, kNil, owner, symbol_, S, Kind::Limit};
        if (OB_LIKELY(own<S>().push(s))) {
          remember(id, s);
        } else {
          store_->pool.free(s);
          emit(EventType::Cancel, id, 0, S, px, qty, Reason::Capacity);
        }
      }
    }
    if (crossing) after_trades();
  }

  // Trades against the other side until done or no longer crossing. Returns what is left.
  template <Side S>
  Qty match(OrderId taker, Px limit, Qty qty) noexcept {
    auto& book = contra<S>();
    OrderPool& pool = store_->pool;
    do {
      const Px px = book.best();
      last_ = px;
      lo_ = std::min(lo_, px);
      hi_ = std::max(hi_, px);
      const Slot s = book.best_level().head;
      Order& maker = pool[s];
      if (qty < maker.qty) {
        emit(EventType::Trade, taker, maker.id, S, px, qty);
        maker.qty -= qty;
        book.best_level().qty -= qty;
        return 0;
      }
      pool.prefetch(maker.next);
      emit(EventType::Trade, taker, maker.id, S, px, maker.qty);
      qty -= maker.qty;
      book.pop_best_front();
      store_->ids.erase(maker.id, s);
      pool.free(s);
    } while (qty != 0 && crosses<S>(limit, book.best()));
    return qty;
  }

  // A limit order whose price changed or size grew: re-enters as if new, keeping its slot.
  template <Side S>
  OB_INLINE void requeue(Slot s) noexcept {
    Order& o = store_->pool[s];
    const bool crossing = crosses<S>(o.px, contra<S>().best());
    if (crossing) o.qty = match<S>(o.id, o.px, o.qty);
    if (o.qty == 0) {
      store_->ids.erase(o.id, s);
      store_->pool.free(s);
    } else if (OB_UNLIKELY(!own<S>().push(s))) {
      drop(s);
    }
    if (crossing) after_trades();
  }

  // Second half of replace(): the order is in its slot but in neither a queue nor the id map.
  template <Side S>
  OB_INLINE void reenter(Slot s) noexcept {
    Order& o = store_->pool[s];
    const bool crossing = crosses<S>(o.px, contra<S>().best());
    if (crossing) o.qty = match<S>(o.id, o.px, o.qty);
    if (OB_UNLIKELY(o.qty == 0)) {
      store_->pool.free(s);
    } else if (OB_LIKELY(own<S>().push(s))) {
      remember(o.id, s);
    } else {
      store_->pool.free(s);
      emit(EventType::Cancel, o.id, 0, S, o.px, o.qty, Reason::Capacity);
    }
    if (crossing) after_trades();
  }

  // Rests or activates a stop that is in neither a queue nor the id map.
  OB_INLINE void place_stop(Slot s) noexcept {
    const Order& o = store_->pool[s];
    if (OB_UNLIKELY(triggered_by_last(o.side, o.px))) {
      activate(s);
      run_stops();
    } else if (OB_LIKELY(push_stop(s))) {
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
    } else if (!push_stop(s)) {
      drop(s);
    }
  }

  OB_NOINLINE void drop(Slot s) noexcept {
    const Order& o = store_->pool[s];
    emit(EventType::Cancel, o.id, 0, o.side, o.px, o.qty, Reason::Capacity);
    store_->ids.erase(o.id, s);
    store_->pool.free(s);
  }

  OB_INLINE void unlink(Slot s) noexcept {
    const Order& o = store_->pool[s];
    if (OB_LIKELY(o.kind == Kind::Limit)) {
      if (o.side == Side::Buy) bids_.unlink(s); else asks_.unlink(s);
    } else {
      if (o.side == Side::Buy) buy_stops_.unlink(s); else sell_stops_.unlink(s);
    }
  }
  OB_INLINE void reduce(Slot s, Qty by) noexcept {
    const Order& o = store_->pool[s];
    if (OB_LIKELY(o.kind == Kind::Limit)) {
      if (o.side == Side::Buy) bids_.reduce(s, by); else asks_.reduce(s, by);
    } else {
      if (o.side == Side::Buy) buy_stops_.reduce(s, by); else sell_stops_.reduce(s, by);
    }
  }
  bool push_stop(Slot s) noexcept {
    return store_->pool[s].side == Side::Buy ? buy_stops_.push(s) : sell_stops_.push(s);
  }

  // ---- stops ----------------------------------------------------------------------------

  bool triggered_by_last(Side side, Px trigger) const noexcept {
    return last_ != 0 && (side == Side::Buy ? last_ >= trigger : last_ <= trigger);
  }

  OB_INLINE void after_trades() noexcept {
    if (OB_UNLIKELY(buy_stops_.best() <= hi_ || sell_stops_.best() >= lo_)) {
      collect_triggered();
      run_stops();
    }
    lo_ = kNoAsk;
    hi_ = kNoBid;
  }

  // Moves every stop reached by [lo_, hi_] to the activation queue, then resets the range.
  void collect_triggered() noexcept {
    while (buy_stops_.best() <= hi_) take_front(buy_stops_);
    while (sell_stops_.best() >= lo_) take_front(sell_stops_);
    lo_ = kNoAsk;
    hi_ = kNoBid;
  }

  template <class L>
  void take_front(L& stops) noexcept {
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
      const Px limit = o.side == Side::Buy ? kMaxPx : 0;
      if (o.side == Side::Buy) {
        if (!asks_.empty()) left = match<Side::Buy>(o.id, limit, left);
      } else {
        if (!bids_.empty()) left = match<Side::Sell>(o.id, limit, left);
      }
      if (left != 0) emit(EventType::Cancel, o.id, 0, o.side, limit, left, Reason::Unfilled);
      collect_triggered();
    }
  }

  OrderStore* store_;
  Sink* sink_;
  Px last_ = 0;
  Px lo_ = kNoAsk;  // price range printed since stops were last evaluated
  Px hi_ = kNoBid;
  Px tick_;
  std::uint16_t symbol_;
  bool trusted_ids_;
  BidLadder bids_;
  AskLadder asks_;
  AskLadder buy_stops_;   // lowest trigger first
  BidLadder sell_stops_;  // highest trigger first
  OrderId max_id_ = 0;  // highest id that ever rested here
  Slot active_head_ = kNil;
  Slot active_tail_ = kNil;
};

}  // namespace ob
