// Exports what the order-flow model needs for one symbol during regular hours.
//   itch_export <file.itch> <SYMBOL> <out-prefix> [start_min end_min]   (minutes after 09:30)
//
// <prefix>_events.bin   one record per limit order, cancel and inferred aggressive order
// <prefix>_profile.csv  by distance from the same-side best: order-seconds, share-seconds,
//                       limit and cancel counts (gives the per-order cancel hazard)
// <prefix>_bins.csv     cancels and order-seconds per half hour (time-of-day cancel activity)
// <prefix>_series.csv   one-second samples of the top of book and near depth
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "itch/book_builder.hpp"
#include "itch/file.hpp"

using namespace ob;

namespace {

constexpr int kMaxDist = 100;  // ticks from the same-side best that are tracked
constexpr Px kTick = 100;
constexpr int kBins = 13;      // half hours

#pragma pack(push, 1)
struct Record {
  double t;             // seconds after 09:30
  std::int32_t dist;    // limit/cancel: ticks behind the same-side best (negative = improves it)
                        // aggressive: ticks between the mid and the worst fill, times two
  std::uint32_t qty;
  std::uint16_t spread; // ticks, before the event
  std::uint8_t type;    // 0 limit, 1 cancel, 2 aggressive
  std::uint8_t side;    // 0 buy, 1 sell (the aggressor's side for type 2)
  std::uint16_t levels; // aggressive: price levels touched
  std::uint16_t pad;
};
#pragma pack(pop)
static_assert(sizeof(Record) == 24);

struct Exporter {
  std::string symbol;
  std::uint64_t start, stop;
  std::FILE* events;
  std::FILE* series;
  itch::BookBuilder b{2'000'000, LadderConfig{}};
  int loc = -1;
  std::uint64_t last_ts = 0, next_sample = 0;
  double order_s[2][kMaxDist] = {}, share_s[2][kMaxDist] = {};
  double bin_order_s[kBins][kMaxDist] = {};
  std::uint64_t bin_cancels[kBins] = {};
  std::uint64_t limits[kMaxDist] = {}, cancels[kMaxDist] = {}, improving = 0, n = 0;

  // run of executions not yet written out
  std::uint64_t run_ts = 0;
  Side run_side = Side::Buy;  // resting side
  Qty run_qty = 0;
  Px run_first = 0, run_last = 0, run_mid2 = 0;
  int run_levels = 0, run_spread = 0;

  itch::Book& book() { return *b.book(std::uint16_t(loc)); }
  bool live(std::uint64_t ts) const { return ts >= start && ts < stop; }
  bool two_sided() { return !book().bids.empty() && !book().asks.empty(); }
  static int bin(std::uint64_t ts) { return std::min(int((ts - 34'200'000'000'000ull) / 1'800'000'000'000ull), kBins - 1); }
  int spread() { return two_sided() ? std::min((book().asks.best() - book().bids.best()) / kTick, 65535) : 0; }
  int distance(Side s, Px px) {
    return s == Side::Buy ? (book().bids.best() - px) / kTick : (px - book().asks.best()) / kTick;
  }

  void write(std::uint64_t ts, int type, Side side, int dist, Qty qty, int spr, int levels = 0) {
    const Record r{double(ts - 34'200'000'000'000ull) / 1e9, dist, qty, std::uint16_t(spr), std::uint8_t(type),
                   std::uint8_t(side), std::uint16_t(levels), 0};
    std::fwrite(&r, sizeof r, 1, events);
    ++n;
  }

  // Integrates depth over the time since the previous event, and emits one-second samples.
  void advance(std::uint64_t ts) {
    if (ts <= last_ts) return;
    if (live(last_ts) && two_sided()) {
      const double dt = double(std::min(ts, stop) - last_ts) / 1e9;
      const auto walk = [&](const auto& ladder, int side) {
        const Px best = ladder.best();
        ladder.for_each([&](Px px, const Level& lv) {
          const int d = std::abs(px - best) / kTick;
          if (d >= kMaxDist) return false;
          order_s[side][d] += dt * lv.count;
          bin_order_s[bin(last_ts)][d] += dt * lv.count;
          share_s[side][d] += dt * lv.qty;
          return true;
        });
      };
      walk(book().bids, 0);
      walk(book().asks, 1);
      while (next_sample < ts && next_sample < stop) {
        std::fprintf(series, "%.0f,%d,%d,%llu,%llu\n", double(next_sample - 34'200'000'000'000ull) / 1e9,
                     book().bids.best(), book().asks.best(), (unsigned long long)book().bids.depth(10),
                     (unsigned long long)book().asks.depth(10));
        next_sample += 1'000'000'000;
      }
    }
    last_ts = ts;
    if (next_sample < ts && ts >= start) next_sample = (ts / 1'000'000'000 + 1) * 1'000'000'000;
  }

  void end_run() {
    if (run_qty && live(run_ts)) write(run_ts, 2, opposite(run_side), std::abs(2 * run_last - run_mid2) / kTick, run_qty, run_spread, run_levels);
    run_qty = 0;
  }
  void limit(std::uint64_t ts, Side side, Px px, Qty qty) {
    if (!live(ts) || !two_sided()) return;
    const int d = distance(side, px);
    if (d < 0) ++improving; else if (d < kMaxDist) ++limits[d];
    if (d < kMaxDist) write(ts, 0, side, d, qty, spread());
  }
  void cancel(std::uint64_t ts, OrderId ref, Qty qty, bool whole) {
    const Slot s = b.store().ids.find(ref);
    if (s == kNil || !live(ts) || !two_sided()) return;
    const Order& o = b.store().pool[s];
    const int d = distance(o.side, o.px);
    if (d >= kMaxDist) return;
    if (whole) { ++cancels[d]; ++bin_cancels[bin(ts)]; write(ts, 1, o.side, d, qty ? qty : o.qty, spread()); }
  }

  template <class M>
  bool mine(const M& m) {
    if (int(m.locate) != loc) return false;
    advance(m.ts);
    return true;
  }

  void on(const itch::Directory& m) { if (symbol == m.stock) { loc = m.locate; b.add_symbol(m.locate); } }
  void on(const itch::Add& m) { if (!mine(m)) return; end_run(); limit(m.ts, m.side, m.px, m.qty); b.on(m); }
  void on(const itch::Delete& m) { if (!mine(m)) return; end_run(); cancel(m.ts, m.ref, 0, true); b.on(m); }
  void on(const itch::Reduce& m) { if (!mine(m)) return; end_run(); cancel(m.ts, m.ref, m.qty, false); b.on(m); }
  void on(const itch::Replace& m) {
    if (!mine(m)) return;
    end_run();
    const Slot s = b.store().ids.find(m.ref);
    if (s == kNil) return;
    const Side side = b.store().pool[s].side;
    cancel(m.ts, m.ref, 0, true);
    b.on(itch::Delete{{m.ts, m.locate}, m.ref});
    limit(m.ts, side, m.px, m.qty);
    b.on(itch::Add{{m.ts, m.locate}, m.new_ref, side, m.qty, m.px});
  }
  void on(const itch::Execute& m) {
    if (!mine(m)) return;
    const Slot s = b.store().ids.find(m.ref);
    if (s == kNil) return;
    const Order& o = b.store().pool[s];
    if (run_qty && (run_ts != m.ts || run_side != o.side)) end_run();
    if (!run_qty) {
      run_ts = m.ts;
      run_side = o.side;
      run_mid2 = two_sided() ? book().bids.best() + book().asks.best() : 2 * o.px;
      run_spread = spread();
      run_levels = 1;
      run_last = o.px;
    }
    if (o.px != run_last) ++run_levels;
    run_last = o.px;
    run_qty += m.qty;
    b.on(m);
  }
  void on(const itch::ExecutePx& m) { if (mine(m)) { end_run(); b.on(m); } }
  template <class T>
  void on(const T&) {}
};

}  // namespace

int main(int argc, char** argv) try {
  if (argc < 4) { std::puts("usage: itch_export <file.itch> <SYMBOL> <out-prefix> [start_min end_min]"); return 2; }
  const std::string prefix = argv[3];
  auto x = std::make_unique<Exporter>();
  x->symbol = argv[2];
  const std::uint64_t open = 34'200'000'000'000ull, minute = 60'000'000'000ull;
  x->start = open + minute * std::uint64_t(argc > 4 ? std::atoi(argv[4]) : 0);
  x->stop = open + minute * std::uint64_t(argc > 5 ? std::atoi(argv[5]) : 390);
  x->next_sample = x->start;
  x->events = std::fopen((prefix + "_events.bin").c_str(), "wb");
  x->series = std::fopen((prefix + "_series.csv").c_str(), "w");
  if (!x->events || !x->series) throw std::runtime_error("cannot write to " + prefix);
  std::fprintf(x->series, "t,bid,ask,bid_depth10,ask_depth10\n");
  const auto file = itch::read_file(argv[1]);
  itch::parse(file.data(), file.data() + file.size(), *x);
  if (x->loc < 0) throw std::runtime_error("symbol not in file");
  x->end_run();
  std::fclose(x->events);
  std::fclose(x->series);
  std::FILE* p = std::fopen((prefix + "_profile.csv").c_str(), "w");
  std::fprintf(p, "dist,order_seconds_bid,order_seconds_ask,share_seconds_bid,share_seconds_ask,limits,cancels\n");
  for (int d = 0; d < kMaxDist; ++d)
    std::fprintf(p, "%d,%.3f,%.3f,%.1f,%.1f,%llu,%llu\n", d, x->order_s[0][d], x->order_s[1][d], x->share_s[0][d],
                 x->share_s[1][d], (unsigned long long)x->limits[d], (unsigned long long)x->cancels[d]);
  std::fclose(p);
  p = std::fopen((prefix + "_bins.csv").c_str(), "w");
  std::fprintf(p, "bin,cancels");
  for (int d = 0; d < kMaxDist; ++d) std::fprintf(p, ",order_seconds_%d", d);
  for (int i = 0; i < kBins; ++i) {
    std::fprintf(p, "\n%d,%llu", i, (unsigned long long)x->bin_cancels[i]);
    for (int d = 0; d < kMaxDist; ++d) std::fprintf(p, ",%.3f", x->bin_order_s[i][d]);
  }
  std::fprintf(p, "\n");
  std::fclose(p);
  std::printf("%s: %llu events, %llu spread-improving limits\n", argv[2], (unsigned long long)x->n, (unsigned long long)x->improving);
} catch (const std::exception& e) {
  std::fprintf(stderr, "error: %s\n", e.what());
  return 1;
}
