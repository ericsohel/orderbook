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
// Design: levels live in two best-first sorted vectors for cache-friendly
// scans; std::lower_bound gives O(log L) level lookup/insert over L price
// levels; best-of-book is O(1). An id -> (side, price) map locates an order
// for the by-id events in O(log L + K) for a K-deep level. Erasing an
// exhausted best level from the vector front is O(L), which stays cheap
// because L (distinct live price levels) is small in practice — measured in
// the benchmark.

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ob {

enum class Side : uint8_t { Buy, Sell };

inline Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

class OrderBook {
 public:
  struct Open {
    uint64_t id;
    int64_t qty;
  };
  struct Level {
    int64_t price;
    std::deque<Open> orders;  // FIFO: oldest order at the front
  };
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
    const auto& book = side == Side::Buy ? bids_ : asks_;
    if (book.empty()) return std::nullopt;
    const Level& lvl = book.front();
    const Open& o = lvl.orders.front();
    return Top{o.id, lvl.price, o.qty};
  }

  /** Remaining shares on a resting order, if it is resting at all. */
  std::optional<int64_t> order_qty(uint64_t id) const {
    const auto loc = locate_.find(id);
    if (loc == locate_.end()) return std::nullopt;
    const auto& book = loc->second.first == Side::Buy ? bids_ : asks_;
    for (const auto& lvl : book) {
      if (lvl.price != loc->second.second) continue;
      for (const auto& o : lvl.orders) {
        if (o.id == id) return o.qty;
      }
    }
    return std::nullopt;
  }

  /** Aggregated size per price level, best-first. */
  std::vector<std::pair<int64_t, int64_t>> depth(Side side, size_t levels = 10) const {
    const auto& book = side == Side::Buy ? bids_ : asks_;
    std::vector<std::pair<int64_t, int64_t>> out;
    out.reserve(std::min(levels, book.size()));
    for (size_t i = 0; i < book.size() && i < levels; ++i) {
      int64_t total = 0;
      for (const auto& o : book[i].orders) total += o.qty;
      out.emplace_back(book[i].price, total);
    }
    return out;
  }

  size_t level_count(Side side) const {
    return (side == Side::Buy ? bids_ : asks_).size();
  }

  // ── events ─────────────────────────────────────────────────────────────────
  // Malformed events are refused, not absorbed: a false / nullopt return means
  // the book did not change. The caller decides whether that is an error (the
  // matching engine treats its own bookkeeping going wrong as impossible; an
  // ITCH replay counts it as a feed-integrity violation).

  /** Rest an order with a caller-chosen id at the back of its level's queue. */
  bool add_resting(uint64_t id, Side side, int64_t price, int64_t qty) {
    if (price <= 0 || qty <= 0) return false;
    if (locate_.count(id) != 0) return false;
    auto& book = side == Side::Buy ? bids_ : asks_;
    auto it = level_bound(book, side, price);
    if (it == book.end() || it->price != price) it = book.insert(it, Level{price, {}});
    it->orders.push_back({id, qty});
    locate_.emplace(id, std::make_pair(side, price));
    return true;
  }

  /** Trade shares out of a specific resting order. Returns the trade price. */
  std::optional<int64_t> execute(uint64_t id, int64_t qty) {
    if (qty <= 0) return std::nullopt;
    Found f = find(id);
    if (!f.ok() || qty > f.open->qty) return std::nullopt;
    const int64_t price = f.level->price;
    f.open->qty -= qty;
    if (f.open->qty == 0) erase_open(f);
    last_trade_price_ = price;
    return price;
  }

  /** Shed shares without losing queue position; shedding them all removes. */
  bool reduce(uint64_t id, int64_t qty) {
    if (qty <= 0) return false;
    Found f = find(id);
    if (!f.ok() || qty > f.open->qty) return false;
    f.open->qty -= qty;
    if (f.open->qty == 0) erase_open(f);
    return true;
  }

  /** Remove a resting order outright. Returns true if it was resting. */
  bool remove(uint64_t id) {
    Found f = find(id);
    if (!f.ok()) return false;
    erase_open(f);
    return true;
  }

  /** Remove old_id and rest new_id at the back of its (possibly new) level —
      priority is lost by design, matching exchange replace semantics. */
  bool replace(uint64_t old_id, uint64_t new_id, int64_t price, int64_t qty) {
    const auto loc = locate_.find(old_id);
    if (loc == locate_.end()) return false;
    if (new_id != old_id && locate_.count(new_id) != 0) return false;
    if (price <= 0 || qty <= 0) return false;
    const Side side = loc->second.first;
    remove(old_id);
    add_resting(new_id, side, price, qty);
    return true;
  }

 private:
  // A located order: the book side, the level, and the entry itself. Iterators
  // stay valid only until the next event — find, act, discard.
  struct Found {
    std::vector<Level>* book = nullptr;
    std::vector<Level>::iterator level;
    std::deque<Open>::iterator open;
    std::unordered_map<uint64_t, std::pair<Side, int64_t>>::iterator loc;
    bool ok() const { return book != nullptr; }
  };

  Found find(uint64_t id) {
    Found f;
    const auto loc = locate_.find(id);
    if (loc == locate_.end()) return f;
    auto& book = loc->second.first == Side::Buy ? bids_ : asks_;
    const auto it = level_bound(book, loc->second.first, loc->second.second);
    if (it == book.end() || it->price != loc->second.second) return f;
    for (auto o = it->orders.begin(); o != it->orders.end(); ++o) {
      if (o->id == id) {
        f.book = &book;
        f.level = it;
        f.open = o;
        f.loc = loc;
        return f;
      }
    }
    return f;
  }

  void erase_open(Found& f) {
    f.level->orders.erase(f.open);
    if (f.level->orders.empty()) f.book->erase(f.level);
    locate_.erase(f.loc);
  }

  /** Binary search over best-first levels: bids descend, asks ascend. */
  static std::vector<Level>::iterator level_bound(std::vector<Level>& book, Side side,
                                                  int64_t price) {
    return std::lower_bound(
        book.begin(), book.end(), price, [side](const Level& l, int64_t p) {
          return side == Side::Buy ? l.price > p : l.price < p;
        });
  }

  std::vector<Level> bids_;  // best-first: descending price
  std::vector<Level> asks_;  // best-first: ascending price
  std::unordered_map<uint64_t, std::pair<Side, int64_t>> locate_;
  std::optional<int64_t> last_trade_price_;
};

}  // namespace ob
