// Deterministic mixed-workload benchmark for the matching engine.
//
// Workload (seeded, reproducible): 60% limit orders quoted around a drifting
// fair value, 25% cancels of random live orders, 15% small market orders.
//
// The op stream is generated before anything is timed, with cancel targets
// already resolved to concrete order ids, so the timed loops call into the book
// and do nothing else — no RNG draws, no live-order bookkeeping, no branching
// on generator state. An earlier version of this file timed all of that
// alongside the book and published the total as the engine's per-op cost.
//
// Two timed passes over that one stream:
//   throughput — a single clock pair around the whole loop, nothing per op
//   latency    — a clock pair per op, feeding the histogram
// One pass cannot honestly do both: a clock pair costs a meaningful fraction of
// the ops it measures. Splitting keeps the throughput number free of
// instrumentation and lets the latency pass pay for the detail it needs.
//
// Both passes replay the same stream against a fresh book and are checked
// against the generator's fill count and final book shape. A benchmark that
// silently replayed something else would be worse than no benchmark.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <unordered_map>
#include <vector>

#include "hist.hpp"
#include "matching.hpp"

namespace {

using Clock = std::chrono::steady_clock;

uint64_t ns_between(Clock::time_point a, Clock::time_point b) {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
}

// Resting orders the workload aims to keep on the book, and how often a limit
// order takes liquidity below and above that mark (out of 10).
constexpr size_t kTargetResting = 8'000;
constexpr int kTakeNormal = 1;
constexpr int kTakeOverTarget = 5;

enum class Kind : uint8_t { Limit = 0, Cancel = 1, Market = 2 };
constexpr int kKindCount = 3;
const char* const kKindName[kKindCount] = {"limit", "cancel", "market"};

struct Op {
  Kind kind;
  ob::Side side;    // limit and market
  int64_t price;    // limit only
  int64_t qty;      // limit and market
  uint64_t target;  // cancel only: the resting order to pull
};

struct Workload {
  std::vector<Op> ops;
  long long fills = 0;    // over the whole stream, warmup included
  size_t bid_levels = 0;  // final book shape, for replay verification
  size_t ask_levels = 0;
  size_t resting = 0;     // orders left on the book at the end
};

// Runs the workload once against a scratch book so that each cancel can be
// recorded against the order id it actually pulls. Replay reproduces those ids
// exactly: the engine hands them out sequentially, and the op sequence is
// identical, so the same call order yields the same ids.
Workload generate(long long total, uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::uniform_int_distribution<int> pct(0, 99);
  std::uniform_int_distribution<int> qty_d(1, 20);
  std::uniform_int_distribution<int> off_d(0, 15);    // how deep a passive quote sits
  std::uniform_int_distribution<int> cross_d(0, 3);   // how far an aggressive one reaches
  std::uniform_int_distribution<int> take_d(0, 9);    // 1 in 10 limits takes liquidity
  std::uniform_int_distribution<int> drift_d(-1, 1);

  ob::MatchingEngine book;
  int64_t fair = 10'000;

  // What is actually still on the book, and a vector to sample from. Orders
  // leave the book by being filled, which the sampler cannot see, so `live`
  // accumulates ids that are already gone and they get discarded on the way
  // out. Skipping this is not a small inaccuracy: sampling blindly makes ~97%
  // of the cancels miss, and the workload silently becomes a benchmark of
  // failed hash lookups instead of cancels.
  std::unordered_map<uint64_t, int64_t> resting;
  std::vector<uint64_t> live;
  live.reserve(1 << 20);

  const auto consume_fills = [&](const std::vector<ob::Fill>& fills) {
    for (const auto& f : fills) {
      const auto it = resting.find(f.maker_id);
      if (it == resting.end()) continue;
      it->second -= f.qty;
      if (it->second <= 0) resting.erase(it);
    }
  };

  // Draws sampled ids until one is still resting, dropping the dead as it goes.
  // Returns 0 once nothing is left to cancel.
  const auto take_resting_id = [&]() -> uint64_t {
    while (!live.empty()) {
      std::uniform_int_distribution<size_t> pick(0, live.size() - 1);
      const size_t at = pick(rng);
      const uint64_t id = live[at];
      live[at] = live.back();
      live.pop_back();
      if (resting.count(id) != 0) return id;
    }
    return 0;
  };

  Workload w;
  w.ops.reserve(static_cast<size_t>(total));

  for (long long i = 0; i < total; ++i) {
    const int roll = pct(rng);
    fair += drift_d(rng);

    if (roll < 60) {
      const ob::Side side = (roll & 1) ? ob::Side::Buy : ob::Side::Sell;

      // Most limit orders join the book and a minority take liquidity, which is
      // what gives the book depth to work against. Quoting both sides around
      // one fair value instead — the obvious thing — makes the ranges overlap,
      // so nearly everything crosses on arrival and the book never holds more
      // than a few levels.
      //
      // Arrivals and removals are independent rates, so any imbalance between
      // them compounds: the book either drains to nothing or grows all run.
      // Left alone it reaches ~3,500 orders at a single price, which no real
      // book does, and a FIFO scan through that would flatter any measurement
      // of cancel. Taking liquidity more often while above target supplies the
      // missing restoring force and holds depth near kTargetResting, without
      // disturbing the 60/25/15 op mix.
      const bool aggressive =
          take_d(rng) < (resting.size() > kTargetResting ? kTakeOverTarget : kTakeNormal);
      const auto touch = side == ob::Side::Buy ? book.best_ask() : book.best_bid();
      const int64_t ref = touch ? *touch : fair;
      const int64_t quoted =
          side == ob::Side::Buy
              ? (aggressive ? ref + cross_d(rng) : ref - 1 - off_d(rng))
              : (aggressive ? ref - cross_d(rng) : ref + 1 + off_d(rng));
      const int64_t price = quoted > 0 ? quoted : 1;
      const int64_t qty = qty_d(rng);
      const auto r = book.submit_limit(side, price, qty);
      consume_fills(r.fills);
      w.fills += static_cast<long long>(r.fills.size());
      if (r.rested_qty > 0) {
        resting.emplace(r.order_id, r.rested_qty);
        live.push_back(r.order_id);
      }
      w.ops.push_back(Op{Kind::Limit, side, price, qty, 0});
      continue;
    }

    // Cancel if there is anything to cancel; otherwise fall through to a
    // market order, which is what the empty-book case did before.
    const uint64_t target = roll < 85 ? take_resting_id() : 0;
    if (target != 0) {
      book.cancel(target);
      resting.erase(target);
      w.ops.push_back(Op{Kind::Cancel, ob::Side::Buy, 0, 0, target});
    } else {
      const ob::Side side = (roll & 1) ? ob::Side::Buy : ob::Side::Sell;
      const int64_t qty = qty_d(rng);
      const auto r = book.submit_market(side, qty);
      consume_fills(r.fills);
      w.fills += static_cast<long long>(r.fills.size());
      w.ops.push_back(Op{Kind::Market, side, 0, qty, 0});
    }
  }

  w.bid_levels = book.level_count(ob::Side::Buy);
  w.ask_levels = book.level_count(ob::Side::Sell);
  w.resting = resting.size();
  return w;
}

// Returns the fill count so both passes observe the result — otherwise the
// compiler is free to decide the work is dead.
inline long long apply(ob::MatchingEngine& book, const Op& op) {
  switch (op.kind) {
    case Kind::Limit:
      return static_cast<long long>(
          book.submit_limit(op.side, op.price, op.qty).fills.size());
    case Kind::Cancel:
      book.cancel(op.target);
      return 0;
    case Kind::Market:
      return static_cast<long long>(book.submit_market(op.side, op.qty).fills.size());
  }
  return 0;
}

bool verify(const ob::MatchingEngine& book, const Workload& w, long long fills, const char* pass) {
  const size_t bids = book.level_count(ob::Side::Buy);
  const size_t asks = book.level_count(ob::Side::Sell);
  if (fills == w.fills && bids == w.bid_levels && asks == w.ask_levels) return true;
  std::fprintf(stderr,
               "replay diverged in the %s pass: %lld fills vs %lld, "
               "levels %zu/%zu vs %zu/%zu\n",
               pass, fills, w.fills, bids, asks, w.bid_levels, w.ask_levels);
  return false;
}

struct TimerInfo {
  uint64_t floor_ns;   // smallest non-zero gap two reads can resolve
  uint64_t overhead_ns;  // what a latency sample costs before the op is counted
};

volatile uint64_t g_sink = 0;

// Percentiles are worth exactly as much as the clock underneath them. Apple
// Silicon's steady_clock ticks about every 42 ns — the same order as a cancel —
// so the floor is measured and printed rather than assumed, and the reporting
// refuses to quote percentiles below it.
//
// The overhead is measured in the same shape the latency loop uses (clock pair
// wrapped around one call) with nothing in the middle, so it captures what an
// actual sample pays rather than the cost of two isolated clock reads.
TimerInfo calibrate() {
  constexpr int kSamples = 200'000;

  uint64_t floor_ns = UINT64_MAX;
  for (int i = 0; i < kSamples; ++i) {
    const auto a = Clock::now();
    const auto b = Clock::now();
    const uint64_t d = ns_between(a, b);
    if (d > 0 && d < floor_ns) floor_ns = d;
  }
  if (floor_ns == UINT64_MAX) floor_ns = 0;

  uint64_t total = 0;
  uint64_t sink = 0;
  for (int i = 0; i < kSamples; ++i) {
    const auto t0 = Clock::now();
    // A statement the optimizer must keep, standing in for the op call.
    asm volatile("" ::: "memory");
    const auto t1 = Clock::now();
    const uint64_t took = ns_between(t0, t1);
    total += took;
    sink += took;
  }
  g_sink = sink;

  return TimerInfo{floor_ns, total / kSamples};
}

double run_throughput(const Workload& w, long long warmup) {
  ob::MatchingEngine book;
  long long fills = 0;
  const auto& ops = w.ops;

  for (long long i = 0; i < warmup; ++i) fills += apply(book, ops[static_cast<size_t>(i)]);

  const auto t0 = Clock::now();
  for (size_t i = static_cast<size_t>(warmup); i < ops.size(); ++i) fills += apply(book, ops[i]);
  const auto t1 = Clock::now();

  if (!verify(book, w, fills, "throughput")) std::exit(1);
  return static_cast<double>(ns_between(t0, t1)) / 1e9;
}

// Samples are recorded raw. A sample is (op + one clock read), and the clock
// read is a constant bias, so it is removed once at report time rather than
// per sample: subtracting it from each sample and clamping at zero would drag
// every sub-tick op down to zero and report a mean far below the truth.
void run_latency(const Workload& w, long long warmup, bench::Histogram* by_kind,
                 bench::Histogram& all) {
  ob::MatchingEngine book;
  long long fills = 0;
  const auto& ops = w.ops;

  for (long long i = 0; i < warmup; ++i) fills += apply(book, ops[static_cast<size_t>(i)]);

  for (size_t i = static_cast<size_t>(warmup); i < ops.size(); ++i) {
    const Op& op = ops[i];
    const auto t0 = Clock::now();
    fills += apply(book, op);
    const auto t1 = Clock::now();
    const uint64_t took = ns_between(t0, t1);
    by_kind[static_cast<int>(op.kind)].record(took);
    all.record(took);
  }

  if (!verify(book, w, fills, "latency")) std::exit(1);
}

// Quantization is unbiased across millions of samples, so a mean survives a
// coarse clock. A single percentile does not: below one tick the only honest
// statement is an upper bound.
void print_stat(uint64_t raw, const TimerInfo& t, int width) {
  const uint64_t corrected = raw > t.overhead_ns ? raw - t.overhead_ns : 0;
  char cell[32];
  if (corrected < t.floor_ns) {
    std::snprintf(cell, sizeof(cell), "<%llu", static_cast<unsigned long long>(t.floor_ns));
  } else {
    std::snprintf(cell, sizeof(cell), "%llu", static_cast<unsigned long long>(corrected));
  }
  std::printf(" %*s", width, cell);
}

void print_mean(const bench::Histogram& h, const TimerInfo& t, int width) {
  const double mean = h.mean() - static_cast<double>(t.overhead_ns);
  char cell[32];
  if (mean < static_cast<double>(t.floor_ns)) {
    std::snprintf(cell, sizeof(cell), "<%llu", static_cast<unsigned long long>(t.floor_ns));
  } else {
    std::snprintf(cell, sizeof(cell), "%.0f", mean);
  }
  std::printf(" %*s", width, cell);
}

void print_row(const char* name, const bench::Histogram& h, const TimerInfo& t) {
  if (h.count() == 0) return;
  std::printf("  %-8s %10llu", name, static_cast<unsigned long long>(h.count()));
  print_mean(h, t, 7);
  print_stat(h.percentile(50), t, 7);
  print_stat(h.percentile(90), t, 7);
  print_stat(h.percentile(99), t, 7);
  print_stat(h.percentile(99.9), t, 8);
  print_stat(h.max(), t, 9);
  std::printf("\n");
}

// Cancel cost against the number of orders resting at one price.
//
// A cancel is far too fast for a 41 ns clock to time individually, so a whole
// sweep of them is timed with one clock pair and divided — the same reason a
// stopwatch times a lap, not a footstep. That costs the distribution and keeps
// the average, which is the right trade here: the question is how the average
// scales, not what its tail looks like.
//
// This is the measurement M3 exists to move. Today a cancel binary-searches to
// the level and then walks the FIFO to find its order, so cost should climb
// with depth; an intrusive list and a handle map should flatten it.
void run_cancel_scaling() {
  constexpr int kLevels = 64;

  std::printf("\ncancel scaling (bulk-timed sweep, shuffled cancel order)\n");
  std::printf("  %11s %10s %12s\n", "per level", "cancels", "ns/cancel");

  for (const int per_level : {1, 4, 16, 64, 256, 1024}) {
    ob::MatchingEngine book;
    std::vector<uint64_t> ids;
    ids.reserve(static_cast<size_t>(kLevels) * static_cast<size_t>(per_level));

    // Bids only, so nothing can cross and every order rests.
    for (int lvl = 0; lvl < kLevels; ++lvl) {
      const int64_t price = 1000 + lvl;
      for (int k = 0; k < per_level; ++k) {
        ids.push_back(book.submit_limit(ob::Side::Buy, price, 1).order_id);
      }
    }

    // Shuffled: cancelling in insertion order would only ever pull from the
    // front of each FIFO, which is the one case that is already cheap.
    std::mt19937_64 rng(7);
    std::shuffle(ids.begin(), ids.end(), rng);

    size_t removed = 0;
    const auto t0 = Clock::now();
    for (const uint64_t id : ids) removed += book.cancel(id) ? 1 : 0;
    const auto t1 = Clock::now();
    g_sink = removed;

    if (removed != ids.size()) {
      std::fprintf(stderr, "cancel scaling: %zu of %zu cancels missed\n", removed, ids.size());
      std::exit(1);
    }
    std::printf("  %11d %10zu %12.1f\n", per_level, ids.size(),
                static_cast<double>(ns_between(t0, t1)) / static_cast<double>(ids.size()));
  }
}

void usage(const char* argv0) {
  std::fprintf(stderr, "usage: %s [--ops N] [--seed S]\n", argv0);
}

}  // namespace

int main(int argc, char** argv) {
  long long ops = 2'000'000;
  uint64_t seed = 42;

  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--ops") == 0 && i + 1 < argc) {
      ops = std::atoll(argv[++i]);
    } else if (std::strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
      seed = std::strtoull(argv[++i], nullptr, 10);
    } else {
      usage(argv[0]);
      return 1;
    }
  }
  if (ops <= 0) {
    usage(argv[0]);
    return 1;
  }

  const long long warmup = ops / 10 < 100'000 ? ops / 10 : 100'000;
  const TimerInfo timer = calibrate();
  const Workload w = generate(ops + warmup, seed);

  const double secs = run_throughput(w, warmup);

  bench::Histogram by_kind[kKindCount];
  bench::Histogram all;
  run_latency(w, warmup, by_kind, all);

  std::printf("workload    %lld ops after %lld warmup · seed %llu\n", ops, warmup,
              static_cast<unsigned long long>(seed));
  std::printf("            60%% limit / 25%% cancel / 15%% market around a drifting fair value\n");
  std::printf("            %lld fills · book held near %zu resting orders\n", w.fills,
              kTargetResting);
  std::printf("            ended %zu bid / %zu ask levels · %zu orders · %.0f per level\n",
              w.bid_levels, w.ask_levels, w.resting,
              static_cast<double>(w.resting) /
                  static_cast<double>(w.bid_levels + w.ask_levels));
  std::printf("timer       steady_clock · %llu ns floor · %llu ns sample overhead\n",
              static_cast<unsigned long long>(timer.floor_ns),
              static_cast<unsigned long long>(timer.overhead_ns));

  std::printf("\nthroughput  (one clock pair around the whole loop, no per-op cost)\n");
  std::printf("  wall        %.3f s\n", secs);
  std::printf("  throughput  %.2f M ops/s\n", static_cast<double>(ops) / secs / 1e6);
  std::printf("  mean        %.0f ns/op\n", secs / static_cast<double>(ops) * 1e9);

  std::printf("\nlatency     (per-op clock pair, sample overhead subtracted)\n");
  std::printf("  %-8s %10s %7s %7s %7s %7s %8s %9s\n", "op", "n", "mean", "p50", "p90", "p99",
              "p99.9", "max");
  for (int k = 0; k < kKindCount; ++k) print_row(kKindName[k], by_kind[k], timer);
  print_row("all", all, timer);

  std::printf("\n  A %llu ns clock cannot resolve a sub-tick op: those cells read <%llu.\n",
              static_cast<unsigned long long>(timer.floor_ns),
              static_cast<unsigned long long>(timer.floor_ns));
  std::printf("  A mean survives it — quantization averages out over millions of\n");
  std::printf("  samples — but a single percentile does not, so anything under one\n");
  std::printf("  tick is reported as a bound rather than invented. The tail is\n");
  std::printf("  hundreds of ticks wide and is measured properly. The sweep below\n");
  std::printf("  times in bulk, which resolves what a per-op clock cannot.\n");

  run_cancel_scaling();
  return 0;
}
