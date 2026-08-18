import test from "node:test";
import assert from "node:assert/strict";
import { OrderBook } from "../engine.js";

function book() {
  return new OrderBook();
}

test("resting limit orders populate depth without matching", () => {
  const b = book();
  b.submit({ side: "buy", price: 99, qty: 5 });
  b.submit({ side: "sell", price: 101, qty: 7 });
  assert.equal(b.bestBid(), 99);
  assert.equal(b.bestAsk(), 101);
  assert.equal(b.spread(), 2);
  assert.deepEqual(b.depth(), { bids: [[99, 5]], asks: [[101, 7]] });
});

test("crossing limit fills at the maker price (price improvement)", () => {
  const b = book();
  b.submit({ side: "sell", price: 100, qty: 5 });
  const { fills, restedQty } = b.submit({ side: "buy", price: 105, qty: 5 });
  assert.equal(fills.length, 1);
  assert.equal(fills[0].price, 100); // taker was willing to pay 105
  assert.equal(restedQty, 0);
  assert.equal(b.bestAsk(), null);
});

test("price priority: best-priced maker fills first", () => {
  const b = book();
  b.submit({ id: "cheap", side: "sell", price: 100, qty: 1 });
  b.submit({ id: "rich", side: "sell", price: 102, qty: 1 });
  const { fills } = b.submit({ side: "buy", price: 102, qty: 2 });
  assert.deepEqual(fills.map((f) => f.makerId), ["cheap", "rich"]);
  assert.deepEqual(fills.map((f) => f.price), [100, 102]);
});

test("time priority: FIFO within a price level", () => {
  const b = book();
  b.submit({ id: "first", side: "sell", price: 100, qty: 3 });
  b.submit({ id: "second", side: "sell", price: 100, qty: 3 });
  const { fills } = b.submit({ side: "buy", price: 100, qty: 4 });
  assert.deepEqual(fills.map((f) => [f.makerId, f.qty]), [["first", 3], ["second", 1]]);
});

test("partial fill rests the remainder", () => {
  const b = book();
  b.submit({ side: "sell", price: 100, qty: 2 });
  const { fills, restedQty } = b.submit({ side: "buy", price: 100, qty: 5 });
  assert.equal(fills[0].qty, 2);
  assert.equal(restedQty, 3);
  assert.equal(b.bestBid(), 100);
  assert.deepEqual(b.depth().bids, [[100, 3]]);
});

test("market order walks the book through multiple levels", () => {
  const b = book();
  b.submit({ side: "sell", price: 100, qty: 2 });
  b.submit({ side: "sell", price: 101, qty: 2 });
  b.submit({ side: "sell", price: 102, qty: 2 });
  const { fills } = b.submit({ side: "buy", type: "market", qty: 5 });
  assert.deepEqual(fills.map((f) => [f.price, f.qty]), [[100, 2], [101, 2], [102, 1]]);
  assert.deepEqual(b.depth().asks, [[102, 1]]);
});

test("market order against an empty book fills nothing and rests nothing", () => {
  const b = book();
  const { fills, restedQty } = b.submit({ side: "buy", type: "market", qty: 5 });
  assert.equal(fills.length, 0);
  assert.equal(restedQty, 0);
  assert.equal(b.bestBid(), null);
});

test("cancel removes a resting order and empties its level", () => {
  const b = book();
  const { orderId } = b.submit({ side: "buy", price: 99, qty: 5 });
  assert.equal(b.cancel(orderId), true);
  assert.equal(b.bestBid(), null);
  assert.equal(b.cancel(orderId), false); // already gone
});

test("cancel respects queue position of remaining orders", () => {
  const b = book();
  b.submit({ id: "a", side: "sell", price: 100, qty: 1 });
  b.submit({ id: "b", side: "sell", price: 100, qty: 1 });
  b.submit({ id: "c", side: "sell", price: 100, qty: 1 });
  b.cancel("b");
  const { fills } = b.submit({ side: "buy", price: 100, qty: 2 });
  assert.deepEqual(fills.map((f) => f.makerId), ["a", "c"]);
});

test("mid falls back sensibly on one-sided and empty books", () => {
  const b = book();
  assert.equal(b.mid(), null);
  b.submit({ side: "buy", price: 98, qty: 1 });
  assert.equal(b.mid(), 98);
  b.submit({ side: "sell", price: 100, qty: 1 });
  assert.equal(b.mid(), 99);
});

test("onTrade fires once per fill with maker and taker ids", () => {
  const b = book();
  const seen = [];
  b.onTrade = (t) => seen.push(t);
  b.submit({ id: "m1", side: "sell", price: 100, qty: 2 });
  b.submit({ id: "m2", side: "sell", price: 101, qty: 2 });
  b.submit({ id: "taker", side: "buy", price: 101, qty: 3 });
  assert.equal(seen.length, 2);
  assert.deepEqual(seen.map((t) => t.makerId), ["m1", "m2"]);
  assert.ok(seen.every((t) => t.takerId === "taker"));
});

test("invalid orders are rejected loudly", () => {
  const b = book();
  assert.throws(() => b.submit({ side: "hold", price: 100, qty: 1 }));
  assert.throws(() => b.submit({ side: "buy", price: 100, qty: 0 }));
  assert.throws(() => b.submit({ side: "buy", price: -5, qty: 1 }));
  assert.throws(() => b.submit({ side: "buy", type: "limit", qty: 1 }));
});
