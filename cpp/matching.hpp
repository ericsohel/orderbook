#pragma once
// Price-time priority matching over the order-book structure.
//
// The engine owns everything the book refuses to decide: id assignment,
// whether an incoming order crosses, who trades with whom, and what rests.
// It expresses every decision through the book's event API — add_resting,
// execute, remove — which is the same vocabulary an exchange feed delivers.
// That symmetry is the point of the split: an exchange runs this engine and
// publishes the events; a feed consumer applies the events with no engine at
// all. One structure serves both ends of the wire.
//
// Invariants (mirrored from engine.js, tested against the same case list):
//  - Price priority: better-priced resting orders always fill first.
//  - Time priority: strict FIFO within a price level.
//  - Price improvement: every trade executes at the resting (maker) price.
//  - Market orders are immediate-or-cancel: fill what the book has, drop the rest.

#include <cstdint>
#include <stdexcept>
#include <vector>

#include "orderbook.hpp"

namespace ob {

struct Fill {
  int64_t price;      // maker price — the taker gets price improvement
  int64_t qty;
  Side taker_side;
  uint64_t maker_id;
  uint64_t taker_id;
};

struct SubmitResult {
  uint64_t order_id = 0;
  std::vector<Fill> fills;
  int64_t rested_qty = 0;
};

class MatchingEngine {
 public:
  SubmitResult submit_limit(Side side, int64_t price, int64_t qty) {
    if (price <= 0) throw std::invalid_argument("limit orders need a positive price");
    return submit(side, /*is_market=*/false, price, qty);
  }

  SubmitResult submit_market(Side side, int64_t qty) {
    return submit(side, /*is_market=*/true, /*price=*/0, qty);
  }

  /** Cancel a resting order by id. Returns true if found and removed. */
  bool cancel(uint64_t id) { return book_.remove(id); }

  const OrderBook& book() const { return book_; }

  // Query pass-throughs, so callers that only match and read never touch two
  // objects.
  std::optional<int64_t> best_bid() const { return book_.best_bid(); }
  std::optional<int64_t> best_ask() const { return book_.best_ask(); }
  std::optional<int64_t> spread() const { return book_.spread(); }
  std::optional<double> mid() const { return book_.mid(); }
  std::vector<std::pair<int64_t, int64_t>> depth(Side side, size_t levels = 10) const {
    return book_.depth(side, levels);
  }
  size_t level_count(Side side) const { return book_.level_count(side); }

 private:
  SubmitResult submit(Side side, bool is_market, int64_t price, int64_t qty) {
    if (qty <= 0) throw std::invalid_argument("qty must be a positive integer");

    SubmitResult res;
    res.order_id = next_id_++;

    const Side against = opposite(side);
    const auto crosses = [&](int64_t maker_price) {
      if (is_market) return true;
      return side == Side::Buy ? maker_price <= price : maker_price >= price;
    };

    int64_t remaining = qty;
    for (;;) {
      if (remaining == 0) break;
      const auto maker = book_.front(against);
      if (!maker || !crosses(maker->price)) break;
      const int64_t traded = remaining < maker->qty ? remaining : maker->qty;
      // The book vouched for this order one line ago; execute cannot refuse it.
      book_.execute(maker->id, traded);
      remaining -= traded;
      res.fills.push_back({maker->price, traded, side, maker->id, res.order_id});
    }

    if (remaining > 0 && !is_market) {
      book_.add_resting(res.order_id, side, price, remaining);
      res.rested_qty = remaining;
    }
    return res;
  }

  OrderBook book_;
  uint64_t next_id_ = 1;
};

}  // namespace ob
