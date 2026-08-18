# orderbook

> A price-time priority limit order book and matching engine — the data
> structure at the center of every exchange. Zero dependencies; the same
> file runs in Node and the browser.

![ci](https://github.com/ericsohel/orderbook/actions/workflows/ci.yml/badge.svg)

**[Trade against it live →](https://ericsohel.com#orderbook)** — the demo on my
site runs this exact engine, unminified, with a market maker and a noise
trader providing liquidity in $ERIC.

## Usage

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

Levels are kept in two best-first sorted arrays (bids descending, asks
ascending), each level a FIFO queue of orders. Binary search gives
O(log L) level lookup/insert over L price levels; best-of-book is O(1);
each fill is O(1) amortized. An id → location map makes cancels O(log L)
instead of a scan. No allocations beyond the orders themselves.

`bots.js` (market maker + noise trader) exists for the live demo and isn't
part of the engine.

## Tests

Twelve `node:test` cases cover priority, FIFO-across-cancels, partial fills,
price improvement, multi-level market sweeps, one-sided books, and input
validation — run by CI on every push:

```bash
npm test
```
