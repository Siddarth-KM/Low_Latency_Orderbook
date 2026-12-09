# Benchmarks

**Status: provisional.** Every figure here was measured on battery, where Windows limits the clock speed. Rerun
`scripts\bench.ps1` on mains power before quoting any of them.

## Method

- AMD Ryzen AI 9 365, pinned to one full Zen 5 core at high priority. Clang 23, `-O3 -march=znver5`.
- The timed region is one engine call, including order id lookup and writing events.
- The timer costs 30 ns at 3.28 GHz and 40 ns at 1.99 GHz. It is included in every latency figure. It moves in
  10 ns steps, so differences smaller than that mean nothing.
- No samples are discarded.
- **Replay** runs every engine call implied by 9 December 2025, regular hours, for AAPL, NVDA, MSFT, TSLA, AMD,
  INTC, SPY and QQQ: 34 million per run. Aggressive orders are inferred from executions.
- **Mixed** is a synthetic single-symbol stream that adds market, IOC, FOK and stop orders.

Operations run back to back, which keeps the cache warm and flatters the result.

## Latency

Three runs each, in ns. Windows lowered the clock during testing, so both states are shown.

| Workload | Core clock | p50 | p90 | p99 | p99.9 | Mean, untimed |
|---|---|---|---|---|---|---|
| Replay, 8 symbols | 3.28 GHz | 60 | 90 | **311** | 792 | 35 |
| Replay, AAPL only | 3.28 GHz | 60 | 80 | 160 | 531 | 31 |
| Mixed | 3.28 GHz | 60 | 80 | 110 | 271 | 28 |
| Replay, 8 symbols | 1.99 GHz | 110 | 150 | 401 | 932 | 57 |
| Replay, AAPL only | 1.99 GHz | 100 | 130 | 311 | 661 | 53 |
| Mixed | 1.99 GHz | 100 | 140 | 210 | 441 | 48 |

The 3.28 GHz means come from the same build settings in neighbouring runs.

With a cooler cache the figures are much worse (replay, 1.99 GHz, one run each):

| Condition | p50 | p99 |
|---|---|---|
| 1 microsecond idle between operations | 110 | 731 |
| 2 MB of other data touched between operations | 541 | 1,944 |

## Why p99 misses the target

One load from DRAM takes 120 to 140 ns on this machine, so to reach a p99 of 100 ns, fewer than 1% of operations
may miss the cache. About 1.2% of operations act on an order more than 50,000 insertions old, and those are
mostly in DRAM. They account for more of the operations over 200 ns than any other single cause.

A faster clock shortens everything except those loads. Large pages should also help by making address
translation cheaper. They need the Windows "Lock pages in memory" right and have not been tested.

## What each change did

Replay, 8 symbols, 3.28 GHz:

| Change | p50 | p90 | p99 | Mean, untimed |
|---|---|---|---|---|
| First version, one scrambled hash table | 170 | 341 | 471 | 63 |
| Hash that keeps neighbouring ids together | 70 | 291-471 | 500-10,900 | 48-506 |
| Two-tier id table | 60 | 90 | 351 | 36 |
| Trusted ids, free-slot prefetch, smaller cold table | 60-70 | 90 | 301-321 | 35 |
| Profile-guided and link-time optimisation | 60 | 90 | 301 | 34 |

The second row was rejected: bursts of nearby ids overloaded neighbouring buckets. The last row is within
noise and is not used by default.

## SIMD

ns per call at 1.99 GHz, best of 7. The ranking was the same at 3.28 GHz.

| Kernel | Scalar | AVX2 | AVX-512 | Used |
|---|---|---|---|---|
| FOK check, 50 ticks deep | 23.6 | 18.5 | 24.1 | AVX2 |
| FOK check, 200 ticks deep | 69.8 | 43.5 | 142.3 | AVX2 |
| Depth within 200 ticks | 46.1 | 42.5 | 39.1 | AVX2 |
| Order id find, erase, insert | 25.3 | 25.5 | 26.3 | Scalar |
| Decode one Add message | 2.9 | not tried | 1.9 | Scalar |

AVX-512 loses the deep FOK check, probably because its 64-byte loads usually straddle two cache lines. It saves
about 1 ns on decoding, which did not justify a second code path.

## Full market

589.6 million messages across 12,090 symbols, decoded and applied on one core, with 5.3 million orders live at the peak:

| Core clock | Mean | Throughput | p50 | p99 |
|---|---|---|---|---|
| 3.28 GHz | 129 ns | 7.7 million/s | 190 ns | 872 ns |
| 1.99 GHz | 169 ns | 5.9 million/s | 250 ns | 1,072 ns |

The two rows also differ in order store size (30 million against 8 million orders).
