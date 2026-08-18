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

Deterministic mixed workload (seeded): 60% limit orders around a drifting
fair value, 25% cancels of random live orders, 15% market orders.

```
Apple M-series (arm64, clang -O3):
  2,000,000 ops · 0.54 s · 3.7 M ops/s · 269 ns mean per op · 1.47 M fills
```

Reproduce with `make -C cpp bench`. CI runs the same benchmark on every push.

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
make -C cpp test  # C++ engine (43 checks, -Wall -Wextra -Werror)
```
