# Design

## Engine

| Part | Choice | Why |
|---|---|---|
| Price | 32-bit integer, 1/10,000 dollar | Exact for every ITCH price |
| Price levels | Flat array of 16-byte levels per side, covering a window of 65,536 ticks | Level lookup is one multiply and one load |
| Prices outside the window | `std::map` | Stub quotes near $0 or $200,000 are common but almost never trade |
| Next best price | Three-level bitmap | At most three bit-scan instructions, however wide the gap |
| Orders | 32-byte nodes in a fixed pool, linked by index | No allocation, two orders per cache line, constant-time cancel |
| Buy and sell sides | One ladder type; bid prices are stored negated | Both sides run the same instructions, so the side of an order needs no branch |
| Order id lookup | Small hot table in L2, large cold table behind it, 16-bit tags | See below |
| Output | Sink passed as a template parameter | No virtual calls |

The window moves if a new best price falls outside it. That path is slow and may allocate, as may
storing a price outside the window; nothing else allocates after start-up.

### Order id lookup

This was the decision that mattered most, and it was made twice. A single hash table large enough for every
live order took 33 MB. New ids landed on random lines of it, so nearly every insert went to DRAM, at 120 to 140 ns.

Measured on 9 December 2025, order flow is very local: about 58% of operations act on an order among the
last 10,000 inserted, and only 1.4% on one older than 50,000. New ids therefore go into a small table
that fits in L2. When one of its sets is full, an entry moves to the large table. That move is
queued behind a prefetch, so its cache miss overlaps later work.

The second version shrank both tables. An entry is a 16-bit tag and a 32-bit pool slot, ten to a 64-byte line
instead of five, and the full 64-bit id is not stored at all. A matching tag is confirmed by comparing the id
held in the order itself, which the caller reads next anyway. The tag, the hot set and the cold line all come from
one fingerprint of the id, so moving an entry between tiers never touches the order. The large table fell
from 17 MB to 5 MB, and p99 on real flow from 170 to 140 ns. The price: a lookup that matches a tag but not the id
costs a wasted read of one order, and every user of the table must keep the order in its slot while it is mapped.
Tests force identical fingerprints to check that such collisions are resolved correctly.

### Buy and sell sides

A ladder keeps a key in which a lower value is always a better price: the price itself for asks and buy stops, the
negation for bids and sell stops. The engine then needs one code path per operation instead of one per side, and the
side of an order (close to a coin flip) never has to be predicted by a branch. This cut the mean cost per operation
by about 5%.

### Replace

`replace(id, new_id, price, qty)` is a cancel and a new order as one operation. It emits the same events, loses
queue priority, and may trade like any new order, but it reuses the order's pool slot and starts loading the new
id's table line and the price levels before the old order has been read. Replacements were a quarter of all
operations on real flow. The differential fuzzer checks that `replace` produces exactly the events of a cancel
followed by a new order on the reference engine.

### Rules

- Trades print at the resting order's price.
- Market and IOC orders cancel any remainder. FOK checks available quantity before touching the book.
- Reducing size at the same price keeps queue priority. Any other modify loses it and may trade.
- Stops trigger on trade prices, after the incoming order has finished. Every price it printed counts, not
  just the last. Triggered stops run one at a time, and any they set off queue behind them.
- Engines that share an order store need ids that are unique across all of them, as ITCH references are.
- `replace` rejects a bad price, a bad quantity or a duplicate new id under the *new* id and leaves the original order untouched.

## Checks against real data

**Every execution hit the best price** on both days, 2.35 million in total for the eight symbols. Two kinds of
execution did not hit the front of the queue:

- *Executions at a price other than the displayed one* (ITCH type `C`, about 91,000). On 9 December nearly
  all gave the resting order a better price, two thirds of them exactly the midpoint. Displayed priority does not apply.
- *Ordinary executions that skipped the queue* (7,497, or 0.33%). Every one filled an order that first appeared
  within 37 seconds of the 09:30 open, including orders that filled hours later. The pattern was found on
  9 December and then held for all 4,645 cases on 10 December. A plausible reading is that these orders
  were entered before the open and kept their original priority, but **the cause is not confirmed**.
  Nasdaq's Extended Life Priority attribute was considered and rejected: some of the orders had
  rested for less than its one-second minimum, and Nasdaq filed to remove it in 2018.

## Simulator

- **Arrivals:** limit and aggressive orders, buy and sell, follow a four-dimensional Hawkes process fitted to AAPL on
  9 December. Six decay rates run from 50 microseconds to 50 seconds. The branching ratio is 0.92.
- **Cancels:** each resting order cancels at a rate set by its distance from the best price and the time of
  day. An earlier version ignored time of day, and the book slowly drained during quiet hours.
- **Sizes and placement:** drawn from the observed distributions.
- **Stops:** ITCH does not show stop orders, so their rate and placement are **assumptions**.
- **Market maker:** Avellaneda-Stoikov reservation price and spread over ten price levels, with a 10
  microsecond reaction delay. A check when each order is sent makes the inventory limit hard.

### How realistic it is

AAPL, 10:00 to 13:30, ten simulated sessions with no market maker and no stops:

| Measure | 9 Dec (fitted) | 10 Dec (held out) | Simulated |
|---|---|---|---|
| Mean spread, ticks | 2.13 | 2.27 | 2.07 |
| Time at a 1-tick spread | 18% | 19% | **58%** |
| Shares within 10 ticks, per side | 4,579 | 3,066 | 4,827 |
| Volatility at 60 s, cents per root second | 1.41 | 1.27 | **0.83** |
| Trade sign autocorrelation, lag 1 | 0.466 | 0.438 | 0.407 |

![Simulated flow against two real days](img/validation.png)

Depth and the memory in trade direction match well. Two things do not:

- **Volatility is about 40% too low.** The model has no news and no informed traders.
- **The spread has the right mean but the wrong shape:** too often one tick, and too often very wide.

10 December was believed to be a Federal Reserve decision day. The window ends before the usual 14:00
announcement, but that day may still differ from a normal one.

### What the market maker does

Thirty simulated hours each way, at the default 0.2 stops per second, mean and standard error:

| Measure | Without | With |
|---|---|---|
| Mean spread, ticks | 2.75 ± 0.08 | 1.36 ± 0.00 |
| Bid shares within 10 ticks | 4,241 ± 38 | 5,332 ± 40 |
| Ask shares within 10 ticks | 4,244 ± 32 | 5,428 ± 39 |

It adds liquidity and **loses money**: $1,823 ± 171 per hour before fees. It earns 1.12 cents per share at the
moment of each fill, but the price then moves against it, and after 60 seconds that edge is -0.71 cents.

The loss depends heavily on the assumed stop rate. In ten separate hours at each rate it was $168 ± 82 with
no stops and $1,725 ± 279 at 0.2 per second. None of this says how such a strategy would do in a real market.

![Market maker P&L and inventory](img/maker.png)
