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
#include <utility>
#include <vector>

namespace ob {

enum class Side : uint8_t { Buy, Sell };

inline Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

namespace detail {

// Open-addressing id -> handle map: one flat array of 16-byte slots, linear
// probing, backward-shift deletion, grown at half load. It replaced
// std::unordered_map after the M5 profile put the node allocator and the
// erase path at the top of the replay — a chained map pays one heap
// allocation per resting order and a pointer chase per lookup, and this
// workload adds and erases a hundred million times a day. Key 0 is the empty
// sentinel, so 0 is not a valid order id — enforced at add_resting.
//
// Deletion is the textbook backward shift (Knuth 6.4, algorithm R): walk the
// cluster after the hole and move back every entry whose home slot means the
// hole would orphan it. No tombstones to accumulate, no rehash debt; probes
// stay as short as the load factor promises.
class HandleMap {
 public:
  static constexpr size_t npos = static_cast<size_t>(-1);

  size_t size() const { return size_; }

  /** Slot of `key`, or npos. The slot stays valid until the next mutation. */
  size_t find(uint64_t key) const {
    if (slots_.empty()) return npos;
    size_t i = home(key);
    while (slots_[i].key != 0) {
      if (slots_[i].key == key) return i;
      i = (i + 1) & mask_;
    }
    return npos;
  }

  uint32_t value(size_t slot) const { return slots_[slot].val; }

  /** False (and no change) if the key is already present. */
  bool insert(uint64_t key, uint32_t val) {
    if (slots_.empty() || size_ * 2 >= slots_.size()) grow();
    size_t i = home(key);
    while (slots_[i].key != 0) {
      if (slots_[i].key == key) return false;
      i = (i + 1) & mask_;
    }
    slots_[i] = {key, val};
    ++size_;
    return true;
  }

  void erase_at(size_t hole) {
    size_t i = hole;
    for (size_t j = (i + 1) & mask_; slots_[j].key != 0; j = (j + 1) & mask_) {
      // Shift j back into the hole unless its home lies inside (i, j] — in
      // cyclic terms: leave it only when the hole sits between home and j.
      const size_t h = home(slots_[j].key);
      if (((j - h) & mask_) >= ((j - i) & mask_)) {
        slots_[i] = slots_[j];
        i = j;
      }
    }
    slots_[i] = {0, 0};
    --size_;
  }

 private:
  struct Slot {
    uint64_t key;
    uint32_t val;
  };

  size_t home(uint64_t key) const {
    // Fibonacci-style mix so sequential ids spread across the table.
    uint64_t h = key * 0x9E3779B97F4A7C15ull;
    h ^= h >> 32;
    return static_cast<size_t>(h) & mask_;
  }

  void grow() {
    std::vector<Slot> old = std::move(slots_);
    const size_t cap = old.empty() ? 16 : old.size() * 2;
    slots_.assign(cap, {0, 0});
    mask_ = cap - 1;
    size_ = 0;
    for (const Slot& s : old) {
      if (s.key != 0) insert(s.key, s.val);
    }
  }

  std::vector<Slot> slots_;
  size_t mask_ = 0;
  size_t size_ = 0;
};

}  // namespace detail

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
    return bids_.empty() ? std::nullopt : std::optional<int64_t>(bids_.back().price);
  }
  std::optional<int64_t> best_ask() const {
    return asks_.empty() ? std::nullopt : std::optional<int64_t>(asks_.back().price);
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
    const Order& o = orders_[levels_[refs.back().level].head];
    return Top{o.id, o.price, o.qty};
  }

  /** Remaining shares on a resting order, if it is resting at all. */
  std::optional<int64_t> order_qty(uint64_t id) const {
    const size_t loc = locate_.find(id);
    if (loc == detail::HandleMap::npos) return std::nullopt;
    return orders_[locate_.value(loc)].qty;
  }

  /** Aggregated size per price level, best-first. */
  std::vector<std::pair<int64_t, int64_t>> depth(Side side, size_t levels = 10) const {
    const auto& refs = side == Side::Buy ? bids_ : asks_;
    std::vector<std::pair<int64_t, int64_t>> out;
    out.reserve(std::min(levels, refs.size()));
    for (size_t i = 0; i < refs.size() && i < levels; ++i) {
      const LevelRef& ref = refs[refs.size() - 1 - i];  // stored worst-first
      int64_t total = 0;
      for (uint32_t h = levels_[ref.level].head; h != kNone; h = orders_[h].next) {
        total += orders_[h].qty;
      }
      out.emplace_back(ref.price, total);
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

  /** Rest an order with a caller-chosen id at the back of its level's queue.
      Id 0 is reserved as the locate map's empty sentinel and is refused. */
  bool add_resting(uint64_t id, Side side, int64_t price, int64_t qty) {
    if (id == 0 || price <= 0 || qty <= 0) return false;
    if (locate_.find(id) != detail::HandleMap::npos) return false;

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
    locate_.insert(id, h);
    return true;
  }

  /** Trade shares out of a specific resting order. Returns the trade price. */
  std::optional<int64_t> execute(uint64_t id, int64_t qty) {
    if (qty <= 0) return std::nullopt;
    const size_t loc = locate_.find(id);
    if (loc == detail::HandleMap::npos) return std::nullopt;
    Order& o = orders_[locate_.value(loc)];
    if (qty > o.qty) return std::nullopt;
    const int64_t price = o.price;
    o.qty -= qty;
    if (o.qty == 0) erase(loc);
    last_trade_price_ = price;
    return price;
  }

  /** Shed shares without losing queue position; shedding them all removes. */
  bool reduce(uint64_t id, int64_t qty) {
    if (qty <= 0) return false;
    const size_t loc = locate_.find(id);
    if (loc == detail::HandleMap::npos) return false;
    Order& o = orders_[locate_.value(loc)];
    if (qty > o.qty) return false;
    o.qty -= qty;
    if (o.qty == 0) erase(loc);
    return true;
  }

  /** Remove a resting order outright. Returns true if it was resting. */
  bool remove(uint64_t id) {
    const size_t loc = locate_.find(id);
    if (loc == detail::HandleMap::npos) return false;
    erase(loc);
    return true;
  }

  /** Remove old_id and rest new_id at the back of its (possibly new) level —
      priority is lost by design, matching exchange replace semantics. */
  bool replace(uint64_t old_id, uint64_t new_id, int64_t price, int64_t qty) {
    const size_t loc = locate_.find(old_id);
    if (loc == detail::HandleMap::npos) return false;
    if (new_id == 0) return false;
    if (new_id != old_id && locate_.find(new_id) != detail::HandleMap::npos) return false;
    if (price <= 0 || qty <= 0) return false;
    const Side side = orders_[locate_.value(loc)].side;
    remove(old_id);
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
  void erase(size_t loc) {
    const uint32_t h = locate_.value(loc);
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
    locate_.erase_at(loc);
  }

  /** Binary search over worst-first levels: bids ascend, asks descend. */
  static std::vector<LevelRef>::iterator level_bound(std::vector<LevelRef>& refs, Side side,
                                                     int64_t price) {
    return std::lower_bound(
        refs.begin(), refs.end(), price, [side](const LevelRef& l, int64_t p) {
          return side == Side::Buy ? l.price < p : l.price > p;
        });
  }

  std::vector<LevelRef> bids_;  // worst-first: ascending price, best at the back
  std::vector<LevelRef> asks_;  // worst-first: descending price, best at the back
  std::vector<Order> orders_;   // arena; free list through Order::next
  std::vector<Level> levels_;   // arena; free list through Level::head
  uint32_t free_order_ = kNone;
  uint32_t free_level_ = kNone;
  detail::HandleMap locate_;  // id -> order handle
  std::optional<int64_t> last_trade_price_;
};

}  // namespace ob
