// Replays a filtered ITCH file and validates both the book builder and the matching engine.
//   itch_replay <file.itch> [--verbose]
//
// Check 1 (book): every execution must hit the front of the queue at the best price.
// Check 2 (engine): executions that share a symbol, timestamp and side are treated as one
//   aggressive order, which is sent to the matching engine as an IOC. The engine must fill the
//   same resting orders, in the same order, for the same sizes.
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#include "itch/book_builder.hpp"
#include "itch/engine_check.hpp"
#include "itch/file.hpp"

using namespace ob;
using namespace itch;

namespace {

bool g_verbose = false;

const char* clock_str(std::uint64_t ts) {
  static char buf[32];
  const std::uint64_t s = ts / 1'000'000'000;
  std::snprintf(buf, sizeof buf, "%02d:%02d:%02d.%09d", int(s / 3600), int(s / 60 % 60), int(s % 60), int(ts % 1'000'000'000));
  return buf;
}

// ---- check 1 ------------------------------------------------------------------------------

struct Tally {
  std::uint64_t execs = 0, front = 0, not_best = 0, not_front = 0;
};

struct BookCheck {
  itch::BookBuilder builder{4'000'000, LadderConfig{}};
  Session session;
  Tally tally[2][kPhases];  // [E or C][phase]
  std::uint64_t crossed_after_add[kPhases] = {};
  std::uint64_t messages = 0;
  std::uint32_t peak_live = 0;
  int shown = 0;

  void check(OrderId ref, std::uint16_t loc, std::uint64_t ts, int kind) {
    const Slot s = builder.store().ids.find(ref);
    if (s == kNil) return;
    const Order& o = builder.store().pool[s];
    itch::Book& b = *builder.book(loc);
    const bool buy = o.side == Side::Buy;
    const Px best = buy ? b.bids.best() : b.asks.best();
    const Level& lv = buy ? b.bids.best_level() : b.asks.best_level();
    Tally& t = tally[kind][session.phase(loc)];
    ++t.execs;
    if (o.px != best) ++t.not_best;
    else if (lv.head != s) ++t.not_front;
    else { ++t.front; return; }
    if (g_verbose && shown++ < 40)
      std::printf("  %s loc %u %c ref %llu %s px %d best %d\n", clock_str(ts), loc, "EC"[kind], (unsigned long long)ref,
                  o.px != best ? "not-best" : "not-front", o.px, best);
  }
  void crossed(std::uint16_t loc) {
    itch::Book& b = *builder.book(loc);
    if (!b.bids.empty() && !b.asks.empty() && b.bids.best() >= b.asks.best()) ++crossed_after_add[session.phase(loc)];
  }

  void on(const itch::Execute& m) { ++messages; check(m.ref, m.locate, m.ts, 0); builder.on(m); }
  void on(const itch::ExecutePx& m) { ++messages; check(m.ref, m.locate, m.ts, 1); builder.on(m); }
  void on(const itch::Add& m) { ++messages; builder.on(m); crossed(m.locate); peak_live = std::max(peak_live, builder.store().pool.live()); }
  void on(const itch::Replace& m) { ++messages; builder.on(m); crossed(m.locate); }
  void on(const itch::System& m) { session.on(m); }
  void on(const itch::TradingAction& m) { session.on(m); }
  void on(const itch::Directory& m) { builder.add_symbol(m.locate); }
  template <class T>
  void on(const T& m) { ++messages; builder.on(m); }
};

// Both checks maintain the book independently; at the end they must hold the same orders.
bool same_books(BookCheck& a, EngineCheck& b) {
  for (int i = 0; i < 65536; ++i) {
    itch::Book* x = a.builder.book(std::uint16_t(i));
    if (!x) continue;
    auto same = [&](const auto& l, const auto& r) {
      std::vector<std::array<std::int64_t, 3>> u, v;
      l.for_each([&](Px p, const Level& q) { u.push_back({p, q.qty, q.count}); return true; });
      r.for_each([&](Px p, const Level& q) { v.push_back({p, q.qty, q.count}); return true; });
      return u == v;
    };
    auto& e = b.sym[std::size_t(i)]->engine;
    if (!same(x->bids, e.bids()) || !same(x->asks, e.asks())) return false;
    if (!x->bids.check_invariants() || !x->asks.check_invariants() || !e.check_invariants()) return false;
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) try {
  if (argc < 2) { std::puts("usage: itch_replay <file.itch> [--verbose]"); return 2; }
  for (int i = 2; i < argc; ++i) g_verbose |= !std::strcmp(argv[i], "--verbose");
  const auto file = itch::read_file(argv[1]);
  const unsigned char* end = file.data() + file.size();

  auto a = std::make_unique<BookCheck>();
  const auto pr = itch::parse(file.data(), end, *a);
  const auto& st = a->builder.stats();
  std::printf("messages %llu, bad length %llu, trailing bytes %td, peak live orders %u\n", (unsigned long long)pr.messages,
              (unsigned long long)pr.bad_length, end - pr.next, a->peak_live);
  std::printf("builder: unknown refs %llu, over-executions %llu, duplicate refs %llu, dropped %llu, still live %u\n",
              (unsigned long long)st.unknown_ref, (unsigned long long)st.over_execute, (unsigned long long)st.duplicate_ref,
              (unsigned long long)st.dropped, a->builder.store().pool.live());
  std::puts("\ncheck 1: executions hit the front of the best level");
  for (int k = 0; k < 2; ++k)
    for (int p = 0; p < kPhases; ++p) {
      const Tally& t = a->tally[k][p];
      if (t.execs)
        std::printf("  %c %-12s %10llu execs  front %.5f%%  not-best %llu  not-front %llu\n", "EC"[k], kPhaseName[p],
                    (unsigned long long)t.execs, 100.0 * double(t.front) / double(t.execs), (unsigned long long)t.not_best,
                    (unsigned long long)t.not_front);
    }
  for (int p = 0; p < kPhases; ++p) std::printf("  adds leaving book crossed, %s: %llu\n", kPhaseName[p], (unsigned long long)a->crossed_after_add[p]);

  auto b = std::make_unique<EngineCheck>();
  itch::parse(file.data(), end, *b);
  b->finish();
  std::puts("\ncheck 2: matching engine reproduces inferred aggressive orders");
  std::uint64_t differs = 0;
  for (int p = 0; p < kPhases; ++p) {
    const auto& r = b->result[p];
    if (!r.aggressors) continue;
    differs += r.engine_differs;
    std::printf("  %-12s aggressors %llu  exact %.5f%%  history broke priority %llu  ENGINE DIFFERS %llu  (fills %llu, shares %llu, multi-level %llu)\n",
                kPhaseName[p], (unsigned long long)r.aggressors, 100.0 * double(r.exact) / double(r.aggressors),
                (unsigned long long)r.history_broke_priority, (unsigned long long)r.engine_differs, (unsigned long long)r.fills,
                (unsigned long long)r.shares, (unsigned long long)r.multi_level);
  }
  std::printf("  crossing adds refused %llu, priced executions applied directly %llu, unknown refs %llu\n",
              (unsigned long long)b->crossing_adds, (unsigned long long)b->direct, (unsigned long long)b->unknown);
  const bool same = same_books(*a, *b);
  std::printf("\nfinal books identical and structurally valid: %s\n", same ? "yes" : "NO");
  return same && differs == 0 && pr.bad_length == 0 ? 0 : 1;
} catch (const std::exception& e) {
  std::fprintf(stderr, "error: %s\n", e.what());
  return 1;
}
