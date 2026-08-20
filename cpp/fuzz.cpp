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
// The generator uses its own splitmix64 rather than <random>: the distributions
// in <random> are not specified to produce identical sequences across standard
// libraries, so a seed printed by a failure on this laptop would replay as a
// different run in Linux CI — which is the only reason to print it.
//
// Today the oracle is a byte-for-byte copy of the engine, so a divergence here
// would mean a miscompile. That is the intended state: the net is built before
// M3 moves the engine, because a correctness net that arrives with the change
// it was meant to catch is worth nothing. What can fail today is the sanitizer
// build, which fuzzes for undefined behaviour rather than for wrong answers.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <unordered_map>
#include <vector>

#include "orderbook.hpp"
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
// statistical quality — the modulo bias in below() is one part in 2^57 at these
// bounds, which no order book can tell from uniform.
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

// ── comparison ───────────────────────────────────────────────────────────────
// Both return the name of the first thing the two disagree on, or nullptr.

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

const char* book_diff(const ob::OrderBook& e, const obref::OrderBook& o) {
  if (e.best_bid() != o.best_bid()) return "best bid";
  if (e.best_ask() != o.best_ask()) return "best ask";
  if (e.spread() != o.spread()) return "spread";
  if (e.mid() != o.mid()) return "mid";
  for (const ob::Side side : {ob::Side::Buy, ob::Side::Sell}) {
    const size_t levels = e.level_count(side);
    if (levels != o.level_count(mirror(side))) {
      return side == ob::Side::Buy ? "bid level count" : "ask level count";
    }
    // The whole side, not the top ten: a book that is right at the touch and
    // wrong six levels down is a book that will be wrong at the touch later.
    if (e.depth(side, levels) != o.depth(mirror(side), levels)) {
      return side == ob::Side::Buy ? "bid depth" : "ask depth";
    }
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

void report(const Profile& p, uint64_t seed, long long index, const Op& op, const char* what,
            const ob::OrderBook& e, const obref::OrderBook& o) {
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
  ob::OrderBook engine;
  obref::OrderBook oracle;

  // What the generator believes is still on the book. Orders also leave by
  // being filled, which the sampler cannot see, so `live` accumulates ids that
  // are already gone and they are discarded on the way out. Without this ~97%
  // of cancels miss and the profile quietly stops testing cancel at all.
  std::unordered_map<uint64_t, int64_t> resting;
  std::vector<uint64_t> live;
  uint64_t issued = 0;
  int64_t fair = 10'000;

  const auto consume_fills = [&](const std::vector<ob::Fill>& fills) {
    for (const auto& f : fills) {
      const auto it = resting.find(f.maker_id);
      if (it == resting.end()) continue;
      it->second -= f.qty;
      if (it->second <= 0) resting.erase(it);
    }
  };

  const auto take_resting_id = [&]() -> uint64_t {
    while (!live.empty()) {
      const size_t at = static_cast<size_t>(rng.below(live.size()));
      const uint64_t id = live[at];
      live[at] = live.back();
      live.pop_back();
      if (resting.count(id) != 0) return id;
    }
    return 0;
  };

  const auto t0 = Clock::now();
  for (long long i = 0; i < ops; ++i) {
    const int roll = rng.pct();
    fair += rng.span(3) - 1;
    if (fair < 100) fair = 100;

    Op op{};
    if (roll < p.limit_pct) {
      op.kind = Kind::Limit;
      op.side = (rng.next() & 1) ? ob::Side::Buy : ob::Side::Sell;
      const bool over = resting.size() > p.target_resting;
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
      op.target = stale ? 0 : take_resting_id();
      if (op.target == 0) op.target = issued == 0 ? 1 : 1 + rng.below(issued);
    } else {
      op.kind = Kind::Market;
      op.side = (rng.next() & 1) ? ob::Side::Buy : ob::Side::Sell;
      op.qty = 1 + rng.span(p.max_qty);
    }

    if (op.kind == Kind::Cancel) {
      const bool hit = engine.cancel(op.target);
      const bool oracle_hit = oracle.cancel(op.target);
      ++out->cancels_tried;
      if (hit != oracle_hit) {
        report(p, seed, i, op, "cancel return value", engine, oracle);
        return false;
      }
      if (hit) {
        resting.erase(op.target);
        ++out->cancels_hit;
      }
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
      consume_fills(e.fills);
      out->fills += static_cast<long long>(e.fills.size());
      if (e.rested_qty > 0) {
        resting.emplace(e.order_id, e.rested_qty);
        live.push_back(e.order_id);
      }
    }

    if (const char* what = book_diff(engine, oracle)) {
      report(p, seed, i, op, what, engine, oracle);
      return false;
    }
  }
  out->secs = secs_between(t0, Clock::now());

  out->bid_levels = engine.level_count(ob::Side::Buy);
  out->ask_levels = engine.level_count(ob::Side::Sell);
  out->resting = resting.size();
  return true;
}

void usage(const char* argv0) {
  std::fprintf(stderr, "usage: %s [--ops N] [--seed S] [--profile NAME]\n", argv0);
  std::fprintf(stderr, "profiles:\n");
  for (const auto& p : kProfiles) std::fprintf(stderr, "  %-9s %s\n", p.name, p.what);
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

  if (!ran_any) {
    std::fprintf(stderr, "no such profile: %s\n", only);
    usage(argv[0]);
    return 1;
  }

  std::printf("\nok — %lld ops, no divergence, %.2fs\n", total_ops, total_secs);
  return 0;
}
