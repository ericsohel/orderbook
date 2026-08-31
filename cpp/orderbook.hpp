#pragma once
// A limit order book: pure price-time structure, no matching policy.
//
// C++17, header-only, zero dependencies. This class holds resting orders and
// answers queries; it neither assigns ids nor decides when orders trade. Those
// decisions arrive as *events* — add_resting, execute, reduce, remove,
// replace — the same vocabulary an exchange feed delivers, which is what lets
// one book serve both the matching engine (matching.hpp produces these events)
// and an ITCH replay (the feed delivers them). See DESIGN.md.
//
// Invariants:
//  - Levels are best-first: bids descending, asks ascending.
//  - Strict FIFO within a price level, preserved across cancels and reduces.
//  - No empty level survives an event; no order rests with qty <= 0.
//
// Design: orders live in an arena — one std::vector<Order> pool with a free
// list — addressed by 32-bit handles, and each level chains its orders into an
// intrusive doubly-linked FIFO through prev/next handles stored in the orders
// themselves. Handles rather than pointers because the pool reallocates as it
// grows and an index survives that where a pointer dangles. The id -> handle
// map makes every by-id event O(1): hash lookup, unlink, done. Levels get the
// same treatment — an arena of Level nodes so orders can point at their level
// through reallocation — while a sorted vector of (price, handle) per side
// keeps best-of-book O(1) and level lookup O(log L). The one remaining
// non-constant edit is erasing a level's entry from that vector when its last
// order leaves: O(log L + L), unmeasurable at realistic level counts — the
// benchmark's cancel-scaling sweep is the check on that claim.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ob {

enum class Side : uint8_t { Buy, Sell };

inline Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

class OrderBook {
 public:
  /** The oldest order at the best price — what a taker meets first. */
  struct Top {
    uint64_t id;
    int64_t price;
    int64_t qty;
  };

  // ── queries ────────────────────────────────────────────────────────────────

  std::optional<int64_t> best_bid() const {
    return bids_.empty() ? std::nullopt : std::optional<int64_t>(bids_.front().price);
  }
  std::optional<int64_t> best_ask() const {
    return asks_.empty() ? std::nullopt : std::optional<int64_t>(asks_.front().price);
  }

  std::optional<int64_t> spread() const {
    auto b = best_bid(), a = best_ask();
    if (!b || !a) return std::nullopt;
    return *a - *b;
  }

  std::optional<double> mid() const {
    auto b = best_bid(), a = best_ask();
    if (!b && !a) {
      if (last_trade_price_) return static_cast<double>(*last_trade_price_);
      return std::nullopt;
    }
    if (!b) return static_cast<double>(*a);
    if (!a) return static_cast<double>(*b);
    return (static_cast<double>(*a) + static_cast<double>(*b)) / 2.0;
  }

  std::optional<Top> front(Side side) const {
    const auto& refs = side == Side::Buy ? bids_ : asks_;
    if (refs.empty()) return std::nullopt;
    const Order& o = orders_[levels_[refs.front().level].head];
    return Top{o.id, o.price, o.qty};
  }

  /** Remaining shares on a resting order, if it is resting at all. */
  std::optional<int64_t> order_qty(uint64_t id) const {
    const auto loc = locate_.find(id);
    if (loc == locate_.end()) return std::nullopt;
    return orders_[loc->second].qty;
  }

  /** Aggregated size per price level, best-first. */
  std::vector<std::pair<int64_t, int64_t>> depth(Side side, size_t levels = 10) const {
    const auto& refs = side == Side::Buy ? bids_ : asks_;
    std::vector<std::pair<int64_t, int64_t>> out;
    out.reserve(std::min(levels, refs.size()));
    for (size_t i = 0; i < refs.size() && i < levels; ++i) {
      int64_t total = 0;
      for (uint32_t h = levels_[refs[i].level].head; h != kNone; h = orders_[h].next) {
        total += orders_[h].qty;
      }
      out.emplace_back(refs[i].price, total);
    }
    return out;
  }

  size_t level_count(Side side) const {
    return (side == Side::Buy ? bids_ : asks_).size();
  }

  size_t order_count() const { return locate_.size(); }

  // ── events ─────────────────────────────────────────────────────────────────
  // Malformed events are refused, not absorbed: a false / nullopt return means
  // the book did not change. The caller decides whether that is an error (the
  // matching engine treats its own bookkeeping going wrong as impossible; an
  // ITCH replay counts it as a feed-integrity violation).

  /** Rest an order with a caller-chosen id at the back of its level's queue. */
  bool add_resting(uint64_t id, Side side, int64_t price, int64_t qty) {
    if (price <= 0 || qty <= 0) return false;
    if (locate_.count(id) != 0) return false;

    auto& refs = side == Side::Buy ? bids_ : asks_;
    auto it = level_bound(refs, side, price);
    if (it == refs.end() || it->price != price) {
      it = refs.insert(it, LevelRef{price, alloc_level(price)});
    }
    Level& lvl = levels_[it->level];

    const uint32_t h = alloc_order();
    orders_[h] = Order{id, qty, price, lvl.tail, kNone, it->level, side};
    if (lvl.tail != kNone) {
      orders_[lvl.tail].next = h;
    } else {
      lvl.head = h;
    }
    lvl.tail = h;
    locate_.emplace(id, h);
    return true;
  }

  /** Trade shares out of a specific resting order. Returns the trade price. */
  std::optional<int64_t> execute(uint64_t id, int64_t qty) {
    if (qty <= 0) return std::nullopt;
    const auto loc = locate_.find(id);
    if (loc == locate_.end() || qty > orders_[loc->second].qty) return std::nullopt;
    const int64_t price = orders_[loc->second].price;
    orders_[loc->second].qty -= qty;
    if (orders_[loc->second].qty == 0) erase(loc);
    last_trade_price_ = price;
    return price;
  }

  /** Shed shares without losing queue position; shedding them all removes. */
  bool reduce(uint64_t id, int64_t qty) {
    if (qty <= 0) return false;
    const auto loc = locate_.find(id);
    if (loc == locate_.end() || qty > orders_[loc->second].qty) return false;
    orders_[loc->second].qty -= qty;
    if (orders_[loc->second].qty == 0) erase(loc);
    return true;
  }

  /** Remove a resting order outright. Returns true if it was resting. */
  bool remove(uint64_t id) {
    const auto loc = locate_.find(id);
    if (loc == locate_.end()) return false;
    erase(loc);
    return true;
  }

  /** Remove old_id and rest new_id at the back of its (possibly new) level —
      priority is lost by design, matching exchange replace semantics. */
  bool replace(uint64_t old_id, uint64_t new_id, int64_t price, int64_t qty) {
    const auto loc = locate_.find(old_id);
    if (loc == locate_.end()) return false;
    if (new_id != old_id && locate_.count(new_id) != 0) return false;
    if (price <= 0 || qty <= 0) return false;
    const Side side = orders_[loc->second].side;
    erase(loc);
    add_resting(new_id, side, price, qty);
    return true;
  }

 private:
  static constexpr uint32_t kNone = UINT32_MAX;

  struct Order {
    uint64_t id;
    int64_t qty;
    int64_t price;
    uint32_t prev;   // intrusive FIFO links within the level; kNone at the ends
    uint32_t next;   // doubles as the free-list thread when the slot is idle
    uint32_t level;  // handle into levels_
    Side side;
  };
  struct Level {
    int64_t price;
    uint32_t head;  // oldest order; doubles as the free-list thread when idle
    uint32_t tail;
  };
  struct LevelRef {
    int64_t price;
    uint32_t level;  // handle into levels_
  };

  // ── arenas ──────────────────────────────────────────────────────────────────
  // Freed slots are threaded into a free list through a field the live struct
  // already has, so a slot costs nothing extra when idle and allocation never
  // touches the heap after the pools warm up.

  uint32_t alloc_order() {
    if (free_order_ != kNone) {
      const uint32_t h = free_order_;
      free_order_ = orders_[h].next;
      return h;
    }
    orders_.emplace_back();
    return static_cast<uint32_t>(orders_.size() - 1);
  }

  void free_order(uint32_t h) {
    orders_[h].next = free_order_;
    free_order_ = h;
  }

  uint32_t alloc_level(int64_t price) {
    if (free_level_ != kNone) {
      const uint32_t h = free_level_;
      free_level_ = levels_[h].head;
      levels_[h] = Level{price, kNone, kNone};
      return h;
    }
    levels_.push_back(Level{price, kNone, kNone});
    return static_cast<uint32_t>(levels_.size() - 1);
  }

  void free_level(uint32_t h) {
    levels_[h].head = free_level_;
    free_level_ = h;
  }

  /** Unlink an order from its level's FIFO — O(1) — and drop the level's
      sorted-vector entry if the order was the last one on it. */
  void erase(std::unordered_map<uint64_t, uint32_t>::iterator loc) {
    const uint32_t h = loc->second;
    const Order& o = orders_[h];
    Level& lvl = levels_[o.level];

    if (o.prev != kNone) orders_[o.prev].next = o.next; else lvl.head = o.next;
    if (o.next != kNone) orders_[o.next].prev = o.prev; else lvl.tail = o.prev;

    if (lvl.head == kNone) {
      auto& refs = o.side == Side::Buy ? bids_ : asks_;
      refs.erase(level_bound(refs, o.side, o.price));
      free_level(o.level);
    }
    free_order(h);
    locate_.erase(loc);
  }

  /** Binary search over best-first levels: bids descend, asks ascend. */
  static std::vector<LevelRef>::iterator level_bound(std::vector<LevelRef>& refs, Side side,
                                                     int64_t price) {
    return std::lower_bound(
        refs.begin(), refs.end(), price, [side](const LevelRef& l, int64_t p) {
          return side == Side::Buy ? l.price > p : l.price < p;
        });
  }

  std::vector<LevelRef> bids_;  // best-first: descending price
  std::vector<LevelRef> asks_;  // best-first: ascending price
  std::vector<Order> orders_;   // arena; free list through Order::next
  std::vector<Level> levels_;   // arena; free list through Level::head
  uint32_t free_order_ = kNone;
  uint32_t free_level_ = kNone;
  std::unordered_map<uint64_t, uint32_t> locate_;  // id -> order handle
  std::optional<int64_t> last_trade_price_;
};

}  // namespace ob
