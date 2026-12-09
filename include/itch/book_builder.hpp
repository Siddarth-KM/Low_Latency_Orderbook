#pragma once
// Rebuilds displayed books from ITCH messages. One builder serves many symbols, which share an
// order pool and id map; each symbol has its own pair of ladders.
#include <memory>
#include <string>
#include <vector>

#include "itch/messages.hpp"
#include "ob/matching_engine.hpp"

namespace itch {

struct Book {
  Book(ob::OrderStore& store, const ob::LadderConfig& cfg) : bids(store.pool, cfg, 0), asks(store.pool, cfg, 0) {}
  ob::BidLadder bids;
  ob::AskLadder asks;

  OB_INLINE bool push(ob::Slot s, Side side) noexcept { return side == Side::Buy ? bids.push(s) : asks.push(s); }
  OB_INLINE void unlink(ob::Slot s, Side side) noexcept { side == Side::Buy ? bids.unlink(s) : asks.unlink(s); }
  OB_INLINE void reduce(ob::Slot s, Side side, Qty by) noexcept {
    side == Side::Buy ? bids.reduce(s, by) : asks.reduce(s, by);
  }
};

struct BuilderStats {
  std::uint64_t unknown_ref = 0;    // message about an order we never saw
  std::uint64_t over_execute = 0;   // reduces an order by more than its open quantity
  std::uint64_t duplicate_ref = 0;
  std::uint64_t dropped = 0;        // pool or level capacity
};

class BookBuilder {
 public:
  BookBuilder(std::uint32_t max_orders, const ob::LadderConfig& cfg) : store_(max_orders), cfg_(cfg), books_(65536) {}

  void add_symbol(std::uint16_t loc) { add_symbol(loc, cfg_); }
  void add_symbol(std::uint16_t loc, const ob::LadderConfig& cfg) {
    if (!books_[loc]) books_[loc] = std::make_unique<Book>(store_, cfg);
  }
  Book* book(std::uint16_t loc) noexcept { return books_[loc].get(); }
  ob::OrderStore& store() noexcept { return store_; }
  const BuilderStats& stats() const noexcept { return stats_; }

  OB_INLINE void on(const Add& m) noexcept { insert(m.locate, m.ref, m.side, m.qty, m.px); }
  OB_INLINE void on(const Execute& m) noexcept { take(m.ref, m.qty); }
  OB_INLINE void on(const ExecutePx& m) noexcept { take(m.ref, m.qty); }
  OB_INLINE void on(const Reduce& m) noexcept { take(m.ref, m.qty); }
  OB_INLINE void on(const Delete& m) noexcept {
    const ob::Slot s = store_.ids.erase(m.ref);
    if (OB_UNLIKELY(s == ob::kNil)) { ++stats_.unknown_ref; return; }
    remove(s);
  }
  OB_INLINE void on(const Replace& m) noexcept {
    const ob::Slot s = store_.ids.erase(m.ref);
    if (OB_UNLIKELY(s == ob::kNil)) { ++stats_.unknown_ref; return; }
    const Side side = store_.pool[s].side;
    remove(s);
    insert(m.locate, m.new_ref, side, m.qty, m.px);
  }
  template <class Other>
  OB_INLINE void on(const Other&) noexcept {}

 private:
  OB_INLINE void insert(std::uint16_t loc, OrderId ref, Side side, Qty qty, Px px) noexcept {
    Book* b = books_[loc].get();
    if (OB_UNLIKELY(!b)) return;
    if (OB_UNLIKELY(store_.ids.find(ref) != ob::kNil)) { ++stats_.duplicate_ref; return; }
    if (OB_UNLIKELY(store_.pool.full())) { ++stats_.dropped; return; }
    const ob::Slot s = store_.pool.alloc();
    store_.pool[s] = ob::Order{ref, qty, px, ob::kNil, ob::kNil, 0, loc, side, ob::Kind::Limit};
    if (OB_UNLIKELY(!b->push(s, side))) {
      store_.pool.free(s);
      ++stats_.dropped;
      return;
    }
    store_.ids.insert(ref, s);
  }
  OB_INLINE void take(OrderId ref, Qty qty) noexcept {
    const ob::Slot s = store_.ids.find(ref);
    if (OB_UNLIKELY(s == ob::kNil)) { ++stats_.unknown_ref; return; }
    const ob::Order& o = store_.pool[s];
    if (qty < o.qty) {
      books_[o.symbol]->reduce(s, o.side, qty);
      return;
    }
    if (OB_UNLIKELY(qty > o.qty)) ++stats_.over_execute;
    store_.ids.erase(ref, s);
    remove(s);
  }
  OB_INLINE void remove(ob::Slot s) noexcept {
    const ob::Order& o = store_.pool[s];
    books_[o.symbol]->unlink(s, o.side);
    store_.pool.free(s);
  }

  ob::OrderStore store_;
  ob::LadderConfig cfg_;
  std::vector<std::unique_ptr<Book>> books_;
  BuilderStats stats_;
};

}  // namespace itch
