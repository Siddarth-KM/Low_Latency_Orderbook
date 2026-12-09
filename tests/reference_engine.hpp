#pragma once
// Deliberately simple matching engine used as the oracle in differential tests. It shares the
// public types with the real engine but none of its data structures or matching code.
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

#include "ob/events.hpp"

namespace ref {

using namespace ob;

struct Order {
  OrderId id;
  Side side;
  Px px;
  Qty qty;
};

class Engine {
 public:
  explicit Engine(Px tick) : tick_(tick) {}
  std::vector<Event> events;

  void limit(OrderId id, Side side, Px px, Qty qty, Tif tif) {
    if (!good_px(px)) return reject(id, side, px, qty, Reason::BadPrice);
    if (!admit(id, side, px, qty)) return;
    out(EventType::Accept, id, 0, side, px, qty);
    enter(id, side, px, qty, tif);
    sweep_stops();
  }

  void market(OrderId id, Side side, Qty qty, Tif tif) {
    if (!admit(id, side, 0, qty)) return;
    const Px px = side == Side::Buy ? kMaxPx : 0;
    out(EventType::Accept, id, 0, side, px, qty);
    enter(id, side, px, qty, tif == Tif::Fok ? Tif::Fok : Tif::Ioc);
    sweep_stops();
  }

  void stop(OrderId id, Side side, Px trigger, Qty qty) {
    if (!good_px(trigger)) return reject(id, side, trigger, qty, Reason::BadPrice);
    if (!admit(id, side, trigger, qty)) return;
    out(EventType::Accept, id, 0, side, trigger, qty);
    place_stop({id, side, trigger, qty});
    sweep_stops();
  }

  void cancel(OrderId id) {
    auto it = where_.find(id);
    if (it == where_.end()) return reject(id, Side::Buy, 0, 0, Reason::UnknownId);
    const Order o = take(id);
    out(EventType::Cancel, id, 0, o.side, o.px, o.qty, Reason::User);
  }

  void modify(OrderId id, Px px, Qty qty) {
    auto it = where_.find(id);
    if (it == where_.end()) return reject(id, Side::Buy, px, qty, Reason::UnknownId);
    const Where w = it->second;
    if (!good_px(px)) return reject(id, w.side, px, qty, Reason::BadPrice);
    if (qty == 0 || qty > kMaxQty) return reject(id, w.side, px, qty, Reason::BadQty);
    out(EventType::Modify, id, 0, w.side, px, qty);
    for (Order& o : queue(w)) {
      if (o.id == id && o.px == px && qty <= o.qty) {
        o.qty = qty;
        return;
      }
    }
    take(id);
    if (w.is_stop) place_stop({id, w.side, px, qty});
    else enter(id, w.side, px, qty, Tif::Day);
    sweep_stops();
  }

  void replace(OrderId id, OrderId new_id, Px px, Qty qty) {
    auto it = where_.find(id);
    if (it == where_.end()) return reject(id, Side::Buy, px, qty, Reason::UnknownId);
    const Where w = it->second;
    if (!good_px(px)) return reject(new_id, w.side, px, qty, Reason::BadPrice);
    if (!admit(new_id, w.side, px, qty)) return;
    const Order o = take(id);
    out(EventType::Cancel, id, 0, o.side, o.px, o.qty, Reason::User);
    out(EventType::Accept, new_id, 0, o.side, px, qty);
    if (w.is_stop) place_stop({new_id, w.side, px, qty});
    else enter(new_id, w.side, px, qty, Tif::Day);
    sweep_stops();
  }

  using Book = std::map<Px, std::list<Order>>;
  const Book& bids() const { return book_[0]; }
  const Book& asks() const { return book_[1]; }
  const Book& buy_stops() const { return stops_[0]; }
  const Book& sell_stops() const { return stops_[1]; }

 private:
  struct Where {
    bool is_stop;
    Side side;
    Px px;
  };

  bool good_px(Px px) const { return px > 0 && px <= kMaxPx && px % tick_ == 0; }
  bool admit(OrderId id, Side side, Px px, Qty qty) {
    if (qty == 0 || qty > kMaxQty) return reject(id, side, px, qty, Reason::BadQty), false;
    if (id == 0 || where_.count(id)) return reject(id, side, px, qty, Reason::DuplicateId), false;
    return true;
  }
  void out(EventType t, OrderId id, OrderId other, Side side, Px px, Qty qty, Reason r = Reason::None) {
    events.push_back(Event{id, other, px, qty, t, side, r, {}});
  }
  void reject(OrderId id, Side side, Px px, Qty qty, Reason r) { out(EventType::Reject, id, 0, side, px, qty, r); }

  std::list<Order>& queue(const Where& w) { return (w.is_stop ? stops_ : book_)[int(w.side)][w.px]; }

  Order take(OrderId id) {
    const Where w = where_.at(id);
    Book& b = (w.is_stop ? stops_ : book_)[int(w.side)];
    auto level = b.find(w.px);
    for (auto it = level->second.begin();; ++it) {
      if (it->id != id) continue;
      const Order o = *it;
      level->second.erase(it);
      if (level->second.empty()) b.erase(level);
      where_.erase(id);
      return o;
    }
  }

  void enter(OrderId id, Side side, Px px, Qty qty, Tif tif) {
    Book& contra = book_[1 - int(side)];
    auto acceptable = [&](Px p) { return side == Side::Buy ? p <= px : p >= px; };
    if (tif == Tif::Fok) {
      std::uint64_t have = 0;
      for (auto& [p, q] : contra)
        if (acceptable(p))
          for (auto& o : q) have += o.qty;
      if (have < qty) return out(EventType::Cancel, id, 0, side, px, qty, Reason::FokUnfilled);
    }
    while (qty > 0 && !contra.empty()) {
      auto level = side == Side::Buy ? contra.begin() : std::prev(contra.end());
      if (!acceptable(level->first)) break;
      Order& m = level->second.front();
      const Qty fill = std::min(qty, m.qty);
      out(EventType::Trade, id, m.id, side, level->first, fill);
      prints_.push_back(level->first);
      last_ = level->first;
      qty -= fill;
      m.qty -= fill;
      if (m.qty == 0) {
        where_.erase(m.id);
        level->second.pop_front();
        if (level->second.empty()) contra.erase(level);
      }
    }
    if (qty == 0) return;
    if (tif != Tif::Day) return out(EventType::Cancel, id, 0, side, px, qty, Reason::Unfilled);
    book_[int(side)][px].push_back({id, side, px, qty});
    where_[id] = {false, side, px};
  }

  void place_stop(const Order& o) {
    const bool hit = last_ != 0 && (o.side == Side::Buy ? last_ >= o.px : last_ <= o.px);
    if (hit) {
      active_.push_back(o);
    } else {
      stops_[int(o.side)][o.px].push_back(o);
      where_[o.id] = {true, o.side, o.px};
    }
  }

  // Runs activated stops one at a time, collecting newly triggered ones after each.
  void sweep_stops() {
    for (;;) {
      auto printed = [&](auto pred) { for (Px p : prints_) if (pred(p)) return true; return false; };
      for (auto it = stops_[0].begin(); it != stops_[0].end();) {  // ascending
        if (!printed([&](Px p) { return p >= it->first; })) { ++it; continue; }
        for (auto& o : it->second) { active_.push_back(o); where_.erase(o.id); }
        it = stops_[0].erase(it);
      }
      for (auto it = stops_[1].rbegin(); it != stops_[1].rend();) {  // descending
        if (!printed([&](Px p) { return p <= it->first; })) { ++it; continue; }
        for (auto& o : it->second) { active_.push_back(o); where_.erase(o.id); }
        it = std::make_reverse_iterator(stops_[1].erase(std::next(it).base()));
      }
      prints_.clear();
      if (active_.empty()) return;
      const Order o = active_.front();
      active_.pop_front();
      out(EventType::Trigger, o.id, 0, o.side, o.px, o.qty);
      enter(o.id, o.side, o.side == Side::Buy ? kMaxPx : 0, o.qty, Tif::Ioc);
    }
  }

  Px tick_;
  Px last_ = 0;
  Book book_[2];
  Book stops_[2];
  std::unordered_map<OrderId, Where> where_;
  std::vector<Px> prints_;
  std::deque<Order> active_;
};

}  // namespace ref
