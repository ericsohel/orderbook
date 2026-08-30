#pragma once
// Frozen naive oracle — obviously correct, never optimized.
//
// A verbatim copy of orderbook.hpp as it stood at the end of M1, kept in its
// own namespace so fuzz.cpp can run both books against one op stream and
// compare every observable after every op. The engine will be restructured for
// speed; this will not. When the two disagree, this one is right by definition,
// and the diff is a bug report with a seed attached.
//
// M3 adds the event API (add_resting, execute, reduce, remove, replace) here
// in the same spirit: full linear scans, no locate shortcuts on the read path,
// nothing shared with the engine's implementation. Semantics — return values,
// refusal conditions, FIFO effects — mirror the engine's contract exactly.
//
// It duplicates rather than shares code on purpose. A shared helper is a place
// for one mistake to live in both books at once, which is the single failure
// mode a differential test is bought to prevent.
//
// Invariants (the contract both books are held to):
//  - Price priority: better-priced resting orders always fill first.
//  - Time priority: strict FIFO within a price level, preserved across cancels.
//  - Price improvement: every trade executes at the resting (maker) price.
//  - Market orders are immediate-or-cancel: fill what the book has, drop the rest.
//
// Design: levels live in two best-first sorted vectors (bids descending,
// asks ascending) for cache-friendly scans; std::lower_bound gives O(log L)
// level lookup/insert over L price levels; best-of-book is O(1); each fill is
// O(1) amortized. An id -> (side, price) map makes cancels O(log L + K) for a
// K-deep level instead of a full book scan. Erasing an exhausted best level
// from the vector front is O(L), which stays cheap because L (distinct live
// price levels) is small in practice — measured in the benchmark.

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace obref {

enum class Side : uint8_t { Buy, Sell };

inline Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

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

  // ── orders ─────────────────────────────────────────────────────────────────

  SubmitResult submit_limit(Side side, int64_t price, int64_t qty) {
    if (price <= 0) throw std::invalid_argument("limit orders need a positive price");
    return submit(side, /*is_market=*/false, price, qty);
  }

  SubmitResult submit_market(Side side, int64_t qty) {
    return submit(side, /*is_market=*/true, /*price=*/0, qty);
  }

  /** Cancel a resting order by id. Returns true if found and removed. */
  bool cancel(uint64_t id) {
    auto loc = locate_.find(id);
    if (loc == locate_.end()) return false;
    const Side side = loc->second.first;
    const int64_t price = loc->second.second;
    auto& book = side == Side::Buy ? bids_ : asks_;

    auto it = level_bound(book, side, price);
    if (it == book.end() || it->price != price) return false;

    auto& q = it->orders;
    for (auto o = q.begin(); o != q.end(); ++o) {
      if (o->id == id) {
        q.erase(o);
        if (q.empty()) book.erase(it);
        locate_.erase(loc);
        return true;
      }
    }
    return false;
  }

  // ── events ─────────────────────────────────────────────────────────────────
  // Naive by design: every by-id event walks both sides until it finds the
  // order. A refused event (false / nullopt) leaves the book untouched.

  bool add_resting(uint64_t id, Side side, int64_t price, int64_t qty) {
    if (price <= 0 || qty <= 0) return false;
    if (has(id)) return false;
    rest(side, price, qty, id);
    return true;
  }

  std::optional<int64_t> execute(uint64_t id, int64_t qty) {
    if (qty <= 0) return std::nullopt;
    for (auto* book : {&bids_, &asks_}) {
      for (auto lvl = book->begin(); lvl != book->end(); ++lvl) {
        for (auto o = lvl->orders.begin(); o != lvl->orders.end(); ++o) {
          if (o->id != id) continue;
          if (qty > o->qty) return std::nullopt;
          const int64_t price = lvl->price;
          o->qty -= qty;
          if (o->qty == 0) {
            lvl->orders.erase(o);
            if (lvl->orders.empty()) book->erase(lvl);
            locate_.erase(id);
          }
          last_trade_price_ = price;
          return price;
        }
      }
    }
    return std::nullopt;
  }

  bool reduce(uint64_t id, int64_t qty) {
    if (qty <= 0) return false;
    for (auto* book : {&bids_, &asks_}) {
      for (auto lvl = book->begin(); lvl != book->end(); ++lvl) {
        for (auto o = lvl->orders.begin(); o != lvl->orders.end(); ++o) {
          if (o->id != id) continue;
          if (qty > o->qty) return false;
          o->qty -= qty;
          if (o->qty == 0) {
            lvl->orders.erase(o);
            if (lvl->orders.empty()) book->erase(lvl);
            locate_.erase(id);
          }
          return true;
        }
      }
    }
    return false;
  }

  bool remove(uint64_t id) {
    for (auto* book : {&bids_, &asks_}) {
      for (auto lvl = book->begin(); lvl != book->end(); ++lvl) {
        for (auto o = lvl->orders.begin(); o != lvl->orders.end(); ++o) {
          if (o->id != id) continue;
          lvl->orders.erase(o);
          if (lvl->orders.empty()) book->erase(lvl);
          locate_.erase(id);
          return true;
        }
      }
    }
    return false;
  }

  bool replace(uint64_t old_id, uint64_t new_id, int64_t price, int64_t qty) {
    std::optional<Side> side;
    for (const auto* book : {&bids_, &asks_}) {
      for (const auto& lvl : *book) {
        for (const auto& o : lvl.orders) {
          if (o.id == old_id) side = book == &bids_ ? Side::Buy : Side::Sell;
        }
      }
    }
    if (!side) return false;
    if (new_id != old_id && has(new_id)) return false;
    if (price <= 0 || qty <= 0) return false;
    remove(old_id);
    rest(*side, price, qty, new_id);
    return true;
  }

 private:
  bool has(uint64_t id) const {
    for (const auto* book : {&bids_, &asks_}) {
      for (const auto& lvl : *book) {
        for (const auto& o : lvl.orders) {
          if (o.id == id) return true;
        }
      }
    }
    return false;
  }

  SubmitResult submit(Side side, bool is_market, int64_t price, int64_t qty) {
    if (qty <= 0) throw std::invalid_argument("qty must be a positive integer");

    SubmitResult res;
    res.order_id = next_id_++;

    auto& against = side == Side::Buy ? asks_ : bids_;
    const auto crosses = [&](const Level& l) {
      if (is_market) return true;
      return side == Side::Buy ? l.price <= price : l.price >= price;
    };

    int64_t remaining = qty;
    while (remaining > 0 && !against.empty() && crosses(against.front())) {
      Level& lvl = against.front();
      Open& maker = lvl.orders.front();
      const int64_t traded = std::min(remaining, maker.qty);
      maker.qty -= traded;
      remaining -= traded;

      res.fills.push_back({lvl.price, traded, side, maker.id, res.order_id});
      last_trade_price_ = lvl.price;

      if (maker.qty == 0) {
        locate_.erase(maker.id);
        lvl.orders.pop_front();
        if (lvl.orders.empty()) against.erase(against.begin());
      }
    }

    if (remaining > 0 && !is_market) {
      rest(side, price, remaining, res.order_id);
      res.rested_qty = remaining;
    }
    return res;
  }

  void rest(Side side, int64_t price, int64_t qty, uint64_t id) {
    auto& book = side == Side::Buy ? bids_ : asks_;
    auto it = level_bound(book, side, price);
    if (it != book.end() && it->price == price) {
      it->orders.push_back({id, qty});
    } else {
      it = book.insert(it, Level{price, {}});
      it->orders.push_back({id, qty});
    }
    locate_.emplace(id, std::make_pair(side, price));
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
  uint64_t next_id_ = 1;
  std::optional<int64_t> last_trade_price_;
};

}  // namespace obref
