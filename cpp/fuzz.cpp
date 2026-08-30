// Differential fuzzer: the live engine against the frozen oracle.
//
// Generates a seeded stream of limit orders, market orders and cancels under
// five workload profiles, applies each op to both books, and compares every
// observable the API exposes before generating the next one: order id, every
// field of every fill, rested quantity, the cancel return value, best bid and
// ask, spread, mid, level counts, and the full depth of both sides.
//
// Comparing after every op rather than at the end is the whole point. The first
// divergence is a two-line diff against a book you can still read; the
// thousandth is a puzzle. On a mismatch the run prints the seed, the profile,
// the op index, the op itself and both books, and stops.
//
// Three checks, not one. The engine against the oracle, which catches drift in
// what matching means. The engine against the generator's own ledger of what it
// sent, which catches both of them being wrong together. And the engine against
// the facts any book must satisfy — uncrossed, best-first, no level left behind
// with nothing on it — which is the only one of the three that needs no second
// opinion at all.
//
// The generator uses its own splitmix64 rather than <random>: the distributions
// in <random> are not specified to produce identical sequences across standard
// libraries, so a seed printed by a failure on this laptop would replay as a
// different run in Linux CI — which is the only reason to print it.
//
// Today the oracle is a byte-for-byte copy of the engine, so that comparison
// cannot fail short of a miscompile. That is the intended state: the net is
// built before M3 moves the engine, because a correctness net that arrives with
// the change it was meant to catch is worth nothing. The ledger, the structural
// checks and the sanitizer builds are what can find a bug in the engine as it
// stands today.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <unordered_map>
#include <vector>

#include "matching.hpp"
#include "reference.hpp"

namespace {

using Clock = std::chrono::steady_clock;

double secs_between(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration_cast<std::chrono::duration<double>>(b - a).count();
}

obref::Side mirror(ob::Side s) {
  return s == ob::Side::Buy ? obref::Side::Buy : obref::Side::Sell;
}

// splitmix64: ten lines, no state beyond a uint64, and byte-identical output on
// every platform. Reproducibility is the feature being bought here, not
// statistical quality. below() takes a modulo, which skews the low residues by
// at most n/2^64 — under one part in 2^40 at the largest bound drawn here, and
// a workload generator has no use for the rejection loop that would fix it.
class Rng {
 public:
  explicit Rng(uint64_t seed) : s_(seed) {}

  uint64_t next() {
    uint64_t z = (s_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }

  uint64_t below(uint64_t n) { return n == 0 ? 0 : next() % n; }
  int64_t span(int64_t n) { return static_cast<int64_t>(below(static_cast<uint64_t>(n))); }
  int pct() { return static_cast<int>(below(100)); }

 private:
  uint64_t s_;
};

// Each profile bends the same generator toward a different corner of the state
// space. Between them they cover the cases where a book implementation
// historically breaks: an empty side, a queue thousands deep at one price, a
// level emptied and rebuilt in consecutive ops, and hundreds of live levels.
struct Profile {
  const char* name;
  const char* what;
  int limit_pct;          // the rest of the stream splits cancel / market
  int cancel_pct;
  int band;               // ticks a passive quote may sit behind the touch
  int cross_pct;          // share of limit orders priced through the touch
  int stale_pct;          // share of cancels aimed at an id drawn at random
  int max_qty;
  size_t target_resting;  // above this, limits turn aggressive to drain the book
};

const Profile kProfiles[] = {
    {"calm", "passive quoting either side of a drifting fair value", 70, 25, 8, 8, 5, 20, 4000},
    {"crossing", "most orders reach through the touch into a thin book", 70, 5, 6, 70, 5, 30, 400},
    {"fifo", "quotes pinned one tick off the touch, so queues run deep", 75, 20, 1, 10, 5, 10, 6000},
    {"cancels", "two ops in five are cancels, a third of those at dead ids", 58, 40, 6, 10, 33, 15, 3000},
    {"deep", "quotes spread over hundreds of ticks: many levels, few orders", 80, 15, 200, 4, 5, 20, 6000},
};
constexpr size_t kProfileCount = sizeof(kProfiles) / sizeof(kProfiles[0]);

// How often a limit order takes liquidity once the book is over its target.
// Arrivals and removals are independent rates, so without a restoring force the
// book either drains or grows without bound for the whole run.
constexpr int kDrainCrossPct = 60;

enum class Kind : uint8_t { Limit, Market, Cancel };

struct Op {
  Kind kind;
  ob::Side side;
  int64_t price;
  int64_t qty;
  uint64_t target;
};

// ── the generator's ledger ───────────────────────────────────────────────────

// Every order the generator sent that rested, less every fill and cancel it saw
// reported back — an account of the book kept in a different shape (aggregate
// per price, not a queue) from either implementation.
//
// The oracle proves the engine still agrees with itself. The ledger proves both
// agree with the orders they were actually given, which is the only check here
// that can fail while the oracle is still a copy of the engine.
//
// It doubles as the cancel sampler. Orders also leave by being filled, which a
// blind sampler cannot see, so without this ~97% of cancels miss and the
// profile quietly stops testing cancel at all.
class Ledger {
 public:
  void rest(uint64_t id, ob::Side side, int64_t price, int64_t qty) {
    orders_.emplace(id, Resting{side, price, qty});
    levels_(side)[price] += qty;
    live_.push_back(id);
  }

  // Non-null names what went wrong: the engine filled an order the ledger never
  // rested, or filled more of one than was left on it. Neither is a surprise to
  // absorb quietly.
  const char* fill(uint64_t maker_id, int64_t qty) {
    const auto it = orders_.find(maker_id);
    if (it == orders_.end()) return "fill against an order the ledger never rested";
    if (qty > it->second.qty) return "fill larger than the order had left";
    take(it, qty);
    return nullptr;
  }

  // Whether the id was resting — the value the engine's cancel has to return.
  bool cancel(uint64_t id) {
    const auto it = orders_.find(id);
    if (it == orders_.end()) return false;
    take(it, it->second.qty);
    return true;
  }

  // Re-arm an id for sampling after an event that left the order resting.
  void keep(uint64_t id) { live_.push_back(id); }

  struct Position {
    ob::Side side;
    int64_t price;
    int64_t qty;
  };
  std::optional<Position> position(uint64_t id) const {
    const auto it = orders_.find(id);
    if (it == orders_.end()) return std::nullopt;
    return Position{it->second.side, it->second.price, it->second.qty};
  }

  // Draws sampled ids until one is still resting, dropping the dead as it goes.
  // Returns 0 once nothing is left to cancel.
  uint64_t take_live(Rng& rng) {
    while (!live_.empty()) {
      const size_t at = static_cast<size_t>(rng.below(live_.size()));
      const uint64_t id = live_[at];
      live_[at] = live_.back();
      live_.pop_back();
      if (orders_.count(id) != 0) return id;
    }
    return 0;
  }

  size_t resting() const { return orders_.size(); }

  std::vector<std::pair<int64_t, int64_t>> depth(ob::Side side) const {
    const auto& book = side == ob::Side::Buy ? bids_ : asks_;
    std::vector<std::pair<int64_t, int64_t>> out;
    out.reserve(book.size());
    if (side == ob::Side::Buy) {
      for (auto it = book.rbegin(); it != book.rend(); ++it) out.emplace_back(it->first, it->second);
    } else {
      for (const auto& lvl : book) out.emplace_back(lvl.first, lvl.second);
    }
    return out;
  }

 private:
  struct Resting {
    ob::Side side;
    int64_t price;
    int64_t qty;
  };
  using Orders = std::unordered_map<uint64_t, Resting>;

  std::map<int64_t, int64_t>& levels_(ob::Side side) {
    return side == ob::Side::Buy ? bids_ : asks_;
  }

  void take(Orders::iterator it, int64_t qty) {
    auto& book = levels_(it->second.side);
    const auto lvl = book.find(it->second.price);
    lvl->second -= qty;
    if (lvl->second == 0) book.erase(lvl);
    it->second.qty -= qty;
    if (it->second.qty == 0) orders_.erase(it);
  }

  Orders orders_;
  std::map<int64_t, int64_t> bids_;  // price -> resting qty, ascending
  std::map<int64_t, int64_t> asks_;
  std::vector<uint64_t> live_;  // sampling pool; holds ids that are already gone
};

// ── comparison ───────────────────────────────────────────────────────────────
// All three return the name of the first thing that disagrees, or nullptr.

const char* result_diff(const ob::SubmitResult& e, const obref::SubmitResult& o) {
  if (e.order_id != o.order_id) return "order id";
  if (e.rested_qty != o.rested_qty) return "rested qty";
  if (e.fills.size() != o.fills.size()) return "fill count";
  for (size_t i = 0; i < e.fills.size(); ++i) {
    const auto& a = e.fills[i];
    const auto& b = o.fills[i];
    if (a.price != b.price) return "fill price";
    if (a.qty != b.qty) return "fill qty";
    if (mirror(a.taker_side) != b.taker_side) return "fill taker side";
    if (a.maker_id != b.maker_id) return "fill maker id";
    if (a.taker_id != b.taker_id) return "fill taker id";
  }
  return nullptr;
}

// Structural facts any book must satisfy whatever it was asked to do. The
// oracle cannot catch a violation of these — it is the same code, so it would
// break the same way — which is why they are checked against the engine
// directly rather than by comparison.
const char* shape_diff(const std::vector<std::pair<int64_t, int64_t>>& d, ob::Side side) {
  for (size_t i = 0; i < d.size(); ++i) {
    if (d[i].second <= 0) return "level with no size left on it";
    if (i == 0) continue;
    const bool ordered = side == ob::Side::Buy ? d[i].first < d[i - 1].first
                                               : d[i].first > d[i - 1].first;
    if (!ordered) return "levels out of best-first order";
  }
  return nullptr;
}

// Templated over the engine side: op mode compares the matching engine, event
// mode compares the bare book. Both expose the same query surface.
template <typename EngineT>
const char* state_diff(const EngineT& e, const obref::OrderBook& o, const Ledger& ledger) {
  if (e.best_bid() != o.best_bid()) return "best bid";
  if (e.best_ask() != o.best_ask()) return "best ask";
  if (e.spread() != o.spread()) return "spread";
  if (e.mid() != o.mid()) return "mid";
  const auto bid = e.best_bid(), ask = e.best_ask();
  if (bid && ask && *bid >= *ask) return "crossed book";

  for (const ob::Side side : {ob::Side::Buy, ob::Side::Sell}) {
    const bool buy = side == ob::Side::Buy;
    const size_t levels = e.level_count(side);
    if (levels != o.level_count(mirror(side))) return buy ? "bid level count" : "ask level count";
    // The whole side, not the top ten: a book that is right at the touch and
    // wrong six levels down is a book that will be wrong at the touch later.
    const auto depth = e.depth(side, levels);
    if (depth != o.depth(mirror(side), levels)) return buy ? "bid depth" : "ask depth";
    if (depth != ledger.depth(side)) return buy ? "bid depth vs ledger" : "ask depth vs ledger";
    if (const char* what = shape_diff(depth, side)) return what;
  }
  return nullptr;
}

// ── failure reporting ────────────────────────────────────────────────────────

template <typename Book, typename SideType>
void dump_side(const char* label, const Book& b, SideType side) {
  const auto d = b.depth(side, 8);
  std::fprintf(stderr, "    %-14s", label);
  if (d.empty()) std::fprintf(stderr, " (empty)");
  for (const auto& lvl : d) {
    std::fprintf(stderr, " %lldx%lld", static_cast<long long>(lvl.first),
                 static_cast<long long>(lvl.second));
  }
  std::fprintf(stderr, "\n");
}

void describe(const Op& op) {
  const char* side = op.side == ob::Side::Buy ? "buy" : "sell";
  switch (op.kind) {
    case Kind::Limit:
      std::fprintf(stderr, "  op %14s limit %s %lld x %lld\n", "", side,
                   static_cast<long long>(op.price), static_cast<long long>(op.qty));
      break;
    case Kind::Market:
      std::fprintf(stderr, "  op %14s market %s x %lld\n", "", side,
                   static_cast<long long>(op.qty));
      break;
    case Kind::Cancel:
      std::fprintf(stderr, "  op %14s cancel id %llu\n", "",
                   static_cast<unsigned long long>(op.target));
      break;
  }
}

template <typename OpT, typename EngineT>
void report(const Profile& p, uint64_t seed, long long index, const OpT& op, const char* what,
            const EngineT& e, const obref::OrderBook& o) {
  std::fprintf(stderr, "\nDIVERGENCE     profile %s, op %lld: %s\n", p.name, index, what);
  std::fprintf(stderr, "  replay       ./fuzz_bin --seed %llu --profile %s\n",
               static_cast<unsigned long long>(seed), p.name);
  describe(op);
  dump_side("engine bids", e, ob::Side::Buy);
  dump_side("oracle bids", o, obref::Side::Buy);
  dump_side("engine asks", e, ob::Side::Sell);
  dump_side("oracle asks", o, obref::Side::Sell);
  std::fprintf(stderr, "\n");
}

// ── the run ──────────────────────────────────────────────────────────────────

struct Stats {
  long long fills = 0;
  long long cancels_tried = 0;
  long long cancels_hit = 0;
  size_t bid_levels = 0;
  size_t ask_levels = 0;
  size_t resting = 0;
  double secs = 0;
};

bool run_profile(const Profile& p, long long ops, uint64_t seed, uint64_t profile_seed,
                 Stats* out) {
  Rng rng(profile_seed);
  ob::MatchingEngine engine;
  obref::OrderBook oracle;

  Ledger ledger;
  uint64_t issued = 0;
  int64_t fair = 10'000;

  const auto t0 = Clock::now();
  for (long long i = 0; i < ops; ++i) {
    const int roll = rng.pct();
    fair += rng.span(3) - 1;
    if (fair < 100) fair = 100;

    Op op{};
    if (roll < p.limit_pct) {
      op.kind = Kind::Limit;
      op.side = (rng.next() & 1) ? ob::Side::Buy : ob::Side::Sell;
      const bool over = ledger.resting() > p.target_resting;
      const bool aggressive = rng.pct() < (over ? kDrainCrossPct : p.cross_pct);
      // Reach matters as much as frequency. An aggressive order that only ever
      // takes the touch cannot drain a book quoted `band` ticks deep — the
      // orders it can reach are replaced as fast as it eats them while the
      // deep levels pile up forever. Over target, orders sweep as far as the
      // quotes reach.
      const int64_t reach = over ? rng.span(p.band) : rng.span(4);
      const auto touch = op.side == ob::Side::Buy ? engine.best_ask() : engine.best_bid();
      const int64_t ref = touch ? *touch : fair;
      const int64_t quoted =
          op.side == ob::Side::Buy ? (aggressive ? ref + reach : ref - 1 - rng.span(p.band))
                                   : (aggressive ? ref - reach : ref + 1 + rng.span(p.band));
      op.price = quoted > 0 ? quoted : 1;
      op.qty = 1 + rng.span(p.max_qty);
    } else if (roll < p.limit_pct + p.cancel_pct) {
      op.kind = Kind::Cancel;
      // A third of these (per profile) are ids drawn from everything ever
      // issued: already filled, already cancelled, or never resting. The
      // not-found path is a return value both books have to agree on too.
      const bool stale = rng.pct() < p.stale_pct;
      op.target = stale ? 0 : ledger.take_live(rng);
      if (op.target == 0) op.target = issued == 0 ? 1 : 1 + rng.below(issued);
    } else {
      op.kind = Kind::Market;
      op.side = (rng.next() & 1) ? ob::Side::Buy : ob::Side::Sell;
      op.qty = 1 + rng.span(p.max_qty);
    }

    if (op.kind == Kind::Cancel) {
      const bool expected = ledger.cancel(op.target);
      const bool hit = engine.cancel(op.target);
      const bool oracle_hit = oracle.cancel(op.target);
      ++out->cancels_tried;
      if (hit != oracle_hit) {
        report(p, seed, i, op, "cancel return value", engine, oracle);
        return false;
      }
      if (hit != expected) {
        report(p, seed, i, op, "cancel return value vs ledger", engine, oracle);
        return false;
      }
      if (hit) ++out->cancels_hit;
    } else {
      const auto e = op.kind == Kind::Limit ? engine.submit_limit(op.side, op.price, op.qty)
                                            : engine.submit_market(op.side, op.qty);
      const auto o = op.kind == Kind::Limit
                         ? oracle.submit_limit(mirror(op.side), op.price, op.qty)
                         : oracle.submit_market(mirror(op.side), op.qty);
      ++issued;
      if (const char* what = result_diff(e, o)) {
        report(p, seed, i, op, what, engine, oracle);
        return false;
      }
      for (const auto& f : e.fills) {
        if (const char* what = ledger.fill(f.maker_id, f.qty)) {
          report(p, seed, i, op, what, engine, oracle);
          return false;
        }
      }
      out->fills += static_cast<long long>(e.fills.size());
      if (e.rested_qty > 0) ledger.rest(e.order_id, op.side, op.price, e.rested_qty);
    }

    if (const char* what = state_diff(engine, oracle, ledger)) {
      report(p, seed, i, op, what, engine, oracle);
      return false;
    }
  }
  out->secs = secs_between(t0, Clock::now());

  out->bid_levels = engine.level_count(ob::Side::Buy);
  out->ask_levels = engine.level_count(ob::Side::Sell);
  out->resting = ledger.resting();
  return true;
}

// ── event mode ───────────────────────────────────────────────────────────────
// The op-mode profiles above only reach the book's event API through the
// engine's own decisions, which never produce a reduce, a replace, or a
// refusable event. This mode plays the exchange instead: it drives the API
// directly — adds with chosen ids, partial executes, reduces, deletes,
// replaces, and a deliberate share of events the book must refuse — against
// the oracle's independent naive implementation and the ledger.
//
// Like an exchange, the generator never rests or re-prices an order that
// would cross the book (upstream matching would have traded it instead), so
// the uncrossed structural check stays meaningful in this mode too.

struct EventOp {
  char kind;        // 'A' add, 'E' execute, 'X' reduce, 'D' delete, 'U' replace
  uint64_t id;
  uint64_t new_id;  // replace only
  ob::Side side;    // add only
  int64_t price;    // add and replace
  int64_t qty;      // all but delete
};

void describe(const EventOp& op) {
  const char* side = op.side == ob::Side::Buy ? "buy" : "sell";
  switch (op.kind) {
    case 'A':
      std::fprintf(stderr, "  op %14s add id %llu %s %lld x %lld\n", "",
                   static_cast<unsigned long long>(op.id), side,
                   static_cast<long long>(op.price), static_cast<long long>(op.qty));
      break;
    case 'U':
      std::fprintf(stderr, "  op %14s replace id %llu -> %llu %lld x %lld\n", "",
                   static_cast<unsigned long long>(op.id),
                   static_cast<unsigned long long>(op.new_id),
                   static_cast<long long>(op.price), static_cast<long long>(op.qty));
      break;
    default:
      std::fprintf(stderr, "  op %14s %c id %llu x %lld\n", "", op.kind,
                   static_cast<unsigned long long>(op.id), static_cast<long long>(op.qty));
      break;
  }
}

const Profile kEventProfile = {
    "events", "the event API driven directly: add, execute, reduce, delete, replace", 0, 0,
    12, 0, 10, 20, 0};

bool run_event_profile(long long ops, uint64_t seed, uint64_t profile_seed, Stats* out) {
  const Profile& p = kEventProfile;
  Rng rng(profile_seed);
  ob::OrderBook book;
  obref::OrderBook oracle;
  Ledger ledger;
  uint64_t next_id = 1;
  int64_t fair = 10'000;

  const auto t0 = Clock::now();
  for (long long i = 0; i < ops; ++i) {
    const int roll = rng.pct();
    fair += rng.span(3) - 1;
    if (fair < 100) fair = 100;

    // An uncrossable price for `side`, quoted near fair but clamped inside the
    // touch the way an exchange's own matching would guarantee.
    const auto quote = [&](ob::Side side) -> int64_t {
      int64_t price = side == ob::Side::Buy ? fair - rng.span(p.band) : fair + rng.span(p.band);
      const auto bid = book.best_bid(), ask = book.best_ask();
      if (side == ob::Side::Buy && ask) price = std::min(price, *ask - 1);
      if (side == ob::Side::Sell && bid) price = std::max(price, *bid + 1);
      return price > 0 ? price : 1;
    };
    const bool stale = rng.pct() < p.stale_pct;

    // Adds and removals are independent rates here too, and event mode has no
    // crossing to eat the book, so without a restoring force it grows all run —
    // and every extra resting order is oracle scan cost. Over target, most of
    // the add share turns into deletes.
    constexpr size_t kEventTargetResting = 8'000;
    const int add_cut = ledger.resting() > kEventTargetResting ? 15 : 45;

    EventOp op{};
    if (roll < add_cut) {
      op.kind = 'A';
      // A slice of adds reuse a live id, which both books must refuse.
      op.id = stale ? ledger.take_live(rng) : 0;
      const bool dup = op.id != 0;
      if (dup) ledger.keep(op.id);
      if (!dup) op.id = next_id++;
      op.side = (rng.next() & 1) ? ob::Side::Buy : ob::Side::Sell;
      op.price = quote(op.side);
      op.qty = 1 + rng.span(p.max_qty);

      const bool e = book.add_resting(op.id, op.side, op.price, op.qty);
      const bool o = oracle.add_resting(op.id, mirror(op.side), op.price, op.qty);
      if (e != o) {
        report(p, seed, i, op, "add_resting return value", book, oracle);
        return false;
      }
      if (e == dup) {
        report(p, seed, i, op, dup ? "duplicate add accepted" : "fresh add refused", book, oracle);
        return false;
      }
      if (e) ledger.rest(op.id, op.side, op.price, op.qty);
    } else if (roll < add_cut + 25) {
      op.kind = roll < add_cut + 15 ? 'E' : 'X';
      op.id = stale ? 0 : ledger.take_live(rng);
      const auto pos = ledger.position(op.id);
      if (op.id == 0) op.id = next_id + rng.below(next_id);  // never issued or long dead
      // Live target: usually a legal quantity, sometimes one share too many,
      // which the book must refuse without touching the order.
      const bool over = pos && rng.pct() < 10;
      op.qty = pos ? (over ? pos->qty + 1 + rng.span(5) : 1 + rng.span(pos->qty)) : 1 + rng.span(p.max_qty);

      const bool expect = pos.has_value() && !over;
      bool e, o;
      if (op.kind == 'E') {
        const auto ep = book.execute(op.id, op.qty);
        const auto op_ = oracle.execute(op.id, op.qty);
        if (ep != op_) {
          report(p, seed, i, op, "execute price", book, oracle);
          return false;
        }
        e = ep.has_value();
        o = op_.has_value();
        if (e && *ep != pos->price) {
          report(p, seed, i, op, "execute price vs ledger", book, oracle);
          return false;
        }
      } else {
        e = book.reduce(op.id, op.qty);
        o = oracle.reduce(op.id, op.qty);
      }
      if (e != o || e != expect) {
        report(p, seed, i, op, op.kind == 'E' ? "execute outcome" : "reduce outcome", book, oracle);
        return false;
      }
      if (e) {
        ++out->fills;
        if (const char* what = ledger.fill(op.id, op.qty)) {
          report(p, seed, i, op, what, book, oracle);
          return false;
        }
      }
      if (pos && ledger.position(op.id)) ledger.keep(op.id);  // still resting — re-arm
    } else if (roll < 85) {
      op.kind = 'D';
      op.id = stale ? 0 : ledger.take_live(rng);
      if (op.id == 0) op.id = next_id + rng.below(next_id);
      const bool expect = ledger.cancel(op.id);
      const bool e = book.remove(op.id);
      const bool o = oracle.remove(op.id);
      ++out->cancels_tried;
      if (e != o || e != expect) {
        report(p, seed, i, op, "remove return value", book, oracle);
        return false;
      }
      if (e) ++out->cancels_hit;
    } else {
      op.kind = 'U';
      op.id = stale ? 0 : ledger.take_live(rng);
      const auto pos = ledger.position(op.id);
      if (op.id == 0) op.id = next_id + rng.below(next_id);
      op.new_id = next_id++;
      op.side = pos ? pos->side : ob::Side::Buy;
      op.price = quote(op.side);
      op.qty = 1 + rng.span(p.max_qty);

      const bool e = book.replace(op.id, op.new_id, op.price, op.qty);
      const bool o = oracle.replace(op.id, op.new_id, op.price, op.qty);
      if (e != o || e != pos.has_value()) {
        report(p, seed, i, op, "replace return value", book, oracle);
        return false;
      }
      if (e) {
        ledger.cancel(op.id);
        ledger.rest(op.new_id, op.side, op.price, op.qty);
      }
    }

    if (const char* what = state_diff(book, oracle, ledger)) {
      report(p, seed, i, op, what, book, oracle);
      return false;
    }
  }
  out->secs = secs_between(t0, Clock::now());

  out->bid_levels = book.level_count(ob::Side::Buy);
  out->ask_levels = book.level_count(ob::Side::Sell);
  out->resting = ledger.resting();
  return true;
}

void usage(const char* argv0) {
  std::fprintf(stderr, "usage: %s [--ops N] [--seed S] [--profile NAME]\n", argv0);
  std::fprintf(stderr, "profiles:\n");
  for (const auto& p : kProfiles) std::fprintf(stderr, "  %-9s %s\n", p.name, p.what);
  std::fprintf(stderr, "  %-9s %s\n", kEventProfile.name, kEventProfile.what);
}

}  // namespace

int main(int argc, char** argv) {
  long long ops = 400'000;  // five profiles, so a bare run is 2M ops
  uint64_t seed = 0;
  bool seeded = false;
  const char* only = nullptr;

  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--ops") == 0 && i + 1 < argc) {
      ops = std::atoll(argv[++i]);
    } else if (std::strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
      seed = std::strtoull(argv[++i], nullptr, 10);
      seeded = true;
    } else if (std::strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
      only = argv[++i];
    } else {
      usage(argv[0]);
      return 1;
    }
  }
  if (ops <= 0) {
    usage(argv[0]);
    return 1;
  }

  // A fresh seed every run, so each CI push explores ground no previous run
  // covered; printed up front so that a failure is replayable even when the
  // output above it is lost.
  if (!seeded) {
    std::random_device rd;
    seed = (static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(rd()) ^
           static_cast<uint64_t>(Clock::now().time_since_epoch().count());
  }

  std::printf("fuzz        seed %llu · %lld ops per profile · engine vs frozen oracle\n",
              static_cast<unsigned long long>(seed), ops);
  std::printf("  %-9s %10s %11s %15s %9s %9s %8s %8s\n", "profile", "ops", "fills", "cancels hit",
              "levels", "resting", "wall", "Mops/s");

  long long total_ops = 0;
  double total_secs = 0;
  bool ran_any = false;

  for (size_t i = 0; i < kProfileCount; ++i) {
    const Profile& p = kProfiles[i];
    if (only != nullptr && std::strcmp(only, p.name) != 0) continue;
    ran_any = true;

    // Derived from the top-level seed and the profile's position, so one seed
    // reproduces every profile and --profile replays one of them unchanged.
    const uint64_t profile_seed = Rng(seed ^ (0x9E3779B97F4A7C15ull * (i + 1))).next();

    Stats s;
    if (!run_profile(p, ops, seed, profile_seed, &s)) return 1;

    std::printf("  %-9s %10lld %11lld %8lld/%-6lld %4zu/%-4zu %9zu %7.2fs %8.2f\n", p.name, ops,
                s.fills, s.cancels_hit, s.cancels_tried, s.bid_levels, s.ask_levels, s.resting,
                s.secs, static_cast<double>(ops) / s.secs / 1e6);
    std::fflush(stdout);
    total_ops += ops;
    total_secs += s.secs;
  }

  if (only == nullptr || std::strcmp(only, kEventProfile.name) == 0) {
    ran_any = true;
    const uint64_t profile_seed =
        Rng(seed ^ (0x9E3779B97F4A7C15ull * (kProfileCount + 1))).next();
    Stats s;
    if (!run_event_profile(ops, seed, profile_seed, &s)) return 1;
    std::printf("  %-9s %10lld %11lld %8lld/%-6lld %4zu/%-4zu %9zu %7.2fs %8.2f\n",
                kEventProfile.name, ops, s.fills, s.cancels_hit, s.cancels_tried, s.bid_levels,
                s.ask_levels, s.resting, s.secs, static_cast<double>(ops) / s.secs / 1e6);
    std::fflush(stdout);
    total_ops += ops;
    total_secs += s.secs;
  }

  if (!ran_any) {
    std::fprintf(stderr, "no such profile: %s\n", only);
    usage(argv[0]);
    return 1;
  }

  std::printf("\nok — %lld ops, no divergence, %.2fs\n", total_ops, total_secs);
  return 0;
}
