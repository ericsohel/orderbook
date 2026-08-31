# orderbook

> A limit order book, matching engine, and **NASDAQ TotalView-ITCH 5.0 feed
> handler** — the data structures at the center of every exchange, tested by
> replaying a full real trading day through them. A **C++17 performance
> core** and a **JavaScript reference implementation** held to the same
> 12-case test list. Zero dependencies in both.

![ci](https://github.com/ericsohel/orderbook/actions/workflows/ci.yml/badge.svg)

**[Trade against it live →](https://ericsohel.com#orderbook)** — the browser
demo on my site runs the JS engine, unminified, with a market maker and a
noise trader providing liquidity in $ERIC.

## A full trading day, replayed

`scripts/fetch_itch.sh` downloads the day Nasdaq publishes for exactly this
purpose — 2019-12-30, `12302019.NASDAQ_ITCH50` (3.52 GB gzipped, 8.25 GB raw,
sha256 of the .gz `ef03df46a27e6bda4dead017f84c2e3979df7211f02c7868b51d53fceb99c689`)
— and `make -C cpp replay_bin && cpp/replay_bin data/12302019.NASDAQ_ITCH50`
feeds all of it through the book:

```
Apple M5 (arm64), Apple clang 21, -O3 -DNDEBUG:

  268,744,780 messages · 17.0 h of tape · 8,906 symbols
  peak 1,924,078 live orders across the market at once

  parse+apply  20.5s · 13.1 M msgs/s    (stable across runs)
  parse-only   4-10s · 28-67 M msgs/s   (page-cache dependent; the honest
                                         number is the range, not the best run)

  integrity: unknown ref 0 · over-sized event 0 · duplicate add 0 · truncated 0
```

The integrity line is the claim: every execute, cancel, delete and replace on
the tape referred to an order the book knew was resting, 268 million times in
a row — the exchange's own matched stream replays exactly through this
implementation. A violation exits nonzero; it is an assertion, not a
statistic. The gap between the two throughput numbers is the cost of actually
maintaining every order book on the market simultaneously, dominated by
random access into ~1.9M live orders, not by the file.

The replay also writes a per-symbol CSV (message counts, session
time-weighted spread, closing BBO) and can tap one symbol's inside quote all
day:

![AAPL inside quote, 2019-12-30](docs/aapl-bbo-20191230.svg)

Regenerate with `cpp/replay_bin … --bbo AAPL out.csv` and
`scripts/plot_bbo.py` (a dev tool — Python and its plotting stack are not
dependencies; the SVG is written by hand). CI never touches the 8 GB file:
a synthetic ITCH encoder in the test suite round-trips every handled message
type plus the malformed cases on every push.

## Performance — the matching engine itself

Deterministic mixed workload (seeded): 60% limit orders, 25% cancels, 15%
market orders, against a book held near 8,000 resting orders — 52 price levels,
about 154 orders to a price.

```
Apple M5 (arm64), Apple clang 21, -O3 -DNDEBUG, 2,000,000 ops after 100,000 warmup:

  24.3 M ops/s · 41 ns mean per op       (median of 5 runs; 24.0-24.4 across runs)

  op        mean     p50     p90     p99   p99.9
  limit      <41     <41      71     155     197
  cancel     <41     <41     <41     <41      72
  market      68      71     113     197     282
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
  individually: 12 ns at 16 orders per price, 11 ns at 256, 13 ns at 1024 —
  flat where the pre-M3 queue scan climbed with depth (59, 89 and 259 ns on
  the same sweep). BENCHMARKS.md logs how each number moved and why.
- **Both passes are verified before anything prints.** Each replay is checked
  against the generator's fill count and final book shape; a divergence fails
  the run instead of publishing a number for a workload that never happened.

An earlier version of this benchmark reported 3.7 M ops/s and 269 ns per op.
That figure timed the generator alongside the engine, and it ran against a
book whose 456 levels were mostly stale orders left behind by cancels that
silently missed 96.6% of the time. Both are fixed above; the numbers are not
comparable, and the old one should not be quoted.

## Usage

**C++** (header-only — `#include "cpp/matching.hpp"`):

```cpp
ob::MatchingEngine book;
book.submit_limit(ob::Side::Sell, 101, 5);          // rests
auto r = book.submit_limit(ob::Side::Buy, 103, 3);  // crosses
// r.fills[0].price == 101 — the taker gets price improvement
book.submit_market(ob::Side::Sell, 10);             // IOC, walks the bids
book.cancel(r.order_id);
book.best_bid(); book.best_ask(); book.mid(); book.depth(ob::Side::Buy);
```

The structure underneath (`cpp/orderbook.hpp`) is usable on its own: it
applies feed-style events — `add_resting`, `execute`, `reduce`, `remove`,
`replace` — with caller-chosen ids and no matching policy. That event API is
exactly what `cpp/itch.hpp` + `cpp/replay.cpp` drive with the real ITCH feed;
the engine produces the same vocabulary the feed delivers. See `DESIGN.md`.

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

The C++ side splits in two. `orderbook.hpp` is the structure: resting orders
in an arena (one vector pool, free list, 32-bit handles) chained into an
intrusive doubly-linked FIFO per price level, with a sorted (price, handle)
index per side. `matching.hpp` is the policy: it assigns ids, walks the
opposite side while an order crosses, and expresses every decision through
the book's event API — the same five events an exchange feed delivers. Every
by-id operation is a hash lookup and an unlink: O(1), measured flat against
queue depth. The full story, including what each operation costs and the one
honest asterisk, is in [DESIGN.md](DESIGN.md).

The JS engine keeps the simple fused layout — best-first sorted arrays, plain
FIFO queues — because it exists to be read next to the browser demo, not to
be fast.

`bots.js` (market maker + noise trader) exists for the live demo and isn't
part of the engine.

## Tests

The same twelve cases — priority, FIFO-across-cancels, partial fills, price
improvement, multi-level market sweeps, one-sided books, input validation —
run against both engines in CI on every push:

```bash
npm test          # JS reference implementation (node:test)
make -C cpp test  # C++ engine (43) + histogram (263) + ITCH round-trip (24)
```

Both C++ suites build with `-Wall -Wextra -Werror`. The histogram behind the
latency numbers is tested separately from the case list above: a benchmark
whose instrument quietly misreports is worse than one that does not exist.

### Differential fuzzing

Twelve cases are twelve cases. `make -C cpp fuzz` generates a seeded op stream
under six workload profiles — calm quoting, a crossing storm into a thin book,
six thousand orders queued across just two prices, a stream where two ops in
five are cancels with a third of those aimed at dead ids, a book with more
than two hundred live levels a side, and an events profile that plays the
exchange: it drives the book's event API directly with adds under chosen ids,
partial executes, reduces, deletes, replaces, and a deliberate share of events
the book must refuse untouched — and after **every op** compares three
things:

- **the engine against `reference.hpp`**, a verbatim copy of the book frozen
  before any optimization and kept naive on purpose: order ids, every field of
  every fill, rested quantity, cancel return values, best bid and ask, spread,
  mid, and the full depth of both sides;
- **the engine against a ledger** the generator keeps in a different shape
  (aggregate quantity per price, not a queue), which still catches a bug that
  lands in both implementations at once;
- **the engine against the facts any book must satisfy** — uncrossed, levels in
  best-first order, no level left behind with nothing on it.

A failure prints the seed, and `--seed` replays the run exactly. The generator
is a hand-rolled splitmix64 rather than `<random>`, whose distributions are not
specified to produce the same sequence across standard libraries — a seed that
does not reproduce is worse than no seed at all.

The fuzzer itself was checked by injecting bugs into a scratch copy of the
engine, not by trusting that it passes. A FIFO turned into a LIFO is caught at
op 31, on the fill stream, while both depth dumps still agree; an emptied level
left on the book at op 4; a crossing comparison off by one at op 43. Injected
into *both* books at once, where the oracle is no help, the ledger still catches
them — at op 4 and at op 14.

```
Apple M5 (arm64), Apple clang 21, -O2:

  50,000,000 ops across the five op profiles · 28.0M fills · no divergence · 208s
   5,000,000 events driven at the book directly · no divergence · 160s
```

CI runs 2M ops on a fresh seed every push — so the net widens with each one
rather than re-testing a fixed stream — alongside ASan and UBSan builds of both
test suites and a fuzz smoke.
