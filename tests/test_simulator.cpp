#include <gtest/gtest.h>

#include "sim/simulator.hpp"

using namespace sim;

namespace {

const Params& params() {
  static const Params p = Params::load(OB_PARAMS);
  return p;
}
SimConfig config(std::uint64_t seed, bool maker = true) {
  SimConfig c;
  c.seed = seed;
  c.duration = 600;
  c.with_maker = maker;
  c.maker.k = params().fill_k;
  c.maker.sigma = params().sigma;
  return c;
}

TEST(Simulator, SameSeedSameEventsDifferentSeedDifferentEvents) {
  Simulator a(params(), config(1)), b(params(), config(1)), c(params(), config(2));
  a.run();
  b.run();
  c.run();
  EXPECT_EQ(a.stats().hash, b.stats().hash);
  EXPECT_EQ(a.stats().events, b.stats().events);
  EXPECT_NE(a.stats().hash, c.stats().hash);
}

TEST(Simulator, MakerRespectsInventoryLimitAndNeverTradesWithItself) {
  for (std::uint64_t seed = 1; seed <= 10; ++seed) {
    SimConfig c = config(seed);
    c.maker.max_lots = 3;       // tight limit, so it binds
    c.maker.gamma = 1e-4;       // almost no inventory aversion: only the limit protects it
    c.maker.latency = 0.01;     // slow enough for quotes to arrive stale
    c.stop_rate = 2;
    Simulator s(params(), c);
    s.run();
    EXPECT_EQ(s.stats().self_trades, 0u);
    EXPECT_TRUE(s.check_invariants());
    for (const Sample& x : s.samples()) ASSERT_LE(std::abs(x.inventory), 300) << "seed " << seed << " t " << x.t;
  }
}

TEST(Simulator, PnlEqualsCashFlowsRebuiltFromTheTradeTape) {
  Simulator s(params(), config(5));
  s.run();
  double cash = 0;
  std::int64_t inv = 0;
  for (const TradeRow& t : s.trades()) {
    if (t.maker_role == 0) continue;
    const bool buys = (t.maker_role == 2) == (t.side == Side::Buy);
    cash += (buys ? -1.0 : 1.0) * t.px / 1e4 * t.qty;
    inv += buys ? std::int64_t(t.qty) : -std::int64_t(t.qty);
  }
  EXPECT_EQ(inv, s.maker().inventory());
  EXPECT_NEAR(cash + double(inv) * s.mid(), s.maker().pnl(s.mid()), 1e-6 * 1e6);
}

TEST(MarketMaker, QuotesSkewAgainstInventoryAndKeepQueuedOrders) {
  MakerConfig c;
  c.levels = 3;
  c.k = 178;
  c.sigma = 0.013;
  MarketMaker m(c);
  std::vector<Action> a;
  m.decide(1'000'000, 1'000'200, a);
  ASSERT_EQ(a.size(), 6u);
  OrderId id = 1;
  for (const Action& x : a) m.placed(x.side, id++, x.px, x.qty);
  m.decide(1'000'000, 1'000'200, a);
  EXPECT_TRUE(a.empty()) << "an unchanged market must not cause requotes";

  // Long inventory must lower both the best bid and the best ask it wants.
  const auto best = [&](MarketMaker& mm, Side s) {
    std::vector<Action> v;
    mm.decide(1'000'000, 1'000'200, v);
    Px p = s == Side::Buy ? 0 : ob::kMaxPx;
    for (const Action& x : v)
      if (!x.is_cancel && x.side == s) p = s == Side::Buy ? std::max(p, x.px) : std::min(p, x.px);
    return p;
  };
  MakerConfig strong = c;
  strong.gamma = 1.0;
  MarketMaker flat(strong), heavy(strong);
  heavy.on_fill(0, 99, Side::Buy, 1'000'000, 1000, false, 100.01);
  EXPECT_LT(best(heavy, Side::Buy), best(flat, Side::Buy));
  EXPECT_LE(best(heavy, Side::Sell), best(flat, Side::Sell));
}

}  // namespace
