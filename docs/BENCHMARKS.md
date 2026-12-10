# Benchmarks

**Result in one paragraph.** On real Nasdaq order flow (8 symbols, 34 million timed operations per pass) the median
operation takes 60 ns and the p99 is **100 to 120 ns** on mains power, with the timer's own 20 to 30 ns included.
That is a near miss of a 100 ns target, not a pass: the median p99 over ten passes was 100.2 ns, which is the
100 ns timer bin, not under it (six passes 100, three 110, one 120). On a synthetic mix
of market, IOC, FOK and stop orders the p99 is 90 ns in all ten passes, but that book holds only 10,000 orders and fits in cache, so
it says little about real flow. The headline needs the L3 cache reserved for the benchmark (explained below). Without
that, the same build gives a p99 of 130 to 170 ns. The core must also be cool: a first full run that throttled to
2.5 GHz gave 130 to 140 ns (replay) and 120 ns (mixed), so the script now discards a pass whose clock is below 3 GHz
(the rule uses the clock, never the latency; this run discarded none).

## Method

- AMD Ryzen AI 9 365 laptop, pinned to one full Zen 5 core at high priority, **on mains power**. The core ran at
  3.49 GHz, measured with the RDPRU cycle counter and printed by every run. Clang 23, `-O3 -march=znver5`.
- The timed region is one engine call: order id lookup, matching, queue updates and writing events.
  Parsing the feed is outside it.
- The timer costs 20 ns at the median and 30 ns at p99 (68 core cycles) and moves in 10 ns steps. That cost is
  **included in every latency here and never subtracted**. A reading of 100.2 ns means the 100 ns bin.
- No samples are discarded. The percentiles come from an exact histogram.
- **Replay** runs every engine call implied by 9 December 2025, regular hours, for AAPL, NVDA, MSFT, TSLA, AMD,
  INTC, SPY and QQQ: 34,031,441 timed operations per pass, 613,000 orders live at the peak. Aggressive orders are
  inferred from executions, because the feed does not show orders that never rest.
- **Mixed** is a synthetic single-symbol stream of 5 million operations that adds market, IOC, FOK and stop orders.
  Only about 10,000 orders are live, so its data fits in L2 cache.
- All tuning used 9 December. 10 December was run once at the end.
- Operations run back to back, which keeps the cache warm and flatters the result. See "Cold caches" below.

### Reserving the shared cache

The four fast cores share a 16 MB L3 cache. Windows lets any program use it, and the machine is never idle: a
6 MB working set that one core touched constantly stayed in cache (15 ns per access), but after the core paused
for 80 ms an access cost 47 ns, and after 200 ms 85 ns, which is main memory. Other programs had replaced it.

Trading firms avoid this by isolating cores. Windows has no equivalent, so `--reserve-cache` starts a thread on every
other logical processor that shares the benchmark's L3, each sleeping in an `MWAITX` wait. With those held, the same
6 MB set stayed at 15 ns for the whole 200 ms. Variants tried, replay p99 on two passes: no reservation 140 ns,
spinning threads 120 ns, spinning but leaving the sibling hyperthread free 130 ns, `MWAITX` waits 110 ns (used).

This changes what is measured, so every table says which condition it is. It does not remove interrupts, or other
programs' use of the core itself.

## Latency

Dec 9, 3.49 GHz, ns, timer included.

| Build and condition | Passes | Replay p50 | p90 | p99 | p99.9 | Within 100 ns | Mean without timer |
|---|---|---|---|---|---|---|---|
| Original build, cache open | 3 | 60 | 80 | 170-190 | about 450 | 96.0% | 31-32 ns |
| Final build, cache open | 3 | 60 | 80 | 130-170 | 400-430 | 97.1-97.6% | 26.3-28.8 ns |
| **Final build, cache reserved** | **10** | **60** | **80** | **100 in 6, 110 in 3, 120 in 1** | **240-270 (passes 1 and 10)** | **98.0-98.4% (passes 1 and 10)** | **27.5 ns** |
| Final build, 10 Dec, cache reserved | 3 | 60 | 80 | 100 | 210-220 | 98.7-98.9% | 28.2 ns |

| Build and condition | Passes | Mixed p50 | p90 | p99 | p99.9 | Within 100 ns | Mean without timer |
|---|---|---|---|---|---|---|---|
| Original build, cache open | 3 | 60 | 70-80 | 100 | 180-190 | 98.4-98.9% | 27 ns |
| Final build, cache open | 3 | 60 | 70-80 | 90-120 | 150-260 | 97.5-99.3% | 22.0-24.8 ns |
| **Final build, cache reserved** | **10** | **50-60** | **70** | **90 in 10** | **130** | **99.4-99.5% (passes 1 and 10)** | **22.6-23.6 ns** |

Over the ten headline passes the replay p99 was 100, 100, 100, 100, 100, 100, 110, 110, 110 and 120 ns (median
100.2, worst 120.2); mixed was 90 ns in all ten. All passes ran at 3.49 to 3.51 GHz, 30 s apart, none discarded.
An earlier session, before the clock rule existed, had one pass in ten at 240 ns with the same clock. **Its cause
is unknown**, and it did not recur here.

The aim was a median p99 under 100 ns for both workloads over ten passes. Mixed meets it (90 ns). Replay does not:
its median is the 100 ns bin itself, one timer step above "under". Single symbol (AAPL, three passes) gives 90 ns
for both workloads, and the held-out day gives 100 ns in all three passes.

### Cold caches

Final build, mains, 3.49 GHz, cache reserved, one pass each (the second row is a steady 1 microsecond idle
before every operation; the third touches 2 MB of unrelated data before every operation):

| Condition | Replay p50 | Replay p99 | Mixed p50 | Mixed p99 |
|---|---|---|---|---|
| Back to back | 60 | 100 | 60 | 90 |
| 1 microsecond idle between operations | 60 | 190 | 60 | 90 |
| 2 MB of other data touched between operations | 130 | 371 | 100 | 190 |

The original build on battery at 1.99 GHz gave 110 / 731 and 541 / 1,944 ns (replay p50 / p99) in the last two
rows. A real system that receives messages with gaps, and does other work between them, sees numbers closer to the
bottom rows than to the headline. The idle row on replay is worse than the headline because the cache lines of an
idle core are not refreshed between operations.

## Why p99 still sits at about 100 ns

Latency of one load on this machine, from `timer_check` (4 KB pages):

| Working set | 32 KB | 512 KB | 2 MB | 8 MB | 14 MB | 32 MB | 128 MB |
|---|---|---|---|---|---|---|---|
| ns per load | 1.1 | 4.6 | 12.1 | 15.1 | 21.4 | 114 | 138 |

The live orders take about 20 MB (32 bytes each, 613,000 at the peak), more than the 16 MB L3, so some operations must reach main
memory at 114 to 138 ns. For the p99 to be under 100 ns, fewer than 1% of operations may do that.

Operations that exceed 100 ns, timer included, by the one thing that identifies them (reserved cache, final build;
each operation counted once, in the first row that fits):

| Cause | Share of all operations that took over 100 ns | Over 200 ns |
|---|---|---|
| Acts on an order more than 50,000 operations old | 1.08% | 0.51% |
| Level untouched for 100,000+ operations | 0.28% | 0.04% |
| Order or level untouched for 5,000 to 100,000 | 0.52% | 0.00% |
| Order or level untouched for 1,000 to 5,000 | 0.43% | 0.00% |
| Id table demotion | 0.23% | 0.00% |
| Aggressive order | 0.22% | 0.00% |
| Everything recently touched (mostly `replace`) | 0.83% | 0.00% |
| Other (neighbour order untouched, fresh slot, idle symbol) | 0.07% | 0.00% |
| **Total** | **3.65%** | **0.56%** |

1.4% of regular-hours operations name an order more than 50,000 operations old, and a third of them exceed 100 ns.
Prefetching cannot help: nothing in the feed says which old order a message will name until the message arrives.
The "recently touched" row is the engine's own cost: a `replace` that unlinks one order and queues another runs at
a median of about 70 ns with the timer, so it is the operation most likely to cross 100 ns on its own.

## What each change did

**Round 1** (original build, battery, 3.28 GHz, replay p99): single scrambled hash table 471 ns; id hash that keeps
neighbours together, rejected, 500 to 10,900; two-tier id table 351; trusted ids, free-slot prefetch and smaller
cold table 301 to 321; profile-guided and link-time optimisation 301, not used.

**Round 2** (mains, 3.49 GHz). Alternating old and new builds, so drift affects both. Replay p99 unless stated.

| Change | Result | Kept |
|---|---|---|
| Baseline, original code | 180 ns median of 3; 4.0% over 100 ns; mean 32 ns | |
| Tagged id table: 16-bit tags, ten per cache line, ids confirmed against the order itself; 17 MB to 5 MB | 170 to 140 ns over 5 passes; p99.9 440 to 390; over-100 share unchanged | yes |
| Event ring in the benchmark 128 KB to 32 KB | no change beyond noise | yes |
| Native `replace` (one lookup, reuses the order's slot) | no change in p99 | yes |
| Bid prices stored negated, so both sides share one code path | mean cost 30.8 to 29.4 ns (mixed 26.3 to 24.4); p99 within noise | yes |
| Early loads in `replace` (id line and price levels) | mixed p99 down about 10% in cycles, replay down about 1% | yes |
| Hot id table size | p99 in cycles within 8% across 2,048 to 16,384 sets; 4,096 slightly best with the cache reserved | 4,096 |
| Reserving the shared cache | replay p99 120-130 to 100-110 ns | benchmark option |
| Branch-free removal of an emptied level | no gain | reverted |
| Code alignment flags | no gain in replay, worse in mixed | reverted |
| Splitting each order into a 16-byte hot part and a separate id | p99 334 against 335 cycles | reverted |
| Prefetching the next best level's front order | p99 338 against 332 cycles | reverted |

The tagged table is the only code change with a clear effect on the tail. The rest moved the mean by a few
percent. Larger gains came from the environment, not the code.

Not tried or not finished: **large pages** (need the Windows "Lock pages in memory" right; a probe with every load
on its own 4 KB page costs 53 ns against 15 ns when pages are shared, which suggests address translation matters
here, but that is not a measurement of this engine), and **profile-guided optimisation** on the final build.

## SIMD

ns per call, best of 7, mains power, 3.49 GHz.

| Kernel | Scalar | AVX2 | AVX-512 | Used |
|---|---|---|---|---|
| FOK check, 50 ticks deep | 13.1 | 10.5 | 11.5 | AVX2 |
| FOK check, 200 ticks deep | 38.0 | 26.8 | 31.0 | AVX2 |
| Depth within 200 ticks | 25.1 | 17.7 | 17.1 | AVX2 (AVX-512 within 4%) |
| Order id find, erase, insert | 14.8 | 14.4 | 14.5 | AVX-512 (a tie) |
| Decode one Add message | 1.64 | not tried | 1.08 | Scalar |

An earlier build showed AVX-512 three times slower on the deep FOK check (142 ns against 44 ns). It does not do so
now, and the cause was not investigated. For ids, the tag comparison is one vector instruction instead of a loop,
but the three versions are within noise of each other.

## Full market

589,560,010 messages across 12,090 symbols on 9 December, decoded and applied on one core, 5.3 million orders
live at the peak. Mains power, cache not reserved, final build:

| Mean | Throughput | p50 | p90 | p99 | p99.9 |
|---|---|---|---|---|---|
| 122 ns | 8.2 million/s | 180 ns | 421 ns | 842 ns | 1,503 ns |

Thousands of books do not fit in cache, so this run is not expected to approach 100 ns and does not.

## Limits of what this shows

- One machine, one operating system and two days of data from one exchange.
- The mixed workload fits in cache; only the replay says something about a realistic book.
- Run-to-run and session-to-session spread is real: replay p99 is 100 to 120 ns across passes, and a hot laptop
  adds 30 to 40 ns. Report the median and the worst, not the best.
- The headline depends on reserving the L3 cache. A production system would isolate cores instead, but this
  benchmark does not test that.
- Gaps between messages and other work on the core make the engine slower; see "Cold caches".
- Stop orders do not appear in the Nasdaq feed, so stops are exercised only by the mixed workload and the tests.
