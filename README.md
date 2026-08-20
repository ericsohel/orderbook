# orderbook

> A limit order book and matching engine with price-time priority — the data
> structure at the center of every exchange. A **C++17 performance core** and
> a **JavaScript reference implementation** held to the same 12-case test
> list. Zero dependencies in both.

![ci](https://github.com/ericsohel/orderbook/actions/workflows/ci.yml/badge.svg)

**[Trade against it live →](https://ericsohel.com#orderbook)** — the browser
demo on my site runs the JS engine, unminified, with a market maker and a
noise trader providing liquidity in $ERIC.

## Performance — C++ engine

Deterministic mixed workload (seeded): 60% limit orders, 25% cancels, 15%
market orders, against a book held near 8,000 resting orders — 52 price levels,
about 154 orders to a price.

```
Apple M5 (arm64), Apple clang 21, -O3 -DNDEBUG, 2,000,000 ops after 100,000 warmup:

  9.9 M ops/s · 99 ns mean per op        (median of 5 runs; 8.9-9.9 across runs)

  op        mean     p50     p90     p99   p99.9
  limit       56     <41     151     318     524
  cancel     112     109     151     193     235
  market     104      67     235     442     612
```

`make -C cpp bench` reproduces it; `--ops` and `--seed` vary the run. CI runs
the same benchmark on every push, though a shared cloud runner is only good for
catching a regression — the numbers above are from a quiet laptop.

### Methodology

Worth stating plainly, because the easy way to benchmark this is to measure
something other than the engine:

- **The generator is not in the timed region.** The op stream is built up
  front, with cancel targets resolved to concrete order ids, so the timed loop
  calls into the book and does nothing else. Replay reproduces those ids
  exactly — the engine assigns them sequentially over an identical op sequence.
- **Throughput and latency are measured in separate passes.** A clock pair
  costs a real fraction of an op this size, so one pass wraps the whole loop
  and takes no per-op measurements, and a second pass pays for per-op detail.
  Reporting both from one instrumented pass would understate throughput.
- **Percentiles stop where the clock does.** `steady_clock` resolves about
  41 ns on this hardware, and the per-sample overhead is measured at startup in
  the same loop shape it applies to. Quantization averages out of a mean over
  millions of samples but not out of a single percentile, so anything under one
  tick prints as `<41` rather than a fabricated number.
- **Cancel is measured in bulk against depth**, since it is too fast to time
  individually: 55 ns at 16 orders per price, 80 ns at 256, 170 ns at 1024 —
  the FIFO scan showing up as depth grows.
- **Both passes are verified before anything prints.** Each replay is checked
  against the generator's fill count and final book shape; a divergence fails
  the run instead of publishing a number for a workload that never happened.

An earlier version of this benchmark reported 3.7 M ops/s and 269 ns per op.
That figure timed the generator alongside the engine, and it ran against a
book whose 456 levels were mostly stale orders left behind by cancels that
silently missed 96.6% of the time. Both are fixed above; the numbers are not
comparable, and the old one should not be quoted.

## Usage

**C++** (header-only — `#include "cpp/orderbook.hpp"`):

```cpp
ob::OrderBook book;
book.submit_limit(ob::Side::Sell, 101, 5);          // rests
auto r = book.submit_limit(ob::Side::Buy, 103, 3);  // crosses
// r.fills[0].price == 101 — the taker gets price improvement
book.submit_market(ob::Side::Sell, 10);             // IOC, walks the bids
book.cancel(r.order_id);
book.best_bid(); book.best_ask(); book.mid(); book.depth(ob::Side::Buy);
```

**JavaScript** (`engine.js`, runs in Node and the browser):

```js
import { OrderBook } from "./engine.js";

const book = new OrderBook();

book.submit({ side: "sell", price: 101, qty: 5 });     // rests
book.submit({ side: "buy",  price: 99,  qty: 5 });     // rests

const { fills, restedQty } = book.submit({
  side: "buy", price: 103, qty: 3,                     // crosses
});
// fills[0] → { price: 101, qty: 3, takerSide: "buy", makerId, takerId }
//             ^ executes at the maker's price — the taker gets improvement

book.submit({ side: "sell", type: "market", qty: 10 }); // walks the bids (IOC)
book.cancel(someOrderId);

book.bestBid(); book.bestAsk(); book.mid(); book.spread();
book.depth(10); // [[price, aggregatedQty], …] per side, best-first
```

## Invariants

- **Price priority** — better-priced resting orders always fill first.
- **Time priority** — strict FIFO within a price level, preserved across
  cancels.
- **Price improvement** — every trade executes at the resting (maker) price,
  never the taker's limit.
- Market orders are immediate-or-cancel: they fill what the book has and
  discard the rest. Limit remainders rest.

## Design

Both implementations use the same layout: levels in two best-first sorted arrays (bids descending, asks
ascending), each level a FIFO queue of orders. Binary search gives
O(log L) level lookup/insert over L price levels; best-of-book is O(1);
each fill is O(1) amortized. An id → location map makes cancels O(log L)
instead of a scan. No allocations beyond the orders themselves.

`bots.js` (market maker + noise trader) exists for the live demo and isn't
part of the engine.

## Tests

The same twelve cases — priority, FIFO-across-cancels, partial fills, price
improvement, multi-level market sweeps, one-sided books, input validation —
run against both engines in CI on every push:

```bash
npm test          # JS reference implementation (node:test)
make -C cpp test  # C++ engine (43 checks) + histogram (263 checks)
```

Both C++ suites build with `-Wall -Wextra -Werror`. The histogram behind the
latency numbers is tested separately from the case list above: a benchmark
whose instrument quietly misreports is worse than one that does not exist.
