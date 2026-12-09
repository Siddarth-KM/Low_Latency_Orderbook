// Does each vectorised kernel beat its scalar twin? Throughput in ns per call, best of 7.
#include <algorithm>
#include <cstdio>
#include <vector>

#include "itch/messages.hpp"
#include "ob/clock.hpp"
#include "ob/ladder.hpp"

using namespace ob;

namespace {

double g_ghz;
volatile std::uint64_t g_sink;

template <class F>
double best_ns(std::size_t calls, F&& f) {
  double best = 1e18;
  for (int r = 0; r < 7; ++r) {
    const std::uint64_t t0 = tsc_begin();
    g_sink = f();
    best = std::min(best, double(tsc_end() - t0) / g_ghz / double(calls));
  }
  return best;
}

std::uint64_t mix(std::uint64_t z) {
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
  return z ^ (z >> 31);
}

// FOK check that has to look `reach` ticks deep, on a ladder with one level every `gap` ticks.
void bench_can_fill(std::uint32_t reach, std::uint32_t gap) {
  OrderPool pool(100'000);
  AskLadder a(pool, LadderConfig{}, 1'000'000);
  Qty total = 0;
  for (std::uint32_t d = 0; d <= reach; d += gap) {
    const Slot s = pool.alloc();
    pool[s] = Order{d + 1, 100, Px(1'000'000 + d * 100), 0, 0, 0, 0, Side::Sell, Kind::Limit};
    a.push(s);
    total += 100;
  }
  const Px limit = Px(1'000'000 + reach * 100);
  constexpr int kN = 200'000;
  const auto run = [&](auto f) {
    return best_ns(kN, [&] {
      std::uint64_t s = 0;
      for (int i = 0; i < kN; ++i) {
        Qty want = total - Qty(i & 1);
        __asm__ volatile("" : "+r"(want));
        s += f(want);
      }
      return s;
    });
  };
  std::printf("  FOK check, %3u ticks deep, level every %2u: scalar %6.1f  avx2 %6.1f  avx512 %6.1f  bitmap hop %6.1f\n", reach, gap,
              run([&](Qty w) { return a.can_fill<SimdLevel::Scalar>(limit, w); }),
              run([&](Qty w) { return a.can_fill<SimdLevel::Avx2>(limit, w); }),
              run([&](Qty w) { return a.can_fill<SimdLevel::Avx512>(limit, w); }),
              run([&](Qty w) { return a.can_fill_bitmap(limit, w); }));
}

void bench_depth(std::uint32_t ticks) {
  OrderPool pool(100'000);
  BidLadder b(pool, LadderConfig{}, 1'000'000);
  for (std::uint32_t d = 0; d < 400; ++d) {
    const Slot s = pool.alloc();
    pool[s] = Order{d + 1, 100, Px(1'000'000 - d * 100), 0, 0, 0, 0, Side::Buy, Kind::Limit};
    b.push(s);
  }
  constexpr int kN = 200'000;
  const auto run = [&](auto f) {
    return best_ns(kN, [&] {
      std::uint64_t s = 0;
      for (int i = 0; i < kN; ++i) {
        std::uint32_t t = ticks;
        __asm__ volatile("" : "+r"(t));
        s += f(t);
      }
      return s;
    });
  };
  std::printf("  depth within %3u ticks:                   scalar %6.1f  avx2 %6.1f  avx512 %6.1f\n", ticks,
              run([&](std::uint32_t t) { return b.depth<SimdLevel::Scalar>(t); }),
              run([&](std::uint32_t t) { return b.depth<SimdLevel::Avx2>(t); }),
              run([&](std::uint32_t t) { return b.depth<SimdLevel::Avx512>(t); }));
}

// Insert, look up and erase through the hot tier, with a chained dependency to expose latency.
template <SimdLevel L>
double bench_map() {
  OrderPool pool(70'000);
  TieredIdMap<L> m(pool, 200'000);
  constexpr int kLive = 15'000, kN = 1'000'000;
  for (int i = 1; i <= kLive; ++i) {
    pool[Slot(i)].id = OrderId(i) * 8;
    m.insert(OrderId(i) * 8, Slot(i));
  }
  std::uint64_t next = kLive + 1;
  return best_ns(kN, [&] {
    std::uint64_t chain = 0;
    for (int i = 0; i < kN; ++i) {
      const OrderId id = (next - 1 - ((mix(next) + (chain & 1)) % 1000)) * 8;
      chain += m.find(id);
      m.erase((next - kLive) * 8);
      pool[Slot(next & 0xFFFF) + 1].id = next * 8;
      m.insert(next * 8, Slot(next & 0xFFFF) + 1);
      ++next;
    }
    return chain;
  });
}

struct Decoded {
  std::uint64_t ts, ref;
  std::uint32_t qty, px;
  std::uint16_t locate;
  std::uint8_t side;
};

void bench_decode() {
  constexpr std::size_t kStride = 38, kN = 4096;  // an L2-sized batch of Add messages
  std::vector<unsigned char> raw(kStride * kN + 64);
  for (std::size_t i = 0; i < raw.size(); ++i) raw[i] = static_cast<unsigned char>(mix(i));
  constexpr int kReps = 200;
  const auto fold = [](const Decoded& d) { return d.ts ^ d.ref ^ d.qty ^ d.px ^ d.locate ^ d.side; };
  const double scalar = best_ns(kN * kReps, [&] {
    std::uint64_t s = 0;
    for (int r = 0; r < kReps; ++r)
      for (std::size_t i = 0; i < kN; ++i) {
        const unsigned char* m = raw.data() + i * kStride + 2;
        s += fold({itch::timestamp(m), itch::load_be<std::uint64_t>(m + 11), itch::load_be<std::uint32_t>(m + 20),
                   itch::load_be<std::uint32_t>(m + 32), itch::locate(m), std::uint8_t(m[19] == 'S')});
      }
    return s;
  });
#if defined(__AVX512VBMI__)
  alignas(64) unsigned char idx[64] = {};
  const auto put = [&](int at, int from, int n) { for (int i = 0; i < n; ++i) idx[at + i] = static_cast<unsigned char>(from + n - 1 - i); };
  put(0, 5, 6);    // timestamp, upper two bytes masked off
  put(8, 11, 8);   // ref
  put(16, 20, 4);  // shares
  put(20, 32, 4);  // price
  put(24, 1, 2);   // locate
  put(26, 19, 1);  // side
  const __mmask64 keep = 0x07FFFF3Full;  // bytes 0-5 and 8-26
  const double simd = best_ns(kN * kReps, [&] {
    std::uint64_t s = 0;
    const __m512i perm = _mm512_load_si512(idx);
    for (int r = 0; r < kReps; ++r)
      for (std::size_t i = 0; i < kN; ++i) {
        const __m512i v = _mm512_loadu_si512(raw.data() + i * kStride + 2);
        alignas(32) Decoded d;
        _mm256_store_si256(reinterpret_cast<__m256i*>(&d), _mm512_castsi512_si256(_mm512_maskz_permutexvar_epi8(keep, perm, v)));
        d.side = d.side == 'S';
        s += fold(d);
      }
    return s;
  });
  std::printf("  decode one Add message:                   scalar %6.2f  avx512-vbmi %6.2f\n", scalar, simd);
#else
  std::printf("  decode one Add message:                   scalar %6.2f\n", scalar);
#endif
}

}  // namespace

int main() {
  if (!on_ac_power()) std::puts("WARNING: running on battery");
  pin_to_fast_core();
  g_ghz = calibrate_tsc();
  std::puts("ns per call, best of 7:");
  bench_can_fill(10, 1);
  bench_can_fill(50, 1);
  bench_can_fill(200, 1);
  bench_can_fill(50, 10);
  bench_can_fill(200, 25);
  bench_depth(10);
  bench_depth(50);
  bench_depth(200);
  std::printf("  id map find + erase + insert:             scalar %6.1f  avx2 %6.1f  avx512 %6.1f\n", bench_map<SimdLevel::Scalar>(),
              bench_map<SimdLevel::Avx2>(), bench_map<SimdLevel::Avx512>());
  bench_decode();
}
