#pragma once
// Avellaneda-Stoikov market maker that quotes a ladder of price levels.
//
//   reservation price  r = mid - q * gamma * sigma^2 * T
//   half spread        h = gamma * sigma^2 * T / 2 + ln(1 + gamma / k) / gamma
//
// q is inventory in lots, T a rolling horizon rather than time to the close, sigma the mid
// volatility in dollars per sqrt(second), and k the decay of fill intensity per dollar.
// The first level quotes r -/+ h; further levels step away one tick at a time.
#include <algorithm>
#include <cmath>
#include <vector>

#include "ob/types.hpp"

namespace sim {

using ob::OrderId;
using ob::Px;
using ob::Qty;
using ob::Side;

struct MakerConfig {
  double gamma = 0.05;        // risk aversion per dollar per lot
  double horizon = 60.0;      // seconds
  double k = 100.0;           // from calibration
  double sigma = 0.013;       // starting estimate; updated online
  double vol_halflife = 120;  // seconds
  Qty lot = 100;
  int levels = 10;
  int max_lots = 20;          // hard inventory limit, either direction
  double latency = 10e-6;     // seconds from seeing the book to orders reaching it
  double maker_fee = 0.0;     // dollars per share; negative is a rebate
  double taker_fee = 0.0;
  Px tick = 100;
};

struct Quote {
  OrderId id;
  Px px;
  Qty qty;
};

struct Action {
  bool is_cancel;
  Side side;
  OrderId id;  // cancels only
  Px px;
  Qty qty;
};

class MarketMaker {
 public:
  explicit MarketMaker(const MakerConfig& c) : c_(c), var_(c.sigma * c.sigma) {}

  // Volatility estimate from mid changes, weighted by elapsed time.
  void observe_mid(double t, double mid) {
    if (last_mid_ > 0 && t - last_t_ >= 1.0) {
      const double dt = t - last_t_, w = std::exp2(-dt / c_.vol_halflife);
      var_ = w * var_ + (1 - w) * (mid - last_mid_) * (mid - last_mid_) / dt;
    }
    if (last_mid_ <= 0 || t - last_t_ >= 1.0) {
      last_mid_ = mid;
      last_t_ = t;
    }
  }

  // Compares target quotes with live ones and lists the changes: every cancel, then every new
  // order. Prices that are still wanted keep their orders, and with them their queue position.
  // best_bid / best_ask exclude nothing: quotes are clamped so as never to cross the book.
  void decide(Px best_bid, Px best_ask, std::vector<Action>& out) {
    out.clear();
    const double mid = (double(best_bid) + double(best_ask)) / 2e4;
    const double q = double(inventory_) / double(c_.lot);
    const double risk = c_.gamma * var_ * c_.horizon;
    const double r = mid - q * risk;
    const double h = risk / 2 + std::log1p(c_.gamma / c_.k) / c_.gamma;
    const double tick = double(c_.tick) / 1e4;
    Px bid = Px(std::floor((r - h) / tick + 1e-9)) * c_.tick;
    Px ask = Px(std::ceil((r + h) / tick - 1e-9)) * c_.tick;
    bid = std::min(bid, best_ask - c_.tick);
    ask = std::max(ask, best_bid + c_.tick);
    if (ask <= bid) ask = bid + c_.tick;

    const std::int64_t limit = std::int64_t(c_.max_lots) * c_.lot;
    plan(Side::Buy, bid, limit - inventory_, out);
    plan(Side::Sell, ask, limit + inventory_, out);
    std::stable_partition(out.begin(), out.end(), [](const Action& a) { return a.is_cancel; });
  }

  // Pre-trade risk check, run when an order is actually sent. Fills that arrive between the
  // decision and the send would otherwise let stale plans push past the limit. Resting size
  // only turns into position when it fills, so checking here bounds inventory at all times.
  bool within_limit(Side s, Qty qty) const {
    std::int64_t worst = (s == Side::Buy ? inventory_ : -inventory_) + std::int64_t(qty);
    for (const Quote& q : s == Side::Buy ? bids_ : asks_) worst += q.qty;
    return worst <= std::int64_t(c_.max_lots) * c_.lot;
  }

  void placed(Side s, OrderId id, Px px, Qty qty) { quotes(s).push_back({id, px, qty}); }
  void removed(OrderId id) {
    for (auto* v : {&bids_, &asks_}) std::erase_if(*v, [&](const Quote& q) { return q.id == id; });
  }

  // One of our orders traded. `side` is our side.
  void on_fill(double t, OrderId id, Side side, Px px, Qty qty, bool maker, double mid) {
    const double price = double(px) / 1e4, sign = side == Side::Buy ? 1 : -1;
    inventory_ += side == Side::Buy ? std::int64_t(qty) : -std::int64_t(qty);
    cash_ -= sign * price * qty;
    cash_ -= (maker ? c_.maker_fee : c_.taker_fee) * qty;
    edge_ += sign * (mid - price) * qty;
    (maker ? maker_shares_ : taker_shares_) += qty;
    ++fills_;
    if (!maker) return;
    for (Quote& q : quotes(side))
      if (q.id == id) q.qty -= qty;
    std::erase_if(quotes(side), [](const Quote& q) { return q.qty == 0; });
  }

  const MakerConfig& config() const { return c_; }
  std::int64_t inventory() const { return inventory_; }
  double pnl(double mid) const { return cash_ + double(inventory_) * mid; }
  double edge() const { return edge_; }  // value versus mid at the moment of each fill
  double sigma() const { return std::sqrt(var_); }
  std::uint64_t fills() const { return fills_; }
  std::uint64_t maker_shares() const { return maker_shares_; }
  std::uint64_t taker_shares() const { return taker_shares_; }
  const std::vector<Quote>& bids() const { return bids_; }
  const std::vector<Quote>& asks() const { return asks_; }

 private:
  std::vector<Quote>& quotes(Side s) { return s == Side::Buy ? bids_ : asks_; }

  // `room` is how many more shares this side may trade before breaching the inventory limit.
  void plan(Side s, Px first, std::int64_t room, std::vector<Action>& out) {
    const int dir = s == Side::Buy ? -1 : 1;
    const int n = int(std::clamp<std::int64_t>(room / c_.lot, 0, c_.levels));
    const auto level_of = [&](Px px) { return (px - first) * dir / c_.tick; };
    std::vector<char> have(std::size_t(n), 0);
    for (const Quote& q : quotes(s)) {
      const int lv = level_of(q.px);
      if (lv < 0 || lv >= n || have[std::size_t(lv)]) out.push_back({true, s, q.id, q.px, q.qty});
      else have[std::size_t(lv)] = 1;
    }
    for (int i = 0; i < n; ++i)
      if (!have[std::size_t(i)]) {
        const Px px = first + dir * i * c_.tick;
        if (px > 0) out.push_back({false, s, 0, px, c_.lot});
      }
  }

  MakerConfig c_;
  std::vector<Quote> bids_, asks_;
  std::int64_t inventory_ = 0;
  double cash_ = 0, edge_ = 0, var_, last_mid_ = 0, last_t_ = 0;
  std::uint64_t fills_ = 0, maker_shares_ = 0, taker_shares_ = 0;
};

}  // namespace sim
