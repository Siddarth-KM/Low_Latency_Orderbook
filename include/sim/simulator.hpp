#pragma once
// Event-driven market simulator: calibrated background flow plus an optional market maker,
// all trading through the real matching engine.
#include <cstdio>
#include <deque>
#include <memory>

#include "ob/matching_engine.hpp"
#include "sim/flow_hawkes.hpp"
#include "sim/market_maker.hpp"

namespace sim {

struct SimConfig {
  std::uint64_t seed = 1;
  double start = 1800;      // seconds after 09:30; selects the baseline rates
  double duration = 3600;
  double warmup = 60;       // seconds before metrics start
  bool with_maker = true;
  MakerConfig maker;
  // Assumptions, not calibrated: ITCH does not disclose stop orders.
  double stop_rate = 0.2;       // per second, both sides together
  double stop_mean_dist = 10;   // mean ticks from the mid, geometric
};

struct Sample {  // one per simulated second
  double t;
  Px bid, ask;
  std::uint64_t bid_depth, ask_depth;  // shares within 10 ticks of the best
  std::int64_t inventory;
  double pnl;
};

struct TradeRow {
  double t;
  Px px;
  Qty qty;
  Side side;      // aggressor
  std::uint8_t maker_role;  // 0 market maker not involved, 1 it rested, 2 it was the aggressor
  double mid;     // just before the aggressive order
};

struct SimStats {
  std::uint64_t events = 0, trades = 0, triggers = 0, aggressive = 0, limits = 0, cancels = 0;
  std::uint64_t maker_orders = 0, maker_cancels = 0, self_trades = 0, hash = 1469598103934665603ull;
  double time = 0, two_sided = 0, spread_time = 0, depth_time[2] = {0, 0};
  std::vector<double> refill;  // seconds until near depth recovers after a sweep
  std::uint64_t unrefilled = 0;
};

class Simulator {
 public:
  Simulator(const Params& p, const SimConfig& c, std::FILE* event_log = nullptr)
      : p_(p), c_(c), log_(event_log), rng_{c.seed * 0x9E3779B97F4A7C15ull + 1}, flow_(p_), maker_(c.maker), store_(400'000),
        engine_(store_, sink_, engine_config(p)) {
    sink_.self = this;
    for (int s = 0; s < kSpreadBuckets; ++s) {
      double acc = 0;
      for (int d = 0; d < kMaxImprove + kMaxDist; ++d) {
        acc += p_.placement[std::size_t(s * (kMaxImprove + kMaxDist) + d)];
        place_cdf_[s].push_back(acc);
      }
    }
    seed_book();
  }

  void run() {
    const double end = c_.start + c_.duration;
    now_ = c_.start;
    next_sample_ = std::ceil(now_);
    while (now_ < end) {
      if (c_.with_maker && !maker_pending_) consider_quotes();
      double lam[kDims];
      const double hawkes = flow_.intensities(now_, lam);
      double cancel[2];
      cancel[0] = cancel_rate(engine_.bids());
      cancel[1] = cancel_rate(engine_.asks());
      const double bound = hawkes + cancel[0] + cancel[1] + c_.stop_rate;

      // Nothing may jump over the market maker's arrival, a baseline change or the end.
      const double bin_edge = (std::floor(now_ / kBinSeconds) + 1) * kBinSeconds;
      double limit = std::min(bin_edge, end);
      if (maker_pending_) limit = std::min(limit, maker_due_);
      const double t = now_ + rng_.exponential(bound);
      if (t >= limit) {
        advance_to(limit);
        if (maker_pending_ && limit == maker_due_) execute_maker();
        continue;
      }
      advance_to(t);
      const double total = flow_.intensities(now_, lam) + cancel[0] + cancel[1] + c_.stop_rate;
      double u = rng_.uniform() * bound;
      if (u >= total) continue;  // thinned: intensity has decayed since the bound was set
      int kind = 0;
      const double parts[7] = {lam[0], lam[1], lam[2], lam[3], cancel[0], cancel[1], c_.stop_rate};
      while (kind < 6 && u >= parts[kind]) u -= parts[kind++];
      if (kind < 2) arrive_limit(Side(kind));
      else if (kind < 4) arrive_aggressive(Side(kind - 2));
      else if (kind == 4) random_cancel(engine_.bids(), cancel[0]);
      else if (kind == 5) random_cancel(engine_.asks(), cancel[1]);
      else arrive_stop();
      if (kind < 4) flow_.excite(kind);
    }
  }

  const SimStats& stats() const { return stats_; }
  const std::vector<Sample>& samples() const { return samples_; }
  const std::vector<TradeRow>& trades() const { return trades_; }
  const MarketMaker& maker() const { return maker_; }
  double mid() const { return mid_; }
  bool check_invariants() const { return engine_.check_invariants(); }

 private:
  struct Sink {
    Simulator* self = nullptr;
    void operator()(const ob::Event& e) { self->on_event(e); }
  };
  using Engine = ob::MatchingEngine<Sink>;

  static ob::EngineConfig engine_config(const Params& p) {
    ob::EngineConfig c;
    c.reference = p.ref_price;
    return c;
  }

  // The lowest id bit marks the market maker's orders, so ownership needs no lookup.
  OrderId new_id(bool maker) { return (++last_id_ << 1) | OrderId(maker); }
  static bool is_maker(OrderId id) { return id & 1; }

  void seed_book() {
    for (int d = 0; d < kMaxDist; ++d)
      for (const Side s : {Side::Buy, Side::Sell}) {
        const int n = int(p_.mean_orders[std::size_t(d)] + rng_.uniform());
        const Px px = p_.ref_price + (s == Side::Buy ? -d : d + 2) * kTick;
        for (int i = 0; i < n; ++i) engine_.limit(new_id(false), s, px, size(p_.limit_size));
      }
  }

  Qty size(const std::vector<double>& table) { return Qty(table[rng_.index(table.size())]); }

  // ---- background flow --------------------------------------------------------------------

  void arrive_limit(Side s) {
    const Px bid = engine_.best_bid(), ask = engine_.best_ask();
    const bool two_sided = bid != ob::kNoBid && ask != ob::kNoAsk;
    const int spread = two_sided ? (ask - bid) / kTick : 1;
    const auto& cdf = place_cdf_[std::min(spread, kSpreadBuckets) - 1];
    const double u = rng_.uniform() * cdf.back();
    int d = int(std::upper_bound(cdf.begin(), cdf.end(), u) - cdf.begin()) - kMaxImprove;
    d = std::max(d, -(spread - 1));
    // If our own side is empty, re-anchor two ticks from the other side, or on the last mid.
    Px anchor = s == Side::Buy ? bid : ask;
    if (s == Side::Buy && bid == ob::kNoBid) anchor = ask != ob::kNoAsk ? ask - 2 * kTick : Px(std::lround(mid_ * 100)) * kTick;
    if (s == Side::Sell && ask == ob::kNoAsk) anchor = bid != ob::kNoBid ? bid + 2 * kTick : Px(std::lround(mid_ * 100)) * kTick + kTick;
    const Px px = s == Side::Buy ? anchor - d * kTick : anchor + d * kTick;
    if (px <= 0) return;
    ++stats_.limits;
    engine_.limit(new_id(false), s, px, size(p_.limit_size));
  }

  void arrive_aggressive(Side s) {
    ++stats_.aggressive;
    const Px best = s == Side::Buy ? engine_.best_ask() : engine_.best_bid();
    if (best == ob::kNoAsk || best == ob::kNoBid) return;
    const bool through = rng_.uniform() < p_.aggr_multi_level;
    sweep_begin(s);
    if (through) engine_.market(new_id(false), s, size(p_.aggr_size) + best_qty(s));
    else engine_.limit(new_id(false), s, best, size(p_.aggr_size), ob::Tif::Ioc);
    sweep_end(s);
  }
  Qty best_qty(Side s) const {
    return s == Side::Buy ? engine_.asks().best_level().qty : engine_.bids().best_level().qty;
  }

  void arrive_stop() {
    const Side s = rng_.uniform() < 0.5 ? Side::Buy : Side::Sell;
    const int d = 1 + int(rng_.exponential(1.0 / c_.stop_mean_dist));
    const Px centre = Px(std::lround(mid_ * 100)) * kTick;
    const Px px = s == Side::Buy ? centre + d * kTick : centre - d * kTick;
    if (px > 0) engine_.stop(new_id(false), s, px, size(p_.aggr_size));
  }

  // Each background order cancels at the hazard for its distance and time of day.
  template <class L>
  double cancel_rate(const L& ladder) const {
    double total = 0;
    walk(ladder, [&](int, std::uint32_t n, double h, const ob::Level&) { total += h * n; return true; });
    return total;
  }
  template <class L, class F>
  void walk(const L& ladder, F&& f) const {
    const bool buy = std::is_same_v<L, ob::BidLadder>;
    const double scale = p_.cancel_scale[std::size_t(std::min(int(now_ / kBinSeconds), kBins - 1))];
    const Px best = ladder.best();
    ladder.for_each([&](Px px, const ob::Level& lv) {
      const int d = std::min(std::abs(px - best) / kTick, kMaxDist - 1);
      std::uint32_t mine = 0;
      for (const Quote& q : buy ? maker_.bids() : maker_.asks()) mine += q.px == px;
      return f(d, lv.count - mine, scale * p_.cancel_hazard[std::size_t(d)], lv);
    });
  }
  template <class L>
  void random_cancel(const L& ladder, double total) {
    double u = rng_.uniform() * total;
    OrderId victim = 0;
    walk(ladder, [&](int, std::uint32_t n, double h, const ob::Level& lv) {
      if (u >= h * n) { u -= h * n; return true; }
      std::uint32_t k = std::min(std::uint32_t(u / h), n - 1);
      for (ob::Slot s = lv.head; s != ob::kNil; s = store_.pool[s].next) {
        if (is_maker(store_.pool[s].id)) continue;
        if (k-- == 0) { victim = store_.pool[s].id; break; }
      }
      return false;
    });
    if (victim) {
      ++stats_.cancels;
      engine_.cancel(victim);
    }
  }

  // ---- market maker -----------------------------------------------------------------------

  void consider_quotes() {
    const Px bid = engine_.best_bid(), ask = engine_.best_ask();
    if (bid == ob::kNoBid || ask == ob::kNoAsk) return;
    maker_.observe_mid(now_, mid_);
    maker_.decide(bid, ask, planned_);
    if (planned_.empty()) return;
    maker_pending_ = true;
    maker_due_ = now_ + c_.maker.latency;
  }

  // The market may have moved during the latency, so a late quote can trade on arrival or a
  // cancel can find its order already filled. Both are left to happen, as they would live.
  void execute_maker() {
    maker_pending_ = false;
    for (const Action& a : planned_) {
      if (a.is_cancel) {
        if (store_.ids.find(a.id) == ob::kNil) continue;
        ++stats_.maker_cancels;
        engine_.cancel(a.id);
        maker_.removed(a.id);
        continue;
      }
      if (!maker_.within_limit(a.side, a.qty)) continue;
      const OrderId id = new_id(true);
      ++stats_.maker_orders;
      taking_ = 0;
      engine_.limit(id, a.side, a.px, a.qty);
      if (taking_ < a.qty) maker_.placed(a.side, id, a.px, a.qty - taking_);
    }
  }

  // ---- bookkeeping ------------------------------------------------------------------------

  void on_event(const ob::Event& e) {
    ++stats_.events;
    const auto* raw = reinterpret_cast<const unsigned char*>(&e);
    for (std::size_t i = 0; i < sizeof e; ++i) stats_.hash = (stats_.hash ^ raw[i]) * 1099511628211ull;
    if (log_) {
      std::fwrite(&now_, sizeof now_, 1, log_);
      std::fwrite(&e, sizeof e, 1, log_);
    }
    if (e.type == ob::EventType::Trigger) ++stats_.triggers;
    if (e.type != ob::EventType::Trade) return;
    ++stats_.trades;
    const bool taker_mm = is_maker(e.id), maker_mm = is_maker(e.other);
    if (taker_mm && maker_mm) ++stats_.self_trades;
    if (taker_mm) {
      taking_ += e.qty;
      maker_.on_fill(now_, e.id, e.side, e.px, e.qty, false, mid_);
    }
    if (maker_mm) maker_.on_fill(now_, e.other, ob::opposite(e.side), e.px, e.qty, true, mid_);
    trades_.push_back({now_, e.px, e.qty, e.side, std::uint8_t(taker_mm ? 2 : maker_mm ? 1 : 0), mid_});
  }

  // Integrates time-weighted metrics up to t, then moves the clock.
  void advance_to(double t) {
    const double dt = t - now_;
    const Px bid = engine_.best_bid(), ask = engine_.best_ask();
    const bool two = bid != ob::kNoBid && ask != ob::kNoAsk;
    if (two) mid_ = (double(bid) + double(ask)) / 2e4;
    const bool measuring = now_ >= c_.start + c_.warmup;
    const std::uint64_t db = engine_.bids().depth(10), da = engine_.asks().depth(10);
    if (measuring) {
      stats_.time += dt;
      if (two) {
        stats_.two_sided += dt;
        stats_.spread_time += dt * (ask - bid) / double(kTick);
      }
      stats_.depth_time[0] += dt * double(db);
      stats_.depth_time[1] += dt * double(da);
    }
    for (int s = 0; s < 2; ++s)
      if (sweep_[s].active && (s == 0 ? db : da) >= sweep_[s].target) {
        stats_.refill.push_back(now_ - sweep_[s].t);
        sweep_[s].active = false;
      }
    while (next_sample_ <= t) {
      if (measuring && two) samples_.push_back({next_sample_, bid, ask, db, da, maker_.inventory(), maker_.pnl(mid_)});
      next_sample_ += 1.0;
    }
    flow_.decay(dt);
    now_ = t;
  }

  // A sweep is an aggressive order that removes at least 20% of near depth on one side. Refill
  // time is how long that side takes to get back to 90% of its earlier depth.
  void sweep_begin(Side aggressor) {
    before_ = aggressor == Side::Buy ? engine_.asks().depth(10) : engine_.bids().depth(10);
  }
  void sweep_end(Side aggressor) {
    const int s = aggressor == Side::Buy ? 1 : 0;
    const std::uint64_t after = s ? engine_.asks().depth(10) : engine_.bids().depth(10);
    if (now_ < c_.start + c_.warmup || double(after) > 0.8 * double(before_)) return;
    if (sweep_[s].active) ++stats_.unrefilled;
    sweep_[s] = {true, now_, std::uint64_t(0.9 * double(before_))};
  }

  static constexpr Px kTick = 100;
  struct Sweep {
    bool active = false;
    double t = 0;
    std::uint64_t target = 0;
  };

  Params p_;
  SimConfig c_;
  std::FILE* log_;
  Rng rng_;
  HawkesFlow flow_;
  MarketMaker maker_;
  ob::OrderStore store_;
  Sink sink_;
  Engine engine_;
  std::vector<double> place_cdf_[kSpreadBuckets];
  OrderId last_id_ = 0;
  double now_ = 0, mid_ = 0, next_sample_ = 0, maker_due_ = 0;
  bool maker_pending_ = false;
  Qty taking_ = 0;
  std::uint64_t before_ = 0;
  Sweep sweep_[2];
  std::vector<Action> planned_;
  SimStats stats_;
  std::vector<Sample> samples_;
  std::vector<TradeRow> trades_;
};

}  // namespace sim
