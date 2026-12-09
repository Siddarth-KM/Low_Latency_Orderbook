// Full-market stress test: every symbol on the feed, decoded and applied to its book.
//   itch_stress <day.gz> [--levels N] [--blocks N]
//
// The day is decompressed in blocks and only book building is timed. Even blocks measure
// throughput with no per-message timer; odd blocks time each message (decode plus update).
#include <cstdio>
#include <cstring>
#include <string>

#include "itch/book_builder.hpp"
#include "itch/gz_reader.hpp"
#include "ob/clock.hpp"
#include "ob/latency.hpp"

using namespace ob;

namespace {

struct Market {
  itch::BookBuilder b;
  std::uint32_t levels;
  std::uint32_t symbols = 0, peak = 0;

  Market(std::uint32_t capacity, std::uint32_t lv) : b(capacity, LadderConfig{100, lv}), levels(lv) {}

  // Books are created on their first order, when the price tells us the tick size.
  OB_INLINE void on(const itch::Add& m) {
    if (OB_UNLIKELY(!b.book(m.locate))) {
      b.add_symbol(m.locate, LadderConfig{m.px < 10'000 ? 1 : 100, levels});
      ++symbols;
    }
    b.on(m);
    peak = std::max(peak, b.store().pool.live());
  }
  template <class T>
  OB_INLINE void on(const T& m) { b.on(m); }
};

}  // namespace

int main(int argc, char** argv) try {
  if (argc < 2) { std::puts("usage: itch_stress <day.gz> [--levels N] [--blocks N]"); return 2; }
  std::uint32_t levels = 8192;
  long max_blocks = -1;
  for (int i = 2; i + 1 < argc; i += 2) {
    if (!std::strcmp(argv[i], "--levels")) levels = std::uint32_t(std::atoi(argv[i + 1]));
    if (!std::strcmp(argv[i], "--blocks")) max_blocks = std::atol(argv[i + 1]);
  }
  if (!on_ac_power()) std::puts("WARNING: running on battery");
  const CpuInfo cpu = pin_to_fast_core();
  const double ghz = calibrate_tsc();
  itch::GzReader in(argv[1]);
  Market mkt(8'000'000, levels);  // peak live orders were 5.3M on 2025-12-09
  mkt.b.store().prefault();

  LatencyHistogram lat;
  std::uint64_t msgs = 0, fast_msgs = 0, fast_ticks = 0, bad = 0;
  const unsigned char* p = nullptr;
  for (long block = 0; block != max_blocks && in.next(p); ++block) {
    if (block % 2 == 0) {
      const std::uint64_t t0 = tsc_begin();
      const auto r = itch::parse(in.begin(), in.end(), mkt);
      fast_ticks += tsc_end() - t0;
      fast_msgs += r.messages;
      msgs += r.messages;
      bad += r.bad_length;
      p = r.next;
      continue;
    }
    p = in.begin();
    while (in.end() - p >= 2) {
      const std::uint16_t len = itch::load_be<std::uint16_t>(p);
      if (in.end() - p < 2 + len) break;
      const unsigned char* m = p + 2;
      if (itch::message_length(char(m[0])) == len) {
        const std::uint64_t t0 = tsc_begin();
        itch::dispatch(m, mkt);
        lat.add(tsc_end() - t0);
      }
      ++msgs;
      p = m + len;
    }
  }
  const auto& st = mkt.b.stats();
  std::printf("cpu %d, %llu messages, %u symbols with orders, peak live orders %u, still live %u\n", cpu.logical, (unsigned long long)msgs,
              mkt.symbols, mkt.peak, mkt.b.store().pool.live());
  std::printf("bad lengths %llu, unknown refs %llu, over-executions %llu, duplicates %llu, dropped %llu\n", (unsigned long long)bad,
              (unsigned long long)st.unknown_ref, (unsigned long long)st.over_execute, (unsigned long long)st.duplicate_ref, (unsigned long long)st.dropped);
  std::printf("throughput: %.1f ns per message, %.1f M messages/s on one core\n", double(fast_ticks) / ghz / double(fast_msgs),
              double(fast_msgs) / (double(fast_ticks) / ghz) * 1e3);
  std::printf("per message (decode + update, ~30 ns timer included): p50 %.0f  p90 %.0f  p99 %.0f  p99.9 %.0f  max %.0f ns\n", double(lat.percentile(.5)) / ghz,
              double(lat.percentile(.9)) / ghz, double(lat.percentile(.99)) / ghz, double(lat.percentile(.999)) / ghz, double(lat.percentile(1)) / ghz);
  return bad || st.unknown_ref || st.over_execute || st.duplicate_ref || st.dropped ? 1 : 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "error: %s\n", e.what());
  return 1;
}
