// Differential fuzzer: random operations go to both the real engine and the naive reference;
// every event must match, and full book state is compared periodically.
//   fuzz_engine [ops_per_regime] [seed]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

#include "ob/matching_engine.hpp"
#include "reference_engine.hpp"

using namespace ob;

namespace {

struct VecSink {
  std::vector<Event>* v;
  void operator()(const Event& e) { v->push_back(e); }
};

struct Rng {  // splitmix64
  std::uint64_t s;
  std::uint64_t operator()() {
    std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  std::uint32_t below(std::uint32_t n) { return std::uint32_t(((*this)() >> 32) * n >> 32); }
  bool pct(std::uint32_t p) { return below(100) < p; }
};

struct Regime {
  const char* name;
  Px tick;
  std::uint32_t levels;   // small windows force recentring and the far map
  std::uint32_t spread;   // half-width of price placement in ticks
  std::uint32_t drift;    // percent chance per op that the mid moves a tick
  std::uint32_t stop_pct;
  std::uint32_t cancel_pct;
  std::uint32_t far_pct;  // percent of prices placed anywhere at all
  std::uint32_t max_live;
};

constexpr Regime kRegimes[] = {
    {"tight", 100, 65536, 5, 2, 5, 40, 0, 2000},
    {"wide", 100, 65536, 400, 5, 5, 40, 1, 3000},
    {"tiny-window", 100, 64, 60, 30, 5, 35, 5, 800},
    {"stop-storm", 100, 4096, 20, 10, 35, 25, 0, 1500},
    {"subpenny", 1, 1024, 300, 20, 10, 40, 2, 1000},
    {"half-penny", 50, 1024, 30, 10, 10, 40, 1, 1000},
};

[[noreturn]] void fail(const Regime& r, std::uint64_t op, const char* what) {
  std::printf("FAIL regime=%s op=%llu: %s\n", r.name, (unsigned long long)op, what);
  std::exit(1);
}

template <class L, class M>
bool same_side(const L& ladder, const M& book, bool high_first) {
  std::vector<Px> keys;
  for (auto& [p, q] : book) keys.push_back(p);
  if (high_first) std::vector<Px>(keys.rbegin(), keys.rend()).swap(keys);
  std::size_t i = 0;
  bool ok = true;
  ladder.for_each([&](Px p, const Level& lv) {
    if (i >= keys.size() || keys[i] != p) return ok = false;
    std::uint64_t q = 0;
    for (auto& o : book.at(p)) q += o.qty;
    ok = q == lv.qty && book.at(p).size() == lv.count;
    ++i;
    return ok;
  });
  return ok && i == keys.size();
}

void run(const Regime& r, std::uint64_t ops, std::uint64_t seed) {
  Rng rng{seed};
  EngineConfig cfg;
  cfg.book = {r.tick, r.levels};
  cfg.stops = {r.tick, r.levels};
  cfg.reference = r.tick * 10'000;
  OrderStore store(100'000, 64);  // a tiny hot tier, so demotion and cold lookups are constantly exercised
  std::vector<Event> got;
  VecSink sink{&got};
  auto eng = std::make_unique<MatchingEngine<VecSink>>(store, sink, cfg);
  ref::Engine ref(r.tick);

  std::vector<OrderId> ids;  // recently used ids; some are already dead, on purpose
  OrderId next_id = 1;
  std::int64_t mid = 10'000;
  std::uint64_t events = 0, trades = 0, triggers = 0;

  auto price = [&]() -> Px {
    if (rng.pct(r.far_pct)) return Px(1 + rng.below(std::uint32_t(kMaxPx / r.tick))) * r.tick;
    std::int64_t t = mid + std::int64_t(rng.below(2 * r.spread + 1)) - r.spread;
    Px p = Px(std::max<std::int64_t>(t, 1) * r.tick);
    return rng.below(2000) == 0 ? p + 1 : p;  // occasionally off-tick
  };
  auto qty = [&]() -> Qty {
    if (rng.below(5000) == 0) return 0;
    return rng.pct(5) ? 1 + rng.below(20'000) : 1 + rng.below(300);
  };
  auto pick = [&]() -> OrderId { return ids.empty() ? 1 : ids[rng.below(std::uint32_t(ids.size()))]; };

  for (std::uint64_t op = 0; op < ops; ++op) {
    if (rng.pct(r.drift)) mid = std::max<std::int64_t>(mid + (rng.pct(50) ? 1 : -1), 50);
    got.clear();
    ref.events.clear();
    const Side side = rng.pct(50) ? Side::Buy : Side::Sell;
    const std::uint32_t crowd = store.pool.live() > r.max_live ? 40 : 0;  // keep the book bounded
    const std::uint32_t k = rng.below(100);
    const std::uint32_t c = r.cancel_pct + crowd;

    if (k < c) {
      const std::size_t i = ids.empty() ? 0 : rng.below(std::uint32_t(ids.size()));
      const OrderId id = ids.empty() ? 1 : ids[i];
      eng->cancel(id);
      ref.cancel(id);
      if (!ids.empty()) { ids[i] = ids.back(); ids.pop_back(); }
    } else if (k < c + 8) {
      const OrderId id = pick();
      Px p = price();
      const Qty q = qty();
      if (rng.pct(50))  // half the time keep the price, to exercise in-place reductions
        if (const Slot s = store.ids.find(id)) p = store.pool[s].px;
      eng->modify(id, p, q);
      ref.modify(id, p, q);
    } else if (k < c + 14) {
      const std::size_t i = ids.empty() ? 0 : rng.below(std::uint32_t(ids.size()));
      const OrderId id = ids.empty() ? 1 : ids[i];
      const OrderId new_id = rng.below(1000) == 0 ? pick() : next_id++;
      const Px p = price();
      const Qty q = qty();
      eng->replace(id, new_id, p, q);
      ref.replace(id, new_id, p, q);
      if (!ids.empty()) ids[i] = new_id;
    } else {
      const OrderId id = rng.below(3000) == 0 ? pick() : next_id++;
      const Qty q = qty();
      const std::uint32_t t = rng.below(100);
      if (t < r.stop_pct) {
        const Px p = price();
        eng->stop(id, side, p, q);
        ref.stop(id, side, p, q);
      } else if (t < r.stop_pct + 8) {
        const Tif tif = rng.pct(30) ? Tif::Fok : Tif::Ioc;
        eng->market(id, side, q, tif);
        ref.market(id, side, q, tif);
      } else {
        const Px p = price();
        const Tif tif = rng.pct(85) ? Tif::Day : rng.pct(50) ? Tif::Ioc : Tif::Fok;
        eng->limit(id, side, p, q, tif);
        ref.limit(id, side, p, q, tif);
      }
      ids.push_back(id);
    }

    if (got != ref.events) fail(r, op, "event streams differ");
    events += got.size();
    for (const Event& e : got) {
      trades += e.type == EventType::Trade;
      triggers += e.type == EventType::Trigger;
    }
    if (op % 100'003 == 0 || op + 1 == ops) {
      if (!eng->check_invariants()) fail(r, op, "invariant broken");
      if (!same_side(eng->bids(), ref.bids(), true) || !same_side(eng->asks(), ref.asks(), false) ||
          !same_side(eng->buy_stops(), ref.buy_stops(), false) || !same_side(eng->sell_stops(), ref.sell_stops(), true))
        fail(r, op, "book state differs");
    }
  }
  std::printf("ok %-12s ops=%llu events=%llu trades=%llu stop-triggers=%llu recentres=%llu live=%u\n", r.name,
              (unsigned long long)ops, (unsigned long long)events, (unsigned long long)trades,
              (unsigned long long)triggers, (unsigned long long)(eng->bids().recentres() + eng->asks().recentres()),
              store.pool.live());
  std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
  const std::uint64_t ops = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1'000'000;
  const std::uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
  const auto t0 = std::chrono::steady_clock::now();
  for (const Regime& r : kRegimes) run(r, ops, seed);
  std::printf("total %.1fs\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
}
