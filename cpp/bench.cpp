// Deterministic mixed-workload benchmark for the matching engine.
//
// Workload (seeded, reproducible): 60% limit orders quoted around a drifting
// fair value, 25% cancels of random live orders, 15% small market orders.
// Reports wall time, throughput, and mean latency per operation.

#include <chrono>
#include <cstdio>
#include <random>
#include <vector>

#include "orderbook.hpp"

int main(int argc, char** argv) {
  const long long N = argc > 1 ? std::atoll(argv[1]) : 2'000'000;
  const long long WARMUP = 100'000;

  std::mt19937_64 rng(42);
  std::uniform_int_distribution<int> pct(0, 99);
  std::uniform_int_distribution<int> qty_d(1, 20);
  std::uniform_int_distribution<int> off_d(-8, 8);
  std::uniform_int_distribution<int> drift_d(-1, 1);

  ob::OrderBook book;
  int64_t fair = 10'000;
  std::vector<uint64_t> live;
  live.reserve(1 << 20);
  long long fills = 0;

  auto op = [&](long long i) {
    (void)i;
    const int roll = pct(rng);
    fair += drift_d(rng);
    if (roll < 60) {
      const auto side = (roll & 1) ? ob::Side::Buy : ob::Side::Sell;
      const int64_t px = fair + off_d(rng) + (side == ob::Side::Buy ? -2 : 2);
      auto r = book.submit_limit(side, px > 0 ? px : 1, qty_d(rng));
      fills += static_cast<long long>(r.fills.size());
      if (r.rested_qty > 0) live.push_back(r.order_id);
    } else if (roll < 85 && !live.empty()) {
      std::uniform_int_distribution<size_t> pick(0, live.size() - 1);
      const size_t at = pick(rng);
      book.cancel(live[at]);
      live[at] = live.back();
      live.pop_back();
    } else {
      const auto side = (roll & 1) ? ob::Side::Buy : ob::Side::Sell;
      auto r = book.submit_market(side, qty_d(rng));
      fills += static_cast<long long>(r.fills.size());
    }
  };

  for (long long i = 0; i < WARMUP; ++i) op(i);

  const auto t0 = std::chrono::steady_clock::now();
  for (long long i = 0; i < N; ++i) op(i);
  const auto t1 = std::chrono::steady_clock::now();

  const double secs = std::chrono::duration<double>(t1 - t0).count();
  std::printf("ops        %lld\n", N);
  std::printf("fills      %lld\n", fills);
  std::printf("levels     bid=%zu ask=%zu (live at end)\n",
              book.level_count(ob::Side::Buy), book.level_count(ob::Side::Sell));
  std::printf("wall       %.3f s\n", secs);
  std::printf("throughput %.1f M ops/s\n", N / secs / 1e6);
  std::printf("latency    %.0f ns/op (mean)\n", secs / N * 1e9);
  return 0;
}
