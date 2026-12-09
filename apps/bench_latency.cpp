// Per-operation latency of the matching engine.
//   bench_latency [--itch file] [--ops N] [--runs N] [--gap-ns N] [--evict-kb N]
//                 [--cycles] [--large-pages] [--reserve-cache] [--core N] [--locate N] [--hot-sets N] [--capacity N] [--csv prefix] [--require-ac]
//
// Workload "replay": every engine call implied by a real ITCH day. Pre-market builds the book
//   untimed; regular hours are timed.
// Workload "mixed": a synthetic single-symbol stream that also contains market, IOC, FOK and
//   stop orders, which ITCH does not show.
//
// The timed region is one engine call, including order id lookup and event writes. The cost of
// the timer itself is measured and printed but never subtracted.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "itch/engine_check.hpp"
#include "itch/file.hpp"
#include "ob/clock.hpp"
#include "ob/latency.hpp"

using namespace ob;
using itch::Op;

namespace {

struct Options {
  std::string itch, csv;
  std::uint64_t ops = 0;
  int runs = 3, core = -1;
  std::uint64_t gap_ns = 0, evict_kb = 0;
  std::uint32_t capacity = 700'000;  // replay order store; live orders peak near 613,000 on both sample days
  int locate = -1;  // replay one symbol only
  std::uint32_t hot_sets = IdMap::kDefaultHotSets;
  bool cycles = false, reserve = false, large = false, require_ac = false;
};

struct Rng {
  std::uint64_t s;
  std::uint64_t operator()() {
    std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  std::uint32_t below(std::uint32_t n) { return std::uint32_t(((*this)() >> 32) * n >> 32); }
};

// ---- workloads ----------------------------------------------------------------------------

struct Workload {
  std::string name;
  std::vector<Op> ops;
  std::size_t warm = 0;  // leading operations that are executed but not timed
  std::uint32_t capacity = 0;
  Px reference = 1'000'000;
  bool trusted_ids = false;
};

Workload load_replay(const Options& o) {
  const auto file = itch::read_file(o.itch);
  Workload w;
  w.name = "replay";
  w.ops.reserve(file.size() / 28);
  auto chk = std::make_unique<itch::EngineCheck>();
  chk->trace = &w.ops;
  itch::parse(file.data(), file.data() + file.size(), *chk);
  chk->finish();
  if (o.locate >= 0) std::erase_if(w.ops, [&](const Op& op) { return int(op.symbol) != o.locate; });
  while (w.warm < w.ops.size() && w.ops[w.warm].phase == itch::kPre) ++w.warm;
  std::size_t end = w.warm;
  while (end < w.ops.size() && w.ops[end].phase != itch::kPost) ++end;
  if (o.ops) end = std::min(end, w.warm + std::size_t(o.ops));
  w.ops.resize(end);
  w.capacity = o.capacity;
  w.trusted_ids = true;  // ITCH order references are unique by specification
  return w;
}

// Runs a throwaway engine while generating so that cancels and modifies mostly hit live orders.
Workload make_mixed(std::uint64_t n) {
  Workload w;
  w.name = "mixed";
  w.capacity = 65'536;
  OrderStore store(w.capacity);
  NullSink sink;
  auto e = std::make_unique<MatchingEngine<NullSink>>(store, sink);
  Rng rng{12345};
  std::vector<OrderId> ids;
  OrderId next = 1;
  std::int64_t mid = 10'000;
  const std::uint64_t warm = 200'000;
  w.warm = warm;
  for (std::uint64_t i = 0; i < n + warm; ++i) {
    if (rng.below(200) == 0) mid += rng.below(2) ? 1 : -1;
    const Side side = rng.below(2) ? Side::Buy : Side::Sell;
    const int dir = side == Side::Buy ? -1 : 1;
    const Qty q = 100 * (1 + rng.below(5));
    const std::uint32_t k = rng.below(1000);
    const bool full = store.pool.live() > 10'000;
    Op op{next, 0, 0, q, 0, Op::Limit, side, Tif::Day, itch::kRegular, {}};
    if (!ids.empty() && (k < 400 || (full && k < 800))) {
      std::size_t j = rng.below(std::uint32_t(ids.size()));
      while (ids.size() > 1 && store.ids.find(ids[j]) == kNil) {  // skip orders already filled
        ids[j] = ids.back();
        ids.pop_back();
        j = rng.below(std::uint32_t(ids.size()));
      }
      op.id = ids[j];
      const Slot s = store.ids.find(op.id);
      if (s != kNil && k % 10 == 0) {
        op.type = Op::Modify;
        op.side = store.pool[s].side;
        op.px = store.pool[s].px + (rng.below(2) ? 100 * (op.side == Side::Buy ? -1 : 1) : 0);
      } else {
        op.type = Op::Cancel;
        ids[j] = ids.back();
        ids.pop_back();
      }
    } else {
      ++next;
      const auto away = [&](std::uint32_t lo, std::uint32_t hi) { return Px(mid + dir * std::int64_t(lo + rng.below(hi - lo))) * 100; };
      if (k < 940) {
        op.px = away(1, 1 + (rng.below(4) ? 10 : 100));
        ids.push_back(op.id);
      } else if (k < 965) {
        op.type = Op::Market;
        op.tif = Tif::Ioc;
      } else if (k < 980) {
        op.px = Px(mid - dir * 2) * 100;
        op.tif = Tif::Ioc;
      } else if (k < 985) {
        op.px = Px(mid - dir * 3) * 100;
        op.qty = q * 4;
        op.tif = Tif::Fok;
      } else {
        op.type = Op::Stop;
        op.px = Px(mid - dir * std::int64_t(3 + rng.below(30))) * 100;
        ids.push_back(op.id);
      }
    }
    switch (op.type) {
      case Op::Limit: e->limit(op.id, op.side, op.px, op.qty, op.tif); break;
      case Op::Cancel: e->cancel(op.id); break;
      case Op::Modify: e->modify(op.id, op.px, op.qty); break;
      case Op::Market: e->market(op.id, op.side, op.qty, op.tif); break;
      case Op::Stop: e->stop(op.id, op.side, op.px, op.qty); break;
      case Op::Replace: break;
    }
    w.ops.push_back(op);
  }
  return w;
}

// ---- measurement --------------------------------------------------------------------------

enum Class { kAdd, kCancel, kReduce, kReplace, kAggress, kStop, kClasses };
constexpr const char* kClassName[] = {"add (rests)", "cancel", "modify", "replace", "aggressive", "stop entry"};

struct RunResult {
  LatencyHistogram all, by[kClasses];
  std::uint64_t fills = 0, fill_ticks = 0, events = 0;
  std::uint32_t peak_live = 0;
  std::uint64_t store_full = 0;  // operations that ended with no free slot
  double core_ghz = 0;  // clock the core really ran at, from RDPRU
};

using Engine = MatchingEngine<RingSink>;

OB_INLINE void apply(Engine& e, const Op& op) noexcept {
  switch (op.type) {
    case Op::Limit: return e.limit(op.id, op.side, op.px, op.qty, op.tif);
    case Op::Cancel: return e.cancel(op.id);
    case Op::Modify: return e.modify(op.id, op.px, op.qty);
    case Op::Replace: return e.replace(op.id, op.new_id, op.px, op.qty);
    case Op::Market: return e.market(op.id, op.side, op.qty, op.tif);
    case Op::Stop: return e.stop(op.id, op.side, op.px, op.qty);
  }
}

struct Rig {
  Rig(const Workload& w, std::uint32_t hot_sets) : store(w.capacity, hot_sets), sink(10), engines(65536) {
    for (const Op& op : w.ops)
      if (!engines[op.symbol]) {
        EngineConfig c;
        c.symbol = op.symbol;
        c.enforce_tick = false;
        c.reference = w.reference;
        c.trusted_ids = w.trusted_ids;
        engines[op.symbol] = std::make_unique<Engine>(store, sink, c);
        engines[op.symbol]->prefault();
      }
    store.prefault();
    sink.prefault();
    for (std::size_t i = 0; i < engines.size(); ++i) raw[i] = engines[i].get();
  }
  OrderStore store;
  RingSink sink;
  std::vector<std::unique_ptr<Engine>> engines;
  std::vector<Engine*> raw = std::vector<Engine*>(65536);
};

template <bool kCycles>
void timed_pass(const Workload& w, const Options& o, double ghz, RunResult& r) {
  Rig rig(w, o.hot_sets);
  std::vector<unsigned char> trash((o.evict_kb ? o.evict_kb : 1) * 1024);
  const std::uint64_t gap = std::uint64_t(double(o.gap_ns) * ghz);
  volatile unsigned char sink = 0;
  for (std::size_t i = 0; i < w.warm; ++i) apply(*rig.raw[w.ops[i].symbol], w.ops[i]);

  const std::uint64_t run_c0 = has_rdpru() ? aperf() : 0, run_t0 = __rdtsc();
  for (std::size_t i = w.warm; i < w.ops.size(); ++i) {
    // The trace is far larger than L3. A non-temporal prefetch keeps it from evicting engine
    // data on its way through, as a real receiver's small reused buffer would not.
    _mm_prefetch(reinterpret_cast<const char*>(w.ops.data() + std::min(i + 16, w.ops.size() - 1)), _MM_HINT_NTA);
    const Op op = w.ops[i];
    Engine& e = *rig.raw[op.symbol];
    const std::uint64_t ev0 = rig.sink.count();
    if (OB_UNLIKELY(gap)) {
      const std::uint64_t t = __rdtsc();
      while (__rdtsc() - t < gap) _mm_pause();
    }
    if (OB_UNLIKELY(o.evict_kb))
      for (std::size_t k = 0; k < trash.size(); k += 64) sink = sink + (trash[k] += 1);

    std::uint64_t dt;
    if constexpr (kCycles) {
      const std::uint64_t t0 = aperf();
      apply(e, op);
      dt = aperf() - t0;
    } else {
      const std::uint64_t t0 = tsc_begin();
      apply(e, op);
      dt = tsc_end() - t0;
    }

    r.peak_live = std::max(r.peak_live, rig.store.pool.live());
    if (OB_UNLIKELY(rig.store.pool.full())) ++r.store_full;
    std::uint64_t fills = 0;
    const std::uint64_t ev1 = rig.sink.count();
    if (ev1 - ev0 > 1)
      for (std::uint64_t k = ev1 - ev0 > 1024 ? ev1 - 1024 : ev0; k < ev1; ++k) fills += rig.sink.at(k).type == EventType::Trade;
    Class c = kAdd;
    if (op.type == Op::Cancel) c = kCancel;
    else if (op.type == Op::Modify) c = kReduce;
    else if (op.type == Op::Replace) c = kReplace;
    else if (op.type == Op::Stop) c = kStop;
    if (fills || op.type == Op::Market || op.tif != Tif::Day) {
      c = kAggress;
      r.fills += fills;
      r.fill_ticks += dt;
    }
    r.all.add(dt);
    r.by[c].add(dt);
    r.events += ev1 - ev0;
  }
  if (run_c0) r.core_ghz = double(aperf() - run_c0) / double(__rdtsc() - run_t0) * ghz;
}

// Whole-stream cost with no per-operation timer: the honest mean.
double untimed_pass(const Workload& w, const Options& o, double ghz) {
  Rig rig(w, o.hot_sets);
  for (std::size_t i = 0; i < w.warm; ++i) apply(*rig.raw[w.ops[i].symbol], w.ops[i]);
  const std::uint64_t t0 = tsc_begin();
  for (std::size_t i = w.warm; i < w.ops.size(); ++i) apply(*rig.raw[w.ops[i].symbol], w.ops[i]);
  return double(tsc_end() - t0) / ghz / double(w.ops.size() - w.warm);
}

void print_row(const char* name, const LatencyHistogram& h, double unit) {
  if (h.count() == 0) return;
  std::printf("  %-12s %10llu %7.1f %7.1f %7.1f %7.1f %8.1f %10.0f\n", name, (unsigned long long)h.count(),
              double(h.percentile(.5)) / unit, double(h.percentile(.9)) / unit, double(h.percentile(.99)) / unit,
              double(h.percentile(.999)) / unit, double(h.percentile(.9999)) / unit, double(h.percentile(1)) / unit);
}

void run_workload(const Workload& w, const Options& o, double ghz) {
  const double unit = o.cycles ? 1.0 : ghz;
  std::printf("\n=== %s: %zu timed operations, %zu warm-up ===\n", w.name.c_str(), w.ops.size() - w.warm, w.warm);
  std::vector<double> p99, clock;
  RunResult total;
  for (int k = 0; k < o.runs; ++k) {
    RunResult r;
    if (o.cycles) timed_pass<true>(w, o, ghz, r); else timed_pass<false>(w, o, ghz, r);
    p99.push_back(double(r.all.percentile(.99)) / unit);
    clock.push_back(r.core_ghz);
    if (r.store_full) throw std::runtime_error("order store too small for this workload; raise --capacity");
    total.peak_live = std::max(total.peak_live, r.peak_live);
    total.all.merge(r.all);
    for (int c = 0; c < kClasses; ++c) total.by[c].merge(r.by[c]);
    total.fills += r.fills;
    total.fill_ticks += r.fill_ticks;
  }
  std::printf("  %-12s %10s %7s %7s %7s %7s %8s %10s   (%s)\n", "operation", "count", "p50", "p90", "p99", "p99.9",
              "p99.99", "max", o.cycles ? "core cycles" : "ns");
  print_row("ALL", total.all, unit);
  for (int c = 0; c < kClasses; ++c) print_row(kClassName[c], total.by[c], unit);
  if (total.fills)
    std::printf("  aggressive orders: %.2f fills each, %.1f per fill\n", double(total.fills) / double(total.by[kAggress].count()),
                double(total.fill_ticks) / unit / double(total.fills));
  std::sort(p99.begin(), p99.end());
  if (!o.cycles) std::printf("  within 100 ns: %.2f%% of operations (timer included)\n", 100 * total.all.fraction_within(100 * ghz));
  std::printf("  p99 over %d runs: median %.1f, worst %.1f\n", o.runs, p99[p99.size() / 2], p99.back());
  std::printf("  peak live orders %u of %u\n", total.peak_live, w.capacity);
  std::sort(clock.begin(), clock.end());
  std::printf("  core clock during runs: %.2f to %.2f GHz\n", clock.front(), clock.back());
  if (!o.gap_ns && !o.evict_kb) {
    std::vector<double> m;
    for (int k = 0; k < std::min(o.runs, 5); ++k) m.push_back(untimed_pass(w, o, ghz));
    std::sort(m.begin(), m.end());
    std::printf("  no per-op timer: %.1f ns/op mean (%.1f M ops/s)\n", m[m.size() / 2], 1000 / m[m.size() / 2]);
  }
  if (!o.csv.empty()) {
    const std::string path = o.csv + "_" + w.name + ".csv";
    if (std::FILE* f = std::fopen(path.c_str(), "w")) {
      std::fprintf(f, "class,value,count\n");
      auto dump = [&](const char* n, const LatencyHistogram& h) {
        for (std::size_t i = 0; i < h.bins().size(); ++i)
          if (h.bins()[i]) std::fprintf(f, "%s,%.2f,%llu\n", n, double(i) / unit, (unsigned long long)h.bins()[i]);
        for (auto v : h.overflow()) std::fprintf(f, "%s,%.2f,1\n", n, double(v) / unit);
      };
      dump("all", total.all);
      for (int c = 0; c < kClasses; ++c) dump(kClassName[c], total.by[c]);
      std::fclose(f);
    }
  }
}

}  // namespace

int main(int argc, char** argv) try {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto val = [&]() -> const char* {
      if (++i >= argc) throw std::runtime_error("missing value for " + a);
      return argv[i];
    };
    if (a == "--itch") o.itch = val();
    else if (a == "--csv") o.csv = val();
    else if (a == "--ops") o.ops = std::strtoull(val(), nullptr, 10);
    else if (a == "--runs") o.runs = std::max(1, std::atoi(val()));
    else if (a == "--core") o.core = std::atoi(val());
    else if (a == "--capacity") o.capacity = std::uint32_t(std::strtoul(val(), nullptr, 10));
    else if (a == "--locate") o.locate = std::atoi(val());
    else if (a == "--hot-sets") o.hot_sets = std::uint32_t(std::atoi(val()));
    else if (a == "--gap-ns") o.gap_ns = std::strtoull(val(), nullptr, 10);
    else if (a == "--evict-kb") o.evict_kb = std::strtoull(val(), nullptr, 10);
    else if (a == "--reserve-cache") o.reserve = true;
    else if (a == "--cycles") o.cycles = true;
    else if (a == "--large-pages") o.large = true;
    else if (a == "--require-ac") o.require_ac = true;
    else throw std::runtime_error("unknown option " + a);
  }
  if (!on_ac_power()) {
    std::puts("WARNING: running on battery; the CPU will not boost normally");
    if (o.require_ac) return 3;
  }
  if (o.cycles && !has_rdpru()) throw std::runtime_error("--cycles needs an AMD CPU with RDPRU");

  std::vector<Workload> work;
  if (!o.itch.empty()) work.push_back(load_replay(o));
  work.push_back(make_mixed(o.ops ? o.ops : 5'000'000));

  if (o.large && !enable_large_pages()) std::puts("large pages unavailable: account lacks 'Lock pages in memory'");
  const CpuInfo cpu = pin_to_fast_core(o.core);
  std::optional<CacheReservation> hold;
  if (o.reserve) hold.emplace(cpu.logical);
  const double ghz = calibrate_tsc();
  LatencyHistogram empty;
  for (int i = 0; i < 1'000'000; ++i) {
    const auto t0 = o.cycles ? aperf() : tsc_begin();
    empty.add((o.cycles ? aperf() : tsc_end()) - t0);
  }
  const double unit = o.cycles ? 1.0 : ghz;
  std::printf("cpu %d (class %d of %d), TSC %.3f GHz, large pages %s, shared cache %s\n", cpu.logical, cpu.efficiency_class,
              cpu.max_class, ghz, g_use_large_pages ? "on" : "off", hold && hold->held() ? "reserved" : "open to other programs");
  std::printf("timer overhead included in every figure: p50 %.1f, p99 %.1f %s\n", double(empty.percentile(.5)) / unit,
              double(empty.percentile(.99)) / unit, o.cycles ? "cycles" : "ns");
  for (const Workload& w : work) run_workload(w, o, ghz);
} catch (const std::exception& e) {
  std::fprintf(stderr, "error: %s\n", e.what());
  return 1;
}
