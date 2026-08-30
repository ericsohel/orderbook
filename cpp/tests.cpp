// Mirrors test/engine.test.js — the same case list, so the C++ engine and the
// JS reference implementation are held to identical semantics.

#include <cstdio>
#include <cstdlib>

#include "matching.hpp"

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                    \
  do {                                                                 \
    ++checks;                                                          \
    if (!(cond)) {                                                     \
      ++failures;                                                      \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    }                                                                  \
  } while (0)

using ob::MatchingEngine;
using ob::Side;

static void resting_orders_populate_depth() {
  MatchingEngine b;
  b.submit_limit(Side::Buy, 99, 5);
  b.submit_limit(Side::Sell, 101, 7);
  CHECK(b.best_bid() == 99);
  CHECK(b.best_ask() == 101);
  CHECK(b.spread() == 2);
  CHECK(b.depth(Side::Buy) == (std::vector<std::pair<int64_t, int64_t>>{{99, 5}}));
  CHECK(b.depth(Side::Sell) == (std::vector<std::pair<int64_t, int64_t>>{{101, 7}}));
}

static void crossing_limit_fills_at_maker_price() {
  MatchingEngine b;
  b.submit_limit(Side::Sell, 100, 5);
  auto r = b.submit_limit(Side::Buy, 105, 5);
  CHECK(r.fills.size() == 1);
  CHECK(r.fills[0].price == 100);  // taker was willing to pay 105
  CHECK(r.rested_qty == 0);
  CHECK(!b.best_ask().has_value());
}

static void price_priority() {
  MatchingEngine b;
  auto cheap = b.submit_limit(Side::Sell, 100, 1).order_id;
  auto rich = b.submit_limit(Side::Sell, 102, 1).order_id;
  auto r = b.submit_limit(Side::Buy, 102, 2);
  CHECK(r.fills.size() == 2);
  CHECK(r.fills[0].maker_id == cheap && r.fills[0].price == 100);
  CHECK(r.fills[1].maker_id == rich && r.fills[1].price == 102);
}

static void time_priority_fifo() {
  MatchingEngine b;
  auto first = b.submit_limit(Side::Sell, 100, 3).order_id;
  auto second = b.submit_limit(Side::Sell, 100, 3).order_id;
  auto r = b.submit_limit(Side::Buy, 100, 4);
  CHECK(r.fills.size() == 2);
  CHECK(r.fills[0].maker_id == first && r.fills[0].qty == 3);
  CHECK(r.fills[1].maker_id == second && r.fills[1].qty == 1);
}

static void partial_fill_rests_remainder() {
  MatchingEngine b;
  b.submit_limit(Side::Sell, 100, 2);
  auto r = b.submit_limit(Side::Buy, 100, 5);
  CHECK(r.fills.size() == 1 && r.fills[0].qty == 2);
  CHECK(r.rested_qty == 3);
  CHECK(b.best_bid() == 100);
  CHECK(b.depth(Side::Buy) == (std::vector<std::pair<int64_t, int64_t>>{{100, 3}}));
}

static void market_walks_multiple_levels() {
  MatchingEngine b;
  b.submit_limit(Side::Sell, 100, 2);
  b.submit_limit(Side::Sell, 101, 2);
  b.submit_limit(Side::Sell, 102, 2);
  auto r = b.submit_market(Side::Buy, 5);
  CHECK(r.fills.size() == 3);
  CHECK(r.fills[0].price == 100 && r.fills[0].qty == 2);
  CHECK(r.fills[1].price == 101 && r.fills[1].qty == 2);
  CHECK(r.fills[2].price == 102 && r.fills[2].qty == 1);
  CHECK(b.depth(Side::Sell) == (std::vector<std::pair<int64_t, int64_t>>{{102, 1}}));
}

static void market_on_empty_book_is_ioc() {
  MatchingEngine b;
  auto r = b.submit_market(Side::Buy, 5);
  CHECK(r.fills.empty());
  CHECK(r.rested_qty == 0);
  CHECK(!b.best_bid().has_value());
}

static void cancel_removes_and_empties_level() {
  MatchingEngine b;
  auto id = b.submit_limit(Side::Buy, 99, 5).order_id;
  CHECK(b.cancel(id));
  CHECK(!b.best_bid().has_value());
  CHECK(!b.cancel(id));  // already gone
}

static void cancel_preserves_fifo() {
  MatchingEngine b;
  auto a = b.submit_limit(Side::Sell, 100, 1).order_id;
  auto bb = b.submit_limit(Side::Sell, 100, 1).order_id;
  auto c = b.submit_limit(Side::Sell, 100, 1).order_id;
  CHECK(b.cancel(bb));
  auto r = b.submit_limit(Side::Buy, 100, 2);
  CHECK(r.fills.size() == 2);
  CHECK(r.fills[0].maker_id == a);
  CHECK(r.fills[1].maker_id == c);
}

static void mid_fallbacks() {
  MatchingEngine b;
  CHECK(!b.mid().has_value());
  b.submit_limit(Side::Buy, 98, 1);
  CHECK(b.mid() == 98.0);
  b.submit_limit(Side::Sell, 100, 1);
  CHECK(b.mid() == 99.0);
}

static void fills_carry_maker_and_taker_ids() {
  MatchingEngine b;
  auto m1 = b.submit_limit(Side::Sell, 100, 2).order_id;
  auto m2 = b.submit_limit(Side::Sell, 101, 2).order_id;
  auto r = b.submit_limit(Side::Buy, 101, 3);
  CHECK(r.fills.size() == 2);
  CHECK(r.fills[0].maker_id == m1 && r.fills[1].maker_id == m2);
  CHECK(r.fills[0].taker_id == r.order_id && r.fills[1].taker_id == r.order_id);
}

static void invalid_orders_throw() {
  MatchingEngine b;
  bool threw = false;
  try { b.submit_limit(Side::Buy, 100, 0); } catch (const std::invalid_argument&) { threw = true; }
  CHECK(threw);
  threw = false;
  try { b.submit_limit(Side::Buy, -5, 1); } catch (const std::invalid_argument&) { threw = true; }
  CHECK(threw);
  threw = false;
  try { b.submit_market(Side::Sell, -1); } catch (const std::invalid_argument&) { threw = true; }
  CHECK(threw);
}

int main() {
  resting_orders_populate_depth();
  crossing_limit_fills_at_maker_price();
  price_priority();
  time_priority_fifo();
  partial_fill_rests_remainder();
  market_walks_multiple_levels();
  market_on_empty_book_is_ioc();
  cancel_removes_and_empties_level();
  cancel_preserves_fifo();
  mid_fallbacks();
  fills_carry_maker_and_taker_ids();
  invalid_orders_throw();

  if (failures == 0) {
    std::printf("ok — %d checks across 12 cases\n", checks);
    return 0;
  }
  std::fprintf(stderr, "%d/%d checks failed\n", failures, checks);
  return 1;
}
