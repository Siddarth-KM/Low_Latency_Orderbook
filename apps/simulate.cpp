// Runs the market simulator.
//   simulate [--params config/AAPL.params] [--seed N] [--minutes M] [--start-minute M]
//            [--no-mm] [--gamma G] [--levels N] [--max-lots N] [--latency-us U]
//            [--maker-fee F] [--taker-fee F] [--stop-rate R] [--out prefix]
#include <cstdio>
#include <string>

#include "sim/simulator.hpp"

int main(int argc, char** argv) try {
  std::string params = "config/AAPL.params", out;
  sim::SimConfig c;
  double gamma = -1;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    const auto num = [&] {
      if (++i >= argc) throw std::runtime_error("missing value for " + a);
      return std::stod(argv[i]);
    };
    const auto str = [&] {
      if (++i >= argc) throw std::runtime_error("missing value for " + a);
      return std::string(argv[i]);
    };
    if (a == "--params") params = str();
    else if (a == "--out") out = str();
    else if (a == "--seed") c.seed = std::uint64_t(num());
    else if (a == "--minutes") c.duration = num() * 60;
    else if (a == "--start-minute") c.start = num() * 60;
    else if (a == "--no-mm") c.with_maker = false;
    else if (a == "--gamma") gamma = num();
    else if (a == "--levels") c.maker.levels = int(num());
    else if (a == "--max-lots") c.maker.max_lots = int(num());
    else if (a == "--latency-us") c.maker.latency = num() * 1e-6;
    else if (a == "--maker-fee") c.maker.maker_fee = num();
    else if (a == "--taker-fee") c.maker.taker_fee = num();
    else if (a == "--stop-rate") c.stop_rate = num();
    else throw std::runtime_error("unknown option " + a);
  }
  if (c.start + c.duration > 23400) throw std::runtime_error("simulation runs past the close");
  const sim::Params p = sim::Params::load(params);
  c.maker.k = p.fill_k;
  c.maker.sigma = p.sigma;
  if (gamma > 0) c.maker.gamma = gamma;

  std::FILE* log = out.empty() ? nullptr : std::fopen((out + "_events.bin").c_str(), "wb");
  if (!out.empty() && !log) throw std::runtime_error("cannot write to " + out);
  auto s = std::make_unique<sim::Simulator>(p, c, log);
  s->run();
  if (log) std::fclose(log);

  const sim::SimStats& st = s->stats();
  std::printf("seed %llu  market maker %s  %.0f simulated minutes\n", (unsigned long long)c.seed, c.with_maker ? "on" : "off", c.duration / 60);
  std::printf("events %llu  log hash %016llx  invariants %s\n", (unsigned long long)st.events, (unsigned long long)st.hash, s->check_invariants() ? "ok" : "BROKEN");
  std::printf("limits %llu  cancels %llu  aggressive %llu  trades %llu  stops triggered %llu\n", (unsigned long long)st.limits,
              (unsigned long long)st.cancels, (unsigned long long)st.aggressive, (unsigned long long)st.trades, (unsigned long long)st.triggers);
  std::printf("two-sided %.4f%%  mean spread %.3f ticks  depth within 10 ticks: bid %.0f ask %.0f shares\n", 100 * st.two_sided / st.time,
              st.spread_time / st.two_sided, st.depth_time[0] / st.time, st.depth_time[1] / st.time);
  auto r = st.refill;
  std::sort(r.begin(), r.end());
  if (!r.empty())
    std::printf("sweeps of 20%%+ of near depth: %zu  median refill %.3fs  p90 %.3fs  (hit again before refilling: %llu)\n", r.size(), r[r.size() / 2],
                r[r.size() * 9 / 10], (unsigned long long)st.unrefilled);
  if (c.with_maker) {
    const auto& m = s->maker();
    const double pnl = m.pnl(s->mid());
    std::int64_t peak = 0;
    for (const auto& x : s->samples()) peak = std::max(peak, std::abs(x.inventory));
    std::printf("maker: fills %llu  rested %llu sh  took %llu sh  orders %llu  cancels %llu  self-trades %llu\n", (unsigned long long)m.fills(),
                (unsigned long long)m.maker_shares(), (unsigned long long)m.taker_shares(), (unsigned long long)st.maker_orders,
                (unsigned long long)st.maker_cancels, (unsigned long long)st.self_trades);
    std::printf("maker: P&L $%.2f = edge at fill $%.2f + inventory and fees $%.2f  final inventory %lld  peak %lld\n", pnl, m.edge(), pnl - m.edge(),
                (long long)m.inventory(), (long long)peak);
  }
  if (!out.empty()) {
    if (std::FILE* f = std::fopen((out + "_series.csv").c_str(), "w")) {
      std::fprintf(f, "t,bid,ask,bid_depth10,ask_depth10,inventory,pnl\n");
      for (const auto& x : s->samples())
        std::fprintf(f, "%.0f,%d,%d,%llu,%llu,%lld,%.4f\n", x.t, x.bid, x.ask, (unsigned long long)x.bid_depth, (unsigned long long)x.ask_depth,
                     (long long)x.inventory, x.pnl);
      std::fclose(f);
    }
    if (std::FILE* f = std::fopen((out + "_trades.csv").c_str(), "w")) {
      std::fprintf(f, "t,px,qty,side,maker_role,mid\n");
      for (const auto& x : s->trades()) std::fprintf(f, "%.9f,%d,%u,%d,%d,%.5f\n", x.t, x.px, x.qty, int(x.side), x.maker_role, x.mid);
      std::fclose(f);
    }
  }
  return s->check_invariants() && st.self_trades == 0 ? 0 : 1;
} catch (const std::exception& e) {
  std::fprintf(stderr, "error: %s\n", e.what());
  return 1;
}
